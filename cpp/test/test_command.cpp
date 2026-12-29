// test_command.cpp - current command / pipeline refactor tests

#include "ve_test.h"

#include <ve/core/command.h>
#include <ve/core/loop.h>
#include <ve/core/pipeline.h>
#include <ve/core/data.h>
#include <ve/core/schema.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace ve;

VE_TEST(result_code_segments)
{
    Result ok = Result::ok();
    VE_ASSERT(ok.isSuccess());
    VE_ASSERT(!ok.isError());
    VE_ASSERT(!ok.isAccepted());
    VE_ASSERT_EQ(ok.code(), 0);

    Result fail = Result::fail(-7, "bad");
    VE_ASSERT(fail.isError());
    VE_ASSERT_EQ(fail.code(), -7);
    VE_ASSERT_EQ(fail.message(), std::string("bad"));

    Result accepted = Result::accept(9, "queued");
    VE_ASSERT(accepted.isAccepted());
    VE_ASSERT_EQ(accepted.code(), 9);
    VE_ASSERT_EQ(accepted.message(), std::string("queued"));

    // Combine with ok preserves the single non-zero code without shifting.
    Result ok_plus_err = Result::ok() + Result::fail(-2, "bad");
    VE_ASSERT_EQ(ok_plus_err.code(), -2);
    VE_ASSERT_EQ(ok_plus_err.message(), std::string("bad"));
    Result err_plus_ok = Result::fail(-3, "missing") + Result::ok();
    VE_ASSERT_EQ(err_plus_ok.code(), -3);
    VE_ASSERT_EQ(err_plus_ok.message(), std::string("missing"));

    // Two non-zero results pack via left-shift: -1 + -2 == -((1 << 16) + 2).
    Result combined = Result::fail(-1, "e1") + Result::fail(-2, "e2");
    VE_ASSERT(combined.isError());
    VE_ASSERT_EQ(combined.code(), -((1 << 16) + 2));
    VE_ASSERT_EQ(combined.message(), std::string("e1,e2"));

    // Mixed error + accepted remains negative (error).
    Result mixed = Result::accept(1, "a1") + Result::fail(-2, "e2");
    VE_ASSERT(mixed.isError());
    VE_ASSERT_EQ(mixed.code(), -((1 << 16) + 2));

    // Two accepted results pack positively.
    Result both_acc = Result::accept(1, "a1") + Result::accept(2, "a2");
    VE_ASSERT(both_acc.isAccepted());
    VE_ASSERT_EQ(both_acc.code(), (1 << 16) + 2);

    // Chained overflow saturates cleanly to INT_MIN without flipping sign.
    Result sat = combined;
    sat += Result::fail(-3, "e3");
    VE_ASSERT(sat.isError());
    VE_ASSERT_EQ(sat.code(), std::numeric_limits<int>::min());
    VE_ASSERT_EQ(sat.message(), std::string("e1,e2,e3"));
}

VE_TEST(factory_discovery_follows_live_data)
{
    Factory writer("_test/live");
    Factory reader("_test/live");
    Data* root = writer.data();
    auto* parent = writer.reg("net", [] { return 1; });
    auto* child = writer.reg("net.ping", [] { return 2; });
    child->set("_instruction/description", "ping");
    VE_ASSERT((reader.keys() == Strings{"net", "net.ping"}));
    VE_ASSERT((reader.keys('/') == Strings{"net", "net/ping"}));
    VE_ASSERT_EQ(reader.exec<int>("net.ping"), 2);

    // A namespace can stop being callable without removing its subcommands.
    parent->set(Var{});
    VE_ASSERT(!writer.has("net"));
    VE_ASSERT((writer.keys() == Strings{"net.ping"}));
    root->at("net/info")->set(Var::callable([] { return 3; }));
    VE_ASSERT((reader.keys() == Strings{"net.ping", "net.info"}));
    VE_ASSERT_EQ(reader.exec<int>(std::string("net.info")), 3);

    VE_ASSERT(root->erase("net/ping"));
    VE_ASSERT(!writer.has("net.ping"));
    VE_ASSERT_EQ(reader.exec<int>("net.ping"), 0);
    VE_ASSERT(!root->find("net/ping"));
    VE_ASSERT((writer.keys() == Strings{"net.info"}));
    writer.reg("net.ping", [] { return 4; });
    VE_ASSERT_EQ(reader.exec<int>(std::string_view("net.ping")), 4);
    root->clear();
    VE_ASSERT(writer.keys().empty());
}

