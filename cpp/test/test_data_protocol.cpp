#include "ve_test.h"

#include "../src/service/node/node_commands.h"
#include "../src/service/node/message_pack_schema.h"

#include <ve/core/data.h>
#include <ve/core/command.h>
#include <ve/core/factory.h>
#include <ve/core/loop.h>
#include <ve/core/schema.h>
#include <ve/core/pipeline.h>
#include <ve/core/module.h>
#include <ve/core/impl/json.h>

using namespace ve;

VE_SETUP(node_protocol) {
    std::unique_ptr<Module> node(module::factory().exec<Module*>("ve.service.node"));
    VE_ASSERT(node);
    node->exeState<Module::INIT>();
}

VE_TEST(node_message_pack_schema_round_trip)
{
    Data src;
    src.set("id", 42);
    src.set("params/path", "a/b");
    src.set("_session", "internal");
    const auto bytes = schema::fromData<schema::MessagePackS>(&src);
    Data decoded;
    VE_ASSERT(schema::toData<schema::MessagePackS>(&decoded, bytes.data(), bytes.size()));
    VE_ASSERT_EQ(decoded.get("id").toInt(), 42);
    VE_ASSERT_EQ(decoded.get("params/path").toString(), std::string("a/b"));
    VE_ASSERT(!decoded.find("_session"));
    auto pack = schema::toAsset<schema::MessagePackS>(bytes.data(), bytes.size());
    VE_ASSERT(pack.root());
    VE_ASSERT(schema::fromAsset<schema::MessagePackS>(pack.root()) == bytes);
}

VE_TEST(node_message_pack_requires_one_complete_value)
{
    Data target;
    target.set("keep", 1);
    // A valid map followed by a second value, an incomplete map and empty input.
    const Bytes payload{0x81, 0xa1, 'a', 0x01, 0xc0};
    for (auto size : {5, 3, 0}) {
        VE_ASSERT(!schema::toData<schema::MessagePackS>(&target, payload.data(), size));
        VE_ASSERT(!target.find("a"));
        VE_ASSERT_EQ(target.get("keep").toInt(), 1);
    }
    Var value(1);
    VE_ASSERT(schema::MessagePackS::toVar(payload.data() + 4, 1, value) && value.isNull());
}

static void runEnvelope(const std::shared_ptr<service::Session>& session, Pipeline& pipe, Data* out = nullptr)
{
    int replies = 0;
    service::executeNodeRequest(pipe, session, [&](const Data& reply) {
        ++replies;
        if (out) out->copy(&reply, Data::COPY_STRICT);
    });
    VE_ASSERT_EQ(replies, 1);
}

VE_TEST(node_command_discovery_tracks_callable_replacement)
{
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    auto listed = [&] {
        Pipeline pipe;
        pipe.contextData()->set("op", "commands");
        Data reply; runEnvelope(session, pipe, &reply);
        auto* commands = reply.find("data/commands");
        VE_ASSERT(commands);
        if (commands) {
            for (auto* item : *commands) {
                if (item->get("name").toString() == "rpc_test.echo") return true;
            }
        }
        return false;
    };
    auto* node = command::reg("rpc_test.echo", [] { return 7; }, "echo");
    VE_ASSERT(listed());
    node->set("offline");
    VE_ASSERT(!listed());
    VE_ASSERT(!command::create("rpc_test.echo").valid());
    Pipeline pipe;
    pipe.contextData()->set("op", "describe");
    pipe.contextData()->set("params/name", "rpc_test.echo");
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(), service::ERR_NOT_FOUND);
    command::factory().data()->erase("rpc_test");
}

VE_TEST(node_batch_validation_and_failure_payload)
{
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    command::reg("_test.batch.fail", [](Data*, Data*, Data* out) {
        out->set("reason", "busy");
        return Result::fail(-9, "failed");
    });
    auto request = [&](const char* json) {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(), json);
        Var response;
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            response = schema::VarS::fromNode(&reply);
        });
        return response;
    };
    for (auto json : {R"({"id":3,"batch":{},"async":true})", R"({"id":3,"batch":null})",
                      R"({"id":3,"batch":1})", R"({"id":3,"batch":{"a":{"op":"get"}}})"}) {
        auto reply = request(json).toDict();
        VE_ASSERT_EQ(reply["id"].toInt(), 3);
        VE_ASSERT_EQ(reply["code"].toInt(), -2);
        VE_ASSERT(!reply.has("accepted") && !reply.has("batch") && !reply.has("data"));
    }
    auto empty = request(R"({"batch":[]})").toDict();
    VE_ASSERT(empty["data"].isList() && empty["data"].isEmpty());
    auto invalid = request(R"({"batch":[{"op":"set","params":{"path":"x","value":1}},{"cmd":"missing"}]})").toDict();
    VE_ASSERT_EQ(invalid["code"].toInt(), -3);
    VE_ASSERT(!root.find("x") && !invalid.has("data"));
    auto failed = request(R"({"batch":[{"op":"set","params":{"path":"x","value":2}},{"cmd":"_test.batch.fail"},{"op":"erase","params":{"path":"x"}}]})").toDict();
    VE_ASSERT_EQ(root.get("x").toInt(), 2);
    VE_ASSERT_EQ(failed["code"].toInt(), -9);
    VE_ASSERT_EQ(failed["data"].toDict()["reason"].toString(), std::string("busy"));
    auto missing = request(R"({"batch":[{"op":"get","params":{"path":"x"}},{"op":"get","params":{"path":"missing"}}]})").toDict();
    VE_ASSERT_EQ(missing["code"].toInt(), -3);
    VE_ASSERT(!missing.has("data"));
}

