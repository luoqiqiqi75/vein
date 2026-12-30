#include "ve_test.h"
#include "ve/entry.h"
#include "ve/core/log.h"
#include "ve/core/loop.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>

using namespace ve;
namespace fs = std::filesystem;

namespace {
struct TestDirectory
{
    fs::path path = fs::temp_directory_path() / ("ve_runtime_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    TestDirectory() { fs::create_directories(path); }
    ~TestDirectory() { std::error_code ec; fs::remove_all(path, ec); }
};
TestDirectory& directory() { static TestDirectory d; return d; }

bool setupJson(const std::string& json, Data* overrides = nullptr)
{
    data::root()->erase("ve/entry");
    auto path = directory().path / "runtime.json";
    { std::ofstream file(path); file << json; }
    Data options;
    options.at("blacklist")->append("")->set("ve");
    options.at("log/console/enabled")->set(false);
    static int sequence = 0;
    options.at("log/dir")->set((directory().path / ("config_" + std::to_string(++sequence))).string());
    options.copy(overrides);
    options.at("config_file")->set(path.string());
    if (!entry::setup(&options)) return false;
    entry::init();
    return true;
}

static bool _disable_logging()
{
    Data config;
    config.set("log/console/enabled", false);
    config.set("log/file/enabled", false);
    return log::configure(&config);
}

std::vector<std::string> lines(const std::string& path)
{
    std::ifstream file(path);
    std::vector<std::string> result;
    for (std::string line; std::getline(file, line);) { result.push_back(line); }
    return result;
}

struct CountFormatting
{
    int* count;
};
std::ostream& operator<<(std::ostream& stream, CountFormatting value)
{
    ++*value.count;
    return stream << "formatted";
}
} // namespace

VE_TEST(runtime_uses_live_module_tree_for_order_config_and_instances) {
    struct Probe : Module {
        Strings& events;
        Probe(const std::string& key, Strings& events) : Module(key), events(events) {
            events.push_back(name());
        }
        void deinit() override { events.push_back("-" + name()); }
    };
    Strings events;
    auto& factory = module::factory();
    auto add = [&](const std::string& key, int priority) {
        auto* node = factory.data()->at(key, VE_FACTORY_KEY_SEP);
        node->set("priority", priority);
        node->set(Var::callable([&events, key]() -> Module* { return new Probe(key, events); }));
    };
    add("probe.group.first", 20);
    add("probe.second", 20);
    add("probe.early", 10);
    add("probe", 100);
    add("probe.dependent", 0);
    add("probe.excluded", 1);
    Data overrides;
    overrides.at("blacklist")->append()->set("ve");
    overrides.at("blacklist")->append()->set("probe.excluded");
    VE_ASSERT(setupJson(R"({"modules":{"probe":{
        "group":{"first":{"config":{"port":42}}},
        "excluded":{"config":{"port":13}},
        "dependent":{"depends":["probe.second"]}
    }}})", &overrides));
    const Strings expected{"probe", "probe.early", "probe.group.first", "probe.second", "probe.dependent"};
    VE_ASSERT(events == expected);
    auto* first = module::instance("probe.group.first");
    VE_ASSERT(first && first->data()->get("config/port").toInt() == 42);
    VE_ASSERT(!module::instance("probe.group"));
    VE_ASSERT(!module::instance("probe.excluded"));
    VE_ASSERT(!data::root()->find("probe/excluded"));
    entry::deinit();
    VE_ASSERT(!module::instance("probe.group.first"));
    Strings lifecycle = expected;
    for (auto it = expected.rbegin(); it != expected.rend(); ++it) lifecycle.push_back("-" + *it);
    VE_ASSERT(events == lifecycle);
    factory.data()->erase("probe");
    data::root()->erase("probe");
}

