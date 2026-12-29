// ----------------------------------------------------------------------------
// entry.cpp - ve::entry, ve::version, ve::plugin implementations
// ----------------------------------------------------------------------------
#include "ve/entry.h"
#include "ve/core/loop.h"
#include "ve/core/schema.h"
#include "ve/core/impl/json.h"
#include "ve/core/log.h"
#include "platform/os.h"
#include "platform/process_signal.h"

#include <charconv>
#include <fstream>
#include <queue>
#include <filesystem>

#define VE_MIN_API 0

namespace ve {

// ============================================================================
// Internal state
// ============================================================================

namespace {

struct ModuleSlot {
    std::string key;
    Module*     instance = nullptr;
};

struct EntryState {
    Vector<ModuleSlot> modules;

    int                argc = 0;
    char**             argv = nullptr;
    std::string        app_name;
    bool               verbose = false;
    bool               deinitializing = false;
};

EntryState& G()
{
    static EntryState s;
    return s;
}

std::string readFile(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

bool endsWith(const std::string& s, const std::string& suffix)
{
    if (suffix.size() > s.size()) return false;
    return std::equal(suffix.rbegin(), suffix.rend(), s.rbegin(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a))
                == std::tolower(static_cast<unsigned char>(b));
        });
}

/// Avoid treating the next argv after `-r` as host:port when it is clearly a config or plugin path
/// (e.g. `ve.exe -r ve.json` must still load ve.json as config).
bool looksLikeConfigOrPluginArg(std::string_view arg)
{
    std::string s(arg);
    return endsWith(s, ".json") || endsWith(s, ".dll") || endsWith(s, ".so") || endsWith(s, ".dylib");
}

bool isPluginPath(const std::string& s)
{
    return endsWith(s, ".dll") || endsWith(s, ".so") || endsWith(s, ".dylib");
}

std::string canonicalPluginName(const std::string& path)
{
    auto slash = path.find_last_of("/\\");
    std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    if (isPluginPath(name)) name.resize(name.rfind('.'));
    if (name.size() > 3 && name.compare(0, 3, "lib") == 0) name.erase(0, 3);
    return name;
}

bool parseHostPort(std::string_view input, std::string& host, int& port)
{
    if (input.empty()) {
        return false;
    }

    std::string value(input);
    size_t colon = value.rfind(':');
    if (colon == std::string::npos) {
        host = value;
        return !host.empty();
    }

    std::string maybe_port = value.substr(colon + 1);
    if (maybe_port.empty()) {
        return false;
    }
    if (!std::all_of(maybe_port.begin(), maybe_port.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
        host = value;
        return !host.empty();
    }

    host = value.substr(0, colon);
    if (host.empty()) {
        return false;
    }
    int parsed = 0;
    auto [ptr, ec] = std::from_chars(maybe_port.data(), maybe_port.data() + maybe_port.size(), parsed);
    if (ec != std::errc{} || ptr != maybe_port.data() + maybe_port.size()) return false;
    port = parsed;
    return port > 0 && port <= 65535;
}

std::string parentKey(const std::string& key)
{
    auto pos = key.rfind(VE_FACTORY_KEY_SEP);
    return (pos == std::string::npos) ? std::string{} : key.substr(0, pos);
}

} // anon

// ============================================================================
// ve::entry
// ============================================================================

namespace entry {

// --- CLI parse -------------------------------------------------------------
//
// Parse argv into a fresh options node, plus fill in argc/argv/app_name on the
// entry state. Every flag writes straight to the path it will occupy on
// /ve/entry, so there is no second representation to keep in sync. Tokens VE
// does not recognize are left alone — they stay in the argv subtree for the
// application to parse, so adding a flag here cannot break a downstream
// launcher. On error prints to stderr and returns false.

namespace {

bool parseArgs(int argc, char** argv, Data* opts_d)
{
    auto& g = G();
    g.argc = argc;
    g.argv = argv;
    g.verbose = false;

    if (argc > 0 && argv[0]) {
        namespace fs = std::filesystem;
        g.app_name = fs::path(argv[0]).stem().string();
    }

    // Every token, verbatim — VE-consumed or not.
    Data* argv_d = opts_d->at("argv");
    for (int i = 0; i < argc; ++i) {
        if (argv[i]) argv_d->append("")->set(Var(std::string(argv[i])));
    }

    bool terminal = false;
    bool remote_terminal = false;
    std::string remote_host = "127.0.0.1";
    int remote_port = 10000;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--config" || arg == "-c") && i + 1 < argc) {
            opts_d->at("config_file")->set(Var(std::string(argv[++i])));
        } else if (arg == "--verbose" || arg == "-v") {
            opts_d->at("verbose")->set(Var(true));
        } else if (arg == "--terminal" || arg == "--local-terminal" || arg == "-t") {
            terminal = true;
        } else if (arg == "--remote" || arg == "--remote-terminal" || arg == "-r") {
            remote_terminal = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const char* next = argv[i + 1];
                if (!looksLikeConfigOrPluginArg(next)) {
                    if (!parseHostPort(next, remote_host, remote_port)) {
                        std::cerr << "Invalid remote endpoint: " << next << '\n';
                        return false;
                    }
                    ++i;
                }
            }
        } else if (arg.rfind("--remote=", 0) == 0) {
            remote_terminal = true;
            if (!parseHostPort(arg.substr(9), remote_host, remote_port)) {
                std::cerr << "Invalid remote endpoint: " << arg.substr(9) << '\n';
                return false;
            }
        } else if (arg.rfind("--remote-terminal=", 0) == 0) {
            remote_terminal = true;
            if (!parseHostPort(arg.substr(18), remote_host, remote_port)) {
                std::cerr << "Invalid remote endpoint: " << arg.substr(18) << '\n';
                return false;
            }
        } else if (arg[0] != '-') {
            if (isPluginPath(arg)) {
                opts_d->at("plugins")->append("")->at("path")->set(Var(arg));
            } else if (endsWith(arg, ".json") && !opts_d->find("config_file")) {
                opts_d->at("config_file")->set(Var(arg));
            }
        }
        // Anything else: not ours. It is already in the argv subtree.
    }