VE_TEST(data_batch_failure_on_worker_returns_only_failed_output)
{
    EventLoop worker("test.batch.fail");
    VE_ASSERT(worker.start());
    Data* bound = command::reg("_test.batch.worker_fail", [](Data*, Data* out) {
        out->set("reason", "busy");
        return Result::fail(-9, "failed");
    }, {}, &worker);

    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    for (bool background : {false, true}) {
        Pipeline pipe;
        VE_ASSERT(schema::JsonS::toData(pipe.contextData(), R"({"id":7,"batch":[
            {"op":"set","params":{"path":"x","value":1}},
            {"cmd":"_test.batch.worker_fail"},
            {"op":"erase","params":{"path":"x"}}
        ]})"));
        pipe.contextData()->set("async", background);
        std::promise<Var> done;
        auto final_reply = done.get_future();
        int accepted = 0;
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            if (reply.get("accepted").toBool()) ++accepted;
            else done.set_value(schema::VarS::fromNode(&reply));
        });
        VE_ASSERT(final_reply.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        auto reply = final_reply.get().toDict();
        session->waitAsync();
        VE_ASSERT_EQ(accepted, background ? 1 : 0);
        VE_ASSERT_EQ(reply["id"].toInt(), 7);
        VE_ASSERT_EQ(reply["code"].toInt(), -9);
        VE_ASSERT_EQ(reply["data"].toDict().value("reason").toString(), std::string("busy"));
        VE_ASSERT_EQ(root.get("x").toInt(), 1);
    }
    worker.stop();
    bound->remove("_loop");
}

VE_TEST(data_async_batch_dispatches_registered_and_default_loops)
{
    EventLoop connection("test.node.async.connection");
    EventLoop worker("test.node.async");
    connection.start();
    worker.start();
    std::atomic<int> calls{0};
    std::atomic<bool> wrong_loop{false};
    auto bound = command::reg("_test.node.bound_async", [&](Data*, Data*, Data*) {
        if (loop::current() != &worker) wrong_loop = true;
        ++calls;
        return Result::ok();
    });
    bound->set("_loop", Var::ptr(static_cast<Loop*>(&worker)));
    Data root;
    root.set("value", 123);
    auto session = std::make_shared<service::Session>(&root, &root);
    std::atomic<int> acknowledgements{0};
    std::promise<std::string> completed;
    auto finished = completed.get_future();
    connection.post([&] {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(), R"({"async":true,"batch":[
            {"cmd":"_test.node.bound_async"},{"op":"get","params":{"path":"value"}}
        ]})");
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            if (reply.get("accepted").toBool(false)) {
                ++acknowledgements;
            } else {
                if (loop::current() != &connection) wrong_loop = true;
                completed.set_value(schema::fromData<schema::JsonS>(&reply, schema::JsonS::compact()));
            }
        });
    });
    Data reply;
    schema::JsonS::toData(&reply, finished.get());
    connection.stop();
    worker.stop();
    bound->remove("_loop");
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(reply.find("data")->child(1)->get("value").toInt(), 123);
    VE_ASSERT_EQ(acknowledgements.load(), 1);
    VE_ASSERT_EQ(calls.load(), 1);
    VE_ASSERT(!wrong_loop.load());
}

VE_TEST(data_async_option_is_separate_from_command_params)
{
    bool input_async = false;
    command::reg("_test.node.async_param", [&](Data*, Data* in, Data* out) {
        input_async = in->get("async").toBool(false);
        out->set("value", in->get("value"));
        return Result::ok();
    });
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    Pipeline pipe;
    schema::JsonS::toData(pipe.contextData(),
        R"({"cmd":"_test.node.async_param","async":false,"params":{"async":true,"value":123}})");
    int value = 0;
    service::executeNodeRequest(pipe, session, [&](const Data& reply) {
        value = reply.get("data/value").toInt();
    });
    VE_ASSERT(input_async);
    VE_ASSERT_EQ(value, 123);
}

