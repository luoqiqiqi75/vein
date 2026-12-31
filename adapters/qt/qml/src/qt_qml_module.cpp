// ----------------------------------------------------------------------------
// qt_qml_module.cpp — ve.qt.qml module (QQmlApplicationEngine + Vein 1.0 QML)
// ----------------------------------------------------------------------------

#include "ve/qt/qml.h"
#include "ve/qt/var.h"

#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/log.h"
#include "ve/core/loop.h"
#include "ve/core/module.h"
#include "ve/core/object.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"
#include "ve/entry.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlError>
#include <QSet>
#include <QStringList>
#include <QThread>
#include <QUrl>
#include <QtGlobal>

namespace ve::qt {

namespace {

QUrl toQmlUrl(const QString& raw)
{
    if (raw.isEmpty()) {
        return {};
    }
    if (raw.startsWith(QLatin1String("qrc:")) || raw.contains(QLatin1String("://"))) {
        return QUrl(raw);
    }
    return QUrl::fromLocalFile(QFileInfo(raw).absoluteFilePath());
}

std::string extractUrlArg(Data* in)
{
    if (Data* url_d = in->find("url")) {
        return url_d->get().toString();
    }
    if (!in->get().isNull()) {
        return in->get().toString();
    }
    if (Data* first = in->child(0)) {
        return first->getString();
    }
    return {};
}

} // namespace

class QtQmlModule : public Module
{
    struct LoadedRoot
    {
        std::string url;
        QPointer<QObject> obj;
        QMetaObject::Connection destroyed_conn;
    };

    QQmlApplicationEngine* _engine = nullptr;
    std::vector<LoadedRoot> _roots;
    std::unique_ptr<Object> _cfg_obs;
    std::shared_ptr<bool> _alive;
    bool _commands_registered = false;

    void syncRuntime()
    {
        _roots.erase(
            std::remove_if(_roots.begin(), _roots.end(), [](const LoadedRoot& r) { return r.obj.isNull(); }),
            _roots.end());

        Data* rt = data()->at("runtime");
        rt->update("ready", !_roots.empty());
        rt->update("root_count", static_cast<int>(_roots.size()));

        Strings live_urls;
        std::unordered_set<std::string> seen;
        for (const LoadedRoot& r : _roots) {
            if (seen.insert(r.url).second) {
                live_urls.push_back(r.url);
            }
        }

        Data* loaded = rt->at("loaded");
        bool same = (loaded->count() == live_urls.sizeAsInt());
        if (same) {
            for (int i = 0; i < loaded->count(); ++i) {
                if (loaded->child(i)->getString() != live_urls[static_cast<std::size_t>(i)]) {
                    same = false;
                    break;
                }
            }
        }
        if (!same) {
            loaded->clear();
            for (const std::string& u : live_urls) {
                loaded->append()->set(Var(u));
            }
        }
    }

    void syncImportPaths()
    {
        if (!_engine) {
            return;
        }
        Data* paths_d = data()->find("config/import_paths");
        if (!paths_d) {
            return;
        }

        QStringList raw_paths;
        if (paths_d->empty()) {
            const std::string single = paths_d->getString();
            if (!single.empty()) {
                raw_paths.append(utf8ToQString(single));
            }
        } else {
            for (const Data* ch : *paths_d) {
                const std::string p = ch->getString();
                if (!p.empty()) {
                    raw_paths.append(utf8ToQString(p));
                }
            }
        }
        if (raw_paths.isEmpty()) {
            return;
        }

        auto apply = [engine = _engine, raw_paths = std::move(raw_paths)]() {
            QStringList existing = engine->importPathList();
            bool added = false;
            for (const QString& raw_p : raw_paths) {
                const QString normalized = (raw_p.startsWith(QLatin1String("qrc:")) || raw_p.contains(QLatin1String("://")))
                    ? raw_p
                    : QDir::cleanPath(QDir::fromNativeSeparators(raw_p));
                if (!existing.contains(raw_p) && !existing.contains(normalized)) {
                    engine->addImportPath(normalized);
                    existing.append(normalized);
                    added = true;
                }
            }
            if (added) {
                engine->clearComponentCache();
            }
        };

        if (QThread::currentThread() == _engine->thread()) {
            apply();
        } else {
            QMetaObject::invokeMethod(_engine, std::move(apply), Qt::QueuedConnection);
        }
    }

    void ensureEngine()
    {
        if (_engine) {
            return;
        }
        _engine = new QQmlApplicationEngine();
        syncImportPaths();
    }

