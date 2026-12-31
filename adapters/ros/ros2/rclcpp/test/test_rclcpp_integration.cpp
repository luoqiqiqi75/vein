// ----------------------------------------------------------------------------
// test_rclcpp_integration.cpp — Live ROS 2 integration tests for ve.ros2.rclcpp
// ----------------------------------------------------------------------------

#include "ve_test.h"

#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/data.h"
#include "ve/core/module.h"
#include "ve/ros2/rclcpp.h"

#include <rcl_interfaces/msg/log.hpp>

using namespace ve;

namespace {

constexpr int TEST_DOMAIN_ID = 73;

Result runCmd(const std::string& key,
              const std::function<void(Data*)>& fill_in = {},
              Data* out_copy = nullptr)
{
    auto cmd = command::create(key);
    if (!cmd.valid())
        return Result::fail("command not found: " + key);
    if (fill_in)
        fill_in(cmd.inputData());
    cmd.run();
    if (out_copy)
        out_copy->copy(cmd.outputData(), Data::COPY_STRICT);
    return cmd.result();
}

bool dataListContains(const Data* list_d, const std::string& expected)
{
    if (!list_d) return false;
    for (const Data* child : *list_d) {
        if (child->getString() == expected)
            return true;
    }
    return false;
}

struct PeerNodeGuard
{
    ::rclcpp::Node::SharedPtr peer;
    ::rclcpp::executors::SingleThreadedExecutor::SharedPtr exec;
    std::thread spin_thread;

    void start(const ::rclcpp::Context::SharedPtr& ctx)
    {
        ::rclcpp::NodeOptions opts;
        opts.context(ctx);
        opts.start_parameter_services(true);
        peer = std::make_shared<::rclcpp::Node>("ve_peer_node", "/ve_test_ns", opts);
        peer->declare_parameter("gain", 1.5);
        peer->declare_parameter("label", std::string("init"));
        peer->declare_parameter("enabled", true);

        ::rclcpp::ExecutorOptions exec_opts;
        exec_opts.context = ctx;
        exec = std::make_shared<::rclcpp::executors::SingleThreadedExecutor>(exec_opts);
        exec->add_node(peer);
        auto local_exec = exec;
        spin_thread = std::thread([local_exec]() {
            try {
                local_exec->spin();
            } catch (...) {
            }
        });
    }

    void stop()
    {
        if (exec) exec->cancel();
        if (spin_thread.joinable()) spin_thread.join();
        if (exec && peer) {
            try {
                exec->remove_node(peer);
            } catch (...) {
            }
        }
        exec.reset();
        peer.reset();
    }

    ~PeerNodeGuard() { stop(); }
};

} // namespace