VE_TEST(data_foreground_batch_preserves_each_command_loop)
{
    EventLoop connection("test.node.connection");
    EventLoop worker("test.node.worker");
    connection.start();
    worker.start();
    std::atomic<bool> wrong_loop{false};
    auto bound = command::reg("_test.node.batch_bound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &worker) wrong_loop = true;
        out->set("value", 1);
        return Result::ok();
    });
    bound->set("_loop", Var::ptr(static_cast<Loop*>(&worker)));
    command::reg("_test.node.batch_unbound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &connection) wrong_loop = true;
        out->set("value", 2);
        return Result::ok();
    });
    auto local = command::reg("_test.node.batch_local", [](Data*, Data* out) {
        out->set("value", 3);
        return Result::ok();
    }, {}, &connection);
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    std::promise<std::string> completed;
    auto finished = completed.get_future();
    connection.post([&] {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(), R"({"batch":[
            {"cmd":"_test.node.batch_bound"},{"cmd":"_test.node.batch_unbound"},
            {"cmd":"_test.node.batch_local"},{"cmd":"_test.node.batch_bound"}
        ]})");
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            completed.set_value(schema::fromData<schema::JsonS>(&reply, schema::JsonS::compact()));
        });
    });
    Data reply;
    schema::JsonS::toData(&reply, finished.get());
    connection.stop();
    worker.stop();
    bound->remove("_loop");
    local->remove("_loop");
    VE_ASSERT(!wrong_loop.load());
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(reply.find("data")->count(), 4);
    VE_ASSERT_EQ(reply.find("data")->child(1)->get("value").toInt(), 2);
    VE_ASSERT_EQ(reply.find("data")->child(2)->get("value").toInt(), 3);
}

VE_TEST(data_dispatch_get_set_and_children) {
    Data root("root");
    auto session = std::make_shared<service::Session>(&root, &root);

    // set
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "set");
        pipe.contextData()->at("params")->set("path", "a/value");
        pipe.contextData()->at("params")->at("value")->set(Var(42));
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT_EQ(root.find("a/value")->getInt(), 42);
    }

    // get
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "get");
        pipe.contextData()->at("params")->set("path", "a/value");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT_EQ(reply.get("data/value").toInt(), 42);
    }

    // children
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        pipe.contextData()->at("params")->set("path", "a");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        Data* children = reply.find("data/children");
        VE_ASSERT(children != nullptr);
        VE_ASSERT_EQ(children->count(), 1);
        VE_ASSERT_EQ(children->child(0)->count(), 1); // key only by default
        VE_ASSERT_EQ(children->child(0)->get("key").toString(), "value");
    }
}

VE_TEST(data_dispatch_set_replaces_values_and_push_merges_children) {
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    auto execute = [&](const std::string& request) {
        Pipeline pipe;
        VE_ASSERT(schema::JsonS::toData(pipe.contextData(), request));
        Var reply;
        auto result = service::executeNodeRequest(pipe, session, [&](const Data& response) {
            reply = schema::VarS::fromNode(&response);
        });
        VE_ASSERT(result.isSuccess());
        return reply;
    };

    Data* target = root.at("target");
    for (std::string value : {"null", R"("")", "[]", "false", "0",
                              R"([1,2,null,{"_key":"x"},["y"]])"}) {
        target->set(42);
        execute(R"({"op":"set","params":{"path":"target","value":)" + value + "}}");
        const Var expected = impl::json::parse(value);
        VE_ASSERT(target->empty());
        VE_ASSERT(target->get() == expected);
        auto reply = execute(R"({"op":"get","params":{"path":"target"}})");
        const auto data = reply.toDict().value("data").toDict();
        VE_ASSERT(data.has("value"));
        VE_ASSERT(data.value("value") == expected);
    }

    // Empty object {} sets a clean null own-value with DICT container shape (pull -> {}).
    {
        Data* obj_target = root.at("empty_obj");
        obj_target->set(42);
        execute(R"({"op":"set","params":{"path":"empty_obj","value":{}}})");
        VE_ASSERT(obj_target->empty() && obj_target->get().isNull());
        VE_ASSERT(obj_target->capacity().second >= 0);
        auto pull_reply = execute(R"({"op":"pull","params":{"path":"empty_obj"}})");
        const Var pulled = pull_reply.toDict().value("data").toDict().value("tree");
        VE_ASSERT(pulled.isDict() && pulled.isEmpty());
    }

    execute(R"({"op":"push","params":{"path":"target","tree":{"x":42,"keep":7}}})");
    execute(R"({"op":"set","params":{"path":"target","value":{"x":null,"added":[]}}})");
    VE_ASSERT(target->find("x") && target->get("x").isNull());
    VE_ASSERT(target->find("added") && target->get("added").isNull()
              && target->find("added")->capacity().first >= 0 && target->find("added")->capacity().second < 0);
    VE_ASSERT_EQ(target->get("keep").toInt(), 7);
    execute(R"({"op":"push","params":{"path":"target","tree":{"x":{}},"remove":true}})");
    VE_ASSERT(target->find("x") && target->get("x").isNull()
              && target->find("x")->capacity().second >= 0);
    VE_ASSERT(!target->find("keep") && !target->find("added"));
    execute(R"({"op":"push","params":{"path":"items","tree":[1,2]}})");
    VE_ASSERT_EQ(root.find("items")->count(), 2);

    // An object can have anonymous children and still contain named fields.
    execute(R"({"op":"set","params":{"path":"mixed","value":{"":[1],"a":2}}})");
    VE_ASSERT_EQ(root.get("mixed/a").toInt(), 2);
    VE_ASSERT_EQ(root.get("mixed/#0").toInt(), 1);
}