#ifdef VE_VERSION_PROBE_PATH
VE_TEST(runtime_path_only_plugin_checks_its_registered_version) {
    for (int minimum : {27, 28}) {
        Data overrides;
        auto* spec = overrides.at("plugins")->append("");
        spec->set("path", VE_VERSION_PROBE_PATH);
        spec->set("min_api", minimum);
        VE_ASSERT(setupJson(R"({"log":{"async":false,"file":{"enabled":true,"pattern":"%v"}}})", &overrides));
        const auto path = log::getLogFilePath();
        VE_ASSERT(!plugin::loaded().empty() && plugin::loaded().back().api_version == 27);
        VE_ASSERT_EQ(version::number("ve_version_probe"), 27);
        entry::deinit();
        VE_ASSERT(plugin::unload("ve_version_probe"));
        VE_ASSERT(_disable_logging());
        const auto messages = lines(path);
        const bool failed = std::any_of(messages.begin(), messages.end(), [](const auto& line) {
            return line.find("version check failed") != std::string::npos;
        });
        VE_ASSERT_EQ(failed, minimum > 27);
    }
    data::root()->erase("ve/factory/version/ve_version_probe");
}
#endif

VE_TEST(runtime_json_configures_async_logging) {
    auto dir = directory().path / "configured";
    // The path is installed through the caller overlay; other settings come
    // from an actual JSON file, exercising the same path as ve -c file.json.
    Data overrides;
    overrides.at("log/dir")->set(dir.string());
    VE_ASSERT(setupJson(R"({
        "log": {"level": "warn", "async": true, "queue_size": 32,
                "worker_threads": 2, "overflow_policy": "block",
                "flush_interval_seconds": 0, "flush_level": "off",
                "console": {"enabled": false},
                "file": {"enabled": true, "level": "info", "pattern": "%v"}}
    })", &overrides));
    auto path = log::getLogFilePath();
    VE_ASSERT(fs::path(path).parent_path() == dir);

    std::vector<std::thread> producers;
    for (int p = 0; p < 4; ++p) {
        producers.emplace_back([p] {
            for (int i = 0; i < 1000; ++i) { veLogI << p << ':' << i; }
        });
    }
    for (auto& producer : producers) { producer.join(); }
    veLogI << "last message";
    entry::deinit();
    VE_ASSERT_EQ(log::getLogFilePath(), path);
    VE_ASSERT_EQ(lines(path).size(), size_t(4001));
    veLogI << "after module shutdown";
    VE_ASSERT(_disable_logging());
    auto output = lines(path);
    VE_ASSERT_EQ(output.size(), size_t(4002));
    std::set<std::string> unique(output.begin(), output.end());
    VE_ASSERT_EQ(unique.size(), size_t(4002));
    VE_ASSERT(unique.count("last message") == 1);
    VE_ASSERT(unique.count("after module shutdown") == 1);
}

VE_TEST(runtime_pool_uses_compile_time_default_and_accepts_user_replacement) {
#ifdef VE_LOOP_POOL_THREADS
    const unsigned expected = VE_LOOP_POOL_THREADS;
#else
    const unsigned expected = std::max(1u, std::thread::hardware_concurrency()) * 2;
#endif
#ifdef __linux__
    auto threadCount = [] { return std::distance(fs::directory_iterator("/proc/self/task"), fs::directory_iterator{}); };
    auto before = threadCount();
#endif
    auto* pool = loop::pool();
#ifdef __linux__
    VE_ASSERT_EQ(threadCount() - before, expected);
#endif
    std::mutex mutex;
    std::condition_variable cv;
    bool release = false;
    std::set<std::thread::id> workers;
    std::atomic<int> done{0};
    for (unsigned i = 0; i < expected; ++i) {
        pool->post([&] {
            {
                std::unique_lock<std::mutex> lock(mutex);
                workers.insert(std::this_thread::get_id());
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
            ++done;   // last touch of the test's stack: after the unlock
        });
    }
    {
        std::unique_lock<std::mutex> lock(mutex);
        VE_ASSERT(cv.wait_for(lock, std::chrono::seconds(2), [&] { return workers.size() == expected; }));
        release = true;
    }
    cv.notify_all();
    VE_ASSERT(VE_WAIT([&] { return done == static_cast<int>(expected); }));
    VE_ASSERT(setupJson("{}"));
    VE_ASSERT(loop::pool() == pool);
    PoolLoop custom("custom", 2);
    VE_ASSERT(custom.start());
    loop::setPool(&custom);
    VE_ASSERT(loop::pool() == &custom);
    entry::deinit();
    VE_ASSERT(!pool->isRunning());
    VE_ASSERT(custom.isRunning());
    loop::setPool(nullptr);
    VE_ASSERT(loop::pool() == pool);
    VE_ASSERT(pool->isRunning());
    loop::stopDefaultPool();
}

VE_TEST(runtime_rejects_invalid_json_settings) {
    VE_ASSERT(setupJson(R"({"log":{"async":true,"flush_interval_seconds":0,"file":{"pattern":"%v"}}})"));
    auto previous = log::getLogFilePath();
    for (const auto& json : {
        R"({"log":{"queue_size":0}})",
        R"({"log":{"queue_size":-2}})",
        R"({"log":{"worker_threads":1001}})",
        R"({"log":{"worker_threads":0}})",
        R"({"log":{"flush_interval_seconds":-1}})",
        R"({"log":{"overflow_policy":"discard"}})",
        R"({"log":{"overflow_policy":false}})",
        R"({"log":{"level":"unknown"}})"
    }) {
        VE_ASSERT(!setupJson(json));
        VE_ASSERT_EQ(log::getLogFilePath(), previous);
    }
    veLogI << "previous configuration retained";
    entry::deinit();
    VE_ASSERT(_disable_logging());
    auto output = lines(previous);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) VE_ASSERT_EQ(output.front(), std::string("previous configuration retained"));
}