VE_TEST(rclcpp_bridge_helpers_qos_and_parameters) {
    ros::QosProfile profile;
    profile.reliability = "best_effort";
    profile.durability = "transient_local";
    profile.history = "keep_last";
    profile.depth = 5;

    const auto qos = ros2::toRclcppQos(profile);
    const auto rmw_qos = qos.get_rmw_qos_profile();
    VE_ASSERT(rmw_qos.reliability == RMW_QOS_POLICY_RELIABILITY_BEST_EFFORT);
    VE_ASSERT(rmw_qos.durability == RMW_QOS_POLICY_DURABILITY_TRANSIENT_LOCAL);
    VE_ASSERT(rmw_qos.history == RMW_QOS_POLICY_HISTORY_KEEP_LAST);
    VE_ASSERT_EQ(rmw_qos.depth, static_cast<std::size_t>(5));

    ::rclcpp::ParameterValue param_val;
    std::string error;
    VE_ASSERT(ros2::varToParameterValue(Var(static_cast<int64_t>(42)), param_val, error));
    VE_ASSERT_EQ(ros2::parameterValueToVar(param_val).toInt64(), static_cast<int64_t>(42));

    Var::ListV str_list{Var("alpha"), Var("beta")};
    VE_ASSERT(ros2::varToParameterValue(Var(str_list), param_val, error));
    const Var roundtrip = ros2::parameterValueToVar(param_val);
    VE_ASSERT(roundtrip.isList());
    VE_ASSERT_EQ(roundtrip.toList().size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(roundtrip.toList()[0].toString(), std::string("alpha"));
    VE_ASSERT_EQ(roundtrip.toList()[1].toString(), std::string("beta"));

    Var::ListV mixed_bad{Var(1), Var("oops")};
    VE_ASSERT(!ros2::varToParameterValue(Var(mixed_bad), param_val, error));
}

VE_TEST(rclcpp_live_lifecycle_pubsub_params_and_services) {
    Data* rclcpp_entry = module::factory().entry("ve.ros2.rclcpp");
    Data* ros_entry = module::factory().entry("ve.ros");
    VE_ASSERT(rclcpp_entry != nullptr);
    VE_ASSERT(ros_entry != nullptr);
    if (!rclcpp_entry || !ros_entry) return;

    VE_ASSERT_EQ(rclcpp_entry->get("priority").toInt(), 35);
    VE_ASSERT_EQ(ros_entry->get("priority").toInt(), 40);

    data::root()->erase("ve/ros");
    data::root()->erase("ve/ros2");

    data::root()->set("ve/ros/config/domain_id", TEST_DOMAIN_ID);
    data::root()->set("ve/ros/config/node_name", "ve_test_node");
    data::root()->set("ve/ros/config/node_namespace", "/ve_test_ns");

    std::unique_ptr<Module> rclcpp_mod(Factory::exec<Module*>(rclcpp_entry->get()));
    std::unique_ptr<Module> ros_mod(Factory::exec<Module*>(ros_entry->get()));
    VE_ASSERT(rclcpp_mod != nullptr);
    VE_ASSERT(ros_mod != nullptr);
    if (!rclcpp_mod || !ros_mod) return;

    // 1. Module lifecycle: INIT (ve.ros2.rclcpp priority 35 -> ve.ros priority 40)
    rclcpp_mod->exeState<Module::INIT>();
    Data* backend_entry = data::root()->find("ve/factory/ros.backend/ros2/rclcpp");
    VE_ASSERT(backend_entry != nullptr);
    VE_ASSERT(backend_entry && backend_entry->get().isCallable());
    VE_ASSERT_EQ(data::root()->get("ve/ros2/rclcpp/runtime/registered").toBool(false), true);

    ros_mod->exeState<Module::INIT>();
    VE_ASSERT(asset::mounted("ve/factory/cmd/ros"));

    rclcpp_mod->exeState<Module::PREPARE>();
    ros_mod->exeState<Module::PREPARE>();
    ros_mod->exeState<Module::READY>();
    rclcpp_mod->exeState<Module::READY>();

    VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/state").toString(), std::string("ready"));
    VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/backend").toString(), std::string("ros2.rclcpp"));
    VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/domain_id").toInt(-1), TEST_DOMAIN_ID);
    VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/node_full_name").toString(),
                 std::string("/ve_test_ns/ve_test_node"));

    auto live_ctx = ros2::context();
    auto live_node = ros2::node();
    auto live_exec = ros2::executor();
    VE_ASSERT(live_ctx != nullptr);
    VE_ASSERT(live_node != nullptr);
    VE_ASSERT(live_exec != nullptr);
    if (!live_ctx || !live_node || !live_exec) return;

    VE_ASSERT_EQ(static_cast<int>(live_ctx->get_domain_id()), TEST_DOMAIN_ID);
    VE_ASSERT_EQ(std::string(live_node->get_fully_qualified_name()),
                 std::string("/ve_test_ns/ve_test_node"));

    {
        PeerNodeGuard peer_guard;
        peer_guard.start(live_ctx);

        // Wait until peer node is visible on the ROS graph (and verify own helper node is hidden).
        VE_ASSERT(VE_WAIT([&]() {
            Data out;
            if (!runCmd("ros.node.list", {}, &out)) return false;
            return dataListContains(&out, "/ve_test_ns/ve_peer_node")
                && !dataListContains(&out, "/ve_test_ns/ve_test_node");
        }, 5000));

#if defined(VE_ROS_HAS_GENERIC_PUBSUB) && defined(VE_ROS_HAS_DYNAMIC_TYPESUPPORT)
        // 2. Live topic subscribe + publish (YAML string & structured JSON/Var) + once + unsubscribe
        {
            Data sub_out;
            Result sub_res = runCmd("ros.topic.subscribe", [](Data* in) {
                in->set("name", "log_sub");
                in->set("topic", "/ve_test/log_stream");
                in->set("type", "rcl_interfaces/msg/Log");
                in->set("payload_format", "yaml");
                in->set("qos_reliability", "reliable");
                in->set("qos_durability", "transient_local");
            }, &sub_out);
            VE_ASSERT(sub_res.isSuccess());
            VE_ASSERT_EQ(sub_out.get("messages_rx").toInt64(-1), static_cast<int64_t>(0));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/subscriptions/log_sub/topic").toString(),
                         std::string("/ve_test/log_stream"));

            // Publish #1: YAML string payload
            Result pub1 = runCmd("ros.topic.publish", [](Data* in) {
                in->set("topic", "/ve_test/log_stream");
                in->set("type", "rcl_interfaces/msg/Log");
                in->set("payload", "{level: 20, name: 'yaml_src', msg: 'hello_yaml', line: 42}");
                in->set("qos_reliability", "reliable");
                in->set("qos_durability", "transient_local");
            });
            VE_ASSERT(pub1.isSuccess());

            VE_ASSERT(VE_WAIT([]() {
                return data::root()->get("ve/ros/runtime/subscriptions/log_sub/messages_rx").toInt64(0) >= 1
                    && data::root()->get("ve/ros/runtime/messages/log_sub/value/msg").toString() == "hello_yaml";
            }, 5000));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/messages/log_sub/value/level").toInt64(-1),
                         static_cast<int64_t>(20));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/messages/log_sub/value/line").toInt64(-1),
                         static_cast<int64_t>(42));

            // Publish #2: structured JSON/Var object payload
            Result pub2 = runCmd("ros.topic.publish", [](Data* in) {
                in->set("topic", "/ve_test/log_stream");
                in->set("type", "rcl_interfaces/msg/Log");
                in->set("qos_reliability", "reliable");
                in->set("qos_durability", "transient_local");
                in->set("payload/level", 30);
                in->set("payload/name", "var_src");
                in->set("payload/msg", "hello_var");
                in->set("payload/line", 99);
            });
            VE_ASSERT(pub2.isSuccess());

            VE_ASSERT(VE_WAIT([]() {
                return data::root()->get("ve/ros/runtime/subscriptions/log_sub/messages_rx").toInt64(0) >= 2
                    && data::root()->get("ve/ros/runtime/messages/log_sub/value/msg").toString() == "hello_var";
            }, 5000));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/messages/log_sub/value/level").toInt64(-1),
                         static_cast<int64_t>(30));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/messages/log_sub/value/line").toInt64(-1),
                         static_cast<int64_t>(99));

            // Invalid YAML must fail cleanly rather than publishing an empty message
            Result bad_pub = runCmd("ros.topic.publish", [](Data* in) {
                in->set("topic", "/ve_test/log_stream");
                in->set("type", "rcl_interfaces/msg/Log");
                in->set("payload", "{level: [unterminated");
            });
            VE_ASSERT(!bad_pub.isSuccess());

            // Unsubscribe erases ve/ros/runtime/subscriptions/log_sub cleanly
            Result unsub_res = runCmd("ros.topic.unsubscribe", [](Data* in) {
                in->set("name", "log_sub");
            });
            VE_ASSERT(unsub_res.isSuccess());
            VE_ASSERT(data::root()->find("ve/ros/runtime/subscriptions/log_sub") == nullptr);
        }

        // ros.topic.once with type auto-inference
        {
            auto peer_pub = peer_guard.peer->create_publisher<rcl_interfaces::msg::Log>(
                "/ve_test/once_log",
                ::rclcpp::QoS(1).reliable().transient_local());

            rcl_interfaces::msg::Log log_msg;
            log_msg.level = 40;
            log_msg.name = "peer_node";
            log_msg.msg = "once_payload";
            log_msg.line = 7;
            peer_pub->publish(log_msg);

            VE_ASSERT(VE_WAIT([&]() {
                const auto topics = live_node->get_topic_names_and_types();
                return topics.find("/ve_test/once_log") != topics.end();
            }, 5000));

            Data once_out;
            Result once_res = runCmd("ros.topic.once", [](Data* in) {
                in->set("topic", "/ve_test/once_log");
                in->set("qos_reliability", "reliable");
                in->set("qos_durability", "transient_local");
                in->set("timeout_ms", 3000);
            }, &once_out);
            VE_ASSERT(once_res.isSuccess());
            VE_ASSERT_EQ(once_out.get("type").toString(), std::string("rcl_interfaces/msg/Log"));
            VE_ASSERT_EQ(once_out.get("value/msg").toString(), std::string("once_payload"));
            VE_ASSERT_EQ(once_out.get("value/level").toInt64(-1), static_cast<int64_t>(40));
            VE_ASSERT_EQ(once_out.get("value/line").toInt64(-1), static_cast<int64_t>(7));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_once/value/msg").toString(),
                         std::string("once_payload"));
        }