VE_TEST(data_dispatch_meta) {
    Data root;
    root.at("items")->set(7);
    root.at("items")->append("a");
    root.at("items")->append();
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "meta");
    pipe.contextData()->at("params")->set("path", "items");
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    Data* data = reply.find("data");
    VE_ASSERT_EQ(data->count(), 2);
    VE_ASSERT_EQ(data->get("type").toString(), "Int");
    VE_ASSERT_EQ(data->get("count").toInt(), 2);
}

VE_TEST(data_dispatch_children_value_meta_match_get_meta) {
    Data root;
    Data* parent = root.append("items");
    parent->append("item")->set(10);
    parent->append()->set("anonymous");
    parent->append("item");
    parent->child(2)->append("nested");
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "children");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "items");
    params->set("value", true);
    params->set("meta", true);
    Data reply; runEnvelope(session, pipe, &reply);

    Data* list = reply.find("data/children");
    VE_ASSERT_EQ(list->count(), 3);
    const char* keys[] = {"item#0", "#1", "item#1"};
    for (int i = 0; i < 3; ++i) {
        Data* e = list->child(i);
        VE_ASSERT_EQ(e->count(), 4);
        VE_ASSERT_EQ(e->get("key").toString(), keys[i]);
        Data* child = parent->child(i);
        VE_ASSERT(e->get("value") == child->get());
        VE_ASSERT_EQ(e->get("type").toString(), Var::typeName(child->get().type()));
        VE_ASSERT_EQ(e->get("count").toInt(), child->count());
    }
    VE_ASSERT(list->child(2)->find("value") != nullptr); // null value still present when requested
}

VE_TEST(data_dispatch_children_bounds) {
    Data root;
    root.append("first")->set(1);
    root.append("second")->set(2);
    root.append("third")->set(3);
    auto session = std::make_shared<service::Session>(&root, &root);
    struct Range { int offset, limit, count; const char* key; };
    for (auto range : {Range{0, -1, 3, "first"}, {-1, 1, 1, "third"}, {1, 9, 2, "second"},
                       {0, 0, 0, nullptr}, {3, 1, 0, nullptr}, {-4, 1, 0, nullptr}}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        pipe.contextData()->at("params")->set("offset", range.offset);
        pipe.contextData()->at("params")->set("limit", range.limit);
        Data reply; runEnvelope(session, pipe, &reply);
        Data* list = reply.find("data/children");
        VE_ASSERT_EQ(list ? list->count() : 0, range.count);
        if (range.key) VE_ASSERT_EQ(list->child(0)->get("key").toString(), range.key);
    }
}

VE_TEST(data_dispatch_children_same_name_window) {
    Data root;
    Data* parent = root.append("items");
    for (int i = 0; i < 1000; ++i) parent->append(i % 2 ? "" : "item")->set(i);
    auto session = std::make_shared<service::Session>(&root, &root);
    struct Range { int offset, limit, count; const char* key; };
    for (auto range : {Range{-2, 2, 2, "item#499"}, {501, 1, 1, "#501"}, {0, 0, 0, nullptr}, {-1001, 1, 0, nullptr}}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        Data* params = pipe.contextData()->at("params");
        params->set("path", "items");
        params->set("offset", range.offset);
        params->set("limit", range.limit);
        Data reply; runEnvelope(session, pipe, &reply);
        Data* list = reply.find("data/children");
        VE_ASSERT_EQ(list ? list->count() : 0, range.count);
        if (!range.key) continue;
        VE_ASSERT_EQ(list->child(0)->get("key").toString(), range.key);
        const int index = range.offset < 0 ? range.offset + 1000 : range.offset;
        VE_ASSERT(parent->find(range.key) == parent->child(index));
    }
}

VE_TEST(data_dispatch_read_options_do_not_create_missing_paths) {
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    for (const char* op : {"meta", "children", "pull"}) {
        Pipeline pipe;
        pipe.contextData()->set("op", op);
        pipe.contextData()->at("params")->set("path", "missing/#5");
        pipe.contextData()->at("params")->set("format", "xml");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(), service::ERR_NOT_FOUND);
        VE_ASSERT_EQ(root.count(), 0);
    }
}

VE_TEST(data_dispatch_batch) {
    Data root("root");
    root.set("one", 1);
    root.set("two", 2);
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    Data* batch = pipe.contextData()->at("batch");

    Data* item1 = batch->append();
    item1->set("op", "get");
    item1->at("params")->set("path", "one");

    Data* item2 = batch->append();
    item2->set("op", "get");
    item2->at("params")->set("path", "two");

    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    Data* data = reply.find("data");
    VE_ASSERT(data != nullptr);
    VE_ASSERT_EQ(data->count(), 2);
    VE_ASSERT_EQ(data->child(0)->get("value").toInt(), 1);
    VE_ASSERT_EQ(data->child(1)->get("value").toInt(), 2);
}

VE_TEST(data_dispatch_subscribe_unsupported_without_send) {
    Data root("root");
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "subscribe");
    pipe.contextData()->at("params")->set("path", "a");
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT(reply.get("code").toInt(0) < 0);
}