VE_TEST(factory_keys_round_trip_with_custom_separators_and_repeated_names)
{
    Factory f("_test/keys");
    Data* first = f.reg("job:run", [] { return 1; }, nullptr, ':');
    VE_ASSERT(first == f.entry("job/run"));
    VE_ASSERT(first == f.entry("job.run"));
    VE_ASSERT_EQ(f.assetPath("job:run", ':'), first->path(data::root()));
    f.reg("job/run#1", [] { return 2; }, nullptr, '/');
    VE_ASSERT((f.keys('/') == Strings{"job/run#0", "job/run#1"}));
    for (const auto& key : f.keys('/')) VE_ASSERT(f.has(key, '/'));
    for (const auto& key : f.keys()) VE_ASSERT(f.has(key));
    VE_ASSERT_EQ(f.exec<int>(std::string("job.run#1")), 2);
    VE_ASSERT_EQ(f.exec<int>(std::string("job/run#1")), 2);
    f.data()->clear();
}

VE_TEST(factory_reg_proc_and_command_run)
{
    command::reg(command::factory(), "_test_cmd_add",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt() + 5);
            return Result::ok();
        },
        "add five");

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(7);

    Command cmd = command::create("_test_cmd_add", &ctx, in, out);
    VE_ASSERT(cmd.valid());
    VE_ASSERT_EQ(command::description("_test_cmd_add"), std::string("add five"));

    Result r = cmd.run().result();   // run() is chainable, result() reads back
    VE_ASSERT(r.isSuccess());
    VE_ASSERT_EQ(out->get().toInt(), 12);
}

VE_TEST(command_single_step_run_with_internal_context)
{
    // The /health idiom: a single-step sync command needs no pipeline and no
    // external ctx — Command(fn) defaults ctx to its internal node, in/out to
    // ctx/in and ctx/out, and run() chains straight into output().
    auto* fn = command::reg(command::factory(), "_test_single_inc",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt(0) + 1);
            return Result::ok();
        });

    Command cmd(fn);
    VE_ASSERT(cmd.valid());
    VE_ASSERT(cmd.contextData() != nullptr);
    VE_ASSERT_EQ(cmd.inputData(), cmd.contextData()->at("in"));
    VE_ASSERT_EQ(cmd.outputData(), cmd.contextData()->at("out"));

    cmd.inputData()->set(41);
    VE_ASSERT_EQ(cmd.run().outputData()->getInt(), 42);
    VE_ASSERT(cmd.result().isSuccess());
}

VE_TEST(convert_parse_selects_callable_overload)
{
    // The FnTraits overload must actually be selected: an unmatched
    // convert::parse falls back to the primary template and leaves the Proc empty.
    Proc p0;
    VE_ASSERT(convert::parse([] {}, p0));
    VE_ASSERT(p0 != nullptr);

    Proc p1;
    VE_ASSERT(convert::parse([]() -> int64_t { return 1; }, p1));   // any Var-able return
    VE_ASSERT(p1 != nullptr);

    Proc p2;
    VE_ASSERT(convert::parse([](const Var& v) -> Var { return v; }, p2));
    VE_ASSERT(p2 != nullptr);
}