VE_TEST(runtime_log_settings_use_var_conversions) {
    VE_ASSERT(setupJson(R"({"log":{"async":"true","queue_size":"32",
        "worker_threads":"2","flush_interval_seconds":"0","flush_level":"off",
        "file":{"pattern":42}}})"));
    veLogD << "filtered";
    veLogI << "converted pattern";
    auto path = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    auto output = lines(path);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) VE_ASSERT_EQ(output.front(), std::string("42"));
}

VE_TEST(runtime_log_directory_error_returns_failure_and_keeps_previous_logger) {
    VE_ASSERT(setupJson(R"({"log":{"flush_interval_seconds":0,"file":{"pattern":"%v"}}})"));
    auto previous = log::getLogFilePath();
    auto blocker = directory().path / "regular_file";
    { std::ofstream file(blocker); file << "not a directory"; }
    Data overrides;
    overrides.at("log/dir")->set(blocker.string());
    VE_ASSERT(!setupJson("{}", &overrides));
    VE_ASSERT_EQ(log::getLogFilePath(), previous);
    veLogI << "still usable";
    entry::deinit();
    VE_ASSERT(_disable_logging());
    auto output = lines(previous);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) VE_ASSERT_EQ(output.front(), std::string("still usable"));
}

VE_TEST(runtime_log_unwritable_dir_falls_back_to_console_when_console_enabled) {
    auto blocker = directory().path / "console_fallback_blocker";
    { std::ofstream file(blocker); file << "not a directory"; }
    Data overrides;
    overrides.set("log/console/enabled", true);
    overrides.set("log/file/enabled", true);
    overrides.set("log/dir", blocker.string());
    overrides.set("log/flush_interval_seconds", 0);
    VE_ASSERT(setupJson("{}", &overrides));
    VE_ASSERT(log::getLogFilePath().empty());
    VE_ASSERT(!d("ve/log/runtime/file_enabled")->getBool(true));
    VE_ASSERT(!d("ve/log/runtime/file_error")->getString().empty());
    veLogI << "console fallback still logs";
    entry::deinit();
    VE_ASSERT(_disable_logging());
}

VE_TEST(runtime_periodic_and_severity_flush_reach_file) {
    VE_ASSERT(setupJson(R"({"log":{"async":true,"flush_interval_seconds":1,
        "flush_level":"off","file":{"pattern":"%v"}}})"));
    auto periodic_path = log::getLogFilePath();
    veLogI << "periodic";
    VE_ASSERT(VE_WAIT([&] { return lines(periodic_path).size() == 1; }, 2500));
    entry::deinit();
    VE_ASSERT(_disable_logging());
    VE_ASSERT(setupJson(R"({"log":{"async":true,"flush_interval_seconds":0,
        "flush_level":"error","file":{"pattern":"%v"}}})"));
    auto severity_path = log::getLogFilePath();
    veLogI << "buffered";
    veLogE << "flush on error";
    VE_ASSERT(VE_WAIT([&] { return lines(severity_path).size() == 2; }));
    entry::deinit();
    VE_ASSERT(_disable_logging());
}

