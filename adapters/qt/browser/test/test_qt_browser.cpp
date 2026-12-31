// ----------------------------------------------------------------------------
// test_qt_browser.cpp — ve.qt.browser plugin lifecycle, 3-branch Data tree,
//                       10 commands, embedded JSON Schema & clean unmount
// ----------------------------------------------------------------------------

#include "ve_test.h"

#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/module.h"
#include "ve/core/object.h"
#include "ve/entry.h"

using namespace ve;

namespace {

constexpr const char* ALL_COMMANDS[] = {
    "qt.browser.open",
    "qt.browser.load_html",
    "qt.browser.home",
    "qt.browser.reload",
    "qt.browser.stop",
    "qt.browser.back",
    "qt.browser.forward",
    "qt.browser.eval",
    "qt.browser.toolbar",
    "qt.browser.window",
};

bool ensureBrowserPluginLoaded()
{
    static const bool loaded = plugin::load(VE_QT_BROWSER_PLUGIN_FILE);
    return loaded;
}

} // namespace

VE_TEST(qt_browser_tree_commands_schema_and_lifecycle) {
    VE_ASSERT(ensureBrowserPluginLoaded());

    Data* entry = module::factory().entry("ve.qt.browser");
    VE_ASSERT(entry != nullptr);
    VE_ASSERT(entry->get().isCallable());
    VE_ASSERT_EQ(entry->get("priority").toInt(), 30);

    data::root()->erase("ve/qt");
    data::root()->set("ve/service/hosting/server/http/runtime/port", 18080);
    data::root()->set("ve/service/node/server/ws/runtime/port", 18100);

    {
        std::unique_ptr<Module> mod(Factory::exec<Module*>(entry->get()));
        VE_ASSERT(mod != nullptr);

        mod->exeState<Module::INIT>();

        Data* b = data::root()->find("ve/qt/browser");
        VE_ASSERT(b != nullptr);

        // Zero shadow state: old duplicated top-level nodes must not exist.
        VE_ASSERT(b->find("title") == nullptr);
        VE_ASSERT(b->find("toolbar") == nullptr);
        VE_ASSERT(b->find("url") == nullptr);
        VE_ASSERT(b->find("refresh") == nullptr);
        VE_ASSERT(b->find("nav") == nullptr);

        // Strict 3-branch tree defaults.
        VE_ASSERT_EQ(b->get("config/url").toString(), std::string(""));
        VE_ASSERT_EQ(b->get("config/qml").toString(), std::string("qrc:/qml/Main.qml"));
        VE_ASSERT_EQ(b->get("config/user_agent").toString(), std::string(""));
        VE_ASSERT_EQ(b->get("config/toolbar/visible").toBool(true), false);
        VE_ASSERT_EQ(b->get("config/window/title").toString(), std::string("Vein Browser"));
        VE_ASSERT_EQ(b->get("config/window/width").toInt(), 1280);
        VE_ASSERT_EQ(b->get("config/window/height").toInt(), 800);
        VE_ASSERT_EQ(b->get("config/window/min_width").toInt(), 320);
        VE_ASSERT_EQ(b->get("config/window/min_height").toInt(), 240);
        VE_ASSERT_EQ(b->get("config/window/visibility").toString(), std::string("windowed"));
        VE_ASSERT_EQ(b->get("config/window/frameless").toBool(true), false);
        VE_ASSERT_EQ(b->get("config/window/always_on_top").toBool(true), false);

        VE_ASSERT_EQ(b->get("runtime/home_url").toString(), std::string(""));
        VE_ASSERT_EQ(b->get("runtime/current_url").toString(), std::string(""));
        VE_ASSERT_EQ(b->get("runtime/page_title").toString(), std::string(""));
        VE_ASSERT_EQ(b->get("runtime/loading").toBool(true), false);
        VE_ASSERT_EQ(b->get("runtime/load_progress").toInt(-1), 0);
        VE_ASSERT_EQ(b->get("runtime/can_go_back").toBool(true), false);
        VE_ASSERT_EQ(b->get("runtime/can_go_forward").toBool(true), false);
        VE_ASSERT_EQ(b->get("runtime/last_error").toString(), std::string(""));
        VE_ASSERT(b->find("runtime/eval_result") != nullptr);
        VE_ASSERT_EQ(b->get("runtime/window/x").toInt(-1), 0);
        VE_ASSERT_EQ(b->get("runtime/window/y").toInt(-1), 0);
        VE_ASSERT_EQ(b->get("runtime/window/width").toInt(-1), 0);
        VE_ASSERT_EQ(b->get("runtime/window/height").toInt(-1), 0);
        VE_ASSERT_EQ(b->get("runtime/window/visibility").toString(), std::string("windowed"));

        // All 10 commands registered + Asset shard mounted (no inline _instruction overrides).
        auto& cf = command::factory();
        VE_ASSERT(asset::mounted("ve/factory/cmd/qt/browser"));
        for (const char* name : ALL_COMMANDS) {
            VE_ASSERT(cf.has(name));
            VE_ASSERT(cf.entry(name)->find("_instruction") == nullptr);
            VE_ASSERT(command::hasInstruction(name));
        }

        // Verify namespace & command JSON Schema instructions + CLI binding.
        Data ns_instr;
        VE_ASSERT(command::instruction(cf, "qt.browser", &ns_instr));
        VE_ASSERT_EQ(ns_instr.get("description").toString(),
                     std::string("Qt WebView browser shell commands."));

        Data win_instr;
        VE_ASSERT(command::instruction(cf, "qt.browser.window", &win_instr));
        VE_ASSERT(!win_instr.get("description").toString().empty());
        VE_ASSERT_EQ(win_instr.get("input_schema/type").toString(), std::string("object"));
        VE_ASSERT_EQ(win_instr.get("input_schema/properties/visibility/enum/#0").toString(),
                     std::string("windowed"));
        VE_ASSERT_EQ(win_instr.get("input_schema/properties/visibility/enum/#4").toString(),
                     std::string("hidden"));
        VE_ASSERT_EQ(win_instr.get("output_schema/properties/always_on_top/type").toString(),
                     std::string("boolean"));

        Data eval_instr;
        VE_ASSERT(command::instruction(cf, "qt.browser.eval", &eval_instr));
        VE_ASSERT_EQ(eval_instr.get("input_schema/required/#0").toString(), std::string("script"));

        Data html_instr;
        VE_ASSERT(command::instruction(cf, "qt.browser.load_html", &html_instr));
        VE_ASSERT_EQ(html_instr.get("input_schema/required/#0").toString(), std::string("html"));

        // command::bind against embedded JSON Schema.
        {
            Data bound_in;
            std::string err;
            VE_ASSERT(command::bind(cf, "qt.browser.window",
                                    {"--title", "Bound", "--width", "1024", "--height", "768",
                                     "--visibility", "maximized", "--frameless"},
                                    &bound_in, &err));
            VE_ASSERT_EQ(bound_in.get("title").toString(), std::string("Bound"));
            VE_ASSERT_EQ(bound_in.get("width").toInt(), 1024);
            VE_ASSERT_EQ(bound_in.get("height").toInt(), 768);
            VE_ASSERT_EQ(bound_in.get("visibility").toString(), std::string("maximized"));
            VE_ASSERT_EQ(bound_in.get("frameless").toBool(false), true);
        }
        {
            Data bound_in;
            std::string err;
            VE_ASSERT(command::bind(cf, "qt.browser.eval", {"1 + 2"}, &bound_in, &err));
            VE_ASSERT_EQ(bound_in.get("script").toString(), std::string("1 + 2"));
        }
        {
            Data bound_in;
            std::string err;
            VE_ASSERT(command::bind(cf, "qt.browser.load_html",
                                    {"<h1>Hi</h1>", "https://local.test/"},
                                    &bound_in, &err));
            VE_ASSERT_EQ(bound_in.get("html").toString(), std::string("<h1>Hi</h1>"));
            VE_ASSERT_EQ(bound_in.get("base_url").toString(), std::string("https://local.test/"));

            Data missing_in;
            VE_ASSERT(!command::bind(cf, "qt.browser.load_html", {}, &missing_in, &err));
        }

        // qt.browser.home fails -3 before ready() populates runtime/home_url.
        auto early_home = command::create("qt.browser.home");
        early_home.run();
        VE_ASSERT_EQ(early_home.result().code(), -3);

        mod->exeState<Module::PREPARE>();
        mod->exeState<Module::READY>();

        const std::string expected_home = "http://127.0.0.1:18080/#ws=18100";
        VE_ASSERT_EQ(b->get("runtime/home_url").toString(), expected_home);
        VE_ASSERT_EQ(b->get("config/url").toString(), expected_home);

        // Auto-registered QML entry into ve/qt/qml/config/urls without linking veqtqml.
        Data* urls = data::root()->find("ve/qt/qml/config/urls");
        VE_ASSERT(urls != nullptr);
        VE_ASSERT_EQ(urls->count(), 1);
        VE_ASSERT_EQ(urls->child(0)->getString(), std::string("qrc:/qml/Main.qml"));

        // qt.browser.open + qt.browser.home
        auto open_cmd = command::create("qt.browser.open");
        open_cmd.inputData()->set("url", "https://example.org");
        open_cmd.run();
        VE_ASSERT(open_cmd.result().isSuccess());
        VE_ASSERT_EQ(b->get("config/url").toString(), std::string("https://example.org"));

        auto bad_open = command::create("qt.browser.open");
        bad_open.run();
        VE_ASSERT_EQ(bad_open.result().code(), -2);

        auto home_cmd = command::create("qt.browser.home");
        home_cmd.run();
        VE_ASSERT(home_cmd.result().isSuccess());
        VE_ASSERT_EQ(b->get("config/url").toString(), expected_home);

        // qt.browser.toolbar toggle & explicit set
        auto toggle_cmd = command::create("qt.browser.toolbar");
        toggle_cmd.run();
        VE_ASSERT(toggle_cmd.result().isSuccess());
        VE_ASSERT_EQ(toggle_cmd.outputData()->get("visible").toBool(false), true);
        VE_ASSERT_EQ(b->get("config/toolbar/visible").toBool(false), true);

        auto hide_cmd = command::create("qt.browser.toolbar");
        hide_cmd.inputData()->set("visible", false);
        hide_cmd.run();
        VE_ASSERT(hide_cmd.result().isSuccess());
        VE_ASSERT_EQ(hide_cmd.outputData()->get("visible").toBool(true), false);
        VE_ASSERT_EQ(b->get("config/toolbar/visible").toBool(true), false);

        // Action signals: reload, stop, back, forward, load_html, eval
        Object obs("browser_obs");
        int reloads = 0, stops = 0, backs = 0, forwards = 0, html_loads = 0, evals = 0;
        std::string last_html, last_base_url, last_script;
        b->at("action/reload")->connect<Data::DATA_CHANGED>(&obs, [&](const Var&, const Var&) { ++reloads; });
        b->at("action/stop")->connect<Data::DATA_CHANGED>(&obs, [&](const Var&, const Var&) { ++stops; });
        b->at("action/back")->connect<Data::DATA_CHANGED>(&obs, [&](const Var&, const Var&) { ++backs; });
        b->at("action/forward")->connect<Data::DATA_CHANGED>(&obs, [&](const Var&, const Var&) { ++forwards; });
        b->at("action/load_html")->connect<Data::DATA_CHANGED>(&obs, [&](const Var&, const Var&) {
            ++html_loads;
            last_html = b->get("action/load_html/html").toString();
            last_base_url = b->get("action/load_html/base_url").toString();
        });
        b->at("action/eval")->connect<Data::DATA_CHANGED>(&obs, [&](const Var& nv, const Var&) {
            ++evals;
            last_script = nv.toString();
        });

        VE_ASSERT(command::create("qt.browser.reload").run().result().isSuccess());
        VE_ASSERT(command::create("qt.browser.stop").run().result().isSuccess());
        VE_ASSERT(command::create("qt.browser.back").run().result().isSuccess());
        VE_ASSERT(command::create("qt.browser.forward").run().result().isSuccess());
        VE_ASSERT_EQ(reloads, 1);
        VE_ASSERT_EQ(stops, 1);
        VE_ASSERT_EQ(backs, 1);
        VE_ASSERT_EQ(forwards, 1);

        // qt.browser.load_html: named, html-only (clears old base_url), and empty error
        auto html_cmd = command::create("qt.browser.load_html");
        html_cmd.inputData()->set("html", "<p>hello</p>");
        html_cmd.inputData()->set("base_url", "https://app.local/");
        html_cmd.run();
        VE_ASSERT(html_cmd.result().isSuccess());
        VE_ASSERT_EQ(html_loads, 1);
        VE_ASSERT_EQ(last_html, std::string("<p>hello</p>"));
        VE_ASSERT_EQ(last_base_url, std::string("https://app.local/"));

        auto html_only_cmd = command::create("qt.browser.load_html");
        html_only_cmd.inputData()->set("html", "<p>plain</p>");
        html_only_cmd.run();
        VE_ASSERT(html_only_cmd.result().isSuccess());
        VE_ASSERT_EQ(html_loads, 2);
        VE_ASSERT_EQ(last_html, std::string("<p>plain</p>"));
        VE_ASSERT_EQ(last_base_url, std::string(""));

        auto bad_html = command::create("qt.browser.load_html");
        bad_html.run();
        VE_ASSERT_EQ(bad_html.result().code(), -2);

        // qt.browser.eval: repeated identical script still fires DATA_CHANGED, empty fails -2
        auto eval_cmd = command::create("qt.browser.eval");
        eval_cmd.inputData()->set("script", "document.title");
        eval_cmd.run();
        VE_ASSERT(eval_cmd.result().isSuccess());
        VE_ASSERT_EQ(evals, 1);
        VE_ASSERT_EQ(last_script, std::string("document.title"));

        auto eval_again = command::create("qt.browser.eval");
        eval_again.inputData()->set("script", "document.title");
        eval_again.run();
        VE_ASSERT(eval_again.result().isSuccess());
        VE_ASSERT_EQ(evals, 2);

        auto bad_eval = command::create("qt.browser.eval");
        bad_eval.run();
        VE_ASSERT_EQ(bad_eval.result().code(), -2);

        // qt.browser.window: query, update, and atomic validation errors
        auto win_query = command::create("qt.browser.window");
        win_query.run();
        VE_ASSERT(win_query.result().isSuccess());
        VE_ASSERT_EQ(win_query.outputData()->get("title").toString(), std::string("Vein Browser"));
        VE_ASSERT_EQ(win_query.outputData()->get("width").toInt(), 1280);
        VE_ASSERT_EQ(win_query.outputData()->get("height").toInt(), 800);
        VE_ASSERT_EQ(win_query.outputData()->get("visibility").toString(), std::string("windowed"));

        auto win_set = command::create("qt.browser.window");
        win_set.inputData()->set("title", "Vein App");
        win_set.inputData()->set("width", 1440);
        win_set.inputData()->set("height", 900);
        win_set.inputData()->set("min_width", 400);
        win_set.inputData()->set("min_height", 300);
        win_set.inputData()->set("visibility", "fullscreen");
        win_set.inputData()->set("frameless", true);
        win_set.inputData()->set("always_on_top", true);
        win_set.run();
        VE_ASSERT(win_set.result().isSuccess());
        VE_ASSERT_EQ(b->get("config/window/title").toString(), std::string("Vein App"));
        VE_ASSERT_EQ(b->get("config/window/width").toInt(), 1440);
        VE_ASSERT_EQ(b->get("config/window/height").toInt(), 900);
        VE_ASSERT_EQ(b->get("config/window/min_width").toInt(), 400);
        VE_ASSERT_EQ(b->get("config/window/min_height").toInt(), 300);
        VE_ASSERT_EQ(b->get("config/window/visibility").toString(), std::string("fullscreen"));
        VE_ASSERT_EQ(b->get("config/window/frameless").toBool(false), true);
        VE_ASSERT_EQ(b->get("config/window/always_on_top").toBool(false), true);
        VE_ASSERT_EQ(win_set.outputData()->get("title").toString(), std::string("Vein App"));
        VE_ASSERT_EQ(win_set.outputData()->get("width").toInt(), 1440);
        VE_ASSERT_EQ(win_set.outputData()->get("visibility").toString(), std::string("fullscreen"));
        VE_ASSERT_EQ(win_set.outputData()->get("frameless").toBool(false), true);
        VE_ASSERT_EQ(win_set.outputData()->get("always_on_top").toBool(false), true);

        // Invalid visibility must fail -2 without mutating other supplied fields.
        auto bad_vis = command::create("qt.browser.window");
        bad_vis.inputData()->set("title", "ShouldNotApply");
        bad_vis.inputData()->set("visibility", "bogus");
        bad_vis.run();
        VE_ASSERT_EQ(bad_vis.result().code(), -2);
        VE_ASSERT_EQ(b->get("config/window/title").toString(), std::string("Vein App"));
        VE_ASSERT_EQ(b->get("config/window/visibility").toString(), std::string("fullscreen"));

        // Non-positive dimensions must fail -2 without mutating state.
        for (const char* dim : { "width", "height", "min_width", "min_height" }) {
            auto bad_dim = command::create("qt.browser.window");
            bad_dim.inputData()->set("title", "ShouldNotApply");
            bad_dim.inputData()->set(dim, 0);
            bad_dim.run();
            VE_ASSERT_EQ(bad_dim.result().code(), -2);
            VE_ASSERT_EQ(b->get("config/window/title").toString(), std::string("Vein App"));
        }

        // deinit() unregisters all 10 commands AND unmounts Asset shard cleanly.
        mod->exeState<Module::DEINIT>();
        for (const char* name : ALL_COMMANDS) {
            VE_ASSERT(!cf.has(name));
        }
        VE_ASSERT(!asset::mounted("ve/factory/cmd/qt/browser"));
        VE_ASSERT(!command::hasInstruction("qt.browser.window"));
    }

    data::root()->erase("ve/qt");
    data::root()->erase("ve/service/hosting");
    data::root()->erase("ve/service/node");
}