VE_TEST(data_dispatch_pull_full) {
    Data root("root");
    root.set("a/x", 1);
    root.set("a/y", 2);
    root.set("a/deep/z", 3);
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "pull");
    pipe.contextData()->at("params")->set("path", "a");
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    Data* tree = reply.find("data/tree");
    VE_ASSERT(tree != nullptr);
    VE_ASSERT_EQ(tree->get("x").toInt(), 1);
    VE_ASSERT_EQ(tree->get("y").toInt(), 2);
    VE_ASSERT_EQ(tree->get("deep/z").toInt(), 3);
}

VE_TEST(data_dispatch_pull_depth) {
    Data root("root");
    root.set("a/x", 1);
    root.set("a/deep/z", 3);
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "pull");
    pipe.contextData()->at("params")->set("path", "a");
    pipe.contextData()->at("params")->set("depth", int64_t(1));
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    Data* tree = reply.find("data/tree");
    VE_ASSERT(tree != nullptr);
    VE_ASSERT_EQ(tree->get("x").toInt(), 1);
    VE_ASSERT(tree->find("deep") != nullptr);
    VE_ASSERT(tree->find("deep/z") == nullptr);
}

VE_TEST(data_dispatch_pull_native_text) {
    Data root;
    Data* doc = root.append("doc");
    doc->append("item")->set("first");
    doc->child(0)->append("nested")->set(42);
    auto session = std::make_shared<service::Session>(&root, &root);
    Pipeline pipe;
    pipe.contextData()->set("op", "pull");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "doc");
    params->set("format", "xml");
    params->set("depth", 1);
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(), 0);
    VE_ASSERT_EQ(reply.get("data/format").toString(), "xml");
    const std::string text = reply.get("data/text").toString();
    VE_ASSERT(text.find("<item>first</item>") != std::string::npos);
    VE_ASSERT(text.find("nested") == std::string::npos);
    VE_ASSERT(reply.find("data/tree") == nullptr);
}

VE_TEST(data_dispatch_pull_unknown_and_binary_text_format) {
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    for (const char* format : {"missing", "bin"}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "pull");
        pipe.contextData()->at("params")->set("format", format);
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT(reply.get("code").toInt() < 0);
    }
}

VE_TEST(data_dispatch_push) {
    Data root("root");
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "push");
    pipe.contextData()->at("params")->set("path", "b");
    pipe.contextData()->at("params")->at("tree")->set("x", 10);
    pipe.contextData()->at("params")->at("tree")->set("y", 20);
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(root.get("b/x").toInt(), 10);
    VE_ASSERT_EQ(root.get("b/y").toInt(), 20);
}

VE_TEST(data_dispatch_push_flags) {
    for (int flags = 0; flags < 16; ++flags) {
        Data root("root");
        root.set("b/existing", 1);
        root.set("b/stale", 2);
        Data* target = root.find("b");
        target->set(7);
        int changes = 0;
        target->onChanged(&root, [&] { ++changes; });
        auto session = std::make_shared<service::Session>(&root, &root);

        Pipeline pipe;
        pipe.contextData()->set("op", "push");
        Data* params = pipe.contextData()->at("params");
        params->set("path", "b");
        params->set("flags", flags);
        params->set("insert", !(flags & Data::COPY_INSERT));
        params->set("replace", !(flags & Data::COPY_REPLACE));
        params->set("remove", !(flags & Data::COPY_REMOVE));
        params->set("update", !(flags & Data::COPY_UPDATE));
        Data* tree = params->at("tree");
        tree->set(7);
        tree->set("existing", 10);
        tree->set("added", 20);
        Data reply; runEnvelope(session, pipe, &reply);

        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT_EQ(root.get("b/existing").toInt(), (flags & Data::COPY_REPLACE) ? 10 : 1);
        VE_ASSERT_EQ(root.find("b/added") != nullptr, (flags & Data::COPY_INSERT) != 0);
        VE_ASSERT_EQ(root.find("b/stale") == nullptr, (flags & Data::COPY_REMOVE) != 0);
        VE_ASSERT_EQ(changes, (flags & Data::COPY_REPLACE) && !(flags & Data::COPY_UPDATE) ? 1 : 0);
    }
}

VE_TEST(data_dispatch_push_boolean_options) {
    Data root("root");
    root.set("b/existing", 1);
    root.set("b/stale", 2);
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "push");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "b");
    params->set("insert", false);
    params->set("replace", false);
    params->set("remove", true);
    params->set("update", true);
    params->at("tree")->set("existing", 10);
    params->at("tree")->set("added", 20);
    Data reply; runEnvelope(session, pipe, &reply);

    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(root.get("b/existing").toInt(), 1);
    VE_ASSERT(root.find("b/added") == nullptr);
    VE_ASSERT(root.find("b/stale") == nullptr);
}

VE_TEST(data_dispatch_watch_with_session_pushes) {
    Data root("root");
    root.set("watch/me", 1);

    std::string lastPush;
    auto session = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
        lastPush = impl::json::stringify(msg);
    });

    // subscribe
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    }

    // trigger change
    root.find("watch/me")->set(7);
    VE_ASSERT(!lastPush.empty());

    // verify event JSON contains the data
    Data event;
    schema::toData<schema::JsonS>(&event, lastPush);
    VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
    VE_ASSERT_EQ(event.find("data")->getInt(), 7);

    // unsubscribe
    lastPush.clear();
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "unsubscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    }

    root.find("watch/me")->set(9);
    VE_ASSERT(lastPush.empty());
}