    if (terminal && remote_terminal) {
        std::cerr << "Local terminal (-t/--terminal) and remote terminal (-r/--remote) are mutually exclusive.\n";
        return false;
    }
    if (terminal) {
        opts_d->at("modules/ve/client/terminal/stdio/enabled")->set(Var(true));
    }
    if (remote_terminal) {
        // A CLI remote terminal is a thin client.  Remember that distinction
        // explicitly so init() does not construct the application's drivers,
        // inference engines, and servers before attempting the TCP connection.
        opts_d->at("remote_client")->set(Var(true));
        Data* tcp = opts_d->at("modules/ve/client/terminal/tcp");
        tcp->at("enabled")->set(Var(true));
        tcp->at("config/host")->set(Var(remote_host));
        tcp->at("config/port")->set(Var(remote_port));
    }
    return true;
}

// Startup settings are applied after the file/caller overlay, before modules.
bool applyRuntimeSettings(Data* entry_d)
{
    std::string app = entry_d->get("app").toString();
    if (!app.empty()) G().app_name = app;
    else if (!G().app_name.empty()) entry_d->set("app", G().app_name);
    return log::configure(entry_d);
}

} // anon

// --- setup -----------------------------------------------------------------

bool setup(Data* options_d)
{
    auto& g = G();

    // 1. Settings setup() itself needs before it can read anything: where the
    //    config file is, and whether to narrate. Default to "ve.json" so a bare
    //    setup(nullptr) still picks up a local file.
    std::string config_file;
    bool config_loaded = false;
    bool config_missing = false;
    bool verbose = false;
    bool verbose_overridden = false;
    if (options_d) {
        config_file = options_d->get("config_file").toString();
        verbose_overridden = options_d->find("verbose") != nullptr;
        verbose = options_d->get("verbose").toBool(false);
        g.app_name = options_d->get("app").toString(g.app_name);
    }
    g.verbose = verbose;

    Data* entry_d = d("ve/entry");

    // 2. Load the single startup config file. A missing file is not an error —
    //    every setting has a built-in default.
    namespace fs = std::filesystem;
    std::error_code ec;
    if (config_file.empty() && fs::exists("ve.json", ec)) {
        config_file = "ve.json";
    }
    if (!config_file.empty()) {
        std::string content = readFile(config_file);
        if (content.empty()) {
            config_missing = true;
        } else if (!schema::toData<schema::JsonS>(entry_d, content)) {
            veLogE << "[ve/entry] Config parse failed: " << config_file;
            return false;
        } else {
            config_loaded = true;
            if (!verbose_overridden) {
                verbose = entry_d->get("verbose").toBool(false);
                g.verbose = verbose;
            }
        }
    }

    // 3. Refuse a config that asks for a newer VE rather than silently
    //    ignoring the parts this build does not understand.
    int required = entry_d->get("version").toInt(0);
    if (required > VE_ENTRY_VERSION) {
        veLogE << "[ve/entry] Config requires VE version " << required
               << ", this build supports " << VE_ENTRY_VERSION;
        return false;
    }

    // 4. CLI plugins append after file plugins. Every plugin list element is
    // anonymous (#0, #1, ...), so a regular tree copy would otherwise merge
    // the CLI's first element onto the file's first element and silently
    // replace it. Keep the documented load order instead: file entries first,
    // then positional .so/.dll/.dylib arguments.
    if (options_d) {
        if (Data* cli_plugins = options_d->find("plugins")) {
            Data* file_plugins = entry_d->at("plugins");
            for (Data* spec : *cli_plugins) {
                file_plugins->append("")->copy(spec, Data::COPY_STRICT);
            }
            // The list has already been merged above; exclude it from the
            // ordinary CLI overlay below.
            options_d->erase("plugins");
        }
    }

    // 5. Overlay caller options — CLI wins over the file.
    entry_d->copy(options_d);

    // 6. Apply log settings before module resources are created.
    if (!applyRuntimeSettings(entry_d)) return false;

    g.verbose = entry_d->get("verbose").toBool(false);
    if (g.verbose) {
        if (config_missing) veLogW << "[ve/entry] Config file empty or missing: " << config_file;
        if (config_loaded) veLogI << "[ve/entry] Config loaded: " << config_file;
        veLogI << "[ve/entry] setup complete";
    }
    return true;
}

