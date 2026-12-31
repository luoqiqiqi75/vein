// ----------------------------------------------------------------------------
// test_qt_qml.cpp — QuickData / QuickCommand / Vein 1.0 QML / QtQmlModule tests
// ----------------------------------------------------------------------------

#include "ve_test.h"

#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/loop.h"
#include "ve/core/module.h"
#include "ve/core/object.h"
#include "ve/qt/loop.h"
#include "ve/qt/qml.h"
#include "ve/qt/var.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <QtQml>

#include <atomic>
#include <functional>
#include <memory>

class QmlTestProbe : public QObject
{
    Q_OBJECT

public:
    static QPointer<QObject>& captured()
    {
        static QPointer<QObject> s_captured;
        return s_captured;
    }

    Q_INVOKABLE void capture(QObject* obj)
    {
        captured() = obj;
    }
};

namespace {

bool waitUntil(const std::function<bool()>& fn, int timeout_ms = 2000)
{
    QDeadlineTimer deadline(timeout_ms);
    while (!deadline.hasExpired()) {
        if (fn()) return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return fn();
}

void settleEvents(int ms = 20)
{
    QDeadlineTimer deadline(ms);
    while (!deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

void registerTestProbe()
{
    static const bool once = []() {
        qmlRegisterSingletonType<QmlTestProbe>(
            "VeinTestProbe",
            1,
            0,
            "Probe",
            [](QQmlEngine*, QJSEngine*) -> QObject* { return new QmlTestProbe(); });
        return true;
    }();
    (void)once;
}

bool writeTextFile(const QString& path, const QByteArray& content)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const bool ok = f.write(content) == content.size();
    f.close();
    return ok;
}

} // namespace

#define VE_QT_WAIT(...)   waitUntil(__VA_ARGS__)
#define VE_QT_SETTLE(...) settleEvents(__VA_ARGS__)

using namespace ve;

VE_TEST(qml_quick_data_path_and_no_shadow) {
    QuickData q(QStringLiteral("qml_test/a"));
    VE_ASSERT(q.valid());
    VE_ASSERT_EQ(q.veData(), ve::d("qml_test/a", false));
    VE_ASSERT_EQ(qt::qStringToUtf8(q.path()), std::string("qml_test/a"));

    // Leading/duplicate slashes resolve to the same node without shadowing path.
    int path_changed = 0;
    QObject::connect(&q, &QuickData::pathChanged, &q, [&](const QString&) { ++path_changed; });
    q.setPath(QStringLiteral("/qml_test//a/"));
    VE_ASSERT_EQ(path_changed, 0);
    VE_ASSERT_EQ(qt::qStringToUtf8(q.path()), std::string("qml_test/a"));

    // Local standalone Data node computes path directly from Data::path().
    Data local("local");
    QuickData q_local(&local);
    VE_ASSERT(q_local.valid());
    VE_ASSERT_EQ(q_local.veData(), &local);
    VE_ASSERT_EQ(qt::qStringToUtf8(q_local.path()), std::string("local"));

    // "/" binds global data::root(), "" detaches cleanly.
    q.setPath(QStringLiteral("/"));
    VE_ASSERT(q.valid());
    VE_ASSERT_EQ(q.veData(), data::root());
    VE_ASSERT(q.path().isEmpty());
    VE_ASSERT_EQ(path_changed, 1);

    q.setPath(QString());
    VE_ASSERT(!q.valid());
    VE_ASSERT(q.veData() == nullptr);
    VE_ASSERT(q.path().isEmpty());
    VE_ASSERT_EQ(path_changed, 2);

    // Setting empty path when already detached is a no-op.
    q.setPath(QString());
    VE_ASSERT_EQ(path_changed, 2);

    data::root()->erase("qml_test");
}

VE_TEST(qml_quick_data_set_path_value_notifications) {
    Data* populated = ve::d("qml_test/populated");
    populated->set("hello");
    populated->set("c1", 1);
    populated->set("c2", 2);
    populated->watch(true);

    ve::d("qml_test/trigger_only");

    QuickData q;
    int changed_count = 0;
    int count_changed_hits = 0;
    int watch_changed_hits = 0;
    int last_count = -1;
    bool last_watch = false;
    QVariant last_val;

    QObject::connect(&q, &QuickData::changed, &q, [&](const QVariant& v) {
        ++changed_count;
        last_val = v;
    });
    QObject::connect(&q, &QuickData::countChanged, &q, [&](int c) {
        ++count_changed_hits;
        last_count = c;
    });
    QObject::connect(&q, &QuickData::watchChanged, &q, [&](bool w) {
        ++watch_changed_hits;
        last_watch = w;
    });

    // Attaching to a null-valued empty non-watching node emits no spurious signals.
    q.setPath(QStringLiteral("qml_test/trigger_only"));
    VE_ASSERT(q.valid());
    VE_QT_SETTLE(20);
    VE_ASSERT_EQ(changed_count, 0);
    VE_ASSERT_EQ(count_changed_hits, 0);
    VE_ASSERT_EQ(watch_changed_hits, 0);

    // Attaching to a pre-populated node immediately emits changed, countChanged, watchChanged.
    q.setPath(QStringLiteral("qml_test/populated"));
    VE_ASSERT_EQ(changed_count, 1);
    VE_ASSERT_EQ(qt::qStringToUtf8(last_val.toString()), std::string("hello"));
    VE_ASSERT_EQ(count_changed_hits, 1);
    VE_ASSERT_EQ(last_count, 2);
    VE_ASSERT_EQ(watch_changed_hits, 1);
    VE_ASSERT(last_watch);

    // Re-setting the same path does not emit again.
    q.setPath(QStringLiteral("qml_test/populated"));
    VE_ASSERT_EQ(changed_count, 1);
    VE_ASSERT_EQ(count_changed_hits, 1);
    VE_ASSERT_EQ(watch_changed_hits, 1);

    // Detaching notifies value -> invalid, count -> 0, watch -> false.
    q.setPath(QString());
    VE_ASSERT_EQ(changed_count, 2);
    VE_ASSERT(!last_val.isValid());
    VE_ASSERT_EQ(count_changed_hits, 2);
    VE_ASSERT_EQ(last_count, 0);
    VE_ASSERT_EQ(watch_changed_hits, 2);
    VE_ASSERT(!last_watch);

    data::root()->erase("qml_test");
}

VE_TEST(qml_quick_data_real_trigger) {
    Data* node = ve::d("qml_test/trig");
    node->set(77);

    QuickData q(QStringLiteral("qml_test/trig"));
    Object ext_obs("ext_obs");
    int ext_hits = 0;
    int ext_val = 0;
    node->connect<Data::DATA_CHANGED>(&ext_obs, [&](const Var& nv, const Var&) {
        ++ext_hits;
        ext_val = nv.toInt();
    });

    int qml_hits = 0;
    int qml_val = 0;
    QObject::connect(&q, &QuickData::changed, &q, [&](const QVariant& v) {
        ++qml_hits;
        qml_val = v.toInt();
    });

    // Real Data::trigger() notifies both C++ ve::Object listeners and QuickData::changed.
    q.trigger();
    VE_ASSERT_EQ(ext_hits, 1);
    VE_ASSERT_EQ(ext_val, 77);
    VE_ASSERT(VE_QT_WAIT([&] { return qml_hits == 1; }));
    VE_ASSERT_EQ(qml_val, 77);

    // Sub-path trigger from parent reaches child; missing path is read-only.
    QuickData q_parent(QStringLiteral("qml_test"));
    q_parent.trigger(QStringLiteral("trig"));
    VE_ASSERT_EQ(ext_hits, 2);
    VE_ASSERT(VE_QT_WAIT([&] { return qml_hits == 2; }));

    q_parent.trigger(QStringLiteral("nonexistent"));
    VE_ASSERT(ve::d("qml_test/nonexistent", false) == nullptr);

    q.setPath(QString());
    q_parent.setPath(QString());
    node->disconnect(&ext_obs);
    data::root()->erase("qml_test");
}

VE_TEST(qml_quick_data_scalar_subtree_and_structure_signals) {
    Data root("sub");
    QuickData q(&root);

    // Scalar get / set + read-only missing/null default fallback.
    q.set(QStringLiteral("x"), 10);
    VE_ASSERT_EQ(q.get(QStringLiteral("x")).toInt(), 10);
    VE_ASSERT_EQ(q.get(QStringLiteral("missing"), 99).toInt(), 99);
    VE_ASSERT(root.find("missing") == nullptr);

    root.at("empty_node");
    VE_ASSERT_EQ(qt::qStringToUtf8(q.get(QStringLiteral("empty_node"), QStringLiteral("def")).toString()),
                 std::string("def"));

    q.set(QString(), 55);
    VE_ASSERT_EQ(q.value().toInt(), 55);
    VE_ASSERT_EQ(q.get().toInt(), 55);

    // Subtree fromVar / toVar via QVariantS.
    const QVariantMap nested{
        {QStringLiteral("name"), QStringLiteral("vein")},
        {QStringLiteral("nums"), QVariantList{1, 2, 3}},
    };
    q.fromVar(QStringLiteral("cfg"), nested);
    VE_ASSERT_EQ(root.get("cfg/name").toString(), std::string("vein"));
    VE_ASSERT_EQ(root.at("cfg/nums")->count(), 3);

    const QVariantMap exported = q.toVar(QStringLiteral("cfg")).toMap();
    VE_ASSERT_EQ(qt::qStringToUtf8(exported.value(QStringLiteral("name")).toString()), std::string("vein"));
    const QVariantList exp_nums = exported.value(QStringLiteral("nums")).toList();
    VE_ASSERT_EQ(exp_nums.size(), 3);
    VE_ASSERT_EQ(exp_nums[2].toInt(), 3);
    VE_ASSERT(!q.toVar(QStringLiteral("no_such_branch")).isValid());
    VE_ASSERT(root.find("no_such_branch") == nullptr);

    // 1-arg fromVar / 0-arg toVar on self.
    Data self_node("self");
    QuickData q_self(&self_node);
    q_self.fromVar(QVariantMap{{QStringLiteral("k"), 42}});
    VE_ASSERT_EQ(q_self.toVar().toMap().value(QStringLiteral("k")).toInt(), 42);

    // Structure signals: added / reordered / removed.
    Data list("list");
    QuickData q_list(&list);
    QStringList added_keys;
    QStringList removed_keys;
    int reordered_count = 0;

    QObject::connect(&q_list, &QuickData::added, &q_list, [&](const QString& key) { added_keys.append(key); });
    QObject::connect(&q_list, &QuickData::removed, &q_list, [&](const QString& key) { removed_keys.append(key); });
    QObject::connect(&q_list, &QuickData::reordered, &q_list, [&]() { ++reordered_count; });

    list.append("first")->set(1);
    list.append("second")->set(2);
    VE_ASSERT(VE_QT_WAIT([&] { return added_keys.size() == 2; }));
    VE_ASSERT(added_keys[0] == QStringLiteral("first"));
    VE_ASSERT(added_keys[1] == QStringLiteral("second"));

    VE_ASSERT(list.reorder(0, 1));
    VE_ASSERT(VE_QT_WAIT([&] { return reordered_count == 1; }));

    VE_ASSERT(list.remove("first"));
    VE_ASSERT(VE_QT_WAIT([&] { return removed_keys.size() == 1; }));
    VE_ASSERT(removed_keys[0] == QStringLiteral("first"));
}

VE_TEST(qml_quick_data_tree_ops_count_and_watch_bubbling) {
    // Detached checks
    QuickData detached;
    VE_ASSERT_EQ(detached.count(), 0);
    VE_ASSERT(!detached.watch());
    VE_ASSERT(detached.keys().isEmpty());
    VE_ASSERT(!detached.has(QString()));
    VE_ASSERT(!detached.has(QStringLiteral("a")));
    VE_ASSERT(!detached.erase(QStringLiteral("a")));

    Data tree("tree");
    QuickData q(&tree);

    int count_signals = 0;
    int last_count = -1;
    int watch_signals = 0;
    bool last_watch = false;
    int activated_hits = 0;
    qint64 last_sig = 0;
    QString last_source_path;

    QObject::connect(&q, &QuickData::countChanged, &q, [&](int c) {
        ++count_signals;
        last_count = c;
    });
    QObject::connect(&q, &QuickData::watchChanged, &q, [&](bool w) {
        ++watch_signals;
        last_watch = w;
    });
    QObject::connect(&q, &QuickData::activated, &q, [&](qint64 sig, const QString& src) {
        ++activated_hits;
        last_sig = sig;
        last_source_path = src;
    });

    // count / keys / has / erase
    q.set(QStringLiteral("a/leaf"), 1);
    q.set(QStringLiteral("b"), 2);
    q.set(QStringLiteral("c"), 3);
    VE_ASSERT_EQ(q.count(), 3);
    VE_ASSERT(VE_QT_WAIT([&] { return count_signals == 3; }));
    VE_ASSERT_EQ(last_count, 3);

    const QStringList all_keys = q.keys();
    VE_ASSERT_EQ(all_keys.size(), 3);
    VE_ASSERT(all_keys[0] == QStringLiteral("a"));
    VE_ASSERT(all_keys[1] == QStringLiteral("b"));
    VE_ASSERT(all_keys[2] == QStringLiteral("c"));

    const QStringList page = q.keys(1, 1);
    VE_ASSERT_EQ(page.size(), 1);
    VE_ASSERT(page[0] == QStringLiteral("b"));

    VE_ASSERT(q.has(QString()));
    VE_ASSERT(q.has(QStringLiteral("a/leaf")));
    VE_ASSERT(!q.has(QStringLiteral("does_not_exist")));
    VE_ASSERT(tree.find("does_not_exist") == nullptr);

    VE_ASSERT(!q.erase(QString()));
    VE_ASSERT(!q.erase(QStringLiteral("does_not_exist")));
    VE_ASSERT(q.erase(QStringLiteral("b")));
    VE_ASSERT_EQ(q.count(), 2);
    VE_ASSERT(!q.has(QStringLiteral("b")));
    VE_ASSERT(VE_QT_WAIT([&] { return count_signals == 4 && last_count == 2; }));

    // watch / setWatch / watchAll + bubbling activated(signal, sourcePath)
    VE_ASSERT(!q.watch());
    q.setWatch(true);
    VE_ASSERT(q.watch());
    VE_ASSERT_EQ(watch_signals, 1);
    VE_ASSERT(last_watch);
    q.setWatch(true); // no-op when unchanged
    VE_ASSERT_EQ(watch_signals, 1);

    q.watchAll(false);
    VE_ASSERT(!q.watch());
    VE_ASSERT_EQ(watch_signals, 2);
    VE_ASSERT(!last_watch);

    q.watchAll(true);
    VE_ASSERT(q.watch());
    VE_ASSERT_EQ(watch_signals, 3);
    VE_ASSERT(last_watch);

    tree.at("a/leaf")->set(999);
    VE_ASSERT(VE_QT_WAIT([&] { return activated_hits == 1; }));
    VE_ASSERT_EQ(last_sig, static_cast<qint64>(Data::DATA_CHANGED));
    VE_ASSERT_EQ(qt::qStringToUtf8(last_source_path), std::string("a/leaf"));

    q.watchAll(false);
    VE_ASSERT_EQ(watch_signals, 4);
    tree.at("a/leaf")->set(1000);
    VE_QT_SETTLE(25);
    VE_ASSERT_EQ(activated_hits, 1);
}

VE_TEST(qml_quick_command_api) {
    command::reg(
        "qml_test.add",
        [](Data* in, Data* out) -> Result {
            out->set("sum", in->get("a").toInt() + in->get("b").toInt());
            return Result::ok();
        },
        "Add two numbers");

    command::reg(
        "qml_test.fail",
        []() -> Result { return Result::fail(-42, "boom"); },
        "Always fails");

    QuickCommand cmd;
    VE_ASSERT(cmd.has(QStringLiteral("qml_test.add")));
    VE_ASSERT(cmd.has(QStringLiteral("qml_test.fail")));
    VE_ASSERT(!cmd.has(QStringLiteral("qml_test.missing")));

    const QStringList all_keys = cmd.keys();
    VE_ASSERT(all_keys.contains(QStringLiteral("qml_test.add")));
    VE_ASSERT(all_keys.contains(QStringLiteral("qml_test.fail")));

    const QStringList filtered = cmd.keys(QStringLiteral("qml_test."));
    VE_ASSERT_EQ(filtered.size(), 2);
    for (const QString& k : filtered) {
        VE_ASSERT(k.startsWith(QStringLiteral("qml_test.")));
    }
    VE_ASSERT(cmd.keys(QStringLiteral("qml_test.none.")).isEmpty());

    const QVariantMap desc = cmd.describe(QStringLiteral("qml_test.add"));
    VE_ASSERT_EQ(qt::qStringToUtf8(desc.value(QStringLiteral("description")).toString()),
                 std::string("Add two numbers"));
    VE_ASSERT(cmd.describe(QStringLiteral("qml_test.missing")).isEmpty());

    const QVariantMap ok_res = cmd.run(
        QStringLiteral("qml_test.add"),
        QVariantMap{{QStringLiteral("a"), 19}, {QStringLiteral("b"), 23}});
    VE_ASSERT(ok_res.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(ok_res.value(QStringLiteral("code")).toInt(), 0);
    VE_ASSERT_EQ(ok_res.value(QStringLiteral("data")).toMap().value(QStringLiteral("sum")).toInt(), 42);

    const QVariantMap fail_res = cmd.run(QStringLiteral("qml_test.fail"));
    VE_ASSERT(!fail_res.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(fail_res.value(QStringLiteral("code")).toInt(), -42);
    VE_ASSERT_EQ(qt::qStringToUtf8(fail_res.value(QStringLiteral("message")).toString()), std::string("boom"));

    const QVariantMap missing_res = cmd.run(QStringLiteral("qml_test.missing"));
    VE_ASSERT(!missing_res.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(missing_res.value(QStringLiteral("code")).toInt(), -3);
    VE_ASSERT(missing_res.value(QStringLiteral("message")).toString().contains(QStringLiteral("qml_test.missing")));

    command::unregAll("qml_test");
}

VE_TEST(qml_engine_end_to_end_import_vein) {
    registerQuickQml();
    registerQuickQml(); // idempotent

    ve::d("qml_e2e/greeting")->set("hi");

    command::reg("qml_e2e.mul", [](Data* in, Data* out) -> Result {
        out->set("product", in->get("a").toInt() * in->get("b").toInt());
        return Result::ok();
    });

    std::atomic<bool> ran_on_worker{false};
    QThread* main_thread = QCoreApplication::instance()->thread();
    command::reg(
        "qml_e2e.async_echo",
        [main_thread, &ran_on_worker](Data* in, Data* out) -> Result {
            ran_on_worker.store(QThread::currentThread() != main_thread);
            out->set("echo", in->get("msg").toString() + "!");
            return Result::ok();
        },
        "Async echo on pool",
        loop::pool());

    command::reg(
        "qml_e2e.async_echo_noarg",
        [](Data*, Data* out) -> Result {
            out->set("pong", "ready");
            return Result::ok();
        },
        "Async no-arg echo on pool",
        loop::pool());

    QQmlEngine engine;
    QQmlComponent comp(&engine);
    const QByteArray qml_src = R"(
        import QtQml 2.0
        import Vein 1.0

        QtObject {
            id: root
            property string boundGreeting: boundNode.value ? String(boundNode.value) : ""
            property string observedGreeting: ""
            property int greetingChanges: 0
            property int syncProduct: 0
            property int missingCode: 0
            property bool asyncDone: false
            property bool asyncOk: false
            property string asyncEcho: ""
            property bool asyncNoArgDone: false
            property string asyncNoArgPong: ""
            property bool asyncMissingDone: false
            property int asyncMissingCode: 0
            property bool asyncMissing2ArgDone: false
            property int asyncMissing2ArgCode: 0
            property var roundtripObj: null
            property string activatedSource: ""
            property int activatedHits: 0
            property int branchCount: branchNode.count

            property VEData boundNode: VEData {
                path: "qml_e2e/greeting"
            }

            property VEData greetingNode: VEData {
                onChanged: function(v) {
                    root.greetingChanges += 1
                    root.observedGreeting = String(v)
                }
            }

            property VEData branchNode: VEData {
                path: "qml_e2e/branch"
                onActivated: function(sig, sourcePath) {
                    root.activatedHits += 1
                    root.activatedSource = sourcePath
                }
            }

            Component.onCompleted: {
                greetingNode.path = "qml_e2e/greeting"

                branchNode.set("item/val", 1)
                branchNode.watchAll(true)

                VENode.set("qml_e2e/count", 123)
                VENode.fromVar("qml_e2e/payload", { label: "alpha", items: [10, 20, 30] })
                root.roundtripObj = VENode.toVar("qml_e2e/payload")

                var res = VECmd.run("qml_e2e.mul", { a: 6, b: 7 })
                if (res.ok) root.syncProduct = res.data.product

                var miss = VECmd.run("qml_e2e.no_such_cmd")
                root.missingCode = miss.code

                VECmd.call("qml_e2e.async_echo", { msg: "hello" }, function(r) {
                    root.asyncOk = r.ok
                    root.asyncEcho = r.data.echo
                    root.asyncDone = true
                })

                // 2-arg VECmd.call(key, callback) shorthand
                VECmd.call("qml_e2e.async_echo_noarg", function(r) {
                    if (r.ok) root.asyncNoArgPong = r.data.pong
                    root.asyncNoArgDone = true
                })

                VECmd.call("qml_e2e.no_such_cmd", null, function(r) {
                    root.asyncMissingCode = r.code
                    root.asyncMissingDone = true
                })

                VECmd.call("qml_e2e.no_such_cmd", function(r) {
                    root.asyncMissing2ArgCode = r.code
                    root.asyncMissing2ArgDone = true
                })
            }
        }
    )";

    comp.setData(qml_src, QUrl(QStringLiteral("qrc:/test_e2e.qml")));
    VE_ASSERT(comp.isReady());

    std::unique_ptr<QObject> obj(comp.create());
    VE_ASSERT(obj != nullptr);

    // Pre-populated node fired initial onChanged + declarative binding.
    VE_ASSERT_EQ(obj->property("greetingChanges").toInt(), 1);
    VE_ASSERT_EQ(qt::qStringToUtf8(obj->property("observedGreeting").toString()), std::string("hi"));
    VE_ASSERT_EQ(qt::qStringToUtf8(obj->property("boundGreeting").toString()), std::string("hi"));

    // VENode.set + VENode.fromVar / toVar.
    Data* count_d = ve::d("qml_e2e/count", false);
    VE_ASSERT(count_d != nullptr);
    VE_ASSERT_EQ(count_d->get().toInt(), 123);

    Data* payload_d = ve::d("qml_e2e/payload", false);
    VE_ASSERT(payload_d != nullptr);
    VE_ASSERT_EQ(payload_d->get("label").toString(), std::string("alpha"));
    VE_ASSERT_EQ(payload_d->at("items")->count(), 3);
    VE_ASSERT_EQ(payload_d->get("items/#2").toInt(), 30);

    const QVariantMap rt = qt::unwrapJsValue(obj->property("roundtripObj")).toMap();
    VE_ASSERT_EQ(qt::qStringToUtf8(rt.value(QStringLiteral("label")).toString()), std::string("alpha"));
    VE_ASSERT_EQ(rt.value(QStringLiteral("items")).toList().size(), 3);

    // VECmd.run sync results.
    VE_ASSERT_EQ(obj->property("syncProduct").toInt(), 42);
    VE_ASSERT_EQ(obj->property("missingCode").toInt(), -3);

    // C++ -> QML reactive update via VEData + watchAll bubbling activation.
    ve::d("qml_e2e/greeting")->set("world");
    ve::d("qml_e2e/branch/item/val")->set(2);
    VE_ASSERT(VE_QT_WAIT([&] {
        return obj->property("observedGreeting").toString() == QStringLiteral("world")
            && obj->property("boundGreeting").toString() == QStringLiteral("world")
            && obj->property("activatedHits").toInt() >= 1;
    }));
    VE_ASSERT_EQ(obj->property("greetingChanges").toInt(), 2);
    VE_ASSERT_EQ(qt::qStringToUtf8(obj->property("activatedSource").toString()), std::string("item/val"));
    VE_ASSERT_EQ(obj->property("branchCount").toInt(), 1);

    // VECmd.call async worker callbacks (3-arg + 2-arg shorthand + missing).
    VE_ASSERT(VE_QT_WAIT([&] {
        return obj->property("asyncDone").toBool()
            && obj->property("asyncNoArgDone").toBool()
            && obj->property("asyncMissingDone").toBool()
            && obj->property("asyncMissing2ArgDone").toBool();
    }));
    VE_ASSERT(ran_on_worker.load());
    VE_ASSERT(obj->property("asyncOk").toBool());
    VE_ASSERT_EQ(qt::qStringToUtf8(obj->property("asyncEcho").toString()), std::string("hello!"));
    VE_ASSERT_EQ(qt::qStringToUtf8(obj->property("asyncNoArgPong").toString()), std::string("ready"));
    VE_ASSERT_EQ(obj->property("asyncMissingCode").toInt(), -3);
    VE_ASSERT_EQ(obj->property("asyncMissing2ArgCode").toInt(), -3);

    obj.reset();
    loop::stopDefaultPool();
    data::root()->erase("qml_e2e");
    command::unregAll("qml_e2e");
}

VE_TEST(qml_module_lifecycle_and_commands) {
    if (!module::factory().has("ve.qt.qml")) {
        return;
    }
    registerTestProbe();
    QmlTestProbe::captured().clear();

    QTemporaryDir tmp_dir;
    VE_ASSERT(tmp_dir.isValid());
    const QString main_qml_path = tmp_dir.filePath(QStringLiteral("UnitTestMain.qml"));
    const QString second_qml_path = tmp_dir.filePath(QStringLiteral("Second.qml"));

    VE_ASSERT(writeTextFile(
        main_qml_path,
        "import QtQml 2.0\n"
        "import Vein 1.0\n"
        "import VeinTestProbe 1.0\n"
        "QtObject {\n"
        "    id: root\n"
        "    Component.onCompleted: {\n"
        "        Probe.capture(root)\n"
        "        VENode.set(\"qml_mod_test/ver\", 1)\n"
        "    }\n"
        "}\n"));
    VE_ASSERT(writeTextFile(
        second_qml_path,
        "import QtQml 2.0\n"
        "import Vein 1.0\n"
        "QtObject { Component.onCompleted: VENode.set(\"qml_mod_test/second\", true) }\n"));

    qt::QtMainLoop qt_main(QCoreApplication::instance());
    Loop* prev_main = loop::main();
    loop::setMain(&qt_main);

    const std::string main_qml_utf8 = qt::qStringToUtf8(main_qml_path);
    Data* cfg = ve::d("ve/qt/qml/config");
    cfg->set("quit_on_fail", false);
    cfg->set("main_qml", main_qml_utf8);
    // Duplicate entry in config/urls must be deduplicated cleanly.
    cfg->at("urls")->append()->set(main_qml_utf8);

    std::unique_ptr<Module> mod(module::factory().exec<Module*>("ve.qt.qml"));
    VE_ASSERT(mod != nullptr);

    mod->exeState<Module::INIT>();
    VE_ASSERT(command::factory().has("qt.qml.load"));
    VE_ASSERT(command::factory().has("qt.qml.unload"));
    VE_ASSERT(command::factory().has("qt.qml.reload"));
    VE_ASSERT(command::factory().has("qt.qml.clear_cache"));
    VE_ASSERT(asset::mounted("ve/factory/cmd/qt/qml"));

    // Verify embedded JSON Schema instructions for all 4 commands.
    for (const char* key : {"qt.qml.load", "qt.qml.unload", "qt.qml.reload", "qt.qml.clear_cache"}) {
        Data instr;
        VE_ASSERT(command::instruction(command::factory(), key, &instr));
        VE_ASSERT(!instr.get("description").toString().empty());
        VE_ASSERT(!instr.get("usage").toString().empty());
        VE_ASSERT(instr.find("input_schema/properties") != nullptr);
    }
    {
        Data load_instr;
        VE_ASSERT(command::instruction(command::factory(), "qt.qml.load", &load_instr));
        VE_ASSERT_EQ(load_instr.get("input_schema/properties/url/type").toString(), std::string("string"));
        VE_ASSERT_EQ(load_instr.get("output_schema/properties/root_count/type").toString(), std::string("integer"));
    }

    VE_ASSERT(!mod->data()->get("runtime/ready").toBool());
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 0);

    mod->exeState<Module::PREPARE>();
    mod->exeState<Module::READY>();
    VE_ASSERT(mod->data()->get("runtime/ready").toBool());
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 1);
    VE_ASSERT(mod->data()->get("runtime/last_error").toString().empty());
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 1);
    VE_ASSERT_EQ(ve::d("qml_mod_test/ver", false)->get().toInt(), 1);

    QuickCommand cmd;

    // qt.qml.reload picks up edited QML file content after clearing cache.
    VE_ASSERT(writeTextFile(
        main_qml_path,
        "import QtQml 2.0\n"
        "import Vein 1.0\n"
        "import VeinTestProbe 1.0\n"
        "QtObject {\n"
        "    id: root\n"
        "    Component.onCompleted: {\n"
        "        Probe.capture(root)\n"
        "        VENode.set(\"qml_mod_test/ver\", 2)\n"
        "    }\n"
        "}\n"));

    const QVariantMap reload_res = cmd.run(QStringLiteral("qt.qml.reload"));
    VE_ASSERT(reload_res.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(reload_res.value(QStringLiteral("data")).toMap().value(QStringLiteral("reloaded")).toInt(), 1);
    VE_ASSERT_EQ(reload_res.value(QStringLiteral("data")).toMap().value(QStringLiteral("root_count")).toInt(), 1);
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 1);
    VE_ASSERT_EQ(ve::d("qml_mod_test/ver", false)->get().toInt(), 2);

    // Load a second URL, then test single-URL unload and unload-all.
    const QVariantMap load2 = cmd.run(
        QStringLiteral("qt.qml.load"),
        QVariantMap{{QStringLiteral("url"), second_qml_path}});
    VE_ASSERT(load2.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 2);
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 2);

