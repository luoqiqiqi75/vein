#include "ve/qt/loop.h"
#include "ve/qt/var.h"

#include "ve/entry.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/log.h"
#include "ve/core/module.h"
#include "ve/core/object.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"

#include <QCoreApplication>
#include <QDir>
#include <QStringList>
#include <QThread>
#include <QtGlobal>

#ifdef VE_QT_HAS_GUI
#include <QGuiApplication>
#endif

namespace ve::qt {

namespace {

QtMessageHandler installQtMessageHandler()
{
    return qInstallMessageHandler([](QtMsgType type, const QMessageLogContext&, const QString& msg) {
        auto* app = QCoreApplication::instance();
        const std::string thread_info = (app && QThread::currentThread() == app->thread())
            ? std::string("M")
            : qStringToUtf8(QString::number(reinterpret_cast<unsigned long long>(QThread::currentThreadId()) & 0xffffffff, 16));
        const std::string text = qStringToUtf8(msg);
        switch (type) {
            case QtDebugMsg:    veLogD << thread_info << ") " << text; break;
            case QtInfoMsg:     veLogI << thread_info << ") " << text; break;
            case QtWarningMsg:  veLogW << thread_info << ") " << text; break;
            case QtCriticalMsg: veLogE << thread_info << ") " << text; break;
            case QtFatalMsg:    veLogS << thread_info << ") " << text; break;
        }
    });
}

} // namespace

void setupQCoreApplication(const Data* cfg)
{
    const Data* node = cfg ? cfg : data::root()->find("ve/qt/config");
    if (!node) return;

    if (!QCoreApplication::instance()) {
        if (const Data* attrs = node->find("attr")) {
            static constexpr std::pair<const char*, Qt::ApplicationAttribute> ATTR_MAP[] = {
                {"ShareOpenGLContexts", Qt::AA_ShareOpenGLContexts},
                {"Use96Dpi",            Qt::AA_Use96Dpi},
                {"UseSoftwareOpenGL",   Qt::AA_UseSoftwareOpenGL},
                {"UseOpenGLES",         Qt::AA_UseOpenGLES},
                {"UseDesktopOpenGL",    Qt::AA_UseDesktopOpenGL},
            };
            for (const auto& [attr_name, attr_flag] : ATTR_MAP) {
                if (const Data* n = attrs->find(attr_name)) {
                    QCoreApplication::setAttribute(attr_flag, n->getBool(QCoreApplication::testAttribute(attr_flag)));
                }
            }
        }
    }

    if (const Data* env = node->find("env")) {
        for (const Data* ch : *env) {
            const std::string& k = ch->name();
            if (k.empty()) continue;
            const std::string v = ch->getString("");
            qputenv(k.c_str(), QByteArray(v.data(), static_cast<int>(v.size())));
        }
    }

    if (const Data* prep_root = node->find("path/prepend")) {
#if defined(Q_OS_WIN)
        constexpr const char* ENV_KEY = "PATH";
        constexpr char SEP = ';';
        constexpr Qt::CaseSensitivity CASE_SENSITIVITY = Qt::CaseInsensitive;
#elif defined(Q_OS_MACOS)
        constexpr const char* ENV_KEY = "DYLD_LIBRARY_PATH";
        constexpr char SEP = ':';
        constexpr Qt::CaseSensitivity CASE_SENSITIVITY = Qt::CaseSensitive;
#else
        constexpr const char* ENV_KEY = "LD_LIBRARY_PATH";
        constexpr char SEP = ':';
        constexpr Qt::CaseSensitivity CASE_SENSITIVITY = Qt::CaseSensitive;
#endif
        const QString existing = QString::fromLocal8Bit(qgetenv(ENV_KEY));
        QStringList existing_entries;
        for (const QString& part : existing.split(QChar(SEP))) {
            if (!part.isEmpty()) existing_entries.append(QDir::toNativeSeparators(QDir::cleanPath(part)));
        }

        const QString current_dir = QDir::currentPath();
        QStringList prefix;
        for (const Data* path_d : *prep_root) {
            QString env_path = utf8ToQString(path_d->getString(""));
            if (env_path.isEmpty()) continue;
            if (env_path == QLatin1String(".")) {
                env_path = current_dir;
            } else if (env_path.startsWith(QLatin1String("./")) || env_path.startsWith(QLatin1String(".\\"))) {
                env_path.replace(0, 1, current_dir);
            }
            env_path = QDir::toNativeSeparators(QDir::cleanPath(env_path));
            if (existing_entries.contains(env_path, CASE_SENSITIVITY) ||
                prefix.contains(env_path, CASE_SENSITIVITY)) {
                continue;
            }
            prefix.append(env_path);
        }

        if (!prefix.isEmpty()) {
            const QString joined = prefix.join(QChar(SEP));
            const QString full = existing.isEmpty() ? joined : (joined + QChar(SEP) + existing);
            qputenv(ENV_KEY, full.toLocal8Bit());
        }
    }
}

class QtModule : public Module
{
    QCoreApplication* _app = nullptr;
    QtMainLoop* _main_loop = nullptr;
    Loop* _previous_main_loop = nullptr;
    bool _owns_app = false;
    bool _installed_msg_handler = false;
    QtMessageHandler _prev_msg_handler = nullptr;
    bool _registered_commands = false;
    std::unique_ptr<Object> _cfg_obs;
    // Qt keeps a reference to argc for the lifetime of the application.
    std::pair<int, char**> _args{};