VE_TEST(data_subscribe_uses_signal_value_for_shallow_or_leaf) {
    for (int depth : {-1, 0, 1}) {
        for (bool has_children : {false, true}) {
            for (bool once : {false, true}) {
                Data root("root");
                Data* target = root.at("watched");
                if (has_children) target->set("child", 42);

                // Change the live value before the subscriber receives this set's payload.
                target->onChanged(&root, [target]() {
                    target->silent(true);
                    target->set("later");
                    target->silent(false);
                });

                std::vector<std::string> pushes;
                auto session = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
                    pushes.push_back(impl::json::stringify(msg));
                });
                Pipeline pipe;
                pipe.contextData()->set("op", "subscribe");
                Data* params = pipe.contextData()->at("params");
                params->set("path", "watched");
                params->set("depth", depth);
                params->set("once", once);
                Data reply; runEnvelope(session, pipe, &reply);
                VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);

                target->set("snapshot");
                VE_ASSERT_EQ(target->getString(), std::string("later"));
                VE_ASSERT_EQ(pushes.size(), size_t(1));
                Data event;
                schema::toData<schema::JsonS>(&event, pushes.at(0));
                VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
                VE_ASSERT_EQ(event.get("path").toString(), std::string("watched"));
                Data* data = event.find("data");
                VE_ASSERT(data != nullptr);
                if (!data) continue;
                const bool value_only = depth == 0 || !has_children;
                VE_ASSERT_EQ(data->getString(), std::string(value_only ? "snapshot" : "later"));
                VE_ASSERT_EQ(data->count(), value_only ? 0 : 1);
                if (!value_only) VE_ASSERT_EQ(data->get("child").toInt(), 42);

                target->set("next");
                VE_ASSERT_EQ(pushes.size(), once ? size_t(1) : size_t(2));
            }
        }
    }
}

VE_TEST(data_subscribe_preserves_signal_value_types) {
    for (const Var& value : {Var{}, Var(Var::ListV{1, "item"}),
                             Var(Var::DictV{{"key", "value"}})}) {
        Data root("root");
        Data* target = root.at("watched");
        target->set("initial");
        target->onChanged(&root, [target]() {
            target->silent(true);
            target->set("later");
            target->silent(false);
        });
        std::string push;
        auto session = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
            push = impl::json::stringify(msg);
        });
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watched");
        runEnvelope(session, pipe);

        target->set(value);
        Var event = impl::json::parse(push);
        VE_ASSERT(event.isDict());
        VE_ASSERT(event.toDict().has("data"));
        VE_ASSERT(event.toDict()["data"] == value);
    }
}

VE_TEST(data_subscribe_manual_trigger_keeps_current_value) {
    Data root("root");
    root.set("watched", 42);
    Var new_v, old_v;
    root.find("watched")->onChanged(&root, [&](const Var& nv, const Var& ov) {
        new_v = nv;
        old_v = ov;
    });
    std::string push;
    auto session = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
        push = impl::json::stringify(msg);
    });
    Pipeline subscribe;
    subscribe.contextData()->set("op", "subscribe");
    subscribe.contextData()->at("params")->set("path", "watched");
    runEnvelope(session, subscribe);

    Pipeline trigger;
    trigger.contextData()->set("op", "trigger");
    trigger.contextData()->at("params")->set("path", "watched");
    Data reply; runEnvelope(session, trigger, &reply);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    Data event;
    schema::toData<schema::JsonS>(&event, push);
    VE_ASSERT_EQ(event.get("data").toInt(), 42);
    VE_ASSERT_EQ(new_v.toInt(), 42);
    VE_ASSERT_EQ(old_v.toInt(), 42);
}

