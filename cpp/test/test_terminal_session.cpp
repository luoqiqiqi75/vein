// test_terminal_session.cpp — Terminal REPL command binding
// ----------------------------------------------------------------------------

#include "ve_test.h"
#include "../src/service/terminal/terminal_session.h"
#include "../src/service/terminal/terminal_line_editor.h"

#include <ve/core/command.h>
#include <ve/core/factory.h>
#include <ve/core/module.h>
#include <ve/core/schema.h>

#include <filesystem>
#include <memory>
#include <string>
#include <thread>

using namespace ve;

VE_SETUP(terminal_repl) {
    std::unique_ptr<Module> terminal(module::factory().exec<Module*>("ve.service.terminal"));
    VE_ASSERT(terminal);
    terminal->exeState<Module::INIT>();
}

namespace {

struct ComplexCommandCapture
{
    int calls = 0;
    int deviceId = 0;
    std::string deviceName;
    std::string devicePath;
    bool enabled = false;
    double threshold = 0.0;
    int thirdValue = 0;
    std::string secondStepText;
    std::string firstTag;
    std::string unicode;
};

} // namespace

VE_TEST(terminal_help_completion_and_execution_follow_the_same_command_tree)
{
    Data root;
    service::TerminalSession session(&root);
    auto& f = command::factory();
    command::reg("live_test", [] { return Result::fail("parent only"); });
    auto* node = f.data()->at("live_test/ping");
    node->set("_instruction/description", "Live test command");
    node->set(Var::callable([](Data*, Data*, Data* out) {
        out->set("reply", "pong");
        return Result::ok();
    }));
    VE_ASSERT(session.complete("live_test p") == Strings{"ping"});
    VE_ASSERT(session.execute("help --json").find("live_test.ping") != std::string::npos);
    VE_ASSERT(session.execute("live_test").find("parent only") != std::string::npos);
    VE_ASSERT(session.execute("live_test ping").find("pong") != std::string::npos);

    f.data()->erase("live_test");
    VE_ASSERT(session.complete("live_test p").empty());
    VE_ASSERT(session.execute("help --json").find("live_test.ping") == std::string::npos);
    VE_ASSERT(session.execute("live_test ping").find("unknown:") != std::string::npos);
}