VE_TEST(command_reg_wraps_plain_callables)
{
    auto& f = command::factory();

    // void(): pure side effect, always ok
    int hits = 0;
    Command cVoid(command::reg(f, "_test_wrap_void", [&] { ++hits; }));
    VE_ASSERT(cVoid.run().result().isSuccess());
    VE_ASSERT_EQ(hits, 1);

    // R(): produced value lands on the out node (the /health timestamp shape)
    Command cVal(command::reg(f, "_test_wrap_val", [] { return int64_t(7); }));
    VE_ASSERT_EQ(cVal.run().outputData()->getInt(), 7);

    // plain typed args: in is the argument list, arg I = in/I
    Command cSum(command::reg(f, "_test_wrap_sum", [](int a, int b) { return a + b; }));
    cSum.inputData()->append()->set(40);
    cSum.inputData()->append()->set(2);
    VE_ASSERT_EQ(cSum.run().outputData()->getInt(), 42);

    // void(const Var&): consumes args[0]
    Var seen;
    Command cSink(command::reg(f, "_test_wrap_sink", [&](const Var& v) { seen = v; }));
    cSink.inputData()->append()->set(5);
    VE_ASSERT(cSink.run().result().isSuccess());
    VE_ASSERT_EQ(seen.toInt(), 5);

    // Var in, Var out: the echo shape — return value replaces out
    Command cEcho(command::reg(f, "_test_wrap_echo", [](const Var& v) { return v; }));
    cEcho.inputData()->append()->set(7);
    VE_ASSERT(cEcho.run().result().isSuccess());
    VE_ASSERT_EQ(cEcho.outputData()->getInt(), 7);
}

VE_TEST(command_reg_result_returns_pass_through)
{
    auto& f = command::factory();

    // Result return passes through verbatim — nothing is written to out
    Command cCheck(command::reg(f, "_test_wrap_check",
        [](int v) -> Result {
            return v == 1 ? Result::ok() : Result::fail(-42, "refused");
        }));
    Data* arg = cCheck.inputData()->append();
    arg->set(1);
    VE_ASSERT(cCheck.run().result().isSuccess());
    arg->set(2);
    VE_ASSERT_EQ(cCheck.run().result().code(), -42);
    VE_ASSERT_EQ(cCheck.result().message(), std::string("refused"));

    // Result(Data* in, Data* out): Proc without ctx, the ros-module shape
    Command cNode(command::reg(f, "_test_wrap_node",
        [](Data* in, Data* out) -> Result {
            out->set(in->get(0).toInt() + 1);
            return Result::ok();
        }));
    cNode.inputData()->append()->set(41);
    VE_ASSERT_EQ(cNode.run().outputData()->getInt(), 42);
    VE_ASSERT(cNode.result().isSuccess());
}

VE_TEST(command_call_uses_bound_loop)
{
    Loop loop("cmd.loop");
    std::atomic<int> called{0};

    command::reg(command::factory(), "_test_cmd_loop",
        [&](Data*, Data* in, Data* out) -> Result {
            called.fetch_add(1);
            out->set(in->get().toInt() * 2);
            return Result::ok();
        },
        {}, &loop);

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(11);

    Command cmd = command::create("_test_cmd_loop", &ctx, in, out);
    bool finished = false;
    cmd.call([&](Command& done) {
        finished = true;
        VE_ASSERT(done.result().isSuccess());
    });

    VE_ASSERT(finished);
    VE_ASSERT_EQ(called.load(), 1);
    VE_ASSERT_EQ(out->get().toInt(), 22);
}

VE_TEST(var_invoke_packs_pointer_args)
{
    Var callable = Var::callable([](Data* ctx, Data* in, Data* out) -> Result {
        VE_ASSERT(ctx);
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(3);

    Result r = callable.invoke(&ctx, in, out).as<Result>();
    VE_ASSERT(r.isSuccess());
    VE_ASSERT_EQ(out->get().toInt(), 4);
}

VE_TEST(pipeline_linear_proc_chain)
{
    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 2);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 3);
        return Result::ok();
    });
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    bool finished = false;
    p.onFinished(nullptr, [&](Pipeline& pipe) {
        finished = true;
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 9);
    });
    p.sync();

    VE_ASSERT(finished);
    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 9);
}