VE_TEST(data_session_disconnect_isolated_from_subscriber) {
    Data root("root");
    root.set("watch/me", 1);

    std::string subscriberPush;
    auto subscriber = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
        subscriberPush = impl::json::stringify(msg);
    });

    {
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        Data reply; runEnvelope(subscriber, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    }

    std::string disconnectedPush;
    {
        auto disconnectedClient = std::make_shared<service::Session>(&root, &root, [&](const Var& msg) {
            disconnectedPush = impl::json::stringify(msg);
        });
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        Data reply; runEnvelope(disconnectedClient, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    }

    root.find("watch/me")->set(7);
    VE_ASSERT(!subscriberPush.empty());
    VE_ASSERT(disconnectedPush.empty());

    Data event;
    schema::toData<schema::JsonS>(&event, subscriberPush);
    VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
    VE_ASSERT_EQ(event.find("data")->getInt(), 7);
}

VE_TEST(data_protocol_reorder_op) {
    Data root("root");
    Data* lst = root.at("list");
    lst->append("a")->set(1);
    lst->append("a")->set(2);
    lst->append("b")->set(3);
    lst->append("c")->set(4);

    int added = 0, removed = 0, reordered = 0;
    lst->connect<Data::DATA_ADDED>(lst, [&](const std::string&, int) { ++added; });
    lst->connect<Data::DATA_REMOVED>(lst, [&](const std::string&, int) { ++removed; });
    lst->onReordered(lst, [&]() { ++reordered; });

    auto session = std::make_shared<service::Session>(&root, &root);

    // 1. Reorder by keys array (including duplicate keys a#1, a#0)
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","order":["a#1","a#0","b","c"]}})");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT_EQ(reply.get("data/path").toString(), std::string("list"));
        VE_ASSERT(reply.get("data/changed").toBool(false));
        VE_ASSERT_EQ(lst->get("a#0").toInt(), 2);
        VE_ASSERT_EQ(lst->get("a#1").toInt(), 1);
        VE_ASSERT_EQ(added, 0);
        VE_ASSERT_EQ(removed, 0);
        VE_ASSERT_EQ(reordered, 1);
    }

    // 2. Reorder by from/to with negative index
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":0,"to":-1}})");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT(reply.get("data/changed").toBool(false));
        VE_ASSERT(lst->ls() == Strings({"a#0", "b", "c", "a#1"}));
        VE_ASSERT_EQ(lst->get("a#1").toInt(), 2);
        VE_ASSERT_EQ(reordered, 2);
    }

    // 3. No-op returns code 0, changed: false, no signal
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":1,"to":1}})");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT(!reply.get("data/changed").toBool(true));
        VE_ASSERT_EQ(reordered, 2);
    }

    // 4. Error cases: out of bounds, missing params, not found
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":0,"to":99}})");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(0), service::ERR_INVALID);
    }
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"nope","from":0,"to":1}})");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(0), service::ERR_NOT_FOUND);
    }
}

VE_TEST(data_protocol_empty_children_array_and_error_payload_preserved) {
    Data root("root");
    root.set("leaf", 1);
    auto session = std::make_shared<service::Session>(&root, &root);

    // 1. op::children on empty/leaf node serializes children as [] (not null).
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        pipe.contextData()->at("params")->set("path", "leaf");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        std::string json = schema::fromNode<schema::JsonS>(&reply, schema::JsonS::compact());
        VE_ASSERT(json.find("\"children\": []") != std::string::npos);
    }

    // 2. Failed command that writes structured details to out keeps `data` in reply.
    command::reg("_test.fail_with_data", [](Data*, Data*, Data* out) -> Result {
        out->set("exit_code", 2);
        out->set("stderr", "disk full");
        return Result::fail(-1, "process exited");
    });
    command::reg("_test.fail_empty", [](Data*, Data*, Data*) -> Result {
        return Result::fail(-1, "plain error");
    });

    {
        Pipeline pipe;
        pipe.contextData()->set("cmd", "_test.fail_with_data");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(0), -1);
        VE_ASSERT_EQ(reply.get("message").toString(), std::string("process exited"));
        VE_ASSERT(reply.find("data") != nullptr);
        VE_ASSERT_EQ(reply.get("data/exit_code").toInt(), 2);
        VE_ASSERT_EQ(reply.get("data/stderr").toString(), std::string("disk full"));
    }
    {
        Pipeline pipe;
        pipe.contextData()->set("cmd", "_test.fail_empty");
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(0), -1);
        VE_ASSERT(reply.find("data") == nullptr);
    }
}