VE_TEST(terminal_help_opens_one_command_level_at_a_time)
{
    Data root;
    service::TerminalSession::Options opts;
    opts.prompt_color = false;
    service::TerminalSession session(&root, opts);
    auto& f = command::factory();
    VE_ASSERT(f.mount("repo", schema::toAsset<schema::JsonS>(R"({
        "instruction":{"description":"Manage repositories."},
        "clone":{"instruction":{"description":"Copy a repository.",
            "input_schema":{"properties":{"url":{"type":"string","description":"Remote address"}},"required":["url"]}}}
    })")));
    command::reg("repo.clone", [] {});
    command::reg("repo.branch", [] {}, "List branches.");
    command::reg("repo.branch.create", [] {}, "Create a new branch.");
    command::reg("standalone_test", [] {}, "An independent command.");

    // Asset instruction tree aligns 1-to-1 with real repl factory commands (no synthetic category nodes).
    Strings repl_data_names = factory::at("service/repl").data()->childNames();
    Strings repl_asset_names;
    VE_ASSERT(asset::with("ve/factory/service/repl", [&](Asset* a) {
        repl_asset_names = a->childNames();
    }));
    VE_ASSERT(repl_asset_names == repl_data_names);

    const auto index = session.execute("help");
    VE_ASSERT(index.find("Built-in") == std::string::npos);
    VE_ASSERT(index.find("Change current node.") != std::string::npos);
    VE_ASSERT(index.find("get (g)") != std::string::npos);
    VE_ASSERT(index.find("set (s)") != std::string::npos);
    VE_ASSERT(index.find("quit (exit)") != std::string::npos);
    VE_ASSERT(index.find("async / ... &") != std::string::npos);
    VE_ASSERT(index.find("----") != std::string::npos);
    VE_ASSERT(index.find("standalone_test") != std::string::npos);
    VE_ASSERT(index.find("repo ...") != std::string::npos);
    VE_ASSERT(index.find("Manage repositories.") != std::string::npos);
    VE_ASSERT(index.find("Copy a repository.") == std::string::npos);
    VE_ASSERT(index.find("List branches.") == std::string::npos);
    VE_ASSERT(session.execute("help nav").find("unknown command") != std::string::npos);
    VE_ASSERT(session.execute("help general").find("unknown command") != std::string::npos);
    VE_ASSERT(session.complete("help rep") == Strings{"repo"});
    VE_ASSERT(session.complete("help g") == Strings{"get"});

    const auto repo = session.execute("help repo");
    VE_ASSERT(repo.find("Manage repositories.") != std::string::npos);
    VE_ASSERT(repo.find("repo clone") != std::string::npos);
    VE_ASSERT(repo.find("List branches.") != std::string::npos);
    VE_ASSERT(repo.find("Create a new branch.") == std::string::npos);
    VE_ASSERT(repo.find("Remote address") == std::string::npos);
    VE_ASSERT(!f.entry("repo")->find("_instruction"));
    f.entry("repo")->set("_instruction/description", "Local group. More detail.");
    VE_ASSERT(session.execute("help").find("Local group.") != std::string::npos);
    VE_ASSERT(session.execute("help").find("More detail.") == std::string::npos);
    VE_ASSERT(session.execute("help repo").find("More detail.") != std::string::npos);
    f.entry("repo")->erase("_instruction");
    VE_ASSERT(session.execute("help repo branch").find("Create a new branch.") != std::string::npos);
    VE_ASSERT_EQ(session.execute("help repo.branch"), session.execute("help repo branch"));
    const auto detail = session.execute("help repo clone");
    VE_ASSERT(detail.find("repo clone <url>") != std::string::npos);
    VE_ASSERT(detail.find("Remote address") != std::string::npos);
    VE_ASSERT(session.complete("help repo b") == Strings{"branch"});
    VE_ASSERT(session.complete("help repo.b") == Strings{"repo.branch"});
    VE_ASSERT(session.complete("help repo branch ") == Strings{"create"});
    VE_ASSERT(session.complete("repo br") == Strings{"branch"});

    // End-to-end Tab completion through TerminalLineEditor in interactive CONTROLLED mode.
    auto tab_line = [&](const std::string& input) {
        service::TerminalLineEditor ed(&session, service::TerminalLineEditor::Mode::CONTROLLED);
        for (char ch : input) ed.onKey({service::TerminalKey::CHARACTER, ch});
        ed.onKey({service::TerminalKey::TAB});
        return ed.line();
    };
    VE_ASSERT_EQ(tab_line("he"), std::string("help "));
    VE_ASSERT_EQ(tab_line("help g"), std::string("help get"));
    VE_ASSERT_EQ(tab_line("help rep"), std::string("help repo"));
    VE_ASSERT_EQ(tab_line("help repo b"), std::string("help repo branch"));
    VE_ASSERT_EQ(tab_line("help repo.b"), std::string("help repo.branch"));
    VE_ASSERT_EQ(tab_line("help repo branch "), std::string("help repo branch create"));
    VE_ASSERT_EQ(tab_line("repo br"), std::string("repo branch"));
    VE_ASSERT_EQ(tab_line("asset m"), std::string("asset mount"));
    VE_ASSERT_EQ(tab_line("help asset m"), std::string("help asset mount"));
    VE_ASSERT_EQ(tab_line("help "), std::string("help "));
    VE_ASSERT_EQ(tab_line("asset "), std::string("asset "));

    // COOKED mode (nc / pipes / AI port) treats literal '\t' as normal whitespace and executes directly.
    {
        service::TerminalLineEditor cooked(&session, service::TerminalLineEditor::Mode::COOKED);
        for (char ch : std::string("help\tget")) cooked.appendCooked(ch);
        auto res = cooked.onKey({service::TerminalKey::ENTER});
        VE_ASSERT(res.output.find("Read a node's value.") != std::string::npos);
        VE_ASSERT(cooked.line().empty());
    }

    Data json;
    VE_ASSERT(schema::toData<schema::JsonS>(&json, session.execute("help repo --json")));
    VE_ASSERT_EQ(json.get("name").toString(), std::string("repo"));
    VE_ASSERT(json.find("commands") && json.find("commands")->count() == 2);
    VE_ASSERT_EQ(json.get("commands/#0/name").toString(), std::string("repo.clone"));
    VE_ASSERT(json.get("commands/#0/callable").toBool() && !json.get("commands/#0/group").toBool());
    VE_ASSERT_EQ(json.get("commands/#1/name").toString(), std::string("repo.branch"));
    VE_ASSERT(json.get("commands/#1/callable").toBool() && json.get("commands/#1/group").toBool());
    VE_ASSERT(session.execute("help --json").find("repo.branch.create") != std::string::npos);
    f.data()->erase("repo");
    VE_ASSERT(session.execute("help repo").find("unknown command") != std::string::npos);
    VE_ASSERT(session.execute("help").find("Manage repositories.") == std::string::npos);
    VE_ASSERT(f.unmount("repo"));
    f.data()->erase("standalone_test");
}

VE_TEST(terminal_groups_follow_callable_nodes_only)
{
    Data root;
    service::TerminalSession session(&root);
    auto& f = command::factory();
    Loop loop;
    auto* job = command::reg(f, "group_test.job", [] {}, "Run a job.", &loop);
    command::reg(f, "group_test.job.stop", [] {});
    f.data("group_test/unused/_instruction/description")->set("No handler");

    VE_ASSERT(session.complete("group_test ") == Strings{"job"});
    VE_ASSERT(session.complete("group_test job ") == Strings{"stop"});
    VE_ASSERT(session.execute("help group_test").find("job ...") != std::string::npos);
    job->erase("stop");
    VE_ASSERT(session.complete("group_test job ").empty());
    VE_ASSERT(session.execute("help group_test").find("job ...") == std::string::npos);
    VE_ASSERT(session.execute("help group_test job").find("Run a job.") != std::string::npos);

    job->set(Var{});
    VE_ASSERT(session.complete("group_test").empty());
    VE_ASSERT(session.execute("help group_test").find("unknown command") != std::string::npos);
    VE_ASSERT(!f.entry("group_test.unknown"));
    VE_ASSERT(session.execute("help group_test unknown").find("unknown command") != std::string::npos);
    VE_ASSERT(!f.entry("group_test.unknown"));
    f.data()->erase("group_test");
}

VE_TEST(terminal_resolves_shared_names_in_factory_order)
{
    Data root;
    service::TerminalSession session(&root);
    auto& repl = factory::at("service/repl");
    const std::string key = "factory_order_test";
    int selected = 0;
    command::reg(repl, key, [&] { selected = 1; }, "terminal handler");
    command::reg(key, [&] { selected = 2; }, "application handler");
    session.execute(key);
    VE_ASSERT_EQ(selected, 1);
    VE_ASSERT(session.execute("help " + key).find("terminal handler") != std::string::npos);
    VE_ASSERT(session.complete("factory_order_") == Strings{key});
    command::create(key).run();
    VE_ASSERT_EQ(selected, 2);

    repl.data()->erase(key);
    selected = 0;
    session.execute(key);
    VE_ASSERT_EQ(selected, 2);
    VE_ASSERT(session.execute("help " + key).find("application handler") != std::string::npos);
    command::factory().data()->erase(key);
}

VE_TEST(terminal_custom_command_accepts_full_complex_json_body)
{
    auto capture = std::make_shared<ComplexCommandCapture>();
    Data* commandNode = command::reg("_test.terminal.complex",
        [capture](Data*, Data* in, Data* out) -> Result {
            ++capture->calls;
            capture->deviceId = in->get("request/device/id").toInt();
            capture->deviceName = in->get("request/device/name").toString();
            capture->devicePath = in->get("request/device/path").toString();
            capture->enabled = in->get("request/options/enabled").toBool();
            capture->threshold = in->get("request/options/threshold").toDouble();

            Data* steps = in->find("steps");
            Data* firstValues = steps && steps->child(0)
                ? steps->child(0)->find("values") : nullptr;
            if (firstValues) capture->thirdValue = firstValues->get(2).toInt();
            if (steps && steps->child(1))
                capture->secondStepText = steps->child(1)->get("text").toString();

            Data* tags = in->find("tags");
            if (tags) capture->firstTag = tags->get(0).toString();
            capture->unicode = in->get("unicode").toString();
            out->set("received", true);
            return Result::ok();
        });

    VE_ASSERT(command::factory().mount("_test.terminal.complex.instruction",
        schema::toAsset<schema::JsonS>(R"({
      "description":"Exercise full JSON command input.",
      "input_schema":{
        "type":"object",
        "properties":{
          "request":{"type":"object","properties":{
            "device":{"type":"object"},
            "options":{"type":"object"}
          }},
          "steps":{"type":"array","items":{"type":"object"}},
          "tags":{"type":"array","items":{"type":"string"}},
          "unicode":{"type":"string"}
        },
        "required":["request","steps"]
      }
    })")));

    Data root("root");
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    const std::string line =
        R"(_test terminal complex { "request": { "device": { "id": 7, "name": "axis \"A\"", "path": "C:\\robot\\arm" }, "options": { "enabled": true, "threshold": 1.25 } }, "steps": [ { "op": "move", "values": [1, 2, 3] }, { "op": "label", "text": "line\nbreak" } ], "tags": ["alpha beta", "gamma"], "unicode": "\u4f60\u597d" })";

    const std::string output = session.execute(line);

    VE_ASSERT(output.find("ok") != std::string::npos);
    VE_ASSERT_EQ(capture->calls, 1);
    VE_ASSERT_EQ(capture->deviceId, 7);
    VE_ASSERT_EQ(capture->deviceName, std::string("axis \"A\""));
    VE_ASSERT_EQ(capture->devicePath, std::string("C:\\robot\\arm"));
    VE_ASSERT(capture->enabled);
    VE_ASSERT_NEAR(capture->threshold, 1.25, 1e-12);
    VE_ASSERT_EQ(capture->thirdValue, 3);
    VE_ASSERT_EQ(capture->secondStepText, std::string("line\nbreak"));
    VE_ASSERT_EQ(capture->firstTag, std::string("alpha beta"));
    VE_ASSERT_EQ(capture->unicode, std::string(u8"你好"));

    const std::string invalid = session.execute(
        R"(_test terminal complex {"request":{"device":},"steps":[]})");
    VE_ASSERT_EQ(invalid, std::string("error: invalid JSON\n"));
    VE_ASSERT_EQ(capture->calls, 1);
}