#endif // VE_ROS_HAS_GENERIC_PUBSUB && VE_ROS_HAS_DYNAMIC_TYPESUPPORT

        // 3. Live parameter list / get / set against peer node
        VE_ASSERT(VE_WAIT([&]() {
            const auto services = live_node->get_service_names_and_types();
            return services.find("/ve_test_ns/ve_peer_node/list_parameters") != services.end()
                && services.find("/ve_test_ns/ve_peer_node/get_parameters") != services.end();
        }, 5000));

        {
            Data nodes_out;
            VE_ASSERT(runCmd("ros.param.list", {}, &nodes_out).isSuccess());
            VE_ASSERT(dataListContains(&nodes_out, "/ve_test_ns/ve_peer_node"));

            Data params_out;
            VE_ASSERT(runCmd("ros.param.list", [](Data* in) {
                in->set("node", "/ve_test_ns/ve_peer_node");
            }, &params_out).isSuccess());
            VE_ASSERT(dataListContains(&params_out, "/ve_test_ns/ve_peer_node/gain"));
            VE_ASSERT(dataListContains(&params_out, "/ve_test_ns/ve_peer_node/label"));
            VE_ASSERT_NEAR(data::root()->get("ve/ros/runtime/params/ve_test_ns/ve_peer_node/gain").toDouble(),
                           1.5, 1e-6);
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/ve_test_ns/ve_peer_node/label").toString(),
                         std::string("init"));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/ve_test_ns/ve_peer_node/enabled").toBool(false),
                         true);

            Data get_out;
            VE_ASSERT(runCmd("ros.param.get", [](Data* in) {
                in->set("node", "/ve_test_ns/ve_peer_node");
                in->set("name", "label");
            }, &get_out).isSuccess());
            VE_ASSERT_EQ(get_out.get("value").toString(), std::string("init"));

            VE_ASSERT(runCmd("ros.param.set", [](Data* in) {
                in->set("node", "/ve_test_ns/ve_peer_node");
                in->set("name", "gain");
                in->set("value", 4.25);
            }).isSuccess());
            VE_ASSERT_NEAR(peer_guard.peer->get_parameter("gain").as_double(), 4.25, 1e-6);
            VE_ASSERT_NEAR(data::root()->get("ve/ros/runtime/params/ve_test_ns/ve_peer_node/gain").toDouble(),
                           4.25, 1e-6);

            VE_ASSERT(runCmd("ros.param.set", [](Data* in) {
                in->set("node", "/ve_test_ns/ve_peer_node");
                in->set("name", "label");
                in->set("value", "updated");
            }).isSuccess());
            VE_ASSERT_EQ(peer_guard.peer->get_parameter("label").as_string(), std::string("updated"));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/params/ve_test_ns/ve_peer_node/label").toString(),
                         std::string("updated"));
        }