bool setup(int argc, char** argv)
{
    Data opts("options");
    if (!parseArgs(argc, argv, &opts)) {
        return false;
    }
    return setup(&opts);
}

bool setup(const std::string& config_file)
{
    Data opts("options");
    opts.at("config_file")->set(Var(config_file));
    return setup(&opts);
}

// --- init ------------------------------------------------------------------

namespace {

void loadPlugins(const Data* plugins, bool verbose)
{
    if (!plugins) return;
    auto load = [verbose](const Data* spec) {
        if (!spec->get("enabled").toBool(true)) return;
        const auto path = spec->get("path").toString();
        const auto name = spec->get("name").toString();
        const auto& target = path.empty() ? name : path;
        if (target.empty() || !plugin::load(target, verbose)) return;

        const auto key = name.empty() ? canonicalPluginName(path) : name;
        const int min_api = spec->get("min_api").toInt(0);
        if (min_api > VE_MIN_API && !version::check(key, min_api)) {
            veLogE << "[ve/entry] Plugin " << key
                   << " version check failed (min_api=" << min_api << ")";
        }
    };
    if (plugins->find("path") || plugins->find("name")) {
        load(plugins);
    } else {
        for (const Data* spec : plugins->children()) load(spec);
    }
}

struct ModuleCandidate {
    std::string key;
    int priority;
    const Data* config;
};
using ModuleTree = Hash<Vector<ModuleCandidate>>;

ModuleTree selectModules(const Factory& module_factory, const Data* entry_d)
{
    const Data* modules_config = entry_d->find("modules");
    const bool remote_client = entry_d->get("remote_client").toBool(false);

    Vector<std::string> blacklist;
    if (Data* black = entry_d->find("blacklist")) {
        for (Data* item : black->children()) blacklist.push_back(item->getString());
    }

    // Factory traversal visits parents first. Skip namespace-only ancestors
    // while keeping the tree's sibling order for equal priorities.
    ModuleTree children;
    children.try_emplace("");
    for (const auto& key : module_factory.keys()) {
        auto inBranch = [&](std::string_view prefix) {
            return !prefix.empty() && key.compare(0, prefix.size(), prefix) == 0
                && (key.size() == prefix.size() || key[prefix.size()] == VE_FACTORY_KEY_SEP);
        };
        if (remote_client && !inBranch("ve.core") && !inBranch("ve.client")) continue;
        if (std::any_of(blacklist.begin(), blacklist.end(), inBranch)) continue;

        // Service modules are opt-in and need a matching config subtree.
        const Data* config = modules_config ? modules_config->find(key, VE_FACTORY_KEY_SEP) : nullptr;
        if (!config && key.rfind("ve.service.", 0) == 0) continue;

        const Data* entry = module_factory.entry(key);
        if (!entry) continue;
        std::string parent = parentKey(key);
        while (!children.has(parent)) parent = parentKey(parent);
        children[parent].push_back({key, entry->get("priority").toInt(100), config});
        children.try_emplace(key);
    }
    return children;
}

Vector<ModuleSlot> planModules(ModuleTree children, bool verbose)
{
    // Materialize the selected hierarchy and record each parent edge once.
    const int module_count = children.sizeAsInt() - 1; // Exclude the unnamed root.
    Vector<ModuleSlot> modules;
    modules.reserve(module_count);
    Hash<int> key_to_index;
    Vector<Vector<int>> edges(module_count);
    Vector<int> indegree(module_count, 0);
    Data* root = data::root();
    std::function<void(const std::string&, int)> append_children = [&](const std::string& parent, int parent_index) {
        auto& siblings = children.at(parent);
        std::stable_sort(siblings.begin(), siblings.end(),
            [](const ModuleCandidate& a, const ModuleCandidate& b) { return a.priority < b.priority; });
        for (const auto& candidate : siblings) {
            const auto& key = candidate.key;
            const int i = modules.sizeAsInt();
            key_to_index[key] = i;
            modules.push_back({key});
            if (parent_index >= 0) {
                edges[parent_index].push_back(i);
                ++indegree[i];
            }
            Data* node = root->at(key, VE_FACTORY_KEY_SEP);
            if (candidate.config) node->copy(candidate.config);
            append_children(key, i);
        }
    };
    append_children("", -1);

    // Explicit dependencies can refer to modules later in the hierarchy.
    for (int i = 0; i < module_count; ++i) {
        Data* module_d = root->find(modules[i].key, VE_FACTORY_KEY_SEP);
        Data* dependencies = module_d ? module_d->find("depends") : nullptr;
        if (!dependencies) continue;

        for (Data* dependency : *dependencies) {
            std::string dependency_key = dependency->getString();
            auto dependency_it = key_to_index.find(dependency_key);
            if (dependency_it == key_to_index.end()) {
                if (verbose) {
                    veLogW << "[ve/entry] Dependency not found: "
                           << modules[i].key << " -> " << dependency_key;
                }
                continue;
            }
            edges[dependency_it->second].push_back(i);
            ++indegree[i];
        }
    }

    // Stable topological order: the ready queue uses the hierarchy/priority
    // index as its tiebreaker, so dependencies only move what they must.
    auto later_index = [](int a, int b) { return a > b; };
    std::priority_queue<int, std::vector<int>, decltype(later_index)> ready(later_index);
    for (int i = 0; i < module_count; ++i) {
        if (indegree[i] == 0) ready.push(i);
    }

    Vector<int> order;
    order.reserve(module_count);
    while (!ready.empty()) {
        int current = ready.top();
        ready.pop();
        order.push_back(current);
        for (int next : edges[current]) {
            if (--indegree[next] == 0) ready.push(next);
        }
    }

    if (order.sizeAsInt() != module_count) {
        veLogE << "[ve/entry] Circular dependency detected in module graph!";
        return modules;
    }
    Vector<ModuleSlot> sorted;
    sorted.reserve(module_count);
    for (int index : order) sorted.push_back(std::move(modules[index]));
    return sorted;
}

} // namespace