VE_TEST(terminal_foreground_command_honors_registered_loop)
{
    EventLoop command_loop("test.terminal.command");
    command_loop.start();

    const std::thread::id caller_thread = std::this_thread::get_id();
    auto command_thread = std::make_shared<std::thread::id>();
    Data* command_d = command::reg("_test.terminal.loop_affinity",
        [command_thread](Data*, Data*, Data*) -> Result {
            *command_thread = std::this_thread::get_id();
            return Result::ok();
        });
    command_d->set("_loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    Data root("root");
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    const std::string output = session.execute("_test terminal loop_affinity");
    VE_ASSERT(output.find("ok") != std::string::npos);
    VE_ASSERT(*command_thread != std::thread::id{});
    VE_ASSERT(*command_thread != caller_thread);

    command_d->remove("_loop");
    command_loop.stop();
}

VE_TEST(terminal_async_unbound_command_executes)
{
    int calls = 0;
    command::reg("_test.terminal.unbound_async", [&calls](Data*, Data*, Data*) {
        ++calls;
        return Result::ok();
    });
    Data root;
    service::TerminalSession session(&root);
    const auto output = session.execute("async _test.terminal.unbound_async");
    VE_ASSERT_EQ(output, std::string("accepted\n"));
    VE_ASSERT_EQ(calls, 1);
}

VE_TEST(terminal_async_syntax_and_json_preserve_input)
{
    EventLoop worker("test.terminal.async");
    worker.start();
    std::promise<void> started;
    std::promise<void> release;
    auto released = release.get_future().share();
    worker.post([&started, released] {
        started.set_value();
        released.wait();
    });
    started.get_future().wait();

    std::atomic<int> calls{0};
    std::atomic<bool> correct_input{true};
    auto command_d = command::reg("_test.terminal.background", [&](Data*, Data* in, Data* out) {
        if (in->get("text").toString() != "--async") correct_input = false;
        ++calls;
        out->set("finished", true);
        return Result::ok();
    });
    command_d->set("_loop", Var::ptr(static_cast<Loop*>(&worker)));
    Data root;
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);
    std::atomic<int> outputs{0};
    session.setAsyncOutput([&](const std::string& text) {
        if (text.find("finished") != std::string::npos) ++outputs;
    });
    const char* lines[] = {
        R"(async _test terminal background {"text":"--async"})",
        R"(_test.terminal.background {"text":"--async"} &)"
    };
    for (const char* line : lines) VE_ASSERT_EQ(session.execute(line), std::string("accepted\n"));
    VE_ASSERT_EQ(calls.load(), 0);
    release.set_value();
    session.waitAsync();
    VE_ASSERT_EQ(calls.load(), 2);
    VE_ASSERT_EQ(outputs.load(), 2);
    VE_ASSERT(correct_input.load());
    VE_ASSERT(session.execute("a _test.terminal.background").find("unknown:") != std::string::npos);
    command_d->remove("_loop");
    worker.stop();
}

