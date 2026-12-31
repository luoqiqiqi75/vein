// ----------------------------------------------------------------------------
// test_qt_module.cpp — ve.qt setupQCoreApplication and module lifecycle tests
// ----------------------------------------------------------------------------

#include "qt_test.h"

#include "ve/qt.h"
#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/loop.h"
#include "ve/core/module.h"

#include <QCoreApplication>
#include <QDir>
#include <QStringList>
#include <QtGlobal>

using namespace ve;

namespace {

#if defined(Q_OS_WIN)
constexpr const char* PATH_ENV_KEY = "PATH";
constexpr char PATH_SEP = ';';
#elif defined(Q_OS_MACOS)
constexpr const char* PATH_ENV_KEY = "DYLD_LIBRARY_PATH";
constexpr char PATH_SEP = ':';
#else
constexpr const char* PATH_ENV_KEY = "LD_LIBRARY_PATH";
constexpr char PATH_SEP = ':';
#endif

struct EnvGuard
{
    std::string key;
    bool had_value = false;
    QByteArray old_value;

    explicit EnvGuard(const char* k)
        : key(k)
        , had_value(qEnvironmentVariableIsSet(k))
        , old_value(qgetenv(k))
    {}

    ~EnvGuard()
    {
        if (had_value) qputenv(key.c_str(), old_value);
        else qunsetenv(key.c_str());
    }
};

struct TreeCleanupGuard
{
    Strings paths;

    explicit TreeCleanupGuard(Strings ps) : paths(std::move(ps)) {}
    ~TreeCleanupGuard()
    {
        for (const auto& p : paths) data::root()->erase(p);
    }
};

int countPathOccurrences(const QString& target)
{
    const QString val = QString::fromLocal8Bit(qgetenv(PATH_ENV_KEY));
    int count = 0;
    for (const QString& part : val.split(QChar(PATH_SEP))) {
        if (part.isEmpty()) continue;
        const QString norm = QDir::toNativeSeparators(QDir::cleanPath(part));
#if defined(Q_OS_WIN)
        if (norm.compare(target, Qt::CaseInsensitive) == 0) ++count;
#else
        if (norm == target) ++count;
#endif
    }
    return count;
}

} // namespace

VE_TEST(qt_setup_qcore_application_reads_ve_qt_config_and_ignores_ve_entry) {
    EnvGuard g_tree("VE_QT_TEST_TREE");
    EnvGuard g_entry("VE_QT_TEST_ENTRY");
    qunsetenv("VE_QT_TEST_TREE");
    qunsetenv("VE_QT_TEST_ENTRY");

    TreeCleanupGuard cleanup({"ve/qt", "ve/entry"});
    data::root()->erase("ve/qt");
    data::root()->erase("ve/entry");

    data::root()->set("ve/qt/config/env/VE_QT_TEST_TREE", "from_ve_qt");
    data::root()->set("ve/entry/modules/ve/qt/config/env/VE_QT_TEST_ENTRY", "from_ve_entry");

    qt::setupQCoreApplication();
    VE_ASSERT(qgetenv("VE_QT_TEST_TREE") == QByteArray("from_ve_qt"));
    VE_ASSERT(!qEnvironmentVariableIsSet("VE_QT_TEST_ENTRY"));

    // Even when ve/qt/config is absent, setupQCoreApplication must never peek into ve/entry.
    data::root()->erase("ve/qt");
    qt::setupQCoreApplication();
    VE_ASSERT(!qEnvironmentVariableIsSet("VE_QT_TEST_ENTRY"));
}

