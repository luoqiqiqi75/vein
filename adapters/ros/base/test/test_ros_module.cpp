// ----------------------------------------------------------------------------
// test_ros_module.cpp — ve.ros backend factory, selection, tree & command tests
// ----------------------------------------------------------------------------

#include "ve_test.h"

#include "ve/ros.h"
#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/module.h"

#include <cstdlib>

using namespace ve;

namespace {

void setEnvVar(const char* key, const char* value)
{
#if defined(_WIN32)
    _putenv_s(key, value ? value : "");
#else
    if (value) setenv(key, value, 1);
    else unsetenv(key);
#endif
}

struct EnvGuard
{
    std::string key;
    bool        had_value = false;
    std::string old_value;

    explicit EnvGuard(const char* k) : key(k)
    {
#if defined(_WIN32)
        char* val = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&val, &len, k) == 0 && val) {
            had_value = true;
            old_value = val;
            std::free(val);
        }
#else
        if (const char* val = std::getenv(k)) {
            had_value = true;
            old_value = val;
        }
#endif
    }

    ~EnvGuard()
    {
        if (had_value) setEnvVar(key.c_str(), old_value.c_str());
        else setEnvVar(key.c_str(), nullptr);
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

struct BackendGuard
{
    Strings keys;

    explicit BackendGuard(Strings ks) : keys(std::move(ks)) {}
    ~BackendGuard()
    {
        for (const auto& k : keys) ros::unregisterBackend(k);
    }
};

struct MockRecord
{
    int         start_calls            = 0;
    int         stop_calls             = 0;
    int         received_domain_id     = -999;
    std::string received_node_name;
    std::string received_node_ns;
    bool        saw_service_prefix     = false;
    bool        saw_note               = false;

    ros::TopicSubscriptionConfig last_sub;
    std::string                  last_unsub;
    ros::TopicPublishRequest     last_pub;
    ros::TopicOnceRequest        last_once;
    ros::ServiceCallRequest      last_srv_call;

    std::map<std::string, std::map<std::string, Var>> params;
};

class MockBackend : public ros::Backend
{
    std::string                 _key;
    std::string                 _display_name;
    std::string                 _transport;
    int                         _priority  = 100;
    bool                        _available = true;
    bool                        _fail_start = false;
    bool                        _started   = false;
    Data*                       _runtime_d = nullptr;
    std::shared_ptr<MockRecord> _rec;

public:
    MockBackend(std::string key,
                int priority,
                bool available = true,
                std::shared_ptr<MockRecord> rec = nullptr,
                bool fail_start = false)
        : _key(std::move(key))
        , _display_name("Mock " + _key)
        , _transport("mock-ipc")
        , _priority(priority)
        , _available(available)
        , _fail_start(fail_start)
        , _rec(rec ? std::move(rec) : std::make_shared<MockRecord>())
    {}

    std::string key() const override { return _key; }
    std::string displayName() const override { return _display_name; }
    std::string transport() const override { return _transport; }
    int         priority() const override { return _priority; }
    bool        isAvailable() const override { return _available; }
    std::string summary() const override { return "Mock backend " + _key; }
    Var::DictV  details() const override
    {
        Var::DictV d;
        d["mock"] = Var(true);
        d["started"] = Var(_started);
        return d;
    }

    bool start(const Data* config_d, Data* runtime_d, std::string& error) override
    {
        ++_rec->start_calls;
        if (config_d) {
            _rec->received_domain_id = config_d->get("domain_id").toInt(-1);
            _rec->received_node_name = config_d->get("node_name").toString();
            _rec->received_node_ns   = config_d->get("node_namespace").toString();
            _rec->saw_service_prefix = config_d->find("service_prefix") != nullptr;
            _rec->saw_note           = config_d->find("note") != nullptr;
        }
        if (_fail_start) {
            error = "simulated start failure";
            return false;
        }

        _started = true;
        _runtime_d = runtime_d;
        const int dom = _rec->received_domain_id >= 0 ? _rec->received_domain_id : 0;
        const std::string ns = _rec->received_node_ns.empty() ? "/ve" : _rec->received_node_ns;
        const std::string nm = _rec->received_node_name.empty() ? "ve_mock" : _rec->received_node_name;
        runtime_d->set("domain_id", dom);
        runtime_d->set("node_full_name", ns + "/" + nm);
        return true;
    }

    void stop() override
    {
        ++_rec->stop_calls;
        _started = false;
        _runtime_d = nullptr;
    }

    bool isStarted() const override { return _started; }

    Var::ListV listNodes(const std::string& filter) const override
    {
        const Strings all = {"/talker", "/listener", "/ve/mock_node"};
        Var::ListV out;
        for (const auto& n : all) {
            if (!filter.empty() && n.find(filter) == std::string::npos) continue;
            Var::DictV item;
            item["full_name"] = Var(n);
            out.push_back(Var(std::move(item)));
        }
        return out;
    }

    Var::ListV listTopics(const std::string& filter) const override
    {
        const Strings all = {"/chatter", "/cmd_vel"};
        Var::ListV out;
        for (const auto& t : all) {
            if (!filter.empty() && t.find(filter) == std::string::npos) continue;
            Var::DictV item;
            item["name"] = Var(t);
            out.push_back(Var(std::move(item)));
        }
        return out;
    }

    Result topicInfo(const std::string& topic, Data* out) const override
    {
        out->set("name", topic);
        out->at("types")->append()->set("std_msgs/msg/String");
        out->set("publishers", 1);
        out->set("subscribers", 1);
        return Result::ok();
    }

    Result subscribeTopic(const ros::TopicSubscriptionConfig& cfg, Data* out) override
    {
        _rec->last_sub = cfg;
        Data* sub_d = _runtime_d->at("subscriptions")->at(cfg.name);
        sub_d->set("name", cfg.name);
        sub_d->set("topic", cfg.topic);
        sub_d->set("type", cfg.type.empty() ? std::string("std_msgs/msg/String") : cfg.type);
        sub_d->set("payload_format", cfg.payload_format);
        sub_d->set("qos_reliability", cfg.qos.reliability);
        sub_d->set("qos_depth", cfg.qos.depth);
        out->copy(sub_d, Data::COPY_STRICT);
        return Result::ok();
    }

    Result unsubscribeTopic(const std::string& name, Data* out) override
    {
        _rec->last_unsub = name;
        if (!_runtime_d->erase("subscriptions/" + name)) {
            return Result::fail("subscription not found: " + name);
        }
        out->set("name", name);
        out->set("unsubscribed", true);
        return Result::ok();
    }

    Result publishTopic(const ros::TopicPublishRequest& req, Data* out) override
    {
        _rec->last_pub = req;
        out->set("topic", req.topic);
        out->set("type", req.type);
        out->set("payload_format", req.payload_format);
        out->set("has_value", req.has_value);
        out->set("published", true);
        return Result::ok();
    }

    Result onceTopic(const ros::TopicOnceRequest& req, Data* out) override
    {
        _rec->last_once = req;
        out->set("topic", req.topic);
        out->set("type", req.type);
        out->set("payload_format", req.payload_format);
        out->set("timeout_ms", req.timeout_ms);
        out->set("data", "hello_once");
        return Result::ok();
    }

    Var::ListV listServices(const std::string& filter) const override
    {
        const Strings all = {"/add_two_ints", "/trigger"};
        Var::ListV out;
        for (const auto& s : all) {
            if (!filter.empty() && s.find(filter) == std::string::npos) continue;
            Var::DictV item;
            item["name"] = Var(s);
            out.push_back(Var(std::move(item)));
        }
        return out;
    }

    Result serviceInfo(const std::string& service, Data* out) const override
    {
        out->set("name", service);
        out->set("type", "example_interfaces/srv/AddTwoInts");
        return Result::ok();
    }

    Result callService(const ros::ServiceCallRequest& req, Data* out) override
    {
        _rec->last_srv_call = req;
        out->set("service", req.service);
        out->set("type", req.type.empty() ? std::string("inferred/srv/Type") : req.type);
        out->set("payload_format", req.payload_format);
        out->set("has_value", req.has_value);
        out->set("request", req.request);
        if (req.has_value && req.value.isDict()) {
            const auto& d = req.value.toDict();
            out->set("response/sum", d.value("a").toInt(0) + d.value("b").toInt(0));
        } else {
            out->set("response/ok", true);
        }
        return Result::ok();
    }

    Result listParams(const std::string& node_name, Data* out) const override
    {
        if (node_name.empty()) {
            for (const auto& [nn, _] : _rec->params) {
                out->at("nodes")->append()->set(nn);
            }
            return Result::ok();
        }
        out->set("node", node_name);
        auto it = _rec->params.find(node_name);
        if (it != _rec->params.end()) {
            for (const auto& [k, v] : it->second) {
                out->at("params")->append()->set(k);
                schema::VarS::toData(out->at("values")->at(k), v, Data::COPY_STRICT);
            }
        }
        return Result::ok();
    }

    Result getParam(const std::string& node_name, const std::string& name, Data* out) const override
    {
        auto nit = _rec->params.find(node_name);
        if (nit == _rec->params.end()) return Result::fail("node not found: " + node_name);
        auto pit = nit->second.find(name);
        if (pit == nit->second.end()) return Result::fail("param not found: " + name);
        out->set("node", node_name);
        out->set("name", name);
        schema::VarS::toData(out->at("value"), pit->second, Data::COPY_STRICT);
        return Result::ok();
    }

    Result setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out) const override
    {
        _rec->params[node_name][name] = value;
        out->set("node", node_name);
        out->set("name", name);
        out->set("success", true);
        schema::VarS::toData(out->at("value"), value, Data::COPY_STRICT);
        return Result::ok();
    }
};