VE_TEST(terminal_async_prefix_keeps_named_command_params)
{
    EventLoop worker("test.terminal.params");
    worker.start();
    std::atomic<int> calls{0};
    std::atomic<bool> correct{true};
    auto command_d = command::reg("_test.terminal.named", [&](Data*, Data* in, Data*) {
        if (in->get("name").toString() != "abc" || in->get("value").toInt() != 123)
            correct = false;
        ++calls;
        return Result::ok();
    });
    command_d->set("_loop", Var::ptr(static_cast<Loop*>(&worker)));
    VE_ASSERT(command::factory().mount("_test.terminal.named.instruction",
        schema::toAsset<schema::JsonS>(R"({"input_schema":{
        "type":"object","properties":{"name":{"type":"string"},"value":{"type":"integer"}}
    }})")));
    Data root;
    service::TerminalSession session(&root);
    VE_ASSERT_EQ(session.execute("async _test.terminal.named --name abc --value 123"), std::string("accepted\n"));
    VE_ASSERT_EQ(session.execute("_test.terminal.named --name abc --value 123 &"), std::string("accepted\n"));
    session.waitAsync();
    VE_ASSERT_EQ(calls.load(), 2);
    VE_ASSERT(correct.load());

    // Quoted/escaped/embedded '&' stays synchronous and preserves literal value.
    root.at("amp"); root.at("amp2"); root.at("amp3");
    VE_ASSERT(session.execute(R"(set /amp "a &")").find("a &") != std::string::npos);
    VE_ASSERT_EQ(root.get("amp").toString(), std::string("a &"));
    VE_ASSERT(session.execute(R"(set /amp2 foo&)").find("foo&") != std::string::npos);
    VE_ASSERT_EQ(root.get("amp2").toString(), std::string("foo&"));
    VE_ASSERT(session.execute(R"(set /amp3 \&)").find("&") != std::string::npos);
    VE_ASSERT_EQ(root.get("amp3").toString(), std::string("&"));
    command_d->remove("_loop");
    worker.stop();
}