#ifdef VE_ROS_HAS_GENERIC_SERVICE
        // 4. Live ros.service.call (explicit type + YAML string AND omitted type + structured Var)
        {
            Data list_srv_out;
            Result srv1 = runCmd("ros.service.call", [](Data* in) {
                in->set("service", "/ve_test_ns/ve_peer_node/list_parameters");
                in->set("type", "rcl_interfaces/srv/ListParameters");
                in->set("request", "{prefixes: [], depth: 0}");
            }, &list_srv_out);
            VE_ASSERT(srv1.isSuccess());
            VE_ASSERT_EQ(list_srv_out.get("type").toString(),
                         std::string("rcl_interfaces/srv/ListParameters"));
            VE_ASSERT(dataListContains(list_srv_out.find("response/result/names"), "gain"));
            VE_ASSERT(dataListContains(list_srv_out.find("response/result/names"), "label"));

            // Omitted type (auto-inferred) + structured JSON/Var request
            Data get_srv_out;
            Result srv2 = runCmd("ros.service.call", [](Data* in) {
                in->set("service", "/ve_test_ns/ve_peer_node/get_parameters");
                in->at("request/names")->append()->set("label");
            }, &get_srv_out);
            VE_ASSERT(srv2.isSuccess());
            VE_ASSERT_EQ(get_srv_out.get("type").toString(),
                         std::string("rcl_interfaces/srv/GetParameters"));
            VE_ASSERT_EQ(get_srv_out.get("response/values/#0/string_value").toString(),
                         std::string("updated"));
            VE_ASSERT_EQ(data::root()->get("ve/ros/runtime/last_service_call/type").toString(),
                         std::string("rcl_interfaces/srv/GetParameters"));

            // Invalid YAML request fails cleanly
            Result bad_srv = runCmd("ros.service.call", [](Data* in) {
                in->set("service", "/ve_test_ns/ve_peer_node/list_parameters");
                in->set("request", "{prefixes: [broken");
            });
            VE_ASSERT(!bad_srv.isSuccess());
        }
#endif // VE_ROS_HAS_GENERIC_SERVICE

        peer_guard.stop();
    }

    // Release test handles to ROS 2 entities before shutting down the backend context.
    live_exec.reset();
    live_node.reset();
    live_ctx.reset();

    // 5. Clean deinit() order: ve.ros first, then ve.ros2.rclcpp
    ros_mod->exeState<Module::DEINIT>();
    VE_ASSERT(ros2::node() == nullptr);
    VE_ASSERT(ros2::context() == nullptr);
    VE_ASSERT(ros2::executor() == nullptr);
    VE_ASSERT(ros::activeBackend() == nullptr);
    VE_ASSERT(!command::factory().has("ros.info"));
    VE_ASSERT(!command::factory().has("ros.topic.publish"));
    VE_ASSERT(!command::factory().has("ros.service.call"));
    VE_ASSERT(!asset::mounted("ve/factory/cmd/ros"));

    rclcpp_mod->exeState<Module::DEINIT>();
    VE_ASSERT(!ros::backendFactory().has("ros2.rclcpp"));
    VE_ASSERT_EQ(data::root()->get("ve/ros2/rclcpp/runtime/registered").toBool(true), false);
}