VE_TEST(runtime_sync_filtering_skips_formatting_and_honors_file_level) {
    VE_ASSERT(setupJson(R"({"log":{"async":false,"flush_interval_seconds":0,
        "file":{"level":"warn","pattern":"%v"}}})"));
    int formatted = 0;
    veLogI << CountFormatting{&formatted};
    veLogIs(CountFormatting{&formatted}, 42);
    veLogD << CountFormatting{&formatted} << std::endl;
    VE_ASSERT_EQ(formatted, 0);
    veLogWs << "accepted" << 42;
    auto path = log::getLogFilePath();
    log::flush();
    auto output = lines(path);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) VE_ASSERT_EQ(output.front(), std::string("accepted 42"));
    Data config;
    config.set("log/console/enabled", false);
    config.set("log/dir", (directory().path / "sync_info").string());
    config.set("log/level", "info");
    config.set("log/file/pattern", "%v");
    config.set("log/flush_interval_seconds", 0);
    VE_ASSERT(log::configure(&config));
    veLogI(CountFormatting{&formatted}, "!");
    VE_ASSERT_EQ(formatted, 1);
    auto current = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    VE_ASSERT_EQ(lines(path).size(), size_t(1));
    auto updated = lines(current);
    VE_ASSERT_EQ(updated.size(), size_t(1));
    if (!updated.empty()) VE_ASSERT_EQ(updated.front(), std::string("formatted!"));
}

VE_TEST(runtime_disabled_file_creates_no_directory_and_can_be_enabled) {
    Data overrides;
    auto dir = directory().path / "disabled";
    overrides.at("log/dir")->set(dir.string());
    VE_ASSERT(setupJson(R"({"log":{"file":{"enabled":false,"pattern":"%v"}}})", &overrides));
    veLogE << "discarded";
    VE_ASSERT(log::getLogFilePath().empty());
    VE_ASSERT(!fs::exists(dir));
    Data config;
    config.set("log/dir", dir.string());
    config.set("log/console/enabled", false);
    config.set("log/file/enabled", true);
    config.set("log/file/pattern", "%v");
    VE_ASSERT(log::configure(&config));
    veLogI << "enabled";
    auto path = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    auto output = lines(path);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) VE_ASSERT_EQ(output.front(), std::string("enabled"));
}

VE_TEST(runtime_reconfigure_drains_previous_queue_and_changes_directory) {
    VE_ASSERT(setupJson(R"({"log":{"async":true,"worker_threads":1,"queue_size":32,
        "flush_interval_seconds":0,"file":{"pattern":"%v"}}})"));
    auto previous = log::getLogFilePath();
    for (int i = 0; i < 1000; ++i) { veLogI << "queued " << i; }
    VE_ASSERT(setupJson(R"({"log":{"async":true,"flush_interval_seconds":0,"file":{"pattern":"%v"}}})"));
    VE_ASSERT_EQ(lines(previous).size(), size_t(1000));
    veLogI << "new directory";
    auto current = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    VE_ASSERT_EQ(lines(current).size(), size_t(1));
}

VE_TEST(runtime_json_can_disable_both_outputs_and_log_levels) {
    VE_ASSERT(setupJson(R"({"log":{"level":"off","console":{"enabled":false},"file":{"enabled":false}}})"));
    int formatted = 0;
    veLogS << CountFormatting{&formatted};
    VE_ASSERT_EQ(formatted, 0);
    VE_ASSERT(log::getLogFilePath().empty());
    entry::deinit();
    VE_ASSERT(_disable_logging());
}