VE_TEST(terminal_reorder_builtin_single_signal)
{
    Data root("root");
    Data* list = root.at("list");
    list->append("a")->set(1);
    list->append("a")->set(2);
    list->append("b")->set(3);
    list->append("c")->set(4);

    int added = 0, removed = 0, reordered = 0;
    list->connect<Data::DATA_ADDED>(list, [&](const std::string&, int) { ++added; });
    list->connect<Data::DATA_REMOVED>(list, [&](const std::string&, int) { ++removed; });
    list->onReordered(list, [&]() { ++reordered; });

    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    VE_ASSERT(session.execute("reorder -p list a#1 a#0 b c").find("reordered") != std::string::npos);
    VE_ASSERT_EQ(list->get("a#0").toInt(), 2);
    VE_ASSERT_EQ(list->get("a#1").toInt(), 1);
    VE_ASSERT_EQ(added, 0);
    VE_ASSERT_EQ(removed, 0);
    VE_ASSERT_EQ(reordered, 1);

    VE_ASSERT(session.execute("cd list").empty() || true);
    VE_ASSERT(session.execute("reorder -f 0 -t 3").find("reordered") != std::string::npos);
    VE_ASSERT(list->ls() == Strings({"a#0", "b", "c", "a#1"}));
    VE_ASSERT_EQ(list->get("a#1").toInt(), 2);
    VE_ASSERT_EQ(reordered, 2);
}