VE_TEST(qt_setup_qcore_application_explicit_cfg_and_idempotent_path_prepend) {
    EnvGuard g_explicit("VE_QT_TEST_EXPLICIT");
    EnvGuard g_path(PATH_ENV_KEY);
    qunsetenv("VE_QT_TEST_EXPLICIT");

    const QString existing_dir = QDir::toNativeSeparators(QDir::cleanPath(QDir::currentPath() + "/ve_qt_test_existing"));
    qputenv(PATH_ENV_KEY, existing_dir.toLocal8Bit());

    Data cfg("config");
    cfg.set("env/VE_QT_TEST_EXPLICIT", "explicit_val");
    cfg.at("path/prepend")->append()->set("./ve_qt_test_rel_bin");
    cfg.at("path/prepend")->append()->set("./ve_qt_test_rel_bin");
    cfg.at("path/prepend")->append()->set(".");
#if defined(Q_OS_WIN)
    cfg.at("path/prepend")->append()->set("./VE_QT_TEST_EXISTING");
#else
    cfg.at("path/prepend")->append()->set("./ve_qt_test_existing");
#endif

    const QString rel_expected = QDir::toNativeSeparators(QDir::cleanPath(QDir::currentPath() + "/ve_qt_test_rel_bin"));
    const QString dot_expected = QDir::toNativeSeparators(QDir::cleanPath(QDir::currentPath()));

    qt::setupQCoreApplication(&cfg);
    VE_ASSERT(qgetenv("VE_QT_TEST_EXPLICIT") == QByteArray("explicit_val"));
    VE_ASSERT_EQ(countPathOccurrences(rel_expected), 1);
    VE_ASSERT_EQ(countPathOccurrences(dot_expected), 1);
    VE_ASSERT_EQ(countPathOccurrences(existing_dir), 1);

    const QByteArray after_first = qgetenv(PATH_ENV_KEY);
    qt::setupQCoreApplication(&cfg);
    VE_ASSERT(qgetenv(PATH_ENV_KEY) == after_first);
    VE_ASSERT_EQ(countPathOccurrences(rel_expected), 1);
    VE_ASSERT_EQ(countPathOccurrences(dot_expected), 1);
    VE_ASSERT_EQ(countPathOccurrences(existing_dir), 1);

    // Since main.cpp already constructed QCoreApplication, attr/* must not mutate attributes.
    const bool before_share = QCoreApplication::testAttribute(Qt::AA_ShareOpenGLContexts);
    cfg.set("attr/ShareOpenGLContexts", !before_share);
    qt::setupQCoreApplication(&cfg);
    VE_ASSERT_EQ(QCoreApplication::testAttribute(Qt::AA_ShareOpenGLContexts), before_share);
}

VE_TEST(qt_module_lifecycle_external_app_and_commands) {
    EnvGuard g_skipped("VE_QT_TEST_SKIPPED");
    qunsetenv("VE_QT_TEST_SKIPPED");

    TreeCleanupGuard cleanup({"ve/qt"});
    data::root()->erase("ve/qt");
    data::root()->set("ve/qt/config/env/VE_QT_TEST_SKIPPED", "should_not_apply");

    Data* entry = module::factory().entry("ve.qt");
    VE_ASSERT(entry != nullptr);
    VE_ASSERT(entry->get().isCallable());
    VE_ASSERT_EQ(entry->get("priority").toInt(), 5);
    VE_ASSERT_EQ(version::number("ve.qt"), 1);

    Loop* prev_main = loop::main();

    {
        std::unique_ptr<Module> mod(Factory::exec<Module*>(entry->get()));
        VE_ASSERT(mod != nullptr);

        mod->exeState<Module::INIT>();

        // External QCoreApplication exists: early settings are not re-applied.
        VE_ASSERT(!qEnvironmentVariableIsSet("VE_QT_TEST_SKIPPED"));
        VE_ASSERT(loop::main() != prev_main);
        VE_ASSERT(loop::main() != nullptr);
        VE_ASSERT_EQ(loop::main()->name(), std::string("qt.main"));

        Data* rt = data::root()->find("ve/qt/runtime");
        VE_ASSERT(rt != nullptr);
        VE_ASSERT_EQ(rt->get("app_type").toString(), std::string("external"));
        VE_ASSERT_EQ(rt->get("owns_app").toBool(true), false);
        VE_ASSERT(!rt->get("qt_version").toString().empty());
        VE_ASSERT_EQ(rt->get("qt_version").toString(), std::string(qVersion()));
        VE_ASSERT_EQ(rt->get("platform").toString(), std::string("core"));
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);

        mod->exeState<Module::PREPARE>();

        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(false), true);
        VE_ASSERT(asset::mounted("ve/factory/cmd/qt"));
        VE_ASSERT(command::factory().has("qt.info"));
        VE_ASSERT(command::factory().has("qt.quit"));
        VE_ASSERT_EQ(command::description("qt.info"), std::string("Show Qt runtime status"));
        VE_ASSERT_EQ(command::description("qt.quit"), std::string("Quit the Qt application loop"));

        // Verify mounted JSON Schema instructions and CLI token binding.
        Data qt_instr;
        VE_ASSERT(command::instruction(command::factory(), "qt", &qt_instr));
        VE_ASSERT_EQ(qt_instr.get("description").toString(), std::string("Qt runtime integration commands."));

        Data info_instr;
        VE_ASSERT(command::instruction(command::factory(), "qt.info", &info_instr));
        VE_ASSERT_EQ(info_instr.get("description").toString(), std::string("Show Qt runtime status"));
        VE_ASSERT_EQ(info_instr.get("usage").toString(), std::string("qt.info"));
        VE_ASSERT_EQ(info_instr.get("output_schema/properties/app_type/type").toString(), std::string("string"));
        VE_ASSERT_EQ(info_instr.get("output_schema/properties/owns_app/type").toString(), std::string("boolean"));
        VE_ASSERT_EQ(info_instr.get("output_schema/properties/qt_version/type").toString(), std::string("string"));
        VE_ASSERT_EQ(info_instr.get("output_schema/properties/platform/type").toString(), std::string("string"));
        VE_ASSERT_EQ(info_instr.get("output_schema/properties/message_handler_installed/type").toString(), std::string("boolean"));

        Data quit_instr;
        VE_ASSERT(command::instruction(command::factory(), "qt.quit", &quit_instr));
        VE_ASSERT_EQ(quit_instr.get("description").toString(), std::string("Quit the Qt application loop"));
        VE_ASSERT_EQ(quit_instr.get("usage").toString(), std::string("qt.quit [code]"));
        VE_ASSERT_EQ(quit_instr.get("input_schema/properties/code/type").toString(), std::string("integer"));
        VE_ASSERT_EQ(quit_instr.get("input_schema/properties/code/default").toInt(-1), 0);

        Data bound_in;
        std::string bind_err;
        VE_ASSERT(command::bind(command::factory(), "qt.quit", {"7"}, &bound_in, &bind_err));
        VE_ASSERT_EQ(bound_in.get("code").toInt(), 7);

        // Live runtime toggle of message handler config (true -> false -> true).
        data::root()->set("ve/qt/config/log/install_qt_message_handler", false);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);
        data::root()->set("ve/qt/config/log/install_qt_message_handler", true);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(false), true);

        auto info_cmd = command::create("qt.info");
        VE_ASSERT(info_cmd.valid());
        info_cmd.run();
        VE_ASSERT(info_cmd.result().isSuccess());
        Data* out = info_cmd.outputData();
        VE_ASSERT_EQ(out->get("app_type").toString(), std::string("external"));
        VE_ASSERT_EQ(out->get("owns_app").toBool(true), false);
        VE_ASSERT_EQ(out->get("qt_version").toString(), std::string(qVersion()));
        VE_ASSERT_EQ(out->get("platform").toString(), std::string("core"));
        VE_ASSERT_EQ(out->get("message_handler_installed").toBool(false), true);

        auto quit_cmd = command::create("qt.quit");
        VE_ASSERT(quit_cmd.valid());
        quit_cmd.inputData()->set("code", 7);
        quit_cmd.run();
        VE_ASSERT(quit_cmd.result().isSuccess());
        VE_ASSERT_EQ(loop::main()->exec(), 7);
        VE_ASSERT(loop::main()->stop());

        mod->exeState<Module::DEINIT>();

        VE_ASSERT_EQ(loop::main(), prev_main);
        VE_ASSERT(!command::factory().has("qt.info"));
        VE_ASSERT(!command::factory().has("qt.quit"));
        VE_ASSERT(command::factory().data()->find("qt") == nullptr);
        VE_ASSERT(!asset::mounted("ve/factory/cmd/qt"));
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);

        // Observer disconnected on deinit: mutating config no longer toggles handler.
        data::root()->set("ve/qt/config/log/install_qt_message_handler", true);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);
    }
}