    const QVariantMap unload_one = cmd.run(
        QStringLiteral("qt.qml.unload"),
        QVariantMap{{QStringLiteral("url"), second_qml_path}});
    VE_ASSERT(unload_one.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(unload_one.value(QStringLiteral("data")).toMap().value(QStringLiteral("unloaded")).toInt(), 1);
    VE_ASSERT_EQ(unload_one.value(QStringLiteral("data")).toMap().value(QStringLiteral("root_count")).toInt(), 1);
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 1);
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 1);

    const QVariantMap unload_all = cmd.run(QStringLiteral("qt.qml.unload"));
    VE_ASSERT(unload_all.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(unload_all.value(QStringLiteral("data")).toMap().value(QStringLiteral("unloaded")).toInt(), 1);
    VE_ASSERT_EQ(unload_all.value(QStringLiteral("data")).toMap().value(QStringLiteral("root_count")).toInt(), 0);
    VE_ASSERT(!mod->data()->get("runtime/ready").toBool());
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 0);
    VE_QT_SETTLE(10); // flush deferred deletions

    // Reload with nothing loaded returns failure.
    VE_ASSERT(!cmd.run(QStringLiteral("qt.qml.reload")).value(QStringLiteral("ok")).toBool());

    // External root destruction immediately updates runtime/root_count, ready, loaded.
    QmlTestProbe::captured().clear();
    const QVariantMap load_again = cmd.run(
        QStringLiteral("qt.qml.load"),
        QVariantMap{{QStringLiteral("url"), main_qml_path}});
    VE_ASSERT(load_again.value(QStringLiteral("ok")).toBool());
    VE_ASSERT(QmlTestProbe::captured() != nullptr);
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 1);
    VE_ASSERT(mod->data()->get("runtime/ready").toBool());

    delete QmlTestProbe::captured().data();
    VE_ASSERT(QmlTestProbe::captured() == nullptr);
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 0);
    VE_ASSERT(!mod->data()->get("runtime/ready").toBool());
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 0);

    // Dynamic runtime config/import_paths addition syncs into QQmlApplicationEngine.
    const QString import_root = tmp_dir.filePath(QStringLiteral("custom_imports"));
    const QString mod_dir = import_root + QStringLiteral("/CustomMod");
    VE_ASSERT(QDir().mkpath(mod_dir));
    VE_ASSERT(writeTextFile(
        mod_dir + QStringLiteral("/qmldir"),
        "module CustomMod\nCustomObj 1.0 CustomObj.qml\n"));
    VE_ASSERT(writeTextFile(
        mod_dir + QStringLiteral("/CustomObj.qml"),
        "import QtQml 2.0\n"
        "import Vein 1.0\n"
        "QtObject { Component.onCompleted: VENode.set(\"qml_mod_test/from_custom_mod\", 99) }\n"));

    const QString use_mod_qml = tmp_dir.filePath(QStringLiteral("UseCustomMod.qml"));
    VE_ASSERT(writeTextFile(
        use_mod_qml,
        "import QtQml 2.0\n"
        "import CustomMod 1.0\n"
        "CustomObj {}\n"));

    const QVariantMap before_import = cmd.run(
        QStringLiteral("qt.qml.load"),
        QVariantMap{{QStringLiteral("url"), use_mod_qml}});
    VE_ASSERT(!before_import.value(QStringLiteral("ok")).toBool());

    ve::d("ve/qt/qml/config/import_paths")->append()->set(qt::qStringToUtf8(import_root));

    const QVariantMap after_import = cmd.run(
        QStringLiteral("qt.qml.load"),
        QVariantMap{{QStringLiteral("url"), use_mod_qml}});
    VE_ASSERT(after_import.value(QStringLiteral("ok")).toBool());
    VE_ASSERT_EQ(ve::d("qml_mod_test/from_custom_mod", false)->get().toInt(), 99);

    VE_ASSERT(cmd.run(QStringLiteral("qt.qml.clear_cache")).value(QStringLiteral("ok")).toBool());

    // Failure updates last_error.
    const QVariantMap bad_load = cmd.run(
        QStringLiteral("qt.qml.load"),
        QVariantMap{{QStringLiteral("url"), QStringLiteral("qrc:/nonexistent_unit_test.qml")}});
    VE_ASSERT(!bad_load.value(QStringLiteral("ok")).toBool());
    VE_ASSERT(!mod->data()->get("runtime/last_error").toString().empty());

    // DEINIT unregisters all 4 commands AND unmounts Asset shard.
    mod->exeState<Module::DEINIT>();
    VE_ASSERT(!command::factory().has("qt.qml.load"));
    VE_ASSERT(!command::factory().has("qt.qml.unload"));
    VE_ASSERT(!command::factory().has("qt.qml.reload"));
    VE_ASSERT(!command::factory().has("qt.qml.clear_cache"));
    VE_ASSERT(!asset::mounted("ve/factory/cmd/qt/qml"));
    VE_ASSERT(!mod->data()->get("runtime/ready").toBool());
    VE_ASSERT_EQ(mod->data()->get("runtime/root_count").toInt(), 0);
    VE_ASSERT_EQ(mod->data()->find("runtime/loaded")->count(), 0);

    mod.reset();
    loop::setMain(prev_main);
    data::root()->erase("ve/qt/qml");
    data::root()->erase("qml_mod_test");
}

#include "test_qt_qml.moc"