void init()
{
    auto& g = G();
    g.deinitializing = false;
    const bool verbose = g.verbose;
    Data* entry_d = d("ve/entry");
    loadPlugins(entry_d->find("plugins"), verbose);
    const auto& module_factory = module::factory();
    g.modules = planModules(selectModules(module_factory, entry_d), verbose);

    // Create modules, then drive their lifecycle directly.
    for (auto& slot : g.modules) {
        if (verbose) veLogI << "[ve/entry] Creating module: " << slot.key;
        try {
            if (Data* entry = module_factory.entry(slot.key)) {
                slot.instance = Factory::exec<Module*>(entry->get());
                if (slot.instance) entry->set("instance", Var::ptr(slot.instance));
            }
        } catch (const std::exception& e) {
            veLogE << "[ve/entry] Module create failed (" << slot.key << "): " << e.what();
        }
        if (slot.instance && verbose) veLogI << "[ve/entry] Module created: " << slot.key;
    }

    for (auto& slot : g.modules) {
        if (!slot.instance) continue;
        if (verbose) veLogI << "[ve/entry] INIT: " << slot.key;
        slot.instance->exeState<Module::INIT>();
    }
    if (verbose) veLogI << "[ve/entry] " << g.modules.size() << " modules initialized";

    // prepare(): forward order (parents first, children last)
    for (auto& slot : g.modules) {
        if (!slot.instance) continue;
        if (verbose) veLogI << "[ve/entry] PREPARE: " << slot.key;
        slot.instance->exeState<Module::PREPARE>();
    }

    // ready(): reverse order (children first, parents last)
    for (int i = static_cast<int>(g.modules.size()) - 1; i >= 0; --i) {
        auto& slot = g.modules[i];
        if (!slot.instance) continue;
        if (verbose) veLogI << "[ve/entry] READY: " << slot.key;
        slot.instance->exeState<Module::READY>();
    }

    // Configuration has been applied; remove the staging area.
    data::root()->erase("ve/entry");
    if (verbose) veLogI << "[ve/entry] " << g.modules.size() << " modules ready";
}