VE_TEST(qt_module_respects_disabled_message_handler_and_preserves_sibling_commands) {
    TreeCleanupGuard cleanup({"ve/qt", "ve/factory/cmd/qt"});
    data::root()->erase("ve/qt");
    data::root()->set("ve/qt/config/log/install_qt_message_handler", false);

    command::reg("qt.custom", []() -> Result { return Result::ok(); }, "Custom sibling command");

    Data* entry = module::factory().entry("ve.qt");
    VE_ASSERT(entry != nullptr);
    Loop* prev_main = loop::main();

    {
        std::unique_ptr<Module> mod(Factory::exec<Module*>(entry->get()));
        VE_ASSERT(mod != nullptr);

        mod->exeState<Module::INIT>();
        mod->exeState<Module::PREPARE>();

        Data* rt = data::root()->find("ve/qt/runtime");
        VE_ASSERT(rt != nullptr);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);
        VE_ASSERT(asset::mounted("ve/factory/cmd/qt"));

        // Dynamic enable then disable at runtime.
        data::root()->set("ve/qt/config/log/install_qt_message_handler", true);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(false), true);
        data::root()->set("ve/qt/config/log/install_qt_message_handler", false);
        VE_ASSERT_EQ(rt->get("message_handler_installed").toBool(true), false);

        mod->exeState<Module::DEINIT>();
        VE_ASSERT_EQ(loop::main(), prev_main);
        VE_ASSERT(!command::factory().has("qt.info"));
        VE_ASSERT(!command::factory().has("qt.quit"));
        VE_ASSERT(!asset::mounted("ve/factory/cmd/qt"));
        VE_ASSERT(command::factory().has("qt.custom"));
    }
}
