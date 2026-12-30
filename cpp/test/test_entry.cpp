// test_entry.cpp — ve::entry setup: config file loading, CLI parsing, /ve/entry shape
//
// init() is deliberately not exercised here: it instantiates every registered
// module (ve.core, ve.service and its children), which would open real sockets from a
// unit-test binary. These tests cover the rewritten setup() surface only.
#include "ve_test.h"

#include "ve/entry.h"
#include "ve/core/data.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace ve;

namespace {

// A config path that is guaranteed not to exist, so setup() neither loads it
// nor falls back to discovering ve.json in the test's working directory.
const char* kNoFile = "__ve_entry_test_absent.json";

void resetEntry()
{
    data::root()->erase("ve/entry");
}

// Owns the strings argv points into; entry::setup keeps the char** but the
// tests here never read it back after the Argv dies.
struct Argv {
    std::vector<std::string> store;
    std::vector<char*>       ptrs;

    Argv(std::initializer_list<const char*> tokens)
    {
        for (const char* t : tokens) store.emplace_back(t);
        ptrs.reserve(store.size() + 1);
        for (auto& s : store) ptrs.push_back(s.data());
        ptrs.push_back(nullptr);
    }

    int    argc() { return static_cast<int>(store.size()); }
    char** argv() { return ptrs.data(); }
};

struct TempJson {
    std::filesystem::path path;

    TempJson(const std::string& name, const std::string& content)
        : path(std::filesystem::temp_directory_path() / name)
    {
        std::ofstream ofs(path, std::ios::binary);
        ofs << content;
    }
    ~TempJson()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    std::string str() const { return path.string(); }
};

} // namespace

// ============================================================================
// Config file loading
// ============================================================================

VE_TEST(entry_setup_missing_file_is_not_an_error) {
    resetEntry();
    VE_ASSERT(entry::setup(std::string(kNoFile)));
    VE_ASSERT(data::root()->find("ve/entry") != nullptr);
}

VE_TEST(entry_setup_loads_reserved_keys) {
    resetEntry();
    TempJson cfg("ve_entry_test_basic.json", R"({
        "app": "leo",
        "log": { "level": "warn" },
        "version": 2,
        "blacklist": [ "probe.excluded" ],
        "plugins": [ { "path": "a.dll" } ]
    })");

    VE_ASSERT(entry::setup(cfg.str()));

    Data* e = d("ve/entry");
    VE_ASSERT_EQ(e->get("app").toString(), std::string("leo"));
    VE_ASSERT_EQ(e->get("log/level").toString(), std::string("warn"));
    VE_ASSERT_EQ(e->get("blacklist/#0").toString(), std::string("probe.excluded"));
    VE_ASSERT_EQ(e->get("plugins/#0/path").toString(), std::string("a.dll"));
    VE_ASSERT_EQ(entry::appName(), std::string("leo"));
}

VE_TEST(entry_setup_preserves_explicit_module_settings) {
    resetEntry();
    TempJson cfg("ve_entry_test_modules.json", R"({
        "version": 2,
        "modules": {
            "ve":  { "service": { "node": { "server": { "http": { "config": { "transport": "http", "schema": "json", "port": 13000 } } } } } },
            "leo": { "robot": { "controller": { "backend": "external" } } }
        }
    })");

    VE_ASSERT(entry::setup(cfg.str()));

    Data* m = d("ve/entry/modules");
    VE_ASSERT_EQ(m->get("ve/service/node/server/http/config/port").toInt(0), 13000);
    VE_ASSERT_EQ(m->get("leo/robot/controller/backend").toString(), std::string("external"));
}

VE_TEST(entry_setup_rejects_newer_config_version) {
    resetEntry();
    TempJson cfg("ve_entry_test_version.json",
                 R"({ "version": 999, "app": "future" })");

    VE_ASSERT(!entry::setup(cfg.str()));
}

VE_TEST(entry_setup_accepts_config_without_version) {
    resetEntry();
    TempJson cfg("ve_entry_test_noversion.json", R"({ "app": "bare" })");

    VE_ASSERT(entry::setup(cfg.str()));
    VE_ASSERT_EQ(d("ve/entry")->get("app").toString(), std::string("bare"));
}

// ============================================================================
// CLI parsing and module options
// ============================================================================

VE_TEST(entry_exec_help_uses_host_name_and_skips_config_loading) {
    resetEntry();
    TempJson cfg("ve_entry_unused.json", R"({"version":999})");
    const auto path = cfg.str();
    Argv a{"custom_host", "-c", path.c_str(), "--help"};
    std::ostringstream usage;
    auto* previous = std::cout.rdbuf(usage.rdbuf());
    const int code = entry::exec(a.argc(), a.argv());
    std::cout.rdbuf(previous);
    VE_ASSERT_EQ(code, 0);
    VE_ASSERT(!data::root()->find("ve/entry"));
    const auto text = usage.str();
    for (auto token : {"Usage: custom_host", "--config FILE", "--terminal", "--remote HOST[:PORT]"})
        VE_ASSERT(text.find(token) != std::string::npos);
}

VE_TEST(entry_cli_verbose) {
    resetEntry();
    Argv a{"ve", "-c", kNoFile, "-v"};
    VE_ASSERT(entry::setup(a.argc(), a.argv()));

    VE_ASSERT(d("ve/entry")->get("verbose").toBool(false));
    VE_ASSERT(entry::verbose());
}