std::unique_ptr<Module> createRosModule()
{
    Data* entry = module::factory().entry("ve.ros");
    VE_ASSERT(entry != nullptr);
    VE_ASSERT(entry->get().isCallable());
    VE_ASSERT_EQ(entry->get("priority").toInt(), 40);
    VE_ASSERT_EQ(version::number("ve.ros"), 1);
    return std::unique_ptr<Module>(Factory::exec<Module*>(entry->get()));
}

} // namespace

VE_TEST(ros_backend_factory_and_unregister_prunes_ancestors) {
    BackendGuard guard({"mock.ns.alpha"});

    Data* nd = ros::registerBackend(
        "mock.ns.alpha",
        []() -> ros::Backend* { return new MockBackend("mock.ns.alpha", 35); },
        {"Alpha Mock", "mock-ipc", 35, "alpha summary"});

    VE_ASSERT(nd != nullptr);
    VE_ASSERT(ros::backendFactory().has("mock.ns.alpha"));
    VE_ASSERT_EQ(nd->get("display_name").toString(), std::string("Alpha Mock"));
    VE_ASSERT_EQ(nd->get("transport").toString(), std::string("mock-ipc"));
    VE_ASSERT_EQ(nd->get("priority").toInt(), 35);
    VE_ASSERT_EQ(nd->get("summary").toString(), std::string("alpha summary"));

    ros::BackendPtr created = ros::createBackend("mock.ns.alpha");
    VE_ASSERT(created != nullptr);
    VE_ASSERT_EQ(created->key(), std::string("mock.ns.alpha"));

    VE_ASSERT(ros::unregisterBackend("mock.ns.alpha"));
    VE_ASSERT(!ros::backendFactory().has("mock.ns.alpha"));
    VE_ASSERT(ros::backendFactory().data()->find("mock") == nullptr);
    VE_ASSERT(ros::createBackend("mock.ns.alpha") == nullptr);
}