    void syncMessageHandler(bool want)
    {
        if (want && !_installed_msg_handler) {
            _prev_msg_handler = installQtMessageHandler();
            _installed_msg_handler = true;
        } else if (!want && _installed_msg_handler) {
            qInstallMessageHandler(_prev_msg_handler);
            _installed_msg_handler = false;
            _prev_msg_handler = nullptr;
        }
        data()->set("runtime/message_handler_installed", _installed_msg_handler);
    }

    void cleanup()
    {
        _cfg_obs.reset();
        if (_registered_commands) {
            command::unreg("qt.info");
            command::unreg("qt.quit");
            command::factory().unmount("qt");
            _registered_commands = false;
        }
        if (_installed_msg_handler) {
            qInstallMessageHandler(_prev_msg_handler);
            _installed_msg_handler = false;
            _prev_msg_handler = nullptr;
        }
        if (_main_loop) {
            loop::setMain(_previous_main_loop);
            if (loop::current() == _main_loop) loop::setCurrent(_previous_main_loop);
            delete _main_loop;
            _main_loop = nullptr;
            _previous_main_loop = nullptr;
        }
        if (_owns_app) {
            delete _app;
            _owns_app = false;
        }
        _app = nullptr;
    }

public:
    QtModule() = default;
    ~QtModule() override { cleanup(); }

protected:
    void init() override
    {
        Data* cfg = find("config");
        std::string resolved_type;

        if (QCoreApplication::instance()) {
            _app = QCoreApplication::instance();
            _owns_app = false;
            resolved_type = "external";
        } else {
            setupQCoreApplication(cfg);
            _args = entry::args();
#ifdef VE_QT_HAS_GUI
            std::string req_type = "gui";
#else
            std::string req_type = "core";
#endif
            if (cfg) req_type = cfg->get("app_type").toString(req_type);

            if (req_type == "gui") {
#ifdef VE_QT_HAS_GUI
                _app = new QGuiApplication(_args.first, _args.second);
                resolved_type = "gui";
#else
                veLogW << "[ve.qt] app_type=gui requested but built without Qt::Gui; falling back to core";
                _app = new QCoreApplication(_args.first, _args.second);
                resolved_type = "core";
#endif
            } else {
                _app = new QCoreApplication(_args.first, _args.second);
                resolved_type = "core";
            }
            _owns_app = true;
        }

        _main_loop = new QtMainLoop(_app);
        _previous_main_loop = loop::main();
        loop::setMain(_main_loop);

        Data* rt = data()->at("runtime");
        rt->set("app_type", resolved_type);
        rt->set("owns_app", _owns_app);
        rt->set("qt_version", std::string(qVersion()));
        std::string platform = "core";
#ifdef VE_QT_HAS_GUI
        if (qobject_cast<QGuiApplication*>(_app)) {
            platform = qStringToUtf8(QGuiApplication::platformName());
        }
#endif
        rt->set("platform", platform);
        rt->set("message_handler_installed", false);
    }

    void prepare() override
    {
        const bool want = data()->get("config/log/install_qt_message_handler").toBool(true);
        syncMessageHandler(want);

        Data* log_cfg = data()->at("config/log/install_qt_message_handler");
        if (log_cfg->get().isNull()) log_cfg->set(want);
        _cfg_obs = std::make_unique<Object>("ve.qt.cfg");
        log_cfg->connect<Data::DATA_CHANGED>(_cfg_obs.get(), [this](const Var& nv, const Var&) {
            syncMessageHandler(nv.toBool(true));
        });

        if (!_registered_commands) {
            auto& cmd = command::factory();
            cmd.mount("qt", schema::toAsset<schema::JsonS>(std::string(res::read("ve/qt/cmd.json"))));
            command::reg(cmd, "qt.info",
                [this](Data*, Data* out) -> Result {
                    if (auto* rt = find("runtime")) {
                        out->copy(rt, Data::COPY_STRICT);
                    }
                    return Result::ok();
                });
            command::reg(cmd, "qt.quit",
                [](Data* in) -> Result {
                    const int code = in->find("code")
                        ? in->get("code").toInt(0)
                        : (!in->get().isNull() ? in->get().toInt(0) : in->get(0).toInt(0));
                    entry::requestQuit(code);
                    return Result::ok();
                });
            _registered_commands = true;
        }
    }

    void deinit() override
    {
        cleanup();
        if (Data* rt = find("runtime")) {
            rt->set("message_handler_installed", false);
        }
    }
};

} // namespace ve::qt

VE_REGISTER_PRIORITY_MODULE(ve.qt, ve::qt::QtModule, 5, 1)