VE_TEST(pipeline_connects_command_inputs_and_outputs)
{
    command::reg("_test_pipe_double",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt() * 2);
            return Result::ok();
        });

    Pipeline p;
    Data mid1, mid2;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 4);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid1);

    auto* c2 = p.add(command::create("_test_pipe_double"));
    c2->setContextDatas(p.contextData(), &mid1, &mid2);

    auto* c3 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });
    c3->setContextDatas(p.contextData(), &mid2, p.outputData());

    p.inputData()->set(6);
    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 21);   // (6 + 4) * 2 + 1
}

VE_TEST(pipeline_aborts_on_error)
{
    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    int third_ran = 0;
    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);
    p.addProc([](Data*, Data*, Data*) -> Result {
        return Result::fail(-9, "stop");
    });
    p.addProc([&](Data*, Data*, Data* out) -> Result {
        ++third_ran;
        out->set(999);
        return Result::ok();
    });

    bool finished = false;
    p.onFinished(nullptr, [&](Pipeline&) { finished = true; });
    p.sync();

    VE_ASSERT(finished);                            // FINISHED fires on error too; result carries it
    VE_ASSERT(p.result().isError());
    VE_ASSERT_EQ(p.result().code(), -9);
    VE_ASSERT_EQ(p.result().message(), std::string("stop"));
    VE_ASSERT_EQ(third_ran, 0);                     // chain stopped at the failing step
}

VE_TEST(pipeline_async_inline_completes)
{
    bool finished = false;
    Pipeline p;
    auto* c = p.addProc([](Data*, Data*, Data* out) -> Result {
        out->set(42);
        return Result::ok();
    });
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());
    p.onFinished(nullptr, [&](Pipeline& pipe) {
        finished = true;
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 42);
    });
    p.async();

    VE_ASSERT(finished);
}

VE_TEST(pipeline_cross_loop_proc_chain)
{
    EventLoop a("pipe.loopA");
    EventLoop b("pipe.loopB");
    a.start();
    b.start();

    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 2);
        return Result::ok();
    }, &a);
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 10);
        return Result::ok();
    }, &b);
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 30);  // (1 + 2) * 10

    a.stop();
    b.stop();
}

VE_TEST(pipeline_cross_loop_async)
{
    EventLoop a("pipe.async.loopA");
    EventLoop b("pipe.async.loopB");
    a.start();
    b.start();

    std::atomic<bool> finished{false};
    Pipeline p;
    p.inputData()->set(3);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 4);
        return Result::ok();
    }, &a);
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 2);
        return Result::ok();
    }, &b);
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    p.onFinished(nullptr, [&](Pipeline& pipe) {
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 14);  // (3 + 4) * 2
        finished.store(true);
    });
    p.async();

    while (!finished.load()) std::this_thread::yield();
    a.stop();
    b.stop();

    VE_ASSERT(finished.load());
}

// A registered command that takes real wall-clock time, bound to a worker loop
// so it never runs on the calling thread.
static Data* regSlowCommand()
{
    return command::reg("_test_slow",
        [](Data*, Data* in, Data* out) -> Result {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            out->set(in->get().toInt() + 100);
            return Result::ok();
        });
}

VE_TEST(pipeline_slow_command_sync)
{
    auto* slow_d = regSlowCommand();

    EventLoop worker("slow.sync.worker");
    worker.start();

    Pipeline p;
    p.inputData()->set(5);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    auto* c = p.add(cmd);
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 105);

    worker.stop();
}

// Counts how often sync() pumps it; an idle wait must not spin.
struct CountingLoop : Loop
{
    std::atomic<size_t> calls{0};
    size_t processEvents() override { calls.fetch_add(1); return 0; }
};

VE_TEST(pipeline_sync_idle_does_not_spin)
{
    auto* slow_d = regSlowCommand();

    EventLoop worker("slow.idle.worker");
    worker.start();
    CountingLoop cur;

    Pipeline p;
    p.inputData()->set(1);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    p.add(cmd)->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.sync(&cur);   // 50 ms step: ~1 pump per ms when idle, not a busy loop

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 101);
    VE_ASSERT(cur.calls.load() < 1000);
    worker.stop();
}