VE_TEST(runtime_full_reference_preserves_default_services) {
    std::ifstream file(fs::path(VE_CONFIG_SOURCE_DIR) / "ve_full.json", std::ios::binary);
    std::string json{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    VE_ASSERT(json == res::read("ve/ve_full.json"));
    Data config;
    VE_ASSERT(schema::JsonS::toData(&config, json));
    VE_ASSERT(!config.get("modules/ve/service/customize").toBool(true));
    auto* service = config.find("modules/ve/service/default");
    VE_ASSERT(service);
    if (!service) return;
    auto* listeners = service->find("node/server");
    VE_ASSERT(listeners && listeners->count() == 5);
    if (!listeners) return;
    struct Endpoint { const char* name; const char* transport; const char* schema; int port; };
    const Endpoint expected[] = {
        {"http", "http", "json", 12000}, {"ws", "ws", "json", 12100},
        {"tcp", "tcp", "json", 12200}, {"udp", "udp", "json", 12300},
        {"bin", "tcp", "msgpack", 11000}
    };
    for (const auto& endpoint : expected) {
        auto* listener = listeners->find(endpoint.name);
        VE_ASSERT(listener && !listener->find("enable"));
        if (!listener) continue;
        VE_ASSERT_EQ(listener->get("config/transport").toString(), std::string(endpoint.transport));
        VE_ASSERT_EQ(listener->get("config/schema").toString(), std::string(endpoint.schema));
        VE_ASSERT_EQ(listener->get("config/port").toInt(), endpoint.port);
    }
    VE_ASSERT(!service->find("node/enable"));
    VE_ASSERT(!service->find("node/client"));
    VE_ASSERT(!service->get("hosting/server/http/enable").toBool(true));
    VE_ASSERT(service->get("terminal/enable").toBool());
    VE_ASSERT(service->get("terminal/client/mode").toString().empty());
    VE_ASSERT(service->get("terminal/server/repl/enable").toBool());
    VE_ASSERT_EQ(service->get("terminal/server/repl/config/port").toInt(), 10000);
    VE_ASSERT(service->get("terminal/server/ai/enable").toBool());
    VE_ASSERT_EQ(service->get("terminal/server/ai/config/port").toInt(), 10100);
}

VE_TEST(runtime_service_applies_defaults_only_to_selected_modules) {
    // Only the disabled hosting endpoint is eligible, so the test opens no sockets.
    auto check = [](const char* json, std::optional<int> expectedPort) {
        Data options;
        options.set("config_file", "__ve_no_service_config__.json");
        options.set("log/file/enabled", false);
        options.at("whitelist")->append()->set("ve.service.hosting");
        if (json) VE_ASSERT(schema::JsonS::toData(options.at("modules/ve/service"), json));
        VE_ASSERT(entry::setup(&options));
        const auto* staged = data::root()->find("ve/entry/modules/ve/service");
        if (!json) VE_ASSERT(!staged);
        if (options.find("modules/ve/service/default")) VE_ASSERT(staged && staged->find("default"));
        entry::init();
        auto* service = data::root()->find("ve/service");
        VE_ASSERT(service && !service->find("default"));
        VE_ASSERT(!module::instance("ve.service.node") && !module::instance("ve.service.terminal"));
        VE_ASSERT(module::instance("ve.service.hosting"));
        VE_ASSERT(service && !service->find("node") && !service->find("terminal"));
        VE_ASSERT(service && service->count("hosting") == 1);
        VE_ASSERT(service && !service->find("hosting/server/http/runtime"));
        if (expectedPort) {
            VE_ASSERT(service && service->get("hosting/server/http/config/port").toInt() == *expectedPort);
            VE_ASSERT(service && !service->get("hosting/server/http/enable").toBool(true));
        } else {
            VE_ASSERT(service && !service->find("hosting/server"));
        }
        entry::deinit();
        data::root()->erase("ve/service");
    };
    check(nullptr, 12400);
    check(R"({"customize":false})", 12400);
    check(R"({"default":{"hosting":{"server":{"http":{"enable":false,"config":{"port":7531}}}}}})", 7531);
    check(R"({"hosting":{"server":{"http":{"config":{"port":7532}}}}})", 7532);
    check(R"({"customize":true})", std::nullopt);
    check(R"({"customize":true,"default":{"hosting":{"server":{"http":{"enable":false}}}}})", std::nullopt);
}

VE_TEST(runtime_minimal_and_full_reference_have_equal_log_defaults) {
    for (const char* name : {"ve.json", "ve_full.json"}) {
        std::ifstream source(fs::path(VE_CONFIG_SOURCE_DIR) / name);
        std::string json{std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>()};
        VE_ASSERT(!json.empty());
        VE_ASSERT(setupJson(json));
        veLogD << "filtered default";
        veLogI << "accepted default";
        auto path = log::getLogFilePath();
        entry::deinit();
        VE_ASSERT(_disable_logging());
        auto output = lines(path);
        VE_ASSERT_EQ(output.size(), size_t(1));
        if (!output.empty()) {
            VE_ASSERT(output.front().find("I[") == 0);
            VE_ASSERT(output.front().find("accepted default") != std::string::npos);
        }
    }
}

VE_TEST(runtime_automatic_setup_uses_ve_json_and_ignores_full_reference) {
    auto previous = fs::current_path();
    struct RestoreCwd
    {
        fs::path path;
        ~RestoreCwd() { fs::current_path(path); }
    } restore{previous};
    auto cwd = directory().path / "auto_config";
    fs::create_directories(cwd);
    fs::current_path(cwd);
    { std::ofstream file("ve.json"); file << R"({"app":"automatic","log":{"level":"warn"}})"; }
    { std::ofstream file("ve_full.json"); file << R"({"version":999,"log":{"level":"off"}})"; }
    int sequence = 0;
    auto setup = [&] {
        data::root()->erase("ve/entry");
        Data options;
        options.at("blacklist")->append("")->set("ve");
        options.at("log/console/enabled")->set(false);
        options.set("log/dir", (cwd / ("output_" + std::to_string(++sequence))).string());
        if (!entry::setup(&options)) return false;
        entry::init();
        return true;
    };
    VE_ASSERT(setup());
    VE_ASSERT_EQ(entry::appName(), std::string("automatic"));
    veLogI << "filtered by ve.json";
    veLogW << "accepted by ve.json";
    auto configured = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    VE_ASSERT_EQ(lines(configured).size(), size_t(1));
    fs::remove("ve.json");
    VE_ASSERT(setup());
    veLogD << "filtered default";
    veLogI << "accepted default";
    auto defaults = log::getLogFilePath();
    entry::deinit();
    VE_ASSERT(_disable_logging());
    VE_ASSERT_EQ(lines(defaults).size(), size_t(1));
}

VE_TEST(runtime_configure_replaces_complete_snapshot_without_retaining_node) {
#ifdef __linux__
    auto threadCount = [] { return std::distance(fs::directory_iterator("/proc/self/task"), fs::directory_iterator{}); };
    auto before = threadCount();
#endif
    std::string previous;
    {
        Data config;
        config.set("log/dir", (directory().path / "snapshot_async").string());
        config.set("log/console/enabled", false);
        config.set("log/async", true);
        config.set("log/queue_size", 32);
        config.set("log/worker_threads", 2);
        config.set("log/flush_interval_seconds", 0);
        config.set("log/flush_level", "off");
        config.set("log/level", "error");
        config.set("log/file/level", "debug");
        config.set("log/file/pattern", "%v");
        VE_ASSERT(log::configure(&config));
        VE_ASSERT(config.get("log/file/level").toString() == "debug");
        VE_ASSERT(!config.find("log/console/level"));
        previous = log::getLogFilePath();
    }
    for (int i = 0; i < 1000; ++i) { veLogD << "queued " << i; }
    {
        Data config;
        config.set("log/dir", (directory().path / "snapshot_defaults").string());
        config.set("log/console/enabled", false);
        config.set("log/flush_interval_seconds", 0);
        VE_ASSERT(log::configure(&config));
    }
#ifdef __linux__
    VE_ASSERT_EQ(threadCount(), before);
#endif
    VE_ASSERT_EQ(lines(previous).size(), size_t(1000));
    int formatted = 0;
    veLogD << CountFormatting{&formatted};
    VE_ASSERT_EQ(formatted, 0);
    veLogI << CountFormatting{&formatted};
    VE_ASSERT_EQ(formatted, 1);
    auto current = log::getLogFilePath();
    log::flush();
    auto output = lines(current);
    VE_ASSERT_EQ(output.size(), size_t(1));
    if (!output.empty()) {
        VE_ASSERT(output.front().find("I[") == 0);
        VE_ASSERT(output.front().find("formatted") != std::string::npos);
    }
    VE_ASSERT(_disable_logging());
}