VE_TEST(terminal_navigation_boundaries_preserve_cursor)
{
    Data root;
    root.set("a", 1);
    root.set("b", 2);
    VE_ASSERT(asset::mount("nav", Asset::fromData(&root)));
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    for (const std::string prefix : {"", "asset:/nav"}) {
        if (!prefix.empty()) {
            session.execute("asset");
            VE_ASSERT_EQ(session.execute("first"), std::string("not inside a mounted asset\n"));
            VE_ASSERT_EQ(session.execute("cd nav"), std::string(""));
        }
        VE_ASSERT_EQ(session.execute("first"), std::string("-> a\n"));
        VE_ASSERT_EQ(session.execute("prev"), std::string("  (no prev sibling)\n"));
        VE_ASSERT_EQ(session.execute("last"), std::string("  (no children)\n"));
        VE_ASSERT_EQ(session.execute("sibling -1"), std::string("no sibling at offset -1\n"));
        VE_ASSERT_EQ(session.prompt(), prefix + "/a> ");
        VE_ASSERT_EQ(session.execute("sibling 1"), std::string("-> b\n"));
        VE_ASSERT_EQ(session.execute("next"), std::string("  (no next sibling)\n"));
        VE_ASSERT_EQ(session.execute("first"), std::string("  (no children)\n"));
        VE_ASSERT_EQ(session.prompt(), prefix + "/b> ");
    }
    asset::unmount("nav");
}