// --- run -------------------------------------------------------------------

int run()
{
    Loop* main_loop = loop::main();
    if (!main_loop) return 0;

    Loop* previous_loop = loop::current();
    loop::setCurrent(main_loop);
    struct RunScope {
        Loop* previous;
        ~RunScope()
        {
            platform::stopProcessSignalWatcher();
            loop::setCurrent(previous);
        }
    } scope{previous_loop};

    platform::startProcessSignalWatcher([main_loop] {
        main_loop->post([main_loop] { main_loop->quit(0); });
    });
    return main_loop->exec();
}

void requestQuit(int exit_code)
{
    if (Loop* main_loop = loop::main()) {
        main_loop->post([main_loop, exit_code] {
            main_loop->quit(exit_code);
        });
    }
}

// --- deinit ----------------------------------------------------------------

void deinit()
{
    auto& g = G();
    if (g.deinitializing) return;
    g.deinitializing = true;
    Loop* previous_loop = loop::current();
    Loop* main_loop = loop::main();
    loop::setCurrent(main_loop);
    bool verbose = g.verbose;

    for (int i = (int)g.modules.size() - 1; i >= 0; --i) {
        auto& slot = g.modules[i];
        if (!slot.instance) continue;
        if (verbose) {
            veLogI << "[ve/entry] DEINIT: " << slot.key;
        }
        slot.instance->exeState<Module::DEINIT>();
    }

    // destructor: reverse order (children first, parents last)
    const auto& module_factory = module::factory();
    for (int i = (int)g.modules.size() - 1; i >= 0; --i) {
        if (Data* factory_d = module_factory.entry(g.modules[i].key)) {
            factory_d->erase("instance");
        }
        delete g.modules[i].instance;
        g.modules[i].instance = nullptr;
    }
    g.modules.clear();

    loop::stopDefaultPool();
    loop::main()->stop();
    if (previous_loop != main_loop) loop::setCurrent(previous_loop);

    if (verbose) {
        veLogI << "[ve/entry] deinit complete";
    }
    log::stopWorkers();
}

// --- convenience -----------------------------------------------------------

int exec(int argc, char** argv)
{
    if (!setup(argc, argv)) return 2;
    init();
    int code = run();
    deinit();
    return code;
}

// --- queries ---------------------------------------------------------------

std::pair<int, char**> args() { return { G().argc, G().argv }; }
const std::string& appName() { return G().app_name; }
bool   verbose() { return G().verbose; }

} // namespace entry

// ============================================================================
// ve::plugin - cross-platform dynamic library loading
// ============================================================================

namespace plugin {

static Vector<Info>& pluginList()
{
    static Vector<Info> list;
    return list;
}

bool load(const std::string& path, bool verbose)
{
    if (path.empty()) return false;
    const std::string name = canonicalPluginName(path);

    auto& list = pluginList();
    for (const auto& info : list) {
        if (info.name == name) {
            veLogE << "[ve/plugin] Already loaded: " << name;
            return false;
        }
    }

    Strings candidates;
    const bool has_sep = path.find_first_of("/\\") != std::string::npos;
    if (has_sep || isPluginPath(path) || std::string_view(platform::librarySuffix()).empty()) {
        candidates.push_back(path);
    } else {
        const std::string suffix = platform::librarySuffix();
        candidates.push_back("lib" + path + suffix);
        candidates.push_back(path + suffix);
    }

    void* handle = nullptr;
    std::string loaded_path;
    std::string errors;
    for (const auto& candidate : candidates) {
        std::string err;
        handle = platform::openLibrary(candidate, err);
        if (handle) {
            loaded_path = candidate;
            break;
        }
        errors += (errors.empty() ? "" : "; ") + err + ": " + candidate;
    }
    if (!handle) {
        veLogE << "[ve/plugin] " << errors;
        return false;
    }

    Info info;
    info.path   = loaded_path;
    info.name   = name;
    info.handle = handle;
    info.api_version = version::number(name);

    list.push_back(std::move(info));
    if (verbose) veLogI << "[ve/plugin] Loaded: " << name << " (" << loaded_path << ")";
    return true;
}

bool unload(const std::string& name, bool verbose)
{
    auto& list = pluginList();
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->name == name) {
            platform::closeLibrary(it->handle);
            if (verbose) veLogI << "[ve/plugin] Unloaded: " << name;
            list.erase(it);
            return true;
        }
    }
    return false;
}

const Vector<Info>& loaded()
{
    return pluginList();
}

} // namespace plugin

} // namespace ve