VE_TEST(entry_setup_preserves_module_options_without_interpreting_them) {
    resetEntry();
    Argv a{"ve", "--config", kNoFile, "-t", "--remote=[::1]:11777", "-r", "--",
           "--remote", "localhost:1234", "app.json", "veqt.dll", "-platform", "offscreen"};
    VE_ASSERT(entry::setup(a.argc(), a.argv()));
    auto* config = d("ve/entry");
    auto* options = config->find("options");
    VE_ASSERT(options && options->count() == 3);
    VE_ASSERT(options->get("t").toBool());
    VE_ASSERT_EQ(options->get("remote").toString(), std::string("[::1]:11777"));
    VE_ASSERT(options->get("r").isBool());
    VE_ASSERT(!config->find("modules/ve/service"));
    VE_ASSERT(!config->find("plugins") && !config->find("whitelist"));
    VE_ASSERT_EQ(config->get("argv/#10").toString(), std::string("veqt.dll"));
    VE_ASSERT(entry::args().second == a.argv());
}

VE_TEST(entry_setup_leaves_module_config_intact) {
    resetEntry();
    TempJson file("ve_remote.json", R"({"modules":{"ve":{"service":{"terminal":{
        "client":{"mode":"tcp","config":{"host":"::1","port":11777}}
    }}}}})");
    const auto path = file.str();
    Argv a{"ve", "-c", path.c_str(), "-t"};
    VE_ASSERT(entry::setup(a.argc(), a.argv()));
    auto* config = d("ve/entry");
    auto* terminal = config->find("modules/ve/service/terminal");
    VE_ASSERT(terminal && !terminal->find("server"));
    VE_ASSERT_EQ(terminal->get("client/mode").toString(), std::string("tcp"));
    VE_ASSERT_EQ(terminal->get("client/config/port").toInt(), 11777);
    VE_ASSERT(!config->find("whitelist"));
}

VE_TEST(entry_cli_supports_repeated_options_and_end_of_options) {
    Argv a{"ve", "-vcsettings", "--plugin=one.dll", "-p", "two", "--target=first",
           "--target", "second", "--", "-p", "three"};
    resetEntry();
    VE_ASSERT(entry::setup(a.argc(), a.argv()));
    auto& opts = *d("ve/entry");
    VE_ASSERT(opts.get("verbose").toBool());
    VE_ASSERT_EQ(opts.get("config_file").toString(), std::string("settings"));
    VE_ASSERT_EQ(opts.get("plugins/#0/path").toString(), std::string("one.dll"));
    VE_ASSERT_EQ(opts.get("plugins/#1/path").toString(), std::string("two"));
    VE_ASSERT(!opts.find("plugins/#2"));
    VE_ASSERT_EQ(opts.get("options/target").toString(), std::string("first"));
    VE_ASSERT_EQ(opts.find("options")->get("target", 1).toString(), std::string("second"));
    VE_ASSERT_EQ(opts.get("argv/#10").toString(), std::string("three"));
}

VE_TEST(entry_cli_rejects_invalid_startup_options_and_implicit_files) {
    for (auto arg : {"-c", "--plugin=", "--verbose=yes", "--=value", "app.json", "veqt.dll"}) {
        Argv a{"ve", arg};
        VE_ASSERT(!entry::setup(a.argc(), a.argv()));
    }
}

// ============================================================================
// Host arguments after -- survive for the application to parse
// ============================================================================

VE_TEST(entry_cli_keeps_unknown_flags_in_argv) {
    resetEntry();
    Argv a{"ve", "-c", kNoFile, "--", "--driver", "body=ros", "--port-offset", "3"};
    VE_ASSERT(entry::setup(a.argc(), a.argv()));

    Data* argv_d = d("ve/entry/argv");
    std::vector<std::string> tokens;
    for (Data* c : argv_d->children()) tokens.push_back(c->getString());

    VE_ASSERT_EQ(tokens.size(), static_cast<std::size_t>(8));
    VE_ASSERT_EQ(tokens[4], std::string("--driver"));
    VE_ASSERT_EQ(tokens[5], std::string("body=ros"));
    VE_ASSERT_EQ(tokens[7], std::string("3"));
}

// ============================================================================
// Precedence: CLI overlays the config file
// ============================================================================

VE_TEST(entry_cli_overrides_config_file) {
    resetEntry();
    TempJson cfg("ve_entry_test_prec.json", R"({
        "version": 2,
        "app": "from_file",
        "verbose": false,
        "modules": { "ve": { "service": { "node": { "server": { "http": { "config": { "transport": "http", "schema": "json", "port": 12000 } } } } } } }
    })");

    Argv a{"ve", "-c", "PLACEHOLDER", "-v"};
    a.store[2] = cfg.str();
    a.ptrs[2]  = a.store[2].data();

    VE_ASSERT(entry::setup(a.argc(), a.argv()));

    Data* e = d("ve/entry");
    // Untouched by CLI: the file's value stands.
    VE_ASSERT_EQ(e->get("app").toString(), std::string("from_file"));
    VE_ASSERT_EQ(e->get("modules/ve/service/node/server/http/config/port").toInt(0), 12000);
    // Set by both: the CLI wins.
    VE_ASSERT(e->get("verbose").toBool(false));
    VE_ASSERT(entry::verbose());
}