    Result loadUrl(const std::string& raw_url)
    {
        Data* rt = data()->at("runtime");
        if (raw_url.empty()) {
            const std::string err = "empty QML url";
            veLogE << "[ve.qt.qml] " << err;
            rt->set("last_error", err);
            return Result::fail(err);
        }

        const QUrl url = toQmlUrl(utf8ToQString(raw_url));
        if (!url.isValid()) {
            const std::string err = "invalid QML url: " + raw_url;
            veLogE << "[ve.qt.qml] " << err;
            rt->set("last_error", err);
            return Result::fail(err);
        }

        ensureEngine();

        bool creation_failed = false;
        QStringList warning_msgs;

        const QMetaObject::Connection warn_conn = QObject::connect(
            _engine,
            &QQmlEngine::warnings,
            [&](const QList<QQmlError>& warnings) {
                for (const QQmlError& w : warnings) {
                    warning_msgs.append(w.toString());
                }
            });

#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
        const QMetaObject::Connection fail_conn = QObject::connect(
            _engine,
            &QQmlApplicationEngine::objectCreationFailed,
            [&](const QUrl&) { creation_failed = true; });
#else
        const QMetaObject::Connection fail_conn = QObject::connect(
            _engine,
            &QQmlApplicationEngine::objectCreated,
            [&](QObject* obj, const QUrl&) {
                if (!obj) {
                    creation_failed = true;
                }
            });
#endif

        QSet<QObject*> before_objs;
        for (QObject* obj : _engine->rootObjects()) {
            before_objs.insert(obj);
        }

        _engine->load(url);

        QObject::disconnect(fail_conn);
        QObject::disconnect(warn_conn);

        std::vector<QObject*> added_objs;
        for (QObject* obj : _engine->rootObjects()) {
            if (obj && !before_objs.contains(obj)) {
                added_objs.push_back(obj);
            }
        }

        if (!creation_failed && !added_objs.empty()) {
            for (QObject* obj : added_objs) {
                LoadedRoot entry;
                entry.url = raw_url;
                entry.obj = obj;
                entry.destroyed_conn = QObject::connect(
                    obj,
                    &QObject::destroyed,
                    [this, raw_obj = obj]() {
                        auto it = std::find_if(_roots.begin(), _roots.end(), [raw_obj](const LoadedRoot& r) {
                            return r.obj.data() == raw_obj;
                        });
                        if (it != _roots.end()) {
                            _roots.erase(it);
                        }
                        syncRuntime();
                    });
                _roots.push_back(std::move(entry));
            }
            syncRuntime();
            rt->set("last_error", std::string{});
            return Result::ok();
        }

        std::string err = "failed to load QML: " + raw_url;
        if (!warning_msgs.isEmpty()) {
            err += " (" + qStringToUtf8(warning_msgs.join(QStringLiteral("; "))) + ")";
        }
        veLogE << "[ve.qt.qml] " << err;
        syncRuntime();
        rt->set("last_error", err);
        return Result::fail(err);
    }

    int unloadUrls(const std::string& target_url)
    {
        const QUrl target_qurl = target_url.empty() ? QUrl() : toQmlUrl(utf8ToQString(target_url));
        int unloaded = 0;
        std::vector<LoadedRoot> kept;
        kept.reserve(_roots.size());
        std::vector<QPointer<QObject>> to_delete;

        for (LoadedRoot& entry : _roots) {
            if (entry.obj.isNull()) {
                QObject::disconnect(entry.destroyed_conn);
                continue;
            }
            const bool match = target_url.empty()
                || entry.url == target_url
                || (target_qurl.isValid() && toQmlUrl(utf8ToQString(entry.url)) == target_qurl);
            if (match) {
                QObject::disconnect(entry.destroyed_conn);
                to_delete.push_back(entry.obj);
                ++unloaded;
            } else {
                kept.push_back(std::move(entry));
            }
        }
        _roots = std::move(kept);

        for (const QPointer<QObject>& obj : to_delete) {
            if (!obj) {
                continue;
            }
            if (obj->metaObject()->indexOfProperty("visible") >= 0) {
                obj->setProperty("visible", false);
            }
            obj->deleteLater();
        }

        syncRuntime();
        return unloaded;
    }

    Result reloadUrls(const std::string& target_url, int& reloaded_out)
    {
        reloaded_out = 0;
        Strings urls_to_reload;

        if (target_url.empty()) {
            std::unordered_set<std::string> seen;
            for (const LoadedRoot& entry : _roots) {
                if (!entry.obj.isNull() && seen.insert(entry.url).second) {
                    urls_to_reload.push_back(entry.url);
                }
            }
            if (urls_to_reload.empty()) {
                return Result::fail("no loaded QML URLs to reload");
            }
        } else {
            urls_to_reload.push_back(target_url);
        }

        unloadUrls(target_url);
        if (_engine) {
            _engine->clearComponentCache();
        }

        Result last_error = Result::ok();
        for (const std::string& u : urls_to_reload) {
            Result r = loadUrl(u);
            if (r.isSuccess()) {
                ++reloaded_out;
            } else {
                last_error = r;
            }
        }
        return last_error;
    }