VE_TEST(terminal_asset_mode_switch_navigate_and_schema)
{
    Data root("root");
    root.at("live/x")->set(42);

    auto cfg_pack = schema::toAsset<schema::JsonS>(R"({"host":"localhost","port":8080})");
    auto doc_pack = schema::toAsset<schema::MdS>("# Title\nBody\n");
    VE_ASSERT(cfg_pack.valid() && doc_pack.valid());
    VE_ASSERT(asset::mount("cfg", std::move(cfg_pack)));
    VE_ASSERT(asset::mount("docs/en", std::move(doc_pack)));

    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    // Move Data cursor first so we can verify switching back restores it.
    VE_ASSERT_EQ(session.execute("cd live"), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("/live> "));

    // Switch to Asset mode.
    VE_ASSERT(session.execute("asset").find("asset:/") != std::string::npos);
    VE_ASSERT(session.isAssetMode());
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/> "));

    // List mounts & tab-complete at asset:/
    std::string mounts_out = session.execute("ls");
    VE_ASSERT(mounts_out.find("cfg") != std::string::npos);
    VE_ASSERT(mounts_out.find("docs/en") != std::string::npos);
    auto comp_root = session.complete("cd c");
    VE_ASSERT_EQ(comp_root.size(), size_t(1));
    VE_ASSERT_EQ(comp_root[0], std::string("cfg"));

    // Navigate inside mounted shard.
    VE_ASSERT_EQ(session.execute("cd cfg"), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/cfg> "));
    VE_ASSERT_EQ(session.execute("pwd"), std::string("asset:/cfg\n"));
    VE_ASSERT(session.execute("get port").find("8080") != std::string::npos);
    VE_ASSERT(session.execute("first").find("host") != std::string::npos);
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/cfg/host> "));
    VE_ASSERT(session.execute("next").find("port") != std::string::npos);
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/cfg/port> "));
    VE_ASSERT_EQ(session.execute("up"), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/cfg> "));

    // Tab completion inside mounted shard.
    auto comp_child = session.complete("get p");
    VE_ASSERT_EQ(comp_child.size(), size_t(1));
    VE_ASSERT_EQ(comp_child[0], std::string("port"));

    // Multi-segment mount root: cd .. returns to asset:/
    VE_ASSERT_EQ(session.execute("cd /docs/en"), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/docs/en> "));
    VE_ASSERT(session.execute("schema md").find("# Title") != std::string::npos);
    VE_ASSERT_EQ(session.execute("cd .."), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("asset:/> "));

    // Direct schema export & schema -i mount in Asset mode.
    VE_ASSERT(session.execute("schema json cfg").find("8080") != std::string::npos);
    VE_ASSERT(session.execute(R"(schema json inline_cfg -i '{"k":99}')").find("mounted asset:/inline_cfg") != std::string::npos);
    VE_ASSERT(session.execute("get inline_cfg/k").find("99") != std::string::npos);

    // Mutations are rejected in Asset mode.
    VE_ASSERT(session.execute("set cfg/port 1").find("read-only") != std::string::npos);
    VE_ASSERT(session.execute("mk cfg/new").find("read-only") != std::string::npos);
    VE_ASSERT(session.execute("rm cfg/port").find("read-only") != std::string::npos);

    // Bridge helpers: asset subcommands (`asset from`, `asset to`, `asset ls`, `asset unmount`).
    VE_ASSERT(session.complete("asset ") == Strings({"from", "ls", "mount", "to", "unmount"}));
    VE_ASSERT(session.execute("help asset").find("asset mount") != std::string::npos);
    VE_ASSERT(session.execute("asset ls").find("cfg") != std::string::npos);
    VE_ASSERT(session.execute("asset from /live frozen").find("mounted asset:/frozen") != std::string::npos);
    VE_ASSERT(session.execute("get frozen/x").find("42") != std::string::npos);
    VE_ASSERT(session.execute("asset to cfg /copied").find("/copied") != std::string::npos);
    VE_ASSERT_EQ(root.get("copied/port").toInt(), 8080);

    // Unmount and switch back to Data mode (restoring /live cursor).
    VE_ASSERT(session.execute("asset unmount inline_cfg").find("unmounted") != std::string::npos);
    VE_ASSERT(session.execute("data").find("/live") != std::string::npos);
    VE_ASSERT(!session.isAssetMode());
    VE_ASSERT_EQ(session.prompt(), std::string("/live> "));

    asset::unmount("cfg");
    asset::unmount("docs/en");
    asset::unmount("frozen");
}

VE_TEST(terminal_repl_commands_bind_flags_aliases_quit_and_sandbox)
{
    namespace fs = std::filesystem;
    Data root("root");
    root.set("box/a", 1);
    root.set("box/b", 2);
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    // Boolean flag before positional works without stealing path; bundled short flags work via instruction/short.
    VE_ASSERT(session.execute("ls -t /box").find("a") != std::string::npos);
    VE_ASSERT(session.execute("ls -tl /box").find("a") != std::string::npos);
    VE_ASSERT(session.execute("get -t /box/a").find("Int") != std::string::npos);
    VE_ASSERT(session.execute("help ls").find("-t, --tree") != std::string::npos);
    Data ls_help;
    VE_ASSERT(schema::toData<schema::JsonS>(&ls_help, session.execute("help ls --json")));
    VE_ASSERT_EQ(ls_help.get("short/t").toString(), std::string("tree"));
    VE_ASSERT(!ls_help.find("input_schema/properties/tree/short"));
    VE_ASSERT(session.execute("help --json asset").find("\"name\"") != std::string::npos);

    // Aliases g / s bind via $ref input_schema + instruction/short.
    VE_ASSERT(session.execute("g /box/a").find("1") != std::string::npos);
    VE_ASSERT(session.execute("g -t /box/a").find("Int") != std::string::npos);
    VE_ASSERT(session.execute("s /box/a 9").find("9") != std::string::npos);
    VE_ASSERT_EQ(root.get("box/a").toInt(), 9);
    VE_ASSERT(session.execute("rm -c /box").find("cleared 2") != std::string::npos);
    VE_ASSERT(root.find("box")->empty());

    // Negative index in reorder -f/-t and single-arg set.
    root.set("box/x", 10);
    root.set("box/y", 20);
    VE_ASSERT(session.execute("reorder -p /box -f 0 -t -1").find("reordered") != std::string::npos);
    VE_ASSERT(root.find("box")->ls() == Strings({"y", "x"}));
    VE_ASSERT_EQ(session.execute("cd /box/x"), std::string(""));
    VE_ASSERT(session.execute("set 77").find("77") != std::string::npos);
    VE_ASSERT_EQ(root.get("box/x").toInt(), 77);
    VE_ASSERT_EQ(session.execute("cd .."), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("/box> "));
    VE_ASSERT_EQ(session.execute("cd /"), std::string(""));
    VE_ASSERT_EQ(session.prompt(), std::string("/> "));
    VE_ASSERT(session.execute("ls /").find("box") != std::string::npos);

    // schema and asset mount obey ve/core/config/file_io/data_root sandbox.
    fs::path sandbox = fs::temp_directory_path() / ("ve_repl_sandbox_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(sandbox);
    Data* root_cfg = data::root()->at("ve/core/config/file_io/data_root");
    const Var prev = root_cfg->get();
    root_cfg->set(sandbox.generic_string());

    VE_ASSERT(session.execute("schema json /box -f nested/box.json").find("saved to") != std::string::npos);
    VE_ASSERT(fs::exists(sandbox / "nested" / "box.json"));
    VE_ASSERT(session.execute("schema json /box -f ../escape.json").find("outside data_root") != std::string::npos);
    VE_ASSERT(!fs::exists(sandbox.parent_path() / "escape.json"));
    VE_ASSERT(session.execute("schema json /box -i -f ../escape.json").find("outside data_root") != std::string::npos);
    VE_ASSERT(session.execute("asset mount ok nested/box.json json").find("mounted") != std::string::npos);
    VE_ASSERT(session.execute("asset mount bad ../escape.json json").find("outside data_root") != std::string::npos);
    VE_ASSERT(session.execute("asset mount badbin ../escape.bin bin").find("outside data_root") != std::string::npos);
    asset::unmount("ok");

    if (prev.isNull()) data::root()->erase("ve/core/config/file_io/data_root");
    else root_cfg->set(prev);
    std::error_code ec;
    fs::remove_all(sandbox, ec);

    // Quit uses session state instead of "\x04" magic byte; "\x04" output does not disconnect.
    command::reg("_test.ctrl_d_out", [](Data*, Data*, Data* out) {
        out->set("val", std::string(1, '\x04'));
        return Result::ok();
    });
    service::TerminalLineEditor editor(&session, service::TerminalLineEditor::Mode::COOKED);
    for (char ch : std::string("_test.ctrl_d_out")) editor.appendCooked(ch);
    auto non_quit = editor.onKey({service::TerminalKey::ENTER});
    VE_ASSERT(!non_quit.disconnect && !session.shouldQuit());
    command::factory().data()->erase("_test");

    VE_ASSERT(!session.shouldQuit());
    for (char ch : std::string("quit")) editor.appendCooked(ch);
    auto quit_res = editor.onKey({service::TerminalKey::ENTER});
    VE_ASSERT(quit_res.disconnect);
    VE_ASSERT(session.shouldQuit());
    VE_ASSERT_EQ(quit_res.output, std::string("bye\n"));
}