VE_TEST(data_dispatch_subscribe_async_offload_and_direct_var) {
    Data root("root");
    root.set("sensor/temp", 20);
    root.set("sensor/deep/x", 1);

    auto connLoop = std::make_shared<EventLoop>("test.sub.conn");
    VE_ASSERT(connLoop->start());

    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Var> events;
    std::atomic<bool> wrongThread{false};
    const auto publisherTid = std::this_thread::get_id();

    {
        auto session = std::make_shared<service::Session>(&root, &root, [&](const Var& ev) {
            if (loop::current() != connLoop.get() || std::this_thread::get_id() == publisherTid) {
                wrongThread.store(true, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lk(mtx);
                events.push_back(ev);
            }
            cv.notify_all();
        });
        session->event_loop = connLoop;

        // Subscribe to leaf value
        {
            Pipeline pipe;
            pipe.contextData()->set("op", "subscribe");
            pipe.contextData()->at("params")->set("path", "sensor/temp");
            Data reply; runEnvelope(session, pipe, &reply);
            VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        }
        // Subscribe to subtree with depth=1
        {
            Pipeline pipe;
            pipe.contextData()->set("op", "subscribe");
            pipe.contextData()->at("params")->set("path", "sensor");
            pipe.contextData()->at("params")->set("depth", 1);
            Data reply; runEnvelope(session, pipe, &reply);
            VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        }

        // Publish on main thread (not connLoop)
        root.set("sensor/temp", 42);
        root.find("sensor")->trigger<Data::DATA_CHANGED>(Var(), Var());

        std::unique_lock<std::mutex> lk(mtx);
        VE_ASSERT(cv.wait_for(lk, std::chrono::seconds(2), [&] { return events.size() >= 2; }));
        VE_ASSERT(!wrongThread.load());

        const auto& ev0 = events[0].toDict();
        VE_ASSERT_EQ(ev0.value("event").toString(), std::string("data.changed"));
        VE_ASSERT_EQ(ev0.value("path").toString(), std::string("sensor/temp"));
        VE_ASSERT_EQ(ev0.value("data").toInt(), 42);

        const auto& ev1 = events[1].toDict();
        VE_ASSERT_EQ(ev1.value("event").toString(), std::string("data.changed"));
        VE_ASSERT_EQ(ev1.value("path").toString(), std::string("sensor"));
        const Var treeVar = ev1.value("data");
        VE_ASSERT(treeVar.isDict());
        const auto& tree = treeVar.toDict();
        VE_ASSERT_EQ(tree.value("temp").toInt(), 42);
        // depth=1 includes immediate child `deep` but does not recurse into `deep/x`
        VE_ASSERT(tree.has("deep"));
        const Var deepVar = tree.value("deep");
        VE_ASSERT(!deepVar.isDict() || !deepVar.toDict().has("x"));
    }

    // After Session destruction, further writes must not trigger callbacks
    const size_t before = events.size();
    root.set("sensor/temp", 99);
    std::promise<void> flush;
    auto fut = flush.get_future();
    connLoop->post([&] { flush.set_value(); });
    VE_ASSERT(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    {
        std::lock_guard<std::mutex> lk(mtx);
        VE_ASSERT_EQ(events.size(), before);
    }

    connLoop->stop();
}

VE_TEST(data_dispatch_invalid_write_paths_and_positive_results)
{
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    for (const char* op : {"set", "push"}) {
        Pipeline pipe;
        pipe.contextData()->set("op", op);
        auto* params = pipe.contextData()->at("params");
        params->set("path", "bad#abc");
        params->set("value", 1);
        params->set("tree", 2);
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(), int(service::ERR_INVALID));
        VE_ASSERT(root.empty());
    }
    command::reg("_test.queued", [](Data*, Data* out) {
        out->set("seq", 17);
        return Result::accept(9, "queued");
    });
    Pipeline pipe;
    pipe.contextData()->set("id", 12);
    pipe.contextData()->set("cmd", "_test.queued");
    Data reply; runEnvelope(session, pipe, &reply);
    VE_ASSERT_EQ(reply.get("id").toInt(), 12);
    VE_ASSERT_EQ(reply.get("code").toInt(), 9);
    VE_ASSERT_EQ(reply.get("message").toString(), std::string("queued"));
    VE_ASSERT_EQ(reply.get("data/seq").toInt(), 17);
    VE_ASSERT(!reply.find("accepted"));
}

VE_TEST(data_subscribe_alias_and_retired_loop)
{
    // Releasing the whole session from within post() must not destroy its loop mid-call.
    struct RetiringLoop : Loop {
        std::function<void()> retire;
        void post(Task task) override {
            retire();
            task();
        }
    };
    Data root;
    root.set("items/tag", 1);
    bool delivered = false;
    auto session = std::make_shared<service::Session>(&root, &root, [&](const Var&) { delivered = true; });
    auto destination = std::make_shared<RetiringLoop>();
    std::weak_ptr<Loop> weak = destination;
    bool held = false;
    destination->retire = [&] {
        session.reset();
        held = !weak.expired();
    };
    session->event_loop = destination;
    destination.reset();
    {
        Pipeline pipe;
        auto* ctx = pipe.contextData();
        ctx->set("op", "subscribe");
        ctx->set("params/path", "items/#0");
        ctx->set("params/immediate", true);
        Data reply; runEnvelope(session, pipe, &reply);
        VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
        VE_ASSERT_EQ(reply.get("path").toString(), std::string("items/tag"));
        VE_ASSERT_EQ(reply.get("data").toInt(), 1);
        VE_ASSERT(!ctx->find("path"));
    }
    root.set("items/tag", 2);
    VE_ASSERT(held);
    VE_ASSERT(weak.expired());
    VE_ASSERT(!delivered);
}

VE_TEST(data_reply_envelope_whitelists_fields_and_preserves_request_ctx)
{
    Data root;
    root.set("x", 42);
    auto session = std::make_shared<service::Session>(&root, &root);

    Pipeline pipe;
    auto* ctx = pipe.contextData();
    VE_ASSERT(schema::JsonS::toData(ctx, R"({"id":9,"op":"get","params":{"path":"x"},"extra":"leak","path":"spoofed"})"));
    Data reply; runEnvelope(session, pipe, &reply);

    VE_ASSERT_EQ(reply.get("id").toInt(), 9);
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(reply.get("data/value").toInt(), 42);
    VE_ASSERT(!reply.find("extra"));
    VE_ASSERT(!reply.find("path"));
    VE_ASSERT(!reply.find("op"));
    VE_ASSERT(!reply.find("params"));
    // Request context stays untouched.
    VE_ASSERT_EQ(ctx->get("op").toString(), std::string("get"));
    VE_ASSERT_EQ(ctx->get("extra").toString(), std::string("leak"));
}