VE_TEST(pipeline_sync_cancel_waits_inflight_step)
{
    EventLoop worker("cancel.inflight.worker");
    worker.start();

    std::atomic<bool> step_done{false};
    Pipeline p;
    p.addProc([&](Data*, Data*, Data*) -> Result {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        step_done.store(true);
        return Result::ok();
    }, &worker);

    std::thread canceller([p] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        p.cancel();
    });
    p.sync();
    canceller.join();

    VE_ASSERT(step_done.load());                    // sync returned only after the step finished
    VE_ASSERT_EQ(p.result().code(), (int)Pipeline::CANCELED);
    worker.stop();
}

VE_TEST(pipeline_slow_command_async)
{
    auto* slow_d = regSlowCommand();

    EventLoop worker("slow.async.worker");
    worker.start();

    std::atomic<bool> done{false};
    Pipeline p;
    p.inputData()->set(7);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    auto* c = p.add(cmd);
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.onFinished(nullptr, [&](Pipeline& pipe) {
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 107);  // 7 + 100
        done.store(true);
    });
    p.async();

    VE_ASSERT(!done.load());

    while (!done.load()) std::this_thread::yield();
    worker.stop();

    VE_ASSERT(done.load());
}

VE_TEST(factory_bind_from_instruction)
{
    // The instruction-driven arg binder: CLI tokens -> named input fields, coerced
    // by the immutable Asset input_schema.
    auto& f = command::factory();
    Data* n = f.reg("_test_bind",
        Var::callable([](Data*, Data*, Data*) -> Result { return Result::ok(); }));
    VE_ASSERT(f.mount("_test_bind.instruction", schema::toAsset<schema::JsonS>(
        R"({"usage":"_test_bind <path> [count]",
            "input_schema":{"type":"object",
              "properties":{
                "path":{"type":"string"},
                "count":{"type":"integer"},
                "flag":{"type":"boolean"}},
              "required":["path"]}})")));
    // Instruction stays immutable in Asset and never pollutes mutable Data.
    VE_ASSERT(n->find("_instruction") == nullptr);
    VE_ASSERT(command::hasInstruction(f, "_test_bind"));

    // positional path + integer + boolean flag
    {
        Data in;
        std::string err;
        VE_ASSERT(command::bind(f, "_test_bind", ve::Strings{"a/b", "5", "--flag"}, &in, &err));
        VE_ASSERT_EQ(in.get("path").toString(), std::string("a/b"));
        VE_ASSERT_EQ(in.get("count").toInt(), 5);
        VE_ASSERT(in.get("flag").toBool());
    }

    // named flag fills path; positionals then skip it
    {
        Data in;
        VE_ASSERT(command::bind(f, "_test_bind", ve::Strings{"--path", "x"}, &in, nullptr));
        VE_ASSERT_EQ(in.get("path").toString(), std::string("x"));
    }

    // missing required -> fail with message
    {
        Data in;
        std::string err;
        VE_ASSERT(!command::bind(f, "_test_bind", ve::Strings{}, &in, &err));
        VE_ASSERT(!err.empty());
    }

    VE_ASSERT_EQ(command::usage(f, "_test_bind"), std::string("_test_bind <path> [count]"));
    VE_ASSERT(f.unmount("_test_bind.instruction"));
}

VE_TEST(factory_bind_resolves_local_ref_and_isolates_plugins)
{
    // Plugin namespaces mount independent Asset shards under asset:/ve/factory/cmd/<plugin>.
    // Local #/definitions/* $ref resolves strictly against each shard's own root, so
    // registering before/after mount never clobbers Var::callable and plugins never collide.
    auto& f = command::factory();

    // Mount BEFORE registering callable for plugin A, and AFTER registering for plugin B.
    VE_ASSERT(f.mount("_test_plug_a", schema::toAsset<schema::JsonS>(R"({
        "definitions": {
            "selector": {
                "type": "object",
                "properties": { "name": { "type": "string" } },
                "required": ["name"],
                "additionalProperties": false
            }
        },
        "bind_ref": {
            "instruction": {
                "description": "plug A bind",
                "usage": "_test_plug_a.bind_ref <name>",
                "input_schema": { "$ref": "#/definitions/selector" }
            }
        }
    })")));
    Data* a_node = command::reg("_test_plug_a.bind_ref",
        [](Data*, Data*, Data*) -> Result { return Result::ok(); });
    VE_ASSERT(a_node && a_node->get().isCallable());

    Data* b_node = command::reg("_test_plug_b.bind_ref",
        [](Data*, Data*, Data*) -> Result { return Result::ok(); });
    VE_ASSERT(f.mount("_test_plug_b", schema::toAsset<schema::JsonS>(R"({
        "definitions": {
            "selector": {
                "type": "object",
                "properties": { "id": { "type": "integer" } },
                "required": ["id"]
            }
        },
        "bind_ref": {
            "instruction": {
                "input_schema": { "$ref": "#/definitions/selector" }
            }
        }
    })")));
    // Mounting after reg must never overwrite the callable in Data.
    VE_ASSERT(b_node && b_node->get().isCallable());

    {
        Data in;
        std::string err;
        VE_ASSERT(command::bind(f, "_test_plug_a.bind_ref", ve::Strings{"body"}, &in, &err));
        VE_ASSERT_EQ(in.get("name").toString(), std::string("body"));
    }
    {
        Data in;
        VE_ASSERT(command::bind(f, "_test_plug_a.bind_ref", ve::Strings{"--name", "body"}, &in, nullptr));
        VE_ASSERT_EQ(in.get("name").toString(), std::string("body"));
    }
    {
        Data in;
        std::string err;
        VE_ASSERT(!command::bind(f, "_test_plug_a.bind_ref", ve::Strings{}, &in, &err));
        VE_ASSERT(!err.empty());
    }
    // Plugin B uses its own #/definitions/selector (id: integer), isolated from plugin A.
    {
        Data in;
        VE_ASSERT(command::bind(f, "_test_plug_b.bind_ref", ve::Strings{"42"}, &in, nullptr));
        VE_ASSERT_EQ(in.get("id").toInt(), 42);
        VE_ASSERT_EQ(command::usage(f, "_test_plug_b.bind_ref"), std::string("_test_plug_b.bind_ref <id>"));
    }

    // Scoped withInstruction + resolveSchemas expands a describe-style Data copy in place.
    bool saw_schema = false;
    VE_ASSERT(command::withInstruction(f, "_test_plug_a.bind_ref", [&](const Asset* instr, const Asset* root) {
        const Asset* schema = command::inputSchema(instr, root);
        VE_ASSERT(schema != nullptr);
        VE_ASSERT(schema->find("properties/name") != nullptr);

        Data copy;
        copy.fromAsset(instr);
        VE_ASSERT(copy.find("input_schema/$ref") != nullptr);
        command::resolveSchemas(&copy, root);
        VE_ASSERT(copy.find("input_schema/properties/name") != nullptr);
        VE_ASSERT(copy.find("input_schema/$ref") == nullptr);
        saw_schema = true;
    }));
    VE_ASSERT(saw_schema);

    // Inline description passed to command::reg lives on Data, not Asset.
    Data* d_node = command::reg("_test_inline_desc", []() {}, "inline data doc");
    VE_ASSERT(d_node && d_node->find("_instruction/description") != nullptr);
    VE_ASSERT(!asset::mounted(f.assetPath("_test_inline_desc.instruction")));
    VE_ASSERT(command::hasInstruction("_test_inline_desc"));
    VE_ASSERT_EQ(command::description("_test_inline_desc"), std::string("inline data doc"));

    // Data ad-hoc instruction overlays on top of static Asset instruction without mutating Asset.
    VE_ASSERT_EQ(command::description(f, "_test_plug_a.bind_ref"), std::string("plug A bind"));
    a_node->at("_instruction/description")->set("overlaid doc");
    VE_ASSERT_EQ(command::description(f, "_test_plug_a.bind_ref"), std::string("overlaid doc"));
    VE_ASSERT_EQ(command::usage(f, "_test_plug_a.bind_ref"), std::string("_test_plug_a.bind_ref <name>"));
    a_node->erase("_instruction");
    VE_ASSERT_EQ(command::description(f, "_test_plug_a.bind_ref"), std::string("plug A bind"));

    VE_ASSERT(f.unmount("_test_plug_a"));
    VE_ASSERT(f.unmount("_test_plug_b"));
}

VE_TEST(result_convert_to_node)
{
    Result source = Result::fail(-7, "bad request");
    Data target("result");

    VE_ASSERT(convert::parse(source, target));
    VE_ASSERT_EQ(target.get("code").toInt(), -7);
    VE_ASSERT_EQ(target.get("message").toString(), std::string("bad request"));

    Data pointer_target("result_ptr");
    VE_ASSERT(convert::parse(source, &pointer_target));
    VE_ASSERT_EQ(pointer_target.get("code").toInt(), -7);
    VE_ASSERT_EQ(pointer_target.get("message").toString(), std::string("bad request"));
    VE_ASSERT(!convert::parse(source, static_cast<Data*>(nullptr)));
}

VE_TEST(result_convert_from_node)
{
    Data source("result");
    source.set("code", 9);
    source.set("message", "queued");

    Result from_reference;
    VE_ASSERT(convert::parse(source, from_reference));
    VE_ASSERT_EQ(from_reference.code(), 9);
    VE_ASSERT_EQ(from_reference.message(), std::string("queued"));

    Result from_pointer;
    VE_ASSERT(convert::parse(&source, from_pointer));
    VE_ASSERT_EQ(from_pointer.code(), 9);
    VE_ASSERT_EQ(from_pointer.message(), std::string("queued"));

    const Data* null_source = nullptr;
    VE_ASSERT(!convert::parse(null_source, from_pointer));
}

VE_TEST(result_convert_from_node_defaults_missing_fields)
{
    Data source("result");
    Result target = Result::ok();

    VE_ASSERT(convert::parse(source, target));
    VE_ASSERT_EQ(target.code(), Result::FAILED);
    VE_ASSERT_EQ(target.message(), std::string());
}

VE_TEST(describe_resolves_transitive_nested_definitions)
{
    auto& f = command::factory();
    VE_ASSERT(f.mount("_test_nested_defs", schema::toAsset<schema::JsonS>(R"({
        "definitions": {
            "pose": {
                "type": "object",
                "properties": {
                    "frame": { "$ref": "#/definitions/frame_id" },
                    "next":  { "$ref": "#/definitions/tree_node" }
                }
            },
            "frame_id": { "type": "string", "enum": ["base", "tool"] },
            "tree_node": {
                "type": "object",
                "properties": {
                    "child": { "$ref": "#/definitions/tree_node" }
                }
            },
            "unused_def": { "type": "integer" }
        },
        "move": {
            "instruction": {
                "description": "Move with nested refs",
                "input_schema": {
                    "type": "object",
                    "properties": {
                        "target": { "$ref": "#/definitions/pose" }
                    }
                }
            }
        }
    })")));

    bool checked = false;
    VE_ASSERT(command::withInstruction(f, "_test_nested_defs.move",
        [&](const Asset* instr, const Asset* root) {
            Data out;
            out.fromAsset(instr);
            command::resolveSchemas(&out, root);
            VE_ASSERT(out.find("definitions/pose/properties/frame/$ref") != nullptr);
            VE_ASSERT(out.find("definitions/frame_id/type") != nullptr);
            VE_ASSERT(out.find("definitions/tree_node/properties/child/$ref") != nullptr);
            VE_ASSERT(out.find("definitions/unused_def") == nullptr);
            checked = true;
        }));
    VE_ASSERT(checked);
    VE_ASSERT(f.unmount("_test_nested_defs"));
}