    void cleanup()
    {
        _cfg_obs.reset();
        if (_alive) {
            *_alive = false;
            _alive.reset();
        }
        for (LoadedRoot& entry : _roots) {
            QObject::disconnect(entry.destroyed_conn);
        }
        _roots.clear();
        if (_commands_registered) {
            command::unregAll("qt.qml");
            _commands_registered = false;
        }
        if (_engine) {
            delete _engine;
            _engine = nullptr;
        }
        if (Data* rt = data()->find("runtime")) {
            rt->update("ready", false);
            rt->update("root_count", 0);
            if (Data* loaded = rt->find("loaded")) {
                loaded->clear();
            }
        }
    }

public:
    QtQmlModule() = default;

    ~QtQmlModule() override
    {
        cleanup();
    }

protected:
    void init() override
    {
        registerQuickQml();

        Data* rt = data()->at("runtime");
        rt->set("ready", false);
        rt->set("root_count", 0);
        rt->set("last_error", std::string{});

        Data* paths_d = data()->at("config/import_paths");
        paths_d->watchAll(true);
        _cfg_obs = std::make_unique<Object>("qt_qml_cfg_obs");
        paths_d->connect<Data::DATA_CHANGED>(_cfg_obs.get(), [this]() {
            syncImportPaths();
        });
        paths_d->connect<Data::DATA_ADDED>(_cfg_obs.get(), [this, paths_d]() {
            paths_d->watchAll(true, 1);
            syncImportPaths();
        });
        paths_d->connect<Data::DATA_ACTIVATED>(_cfg_obs.get(), [this]() {
            syncImportPaths();
        });

        command::factory().mount(
            "qt.qml",
            schema::toAsset<schema::JsonS>(std::string(res::read("ve/qt/qml/cmd.json"))));

        _alive = std::make_shared<bool>(true);
        Loop* main_loop = loop::main();

        command::reg(
            "qt.qml.load",
            [this, alive = _alive](Data* in, Data* out) -> Result {
                if (!*alive) {
                    return Result::fail("ve.qt.qml is not active");
                }
                const std::string url = extractUrlArg(in);
                Result r = loadUrl(url);
                if (r.isSuccess()) {
                    out->set("url", url);
                    out->set("root_count", static_cast<int>(_roots.size()));
                }
                return r;
            },
            "",
            main_loop);

        command::reg(
            "qt.qml.unload",
            [this, alive = _alive](Data* in, Data* out) -> Result {
                if (!*alive) {
                    return Result::fail("ve.qt.qml is not active");
                }
                const int unloaded = unloadUrls(extractUrlArg(in));
                out->set("unloaded", unloaded);
                out->set("root_count", static_cast<int>(_roots.size()));
                return Result::ok();
            },
            "",
            main_loop);

        command::reg(
            "qt.qml.reload",
            [this, alive = _alive](Data* in, Data* out) -> Result {
                if (!*alive) {
                    return Result::fail("ve.qt.qml is not active");
                }
                int reloaded = 0;
                Result r = reloadUrls(extractUrlArg(in), reloaded);
                if (r.isSuccess()) {
                    out->set("reloaded", reloaded);
                    out->set("root_count", static_cast<int>(_roots.size()));
                }
                return r;
            },
            "",
            main_loop);

        command::reg(
            "qt.qml.clear_cache",
            [this, alive = _alive]() -> Result {
                if (!*alive) {
                    return Result::fail("ve.qt.qml is not active");
                }
                if (_engine) {
                    _engine->clearComponentCache();
                }
                return Result::ok();
            },
            "",
            main_loop);

        _commands_registered = true;
    }

    void ready() override
    {
        Strings urls;
        std::unordered_set<std::string> seen;
        auto push_url = [&](const std::string& u) {
            if (!u.empty() && seen.insert(u).second) {
                urls.push_back(u);
            }
        };

        bool has_import_paths = false;
        bool quit_on_fail = true;
        if (Data* cfg = data()->find("config")) {
            if (Data* main_d = cfg->find("main_qml")) {
                push_url(main_d->getString());
            }
            if (Data* list_d = cfg->find("urls")) {
                for (const Data* ch : *list_d) {
                    push_url(ch->getString());
                }
            }
            if (Data* paths_d = cfg->find("import_paths")) {
                if (paths_d->empty()) {
                    has_import_paths = !paths_d->getString().empty();
                } else {
                    for (const Data* ch : *paths_d) {
                        if (!ch->getString().empty()) {
                            has_import_paths = true;
                            break;
                        }
                    }
                }
            }
            if (Data* qof = cfg->find("quit_on_fail")) {
                quit_on_fail = qof->getBool(true);
            }
        }

        if (has_import_paths || !urls.empty()) {
            ensureEngine();
        }

        bool any_failed = false;
        for (const std::string& u : urls) {
            if (!loadUrl(u).isSuccess()) {
                any_failed = true;
            }
        }

        if (any_failed && quit_on_fail) {
            veLogE << "[ve.qt.qml] initial QML load failed; requesting quit";
            entry::requestQuit(-1);
        }
    }

    void deinit() override
    {
        cleanup();
    }
};

} // namespace ve::qt

VE_REGISTER_PRIORITY_MODULE(ve.qt.qml, ve::qt::QtQmlModule, 6, 1)