VE_TEST(ros_module_priority_selection_ignores_fastdds_env_and_skips_unavailable) {
    EnvGuard g_backend("VE_ROS_BACKEND");
    EnvGuard g_fastdds("FASTRTPS_DEFAULT_PROFILES_FILE");
    setEnvVar("VE_ROS_BACKEND", nullptr);
    setEnvVar("FASTRTPS_DEFAULT_PROFILES_FILE", "/tmp/nonexistent_fastdds.xml");

    TreeCleanupGuard tree_guard({"ve/ros"});
    BackendGuard backend_guard({"mock.low", "mock.unavail", "mock.high"});
    data::root()->erase("ve/ros");

    auto low_rec = std::make_shared<MockRecord>();
    auto unavail_rec = std::make_shared<MockRecord>();
    auto high_rec = std::make_shared<MockRecord>();

    // Register low priority (80) FIRST, unavailable (5) SECOND, high priority (20) THIRD.
    ros::registerBackend(
        "mock.low",
        [low_rec]() -> ros::Backend* { return new MockBackend("mock.low", 80, true, low_rec); },
        {"Low", "mock", 80, "low priority"});
    ros::registerBackend(
        "mock.unavail",
        [unavail_rec]() -> ros::Backend* { return new MockBackend("mock.unavail", 5, false, unavail_rec); },
        {"Unavail", "mock", 5, "unavailable"});
    ros::registerBackend(
        "mock.high",
        [high_rec]() -> ros::Backend* { return new MockBackend("mock.high", 20, true, high_rec); },
        {"High", "mock", 20, "high priority"});

    {
        auto mod = createRosModule();
        mod->exeState<Module::INIT>();
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("init"));
        VE_ASSERT(ros::activeBackend() == nullptr);
        VE_ASSERT(asset::mounted("ve/factory/cmd/ros"));

        mod->exeState<Module::PREPARE>();

        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("ready"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string("mock.high"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_error").toString(), std::string(""));
        VE_ASSERT(ros::activeBackend() != nullptr);
        VE_ASSERT_EQ(ros::activeBackend()->key(), std::string("mock.high"));
        VE_ASSERT_EQ(high_rec->start_calls, 1);
        VE_ASSERT_EQ(low_rec->start_calls, 0);
        VE_ASSERT_EQ(unavail_rec->start_calls, 0);

        mod->exeState<Module::DEINIT>();

        VE_ASSERT_EQ(high_rec->stop_calls, 1);
        VE_ASSERT(ros::activeBackend() == nullptr);
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("stopped"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string(""));
        VE_ASSERT(!command::factory().has("ros.info"));
        VE_ASSERT(command::factory().data()->find("ros") == nullptr);
        VE_ASSERT(!asset::mounted("ve/factory/cmd/ros"));
    }
}

VE_TEST(ros_module_config_and_env_backend_override_and_error_handling) {
    EnvGuard g_backend("VE_ROS_BACKEND");
    TreeCleanupGuard tree_guard({"ve/ros"});
    BackendGuard backend_guard({"mock.fast", "mock.alt"});

    ros::registerBackend(
        "mock.fast",
        []() -> ros::Backend* { return new MockBackend("mock.fast", 10); },
        {"Fast", "mock", 10, "fast"});
    ros::registerBackend(
        "mock.alt",
        []() -> ros::Backend* { return new MockBackend("mock.alt", 90); },
        {"Alt", "mock", 90, "alt"});

    // 1. VE_ROS_BACKEND override selects mock.alt even though mock.fast has lower priority number.
    data::root()->erase("ve/ros");
    setEnvVar("VE_ROS_BACKEND", "mock.alt");
    {
        auto mod = createRosModule();
        mod->exeState<Module::INIT>();
        mod->exeState<Module::PREPARE>();
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("ready"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string("mock.alt"));
        mod->exeState<Module::DEINIT>();
    }

    // 2. Explicit config/backend overrides VE_ROS_BACKEND.
    data::root()->erase("ve/ros");
    data::root()->set("ve/ros/config/backend", "mock.fast");
    {
        auto mod = createRosModule();
        mod->exeState<Module::INIT>();
        mod->exeState<Module::PREPARE>();
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("ready"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string("mock.fast"));
        mod->exeState<Module::DEINIT>();
    }

    // 3. Unknown explicit backend sets error state cleanly without crashing.
    data::root()->erase("ve/ros");
    data::root()->set("ve/ros/config/backend", "mock.missing");
    {
        auto mod = createRosModule();
        mod->exeState<Module::INIT>();
        mod->exeState<Module::PREPARE>();
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("error"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string(""));
        VE_ASSERT(!data::root()->get("ve/ros/runtime/last_error").toString().empty());
        VE_ASSERT(ros::activeBackend() == nullptr);

        auto info_cmd = command::create("ros.info");
        info_cmd.run();
        VE_ASSERT(info_cmd.result().isSuccess());
        VE_ASSERT_EQ(info_cmd.outputData()->get("state").toString(), std::string("error"));

        auto list_cmd = command::create("ros.node.list");
        list_cmd.run();
        VE_ASSERT(list_cmd.result().isError());

        mod->exeState<Module::DEINIT>();
    }
}

VE_TEST(ros_module_config_forwarding_and_single_canonical_tree) {
    EnvGuard g_backend("VE_ROS_BACKEND");
    setEnvVar("VE_ROS_BACKEND", nullptr);

    TreeCleanupGuard tree_guard({"ve/ros"});
    BackendGuard backend_guard({"mock.cfg"});
    data::root()->erase("ve/ros");

    data::root()->set("ve/ros/config/domain_id", 42);
    data::root()->set("ve/ros/config/node_name", "ve_test_node");
    data::root()->set("ve/ros/config/node_namespace", "/robot");

    auto rec = std::make_shared<MockRecord>();
    ros::registerBackend(
        "mock.cfg",
        [rec]() -> ros::Backend* { return new MockBackend("mock.cfg", 15, true, rec); },
        {"Cfg", "mock", 15, "config check"});

    auto mod = createRosModule();
    mod->exeState<Module::INIT>();
    mod->exeState<Module::PREPARE>();

    VE_ASSERT_EQ(rec->received_domain_id, 42);
    VE_ASSERT_EQ(rec->received_node_name, std::string("ve_test_node"));
    VE_ASSERT_EQ(rec->received_node_ns, std::string("/robot"));
    VE_ASSERT(!rec->saw_service_prefix);
    VE_ASSERT(!rec->saw_note);

    Data* ros_d = data::root()->find("ve/ros");
    VE_ASSERT(ros_d != nullptr);
    const Strings top_keys = ros_d->childNames();
    VE_ASSERT_EQ(top_keys.size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(top_keys[0], std::string("config"));
    VE_ASSERT_EQ(top_keys[1], std::string("runtime"));

    VE_ASSERT(ros_d->find("config/service_prefix") == nullptr);
    VE_ASSERT(ros_d->find("config/note") == nullptr);
    VE_ASSERT(ros_d->find("nodes") == nullptr);
    VE_ASSERT(ros_d->find("topics") == nullptr);
    VE_ASSERT(ros_d->find("services") == nullptr);
    VE_ASSERT(ros_d->find("subscriptions") == nullptr);
    VE_ASSERT(ros_d->find("state") == nullptr);
    VE_ASSERT(ros_d->find("params") == nullptr);

    VE_ASSERT_EQ(ros_d->get("runtime/domain_id").toInt(), 42);
    VE_ASSERT_EQ(ros_d->get("runtime/node_full_name").toString(), std::string("/robot/ve_test_node"));

    mod->exeState<Module::DEINIT>();
}

VE_TEST(ros_module_all_commands_and_schemas) {
    EnvGuard g_backend("VE_ROS_BACKEND");
    setEnvVar("VE_ROS_BACKEND", nullptr);

    TreeCleanupGuard tree_guard({"ve/ros"});
    BackendGuard backend_guard({"mock.primary", "mock.secondary"});
    data::root()->erase("ve/ros");

    auto rec = std::make_shared<MockRecord>();
    rec->params["/talker"]["rate"] = Var(10);
    rec->params["/talker"]["label"] = Var("default");

    ros::registerBackend(
        "mock.primary",
        [rec]() -> ros::Backend* { return new MockBackend("mock.primary", 20, true, rec); },
        {"Primary Mock", "mock-ipc", 20, "primary mock backend"});
    ros::registerBackend(
        "mock.secondary",
        []() -> ros::Backend* { return new MockBackend("mock.secondary", 80, true); },
        {"Secondary Mock", "mock-alt", 80, "secondary mock backend"});

    auto mod = createRosModule();
    mod->exeState<Module::INIT>();
    mod->exeState<Module::PREPARE>();

    // --- Mounted JSON Schema instruction checks ---
    VE_ASSERT(asset::mounted("ve/factory/cmd/ros"));
    Data ros_instr;
    VE_ASSERT(command::instruction(command::factory(), "ros", &ros_instr));
    VE_ASSERT_EQ(ros_instr.get("description").toString(), std::string("ROS 1 / ROS 2 integration commands."));

    for (const char* list_cmd_name : {"ros.node.list", "ros.topic.list", "ros.service.list", "ros.param.list"}) {
        Data instr;
        VE_ASSERT(command::instruction(command::factory(), list_cmd_name, &instr));
        VE_ASSERT_EQ(instr.get("output_schema/type").toString(), std::string("array"));
        VE_ASSERT_EQ(instr.get("output_schema/items/type").toString(), std::string("string"));
    }

    Data once_instr;
    VE_ASSERT(command::instruction(command::factory(), "ros.topic.once", &once_instr));
    const Strings once_props = once_instr.find("input_schema/properties")->childNames();
    VE_ASSERT_EQ(once_props.size(), static_cast<std::size_t>(9));
    VE_ASSERT_EQ(once_props[0], std::string("topic"));
    VE_ASSERT_EQ(once_props[1], std::string("type"));
    VE_ASSERT_EQ(once_props[2], std::string("payload_format"));
    VE_ASSERT_EQ(once_props[3], std::string("timeout_ms"));
    VE_ASSERT_EQ(once_props[4], std::string("target_node"));
    VE_ASSERT(once_instr.find("input_schema/properties/payload_format/enum") != nullptr);
    VE_ASSERT(once_instr.find("input_schema/properties/qos_reliability/enum") != nullptr);

    Data srv_call_instr;
    VE_ASSERT(command::instruction(command::factory(), "ros.service.call", &srv_call_instr));
    const Strings srv_props = srv_call_instr.find("input_schema/properties")->childNames();
    VE_ASSERT_EQ(srv_props[0], std::string("service"));
    VE_ASSERT_EQ(srv_props[1], std::string("request"));
    VE_ASSERT_EQ(srv_props[2], std::string("type"));
    const Strings srv_req = srv_call_instr.find("input_schema/required")->toStrings();
    VE_ASSERT_EQ(srv_req.size(), static_cast<std::size_t>(1));
    VE_ASSERT_EQ(srv_req[0], std::string("service"));

    // --- CLI token binding on ros.topic.once without heuristics ---
    {
        Data bound_in;
        std::string bind_err;
        VE_ASSERT(command::bind(
            command::factory(),
            "ros.topic.once",
            {"/chatter", "std_msgs/msg/String", "yaml", "1500", "ve/ros/runtime/messages/chatter"},
            &bound_in,
            &bind_err));
        VE_ASSERT_EQ(bound_in.get("topic").toString(), std::string("/chatter"));
        VE_ASSERT_EQ(bound_in.get("type").toString(), std::string("std_msgs/msg/String"));
        VE_ASSERT_EQ(bound_in.get("payload_format").toString(), std::string("yaml"));
        VE_ASSERT_EQ(bound_in.get("timeout_ms").toInt(), 1500);
        VE_ASSERT_EQ(bound_in.get("target_node").toString(), std::string("ve/ros/runtime/messages/chatter"));

        auto once_cmd = command::create("ros.topic.once", nullptr, &bound_in);
        once_cmd.run();
        VE_ASSERT(once_cmd.result().isSuccess());
        VE_ASSERT_EQ(rec->last_once.topic, std::string("/chatter"));
        VE_ASSERT_EQ(rec->last_once.type, std::string("std_msgs/msg/String"));
        VE_ASSERT_EQ(rec->last_once.payload_format, std::string("yaml"));
        VE_ASSERT_EQ(rec->last_once.timeout_ms, 1500);
        VE_ASSERT_EQ(rec->last_once.target_node, std::string("ve/ros/runtime/messages/chatter"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_once/data").toString(), std::string("hello_once"));
    }

    // Invalid timeout_ms on ros.topic.once must fail cleanly.
    {
        auto bad_once = command::create("ros.topic.once");
        bad_once.inputData()->set("topic", "/chatter");
        bad_once.inputData()->set("timeout_ms", 0);
        bad_once.run();
        VE_ASSERT(bad_once.result().isError());
    }

    // --- ros.info / ros.env / ros.backend.list / ros.backend.info / ros.runtime.refresh ---
    {
        auto c = command::create("ros.info");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT_EQ(c.outputData()->get("state").toString(), std::string("ready"));
        VE_ASSERT_EQ(c.outputData()->get("backend").toString(), std::string("mock.primary"));
        VE_ASSERT_EQ(c.outputData()->get("node_count").toInt(), 3);
        VE_ASSERT_EQ(c.outputData()->get("topic_count").toInt(), 2);
        VE_ASSERT_EQ(c.outputData()->get("service_count").toInt(), 2);
        VE_ASSERT_EQ(c.outputData()->get("subscription_count").toInt(), 0);
    }
    {
        auto c = command::create("ros.env");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT(c.outputData()->find("ROS_DOMAIN_ID") != nullptr);
        VE_ASSERT(c.outputData()->find("VE_ROS_BACKEND") != nullptr);
    }
    {
        auto c = command::create("ros.backend.list");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT(c.outputData()->find("mock.primary") != nullptr);
        VE_ASSERT(c.outputData()->find("mock.secondary") != nullptr);
        VE_ASSERT_EQ(c.outputData()->get("mock.primary/started").toBool(false), true);
        VE_ASSERT_EQ(c.outputData()->get("mock.secondary/started").toBool(true), false);
    }
    {
        auto c_def = command::create("ros.backend.info");
        c_def.run();
        VE_ASSERT(c_def.result().isSuccess());
        VE_ASSERT_EQ(c_def.outputData()->get("key").toString(), std::string("mock.primary"));

        auto c_sec = command::create("ros.backend.info");
        c_sec.inputData()->set("key", "mock.secondary");
        c_sec.run();
        VE_ASSERT(c_sec.result().isSuccess());
        VE_ASSERT_EQ(c_sec.outputData()->get("key").toString(), std::string("mock.secondary"));
        VE_ASSERT_EQ(c_sec.outputData()->get("started").toBool(true), false);
    }
    {
        auto c = command::create("ros.runtime.refresh");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT_EQ(c.outputData()->get("node_count").toInt(), 3);
    }

    // --- ros.node.list / ros.topic.list / ros.topic.info ---
    {
        auto c = command::create("ros.node.list");
        c.inputData()->set("filter", "talk");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT_EQ(c.outputData()->count(), 1);
        VE_ASSERT_EQ(c.outputData()->get(0).toString(), std::string("/talker"));
    }
    {
        auto c = command::create("ros.topic.list");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT_EQ(c.outputData()->count(), 2);
        VE_ASSERT_EQ(c.outputData()->get(0).toString(), std::string("/chatter"));
    }
    {
        auto c = command::create("ros.topic.info");
        c.inputData()->set("name", "/chatter");
        c.run();
        VE_ASSERT(c.result().isSuccess());
        VE_ASSERT_EQ(c.outputData()->get("name").toString(), std::string("/chatter"));
    }

    // --- ros.topic.subscribe / unsubscribe ---
    {
        auto sub = command::create("ros.topic.subscribe");
        sub.inputData()->set("name", "chatter_sub");
        sub.inputData()->set("topic", "/chatter");
        sub.inputData()->set("qos_reliability", "best_effort");
        sub.inputData()->set("qos_depth", 5);
        sub.run();
        VE_ASSERT(sub.result().isSuccess());
        VE_ASSERT_EQ(rec->last_sub.qos.reliability, std::string("best_effort"));
        VE_ASSERT_EQ(rec->last_sub.qos.depth, 5);
        VE_ASSERT(data::root()->find("ve/ros/runtime/subscriptions/chatter_sub") != nullptr);
        VE_ASSERT(data::root()->find("ve/ros/subscriptions") == nullptr);

        auto info = command::create("ros.info");
        info.run();
        VE_ASSERT_EQ(info.outputData()->get("subscription_count").toInt(), 1);

        auto unsub = command::create("ros.topic.unsubscribe");
        unsub.inputData()->set("name", "chatter_sub");
        unsub.run();
        VE_ASSERT(unsub.result().isSuccess());
        VE_ASSERT(data::root()->find("ve/ros/runtime/subscriptions/chatter_sub") == nullptr);
    }

    // --- ros.topic.publish (YAML string + structured JSON object) ---
    {
        auto pub_yaml = command::create("ros.topic.publish");
        pub_yaml.inputData()->set("topic", "/chatter");
        pub_yaml.inputData()->set("payload", "{data: hi}");
        pub_yaml.run();
        VE_ASSERT(pub_yaml.result().isSuccess());
        VE_ASSERT(!rec->last_pub.has_value);
        VE_ASSERT_EQ(rec->last_pub.payload, std::string("{data: hi}"));
        VE_ASSERT_EQ(rec->last_pub.payload_format, std::string("yaml"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_publish/topic").toString(), std::string("/chatter"));

        auto pub_obj = command::create("ros.topic.publish");
        pub_obj.inputData()->set("topic", "/cmd_vel");
        pub_obj.inputData()->set("payload/linear/x", 1.5);
        pub_obj.run();
        VE_ASSERT(pub_obj.result().isSuccess());
        VE_ASSERT(rec->last_pub.has_value);
        VE_ASSERT_EQ(rec->last_pub.payload_format, std::string("var"));
        VE_ASSERT(rec->last_pub.value.isDict());
        VE_ASSERT_NEAR(rec->last_pub.value.toDict().value("linear").toDict().value("x").toDouble(), 1.5, 1e-9);
    }

    // --- ros.service.list / info / call (optional type + optional/structured request) ---
    {
        auto slist = command::create("ros.service.list");
        slist.run();
        VE_ASSERT(slist.result().isSuccess());
        VE_ASSERT_EQ(slist.outputData()->count(), 2);

        auto sinfo = command::create("ros.service.info");
        sinfo.inputData()->set("name", "/add_two_ints");
        sinfo.run();
        VE_ASSERT(sinfo.result().isSuccess());
        VE_ASSERT_EQ(sinfo.outputData()->get("type").toString(), std::string("example_interfaces/srv/AddTwoInts"));

        // Omitted type and omitted request -> defaults request to "{}"
        Data bound_empty_srv;
        std::string srv_bind_err;
        VE_ASSERT(command::bind(command::factory(), "ros.service.call", {"/trigger"}, &bound_empty_srv, &srv_bind_err));
        auto call_empty = command::create("ros.service.call", nullptr, &bound_empty_srv);
        call_empty.run();
        VE_ASSERT(call_empty.result().isSuccess());
        VE_ASSERT_EQ(rec->last_srv_call.type, std::string(""));
        VE_ASSERT(!rec->last_srv_call.has_value);
        VE_ASSERT_EQ(rec->last_srv_call.request, std::string("{}"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_service_call/service").toString(), std::string("/trigger"));

        // CLI bind with positional request and omitted type
        Data bound_yaml_srv;
        VE_ASSERT(command::bind(command::factory(), "ros.service.call", {"/add_two_ints", "{a: 3, b: 4}"}, &bound_yaml_srv, &srv_bind_err));
        auto call_yaml = command::create("ros.service.call", nullptr, &bound_yaml_srv);
        call_yaml.run();
        VE_ASSERT(call_yaml.result().isSuccess());
        VE_ASSERT(!rec->last_srv_call.has_value);
        VE_ASSERT_EQ(rec->last_srv_call.request, std::string("{a: 3, b: 4}"));
        VE_ASSERT_EQ(rec->last_srv_call.type, std::string(""));

        // Structured JSON object request with omitted type
        auto call_obj = command::create("ros.service.call");
        call_obj.inputData()->set("service", "/add_two_ints");
        call_obj.inputData()->set("request/a", 10);
        call_obj.inputData()->set("request/b", 20);
        call_obj.run();
        VE_ASSERT(call_obj.result().isSuccess());
        VE_ASSERT(rec->last_srv_call.has_value);
        VE_ASSERT_EQ(rec->last_srv_call.payload_format, std::string("var"));
        VE_ASSERT_EQ(rec->last_srv_call.type, std::string(""));
        VE_ASSERT_EQ(call_obj.outputData()->get("response/sum").toInt(), 30);
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_service_call/response/sum").toInt(), 30);
    }

    // --- ros.param.list / get / set (mirrored strictly under runtime/params) ---
    {
        auto plist_nodes = command::create("ros.param.list");
        plist_nodes.run();
        VE_ASSERT(plist_nodes.result().isSuccess());
        VE_ASSERT_EQ(plist_nodes.outputData()->count(), 1);
        VE_ASSERT_EQ(plist_nodes.outputData()->get(0).toString(), std::string("/talker"));

        auto plist_vals = command::create("ros.param.list");
        plist_vals.inputData()->set("node", "/talker");
        plist_vals.run();
        VE_ASSERT(plist_vals.result().isSuccess());
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/talker/rate").toInt(), 10);
        VE_ASSERT(data::root()->find("ve/ros/params") == nullptr);

        auto pget = command::create("ros.param.get");
        pget.inputData()->set("node", "/talker");
        pget.inputData()->set("name", "label");
        pget.run();
        VE_ASSERT(pget.result().isSuccess());
        VE_ASSERT_EQ(pget.outputData()->get("value").toString(), std::string("default"));
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/talker/label").toString(), std::string("default"));

        auto pset = command::create("ros.param.set");
        pset.inputData()->set("node", "/talker");
        pset.inputData()->set("name", "rate");
        pset.inputData()->set("value", "42");
        pset.run();
        VE_ASSERT(pset.result().isSuccess());
        VE_ASSERT_EQ(rec->params["/talker"]["rate"].toInt(), 42);
        VE_ASSERT(rec->params["/talker"]["rate"].isInt());
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/talker/rate").toInt(), 42);

        auto pset_list = command::create("ros.param.set");
        pset_list.inputData()->set("node", "/talker");
        pset_list.inputData()->set("name", "gains");
        pset_list.inputData()->at("value")->append()->set(1);
        pset_list.inputData()->at("value")->append()->set(2);
        pset_list.run();
        VE_ASSERT(pset_list.result().isSuccess());
        VE_ASSERT(rec->params["/talker"]["gains"].isList());
        VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/talker/gains/#1").toInt(), 2);
        VE_ASSERT(data::root()->find("ve/ros/params") == nullptr);
    }

    // After all 18 commands, /ve/ros MUST still have strictly {config, runtime} only!
    const Strings final_top = data::root()->find("ve/ros")->childNames();
    VE_ASSERT_EQ(final_top.size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(final_top[0], std::string("config"));
    VE_ASSERT_EQ(final_top[1], std::string("runtime"));

    mod->exeState<Module::DEINIT>();
    VE_ASSERT(!asset::mounted("ve/factory/cmd/ros"));
    VE_ASSERT(!command::factory().has("ros.info"));
    VE_ASSERT(!command::factory().has("ros.param.set"));
    VE_ASSERT(command::factory().data()->find("ros") == nullptr);
}