VE_TEST(qt_browser_preserves_explicit_config_overrides) {
    VE_ASSERT(ensureBrowserPluginLoaded());

    Data* entry = module::factory().entry("ve.qt.browser");
    VE_ASSERT(entry != nullptr);

    data::root()->erase("ve/qt");
    data::root()->set("ve/qt/browser/config/url", "https://custom.example/");
    data::root()->set("ve/qt/browser/config/window/title", "Custom Title");
    data::root()->set("ve/qt/browser/config/window/width", 1024);
    data::root()->set("ve/qt/browser/config/toolbar/visible", true);

    {
        std::unique_ptr<Module> mod(Factory::exec<Module*>(entry->get()));
        VE_ASSERT(mod != nullptr);

        mod->exeState<Module::INIT>();
        mod->exeState<Module::PREPARE>();
        mod->exeState<Module::READY>();

        Data* b = data::root()->find("ve/qt/browser");
        VE_ASSERT(b != nullptr);
        VE_ASSERT_EQ(b->get("config/url").toString(), std::string("https://custom.example/"));
        VE_ASSERT_EQ(b->get("runtime/home_url").toString(), std::string("https://custom.example/"));
        VE_ASSERT_EQ(b->get("config/window/title").toString(), std::string("Custom Title"));
        VE_ASSERT_EQ(b->get("config/window/width").toInt(), 1024);
        VE_ASSERT_EQ(b->get("config/toolbar/visible").toBool(false), true);

        mod->exeState<Module::DEINIT>();
        VE_ASSERT(!asset::mounted("ve/factory/cmd/qt/browser"));
    }

    data::root()->erase("ve/qt");
}
