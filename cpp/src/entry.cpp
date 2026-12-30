// ----------------------------------------------------------------------------
// entry.cpp - ve::entry and ve::plugin implementations
// ----------------------------------------------------------------------------
#include "ve/entry.h"
#include "ve/core/loop.h"
#include "ve/core/schema.h"
#include "ve/core/res.h"
#include "ve/core/log.h"
#include "platform/os.h"
#include "platform/process_signal.h"

#include <filesystem>
#include <fstream>
#include <queue>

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
    bool               help = false;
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

// --- Startup options -------------------------------------------------------

bool setup(int argc, char** argv)
{
    Data settings;
    auto& g = G();
    g.help = false;
    g.argc = argc;
    g.argv = argv;
    if (argc > 0 && argv[0]) g.app_name = std::filesystem::path(argv[0]).stem().string();

    auto* args = settings.at("argv");
    for (int i = 0; i < argc; ++i) {
        if (argv[i]) args->append()->set(argv[i]);
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--") break;
        if (arg.size() < 2 || arg.front() != '-') {
            std::cerr << "Unexpected argument: " << arg << '\n';
            return false;
        }

        const bool long_form = arg[1] == '-';
        auto tail = arg.substr(long_form ? 2 : 1);
        while (!tail.empty()) {
            const auto split = long_form ? tail.find('=') : 1;
            const auto name = tail.substr(0, split);
            tail.remove_prefix(name.size());
            const bool attached = !tail.empty() && tail.front() == '=';
            const bool verbose = name == "v" || name == "verbose";
            const bool help = name == "h" || name == "help";
            if (name.empty() || (attached && (verbose || help))) {
                std::cerr << "Invalid option: " << arg << '\n';
                return false;
            }
            if (verbose || help) {
                settings.set(verbose ? "verbose" : "help", true);
                continue;
            }

            const bool config = name == "c" || name == "config";
            const bool plugin = name == "p" || name == "plugin";
            std::string_view value;
            if (attached || ((config || plugin) && !tail.empty())) {
                value = attached ? tail.substr(1) : tail;
                tail = {};
            } else if (tail.empty() && i + 1 < argc && argv[i + 1][0] != '-') {
                value = argv[++i];
            }

            if ((config || plugin) && value.empty()) {
                std::cerr << "Missing value for " << arg << '\n';
                return false;
            }
            if (config) settings.set("config_file", std::string(value));
            else if (plugin) settings.at("plugins")->append()->set("path", std::string(value));
            else {
                // A plugin can load after setup(). Preserve each occurrence
                // and let its module interpret the name and value.
                auto* option = settings.at("options")->append(std::string(name));
                if (value.data()) option->set(std::string(value));
                else option->set(true);
            }
        }
    }
    if (settings.get("help").toBool()) {
        g.help = true;
        std::cout << "Usage: " << g.app_name << " [options] [-- application-arguments]\n"
                  << "  -c, --config FILE       Load startup configuration (default ve.json)\n"
                  << "  -p, --plugin PATH       Load a plugin (repeatable)\n"
                  << "  -v, --verbose           Log startup and shutdown\n"
                  << "  -h, --help              Show this help\n";
        for (const auto& key : module::factory().keys())
            std::cout << res::read(Data::normalize(key, VE_FACTORY_KEY_SEP) + "/options.txt");
        return false;
    }
    return setup(&settings);
}

namespace {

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
    // then explicit --plugin arguments.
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

bool setup(const std::string& config_file)
{
    Data opts("options");
    opts.at("config_file")->set(Var(config_file));
    return setup(&opts);
}

// --- init ------------------------------------------------------------------

namespace {

bool selectsModule(const Data& settings, std::string_view key)
{
    auto inBranch = [](std::string_view name, std::string_view prefix) {
        return !prefix.empty() && name.substr(0, prefix.size()) == prefix
            && (name.size() == prefix.size() || name[prefix.size()] == VE_FACTORY_KEY_SEP);
    };
    if (const auto* excluded = settings.find("blacklist")) {
        for (auto* item : *excluded) {
            if (inBranch(key, item->getString())) return false;
        }
    }
    const auto* included = settings.find("whitelist");
    if (!included || included->empty()) return true;
    for (auto* item : *included) {
        const auto branch = item->getString();
        // Selecting a branch also selects its registered ancestors.
        if (inBranch(key, branch) || inBranch(branch, key)) return true;
    }
    return false;
}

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

ModuleTree selectModules(const Factory& module_factory, Data* entry_d)
{
    auto* modules_config = entry_d->at("modules");
    // Factory traversal visits parents first. Skip namespace-only ancestors
    // while keeping the tree's sibling order for equal priorities.
    ModuleTree children;
    children.try_emplace("");
    for (const auto& key : module_factory.keys()) {
        auto* config = modules_config->find(key, VE_FACTORY_KEY_SEP);
        if (!selectsModule(*entry_d, key)) {
            // A selected parent copies its subtree. Drop skipped descendants from
            // the staging tree before copying so they cannot appear as live modules.
            if (config) config->parent()->remove(config);
            continue;
        }
        const Data* entry = module_factory.entry(key);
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
            // A configured ancestor already copied this branch.
            if (candidate.config && parent_index < 0) node->copy(candidate.config);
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

int exec(int argc, char** argv)
{
    if (!setup(argc, argv)) return G().help ? 0 : 2;
    init();
    const int code = run();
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
