#include "rclcpp_backend.h"

#include "ve/core/log.h"
#include "ve/core/schema.h"

#include <rmw/rmw.h>

#include <cctype>
#include <cstring>
#include <iomanip>

#ifndef _WIN32
#include <unistd.h>
#endif

#ifndef VE_ROS2_RCLCPP_VERSION
#define VE_ROS2_RCLCPP_VERSION ""
#endif

namespace ve::ros2 {

namespace {

std::string toLowerCopy(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

std::string normalizedPayloadFormat(std::string format)
{
    format = toLowerCopy(std::move(format));
    return format.empty() ? "yaml" : format;
}

std::string fqNodeName(const std::string& name, const std::string& ns)
{
    if (name.empty())
        return "";
    if (ns.empty() || ns == "/")
        return "/" + name;
    if (ns.back() == '/')
        return ns + name;
    return ns + "/" + name;
}

std::string normalizeNodeNamespace(std::string ns)
{
    while (ns.size() > 1 && ns.back() == '/')
        ns.pop_back();
    if (ns.empty())
        return "/";
    if (ns.front() != '/')
        ns.insert(ns.begin(), '/');
    return ns;
}

std::string normalizeRemoteNodeName(std::string name)
{
    if (name.empty())
        return name;
    while (name.size() > 1 && name.back() == '/')
        name.pop_back();
    if (name.empty())
        return "/";
    if (name.front() != '/')
        name.insert(name.begin(), '/');
    return name;
}

bool containsFilter(const std::string& text, const std::string& filter)
{
    return filter.empty() || text.find(filter) != std::string::npos;
}

#ifdef VE_ROS_HAS_GENERIC_PUBSUB
std::string encodeHex(const uint8_t* data, std::size_t size)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < size; ++i)
        oss << std::setw(2) << static_cast<int>(data[i]);
    return oss.str();
}

bool decodeHex(const std::string& text, std::vector<uint8_t>& bytes)
{
    if (text.size() % 2 != 0)
        return false;

    bytes.clear();
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        if (!std::isxdigit(static_cast<unsigned char>(text[i]))
            || !std::isxdigit(static_cast<unsigned char>(text[i + 1])))
            return false;
        unsigned int value = 0;
        std::istringstream iss(text.substr(i, 2));
        iss >> std::hex >> value;
        if (iss.fail())
            return false;
        bytes.push_back(static_cast<uint8_t>(value));
    }
    return true;
}
#endif

std::string defaultRuntimeNodeName()
{
#ifdef _WIN32
    return "ve_ros_runtime";
#else
    return "ve_ros_runtime_" + std::to_string(static_cast<long long>(::getpid()));
#endif
}

bool isInternalParamName(const std::string& name)
{
    return name.rfind("qos_overrides./", 0) == 0
        || name == "start_type_description_service";
}

#ifdef VE_ROS_HAS_GENERIC_PUBSUB
Result decodedMessageResult(const ::rclcpp::SerializedMessage& message,
                            const std::string& topic,
                            const std::string& type,
                            const std::string& payload_format,
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
                            const std::shared_ptr<DynamicTypesupportBridge>& bridge,
#else
                            const std::shared_ptr<void>& bridge,
#endif
                            Data* out)
{
    out->set("topic", Var(topic));
    out->set("type", Var(type));
    out->set("payload_format", Var(payload_format));
    out->set("size", Var(static_cast<int64_t>(message.size())));

    const auto& raw = message.get_rcl_serialized_message();
    if (payload_format == "cdr_hex") {
        out->set("data", Var(encodeHex(raw.buffer, raw.buffer_length)));
        return Result::ok();
    }

#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    Var decoded;
    std::string error;
    if (bridge && bridge->deserializeToVar(message, decoded, error)) {
        schema::VarS::toData(out->at("value"), decoded);
        if (payload_format == "yaml")
            out->set("yaml", Var(ros::yaml::encode(decoded)));
        return Result::ok();
    }

    out->set("data", Var(encodeHex(raw.buffer, raw.buffer_length)));
    out->set("fallback_format", Var(std::string("cdr_hex")));
    return Result::fail(error);
#else
    (void)bridge;
    out->set("data", Var(encodeHex(raw.buffer, raw.buffer_length)));
    out->set("fallback_format", Var(std::string("cdr_hex")));
    return Result::fail("dynamic typesupport not available (ROS 2 Foxy), use cdr_hex format");
#endif
}
#endif

} // namespace

// ============================================================================
// Public C++ bridge helpers (ve/ros2/rclcpp.h)
// ============================================================================

::rclcpp::Context::SharedPtr context()
{
    if (auto active = std::dynamic_pointer_cast<RclcppBackend>(ros::activeBackend()))
        return active->context();
    return nullptr;
}

::rclcpp::Node::SharedPtr node()
{
    if (auto active = std::dynamic_pointer_cast<RclcppBackend>(ros::activeBackend()))
        return active->node();
    return nullptr;
}

::rclcpp::Executor::SharedPtr executor()
{
    if (auto active = std::dynamic_pointer_cast<RclcppBackend>(ros::activeBackend()))
        return active->executor();
    return nullptr;
}

::rclcpp::QoS toRclcppQos(const ros::QosProfile& qos)
{
    const int depth = qos.depth > 0 ? qos.depth : 10;
    const std::string history = toLowerCopy(qos.history);
    const std::string reliability = toLowerCopy(qos.reliability);
    const std::string durability = toLowerCopy(qos.durability);

    ::rclcpp::QoS result = (history == "keep_all")
        ? ::rclcpp::QoS(::rclcpp::KeepAll())
        : ::rclcpp::QoS(::rclcpp::KeepLast(static_cast<std::size_t>(depth)));

    if (reliability == "best_effort")
        result.best_effort();
    else
        result.reliable();

    if (durability == "transient_local")
        result.transient_local();
    else
        result.durability_volatile();

    return result;
}

Var parameterValueToVar(const ::rclcpp::ParameterValue& value)
{
    switch (value.get_type()) {
    case ::rclcpp::ParameterType::PARAMETER_BOOL:
        return Var(value.get<bool>());
    case ::rclcpp::ParameterType::PARAMETER_INTEGER:
        return Var(static_cast<int64_t>(value.get<int64_t>()));
    case ::rclcpp::ParameterType::PARAMETER_DOUBLE:
        return Var(value.get<double>());
    case ::rclcpp::ParameterType::PARAMETER_STRING:
        return Var(value.get<std::string>());
    case ::rclcpp::ParameterType::PARAMETER_BYTE_ARRAY: {
        Var::ListV list;
        for (auto item : value.get<std::vector<uint8_t>>())
            list.push_back(Var(static_cast<int64_t>(item)));
        return Var(std::move(list));
    }
    case ::rclcpp::ParameterType::PARAMETER_BOOL_ARRAY: {
        Var::ListV list;
        for (auto item : value.get<std::vector<bool>>())
            list.push_back(Var(item));
        return Var(std::move(list));
    }
    case ::rclcpp::ParameterType::PARAMETER_INTEGER_ARRAY: {
        Var::ListV list;
        for (auto item : value.get<std::vector<int64_t>>())
            list.push_back(Var(static_cast<int64_t>(item)));
        return Var(std::move(list));
    }
    case ::rclcpp::ParameterType::PARAMETER_DOUBLE_ARRAY: {
        Var::ListV list;
        for (auto item : value.get<std::vector<double>>())
            list.push_back(Var(item));
        return Var(std::move(list));
    }
    case ::rclcpp::ParameterType::PARAMETER_STRING_ARRAY: {
        Var::ListV list;
        for (const auto& item : value.get<std::vector<std::string>>())
            list.push_back(Var(item));
        return Var(std::move(list));
    }
    default:
        return Var();
    }
}

bool varToParameterValue(const Var& value, ::rclcpp::ParameterValue& out, std::string& error)
{
    switch (value.type()) {
    case Var::BOOL:
        out = ::rclcpp::ParameterValue(value.toBool());
        return true;
    case Var::INT:
        out = ::rclcpp::ParameterValue(static_cast<int64_t>(value.toInt64()));
        return true;
    case Var::DOUBLE:
        out = ::rclcpp::ParameterValue(value.toDouble());
        return true;
    case Var::STRING:
        out = ::rclcpp::ParameterValue(value.toString());
        return true;
    case Var::LIST: {
        const auto& list = value.toList();
        if (list.empty()) {
            out = ::rclcpp::ParameterValue(std::vector<std::string>{});
            return true;
        }

        bool all_bool = true;
        bool all_int = true;
        bool all_numeric = true;
        bool all_string = true;
        for (const auto& item : list) {
            all_bool = all_bool && item.isBool();
            all_int = all_int && item.isInt();
            all_numeric = all_numeric && (item.isInt() || item.isDouble());
            all_string = all_string && item.isString();
        }

        if (all_bool) {
            std::vector<bool> values;
            values.reserve(list.size());
            for (const auto& item : list)
                values.push_back(item.toBool());
            out = ::rclcpp::ParameterValue(values);
            return true;
        }
        if (all_int) {
            std::vector<int64_t> values;
            values.reserve(list.size());
            for (const auto& item : list)
                values.push_back(item.toInt64());
            out = ::rclcpp::ParameterValue(values);
            return true;
        }
        if (all_numeric) {
            std::vector<double> values;
            values.reserve(list.size());
            for (const auto& item : list)
                values.push_back(item.toDouble());
            out = ::rclcpp::ParameterValue(values);
            return true;
        }
        if (all_string) {
            std::vector<std::string> values;
            values.reserve(list.size());
            for (const auto& item : list)
                values.push_back(item.toString());
            out = ::rclcpp::ParameterValue(values);
            return true;
        }

        error = "parameter arrays must be homogeneous";
        return false;
    }
    default:
        error = "unsupported parameter type";
        return false;
    }
}

// ============================================================================
// RclcppBackend
// ============================================================================

RclcppBackend::~RclcppBackend()
{
    stop();
}

std::string RclcppBackend::key() const
{
    return "ros2.rclcpp";
}

std::string RclcppBackend::displayName() const
{
    return "ROS 2 rclcpp";
}

std::string RclcppBackend::transport() const
{
    return "rmw";
}

int RclcppBackend::priority() const
{
    return 20;
}

bool RclcppBackend::isAvailable() const
{
    return true;
}

std::string RclcppBackend::summary() const
{
    return "Primary ROS 2 backend using rclcpp and the active RMW implementation.";
}

Var::DictV RclcppBackend::details() const
{
    std::lock_guard<std::mutex> lock(_mu);
    std::string rmw_impl = ros::env("RMW_IMPLEMENTATION");
    if (rmw_impl.empty()) {
        if (const char* id = rmw_get_implementation_identifier())
            rmw_impl = id;
    }

    Var::DictV dict;
    dict["rmw_implementation"] = Var(rmw_impl);
    dict["domain_id"] = Var(static_cast<int64_t>(_domain_id));
    dict["node_name"] = Var(_node_name);
    dict["node_namespace"] = Var(_node_namespace);
    dict["node_full_name"] = Var(_node_full_name);
    dict["rclcpp_version"] = Var(std::string(VE_ROS2_RCLCPP_VERSION));
    return dict;
}

bool RclcppBackend::start(const Data* config_d, Data* runtime_d, std::string& error)
{
    std::lock_guard<std::mutex> lock(_mu);
    if (_node)
        return true;

    try {
        ::rclcpp::InitOptions init_options;
        const int cfg_domain = config_d ? config_d->get("domain_id").toInt(-1) : -1;
        if (cfg_domain >= 0) {
            init_options.set_domain_id(static_cast<std::size_t>(cfg_domain));
        }

        _context = std::make_shared<::rclcpp::Context>();
        _context->init(0, nullptr, init_options);
        _domain_id = static_cast<int>(_context->get_domain_id());

        std::string node_name = config_d ? config_d->get("node_name").toString() : std::string();
        if (node_name.empty()) {
            node_name = defaultRuntimeNodeName();
        }
        std::string node_namespace = config_d ? config_d->get("node_namespace").toString("/ve") : std::string("/ve");
        node_namespace = normalizeNodeNamespace(std::move(node_namespace));

        ::rclcpp::NodeOptions options;
        options.context(_context);
        options.use_global_arguments(true);
        options.start_parameter_services(true);
        options.start_parameter_event_publisher(true);

        _node_name = std::move(node_name);
        _node_namespace = std::move(node_namespace);
        _node = std::make_shared<::rclcpp::Node>(_node_name, _node_namespace, options);
        _node_full_name = _node->get_fully_qualified_name();
        if (!_node->has_parameter("backend"))
            _node->declare_parameter("backend", key());

        ::rclcpp::ExecutorOptions exec_options;
        exec_options.context = _context;
        _executor = std::make_shared<::rclcpp::executors::SingleThreadedExecutor>(exec_options);
        _executor->add_node(_node);
        auto exec = _executor;
        _spin_thread = std::thread([exec]() {
            try {
                exec->spin();
            } catch (const std::exception& e) {
                veLogE << "[ve.ros2.rclcpp] executor spin error: " << e.what();
            }
        });

        _runtime_d = runtime_d;
        if (_runtime_d) {
            _runtime_d->set("domain_id", Var(static_cast<int64_t>(_domain_id)));
            _runtime_d->set("node_full_name", Var(_node_full_name));
        }
    } catch (const std::exception& e) {
        error = e.what();
        if (_executor && _node) {
            try {
                _executor->remove_node(_node);
            } catch (...) {
            }
        }
        _executor.reset();
        _node.reset();
        if (_context) {
            _context->shutdown("ve.ros2.rclcpp start failure");
            _context.reset();
        }
        _runtime_d = nullptr;
        _domain_id = -1;
        _node_name.clear();
        _node_namespace.clear();
        _node_full_name.clear();
        return false;
    }

    return true;
}

void RclcppBackend::stop()
{
    std::thread spin_thread;
    {
        std::lock_guard<std::mutex> lock(_mu);
        for (auto& kv : _subscriptions) {
            if (kv.second.state) {
                std::lock_guard<std::mutex> state_lock(kv.second.state->mu);
                kv.second.state->alive = false;
            }
        }
        if (_executor) {
            _executor->cancel();
        }
        if (_context && _context->is_valid()) {
            _context->shutdown("ve.ros2.rclcpp shutdown");
        }
        spin_thread = std::move(_spin_thread);
    }
    if (spin_thread.joinable()) {
        spin_thread.join();
    }
    {
        std::lock_guard<std::mutex> lock(_param_clients_mu);
        _param_clients.clear();
    }
    std::lock_guard<std::mutex> lock(_mu);
    if (_executor && _node) {
        try {
            _executor->remove_node(_node);
        } catch (...) {
        }
    }
    _subscriptions.clear();
#ifdef VE_ROS_HAS_GENERIC_PUBSUB
    _publishers.clear();
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    _publisher_bridges.clear();
#endif
#endif
    _executor.reset();
    _node.reset();
    _context.reset();
    _runtime_d = nullptr;
    _domain_id = -1;
    _node_name.clear();
    _node_namespace.clear();
    _node_full_name.clear();
}

bool RclcppBackend::isStarted() const
{
    std::lock_guard<std::mutex> lock(_mu);
    return static_cast<bool>(_node);
}

::rclcpp::Context::SharedPtr RclcppBackend::context() const
{
    std::lock_guard<std::mutex> lock(_mu);
    return _context;
}

::rclcpp::Node::SharedPtr RclcppBackend::node() const
{
    std::lock_guard<std::mutex> lock(_mu);
    return _node;
}

::rclcpp::Executor::SharedPtr RclcppBackend::executor() const
{
    std::lock_guard<std::mutex> lock(_mu);
    return _executor;
}

Var::ListV RclcppBackend::listNodes(const std::string& filter) const
{
    std::lock_guard<std::mutex> lock(_mu);
    Var::ListV items;
    if (!_node)
        return items;

    const auto nodes = _node->get_node_graph_interface()->get_node_names_and_namespaces();
    for (const auto& [name, ns] : nodes) {
        const std::string full = fqNodeName(name, ns);
        if (full == _node_full_name)
            continue;
        if (!containsFilter(full, filter) && !containsFilter(name, filter))
            continue;

        Var::DictV item;
        item["name"] = Var(name);
        item["namespace"] = Var(ns);
        item["full_name"] = Var(full);
        items.push_back(Var(std::move(item)));
    }
    return items;
}

Var::ListV RclcppBackend::listTopics(const std::string& filter) const
{
    std::lock_guard<std::mutex> lock(_mu);
    if (!_node)
        return {};

    Var::ListV items;
    const auto topics = _node->get_topic_names_and_types();
    for (const auto& [name, types] : topics) {
        if (!containsFilter(name, filter))
            continue;

        Var::DictV item;
        item["name"] = Var(name);
        item["publisher_count"] = Var(static_cast<int64_t>(_node->count_publishers(name)));
        item["subscriber_count"] = Var(static_cast<int64_t>(_node->count_subscribers(name)));

        Var::ListV type_list;
        for (const auto& type : types)
            type_list.push_back(Var(type));
        item["types"] = Var(std::move(type_list));
        items.push_back(Var(std::move(item)));
    }
    return items;
}

Result RclcppBackend::topicInfo(const std::string& topic, Data* out) const
{
    if (!out)
        return Result::fail("no output node");

    std::lock_guard<std::mutex> lock(_mu);
    if (!_node)
        return Result::fail("rclcpp backend is not started");

    const auto topics = _node->get_topic_names_and_types();
    auto it = topics.find(topic);
    if (it == topics.end())
        return Result::fail("topic not found");

    out->set("topic", Var(topic));

    Var::ListV type_list;
    for (const auto& type : it->second)
        type_list.push_back(Var(type));
    schema::VarS::toData(out->at("types"), Var(std::move(type_list)));

    Var::ListV publishers;
    for (const auto& endpoint : _node->get_publishers_info_by_topic(topic)) {
        Var::DictV item;
        item["node_name"] = Var(endpoint.node_name());
        item["node_namespace"] = Var(endpoint.node_namespace());
        item["topic_type"] = Var(endpoint.topic_type());
        publishers.push_back(Var(std::move(item)));
    }
    schema::VarS::toData(out->at("publishers"), Var(std::move(publishers)));

    Var::ListV subscriptions;
    for (const auto& endpoint : _node->get_subscriptions_info_by_topic(topic)) {
        Var::DictV item;
        item["node_name"] = Var(endpoint.node_name());
        item["node_namespace"] = Var(endpoint.node_namespace());
        item["topic_type"] = Var(endpoint.topic_type());
        subscriptions.push_back(Var(std::move(item)));
    }
    schema::VarS::toData(out->at("subscriptions"), Var(std::move(subscriptions)));

    out->set("publisher_count", Var(static_cast<int64_t>(_node->count_publishers(topic))));
    out->set("subscriber_count", Var(static_cast<int64_t>(_node->count_subscribers(topic))));
    return Result::ok();
}

Result RclcppBackend::subscribeTopic(const ros::TopicSubscriptionConfig& config, Data* out)
{
#ifndef VE_ROS_HAS_GENERIC_PUBSUB
    (void)config;
    (void)out;
    return Result::fail("GenericSubscription not available on Foxy, requires Galactic+");
#else
    std::lock_guard<std::mutex> lock(_mu);
    if (!_node)
        return Result::fail("rclcpp backend is not started");
    if (config.name.empty() || config.topic.empty())
        return Result::fail("name/topic is required");

    const std::string topic_type = config.type.empty() ? inferTopicTypeLocked(config.topic) : config.type;
    if (topic_type.empty())
        return Result::fail("topic type is required");

    const std::string payload_format = normalizedPayloadFormat(config.payload_format);
    if (payload_format != "yaml" && payload_format != "var" && payload_format != "cdr_hex")
        return Result::fail("unsupported payload format: " + payload_format);

    std::string bridge_error;
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    auto bridge = std::make_shared<DynamicTypesupportBridge>();
    if (payload_format != "cdr_hex" && !bridge->initialize(topic_type, bridge_error))
        return Result::fail("failed to initialize dynamic bridge: " + bridge_error);
#else
    auto bridge = std::shared_ptr<void>{};
    if (payload_format != "cdr_hex")
        return Result::fail("dynamic typesupport not available on Foxy, use payload_format=cdr_hex");
#endif

    std::string target_path = config.target_node;
    if (target_path.empty() && _runtime_d) {
        const std::string rt_path = _runtime_d->path();
        target_path = rt_path.empty()
            ? ("messages/" + config.name)
            : (rt_path + "/messages/" + config.name);
    }

    auto existing = _subscriptions.find(config.name);
    if (existing != _subscriptions.end()) {
        if (existing->second.state) {
            std::lock_guard<std::mutex> state_lock(existing->second.state->mu);
            existing->second.state->alive = false;
        }
        _subscriptions.erase(existing);
    }

    auto state = std::make_shared<SubscriptionState>();
    Data* runtime_d = _runtime_d;
    if (runtime_d) {
        Data* sub_d = runtime_d->at("subscriptions/" + config.name);
        sub_d->set("name", Var(config.name));
        sub_d->set("topic", Var(config.topic));
        sub_d->set("type", Var(topic_type));
        sub_d->set("target_node", Var(target_path));
        sub_d->set("payload_format", Var(payload_format));
        sub_d->set("messages_rx", Var(static_cast<int64_t>(0)));
    }

    ::rclcpp::GenericSubscription::SharedPtr subscription;
    try {
        subscription = _node->create_generic_subscription(
            config.topic,
            topic_type,
            toRclcppQos(config.qos),
            [state,
             runtime_d,
             name = config.name,
             topic = config.topic,
             type = topic_type,
             target_path,
             payload_format,
             bridge](std::shared_ptr<::rclcpp::SerializedMessage> message) {
                {
                    std::lock_guard<std::mutex> state_lock(state->mu);
                    if (!state->alive)
                        return;
                }
                Data payload("payload");
                decodedMessageResult(*message, topic, type, payload_format, bridge, &payload);
                std::lock_guard<std::mutex> state_lock(state->mu);
                if (!state->alive)
                    return;
                if (!target_path.empty())
                    ve::d(target_path)->copy(&payload, Data::COPY_STRICT);
                if (runtime_d) {
                    if (Data* sub_d = runtime_d->find("subscriptions/" + name)) {
                        sub_d->set("messages_rx", Var(sub_d->get("messages_rx").toInt64(0) + 1));
                    }
                }
            });
    } catch (const std::exception& e) {
        {
            std::lock_guard<std::mutex> state_lock(state->mu);
            state->alive = false;
        }
        if (runtime_d)
            runtime_d->erase("subscriptions/" + config.name);
        return Result::fail(e.what());
    }

    SubscriptionInfo info;
    info.config = config;
    info.config.type = topic_type;
    info.config.payload_format = payload_format;
    info.target_node = target_path;
    info.state = std::move(state);
    info.subscription = std::move(subscription);
    _subscriptions[config.name] = std::move(info);

    if (out) {
        out->set("name", Var(config.name));
        out->set("topic", Var(config.topic));
        out->set("type", Var(topic_type));
        out->set("target_node", Var(target_path));
        out->set("payload_format", Var(payload_format));
        out->set("messages_rx", Var(static_cast<int64_t>(0)));
    }
    return Result::ok();
#endif
}

Result RclcppBackend::unsubscribeTopic(const std::string& name, Data* out)
{
#ifndef VE_ROS_HAS_GENERIC_PUBSUB
    (void)name;
    (void)out;
    return Result::fail("GenericSubscription not available on Foxy, requires Galactic+");
#else
    std::lock_guard<std::mutex> lock(_mu);
    auto it = _subscriptions.find(name);
    if (it == _subscriptions.end())
        return Result::fail("subscription not found");
    if (it->second.state) {
        std::lock_guard<std::mutex> state_lock(it->second.state->mu);
        it->second.state->alive = false;
    }
    _subscriptions.erase(it);
    if (_runtime_d)
        _runtime_d->erase("subscriptions/" + name);
    if (out)
        out->set("name", Var(name));
    return Result::ok();
#endif
}

Result RclcppBackend::publishTopic(const ros::TopicPublishRequest& request, Data* out)
{
#ifndef VE_ROS_HAS_GENERIC_PUBSUB
    (void)request;
    (void)out;
    return Result::fail("GenericPublisher not available on Foxy, requires Galactic+");
#else
    if (request.topic.empty())
        return Result::fail("topic is required");

    const std::string payload_format = (request.payload_format.empty() && request.has_value)
        ? std::string("var")
        : normalizedPayloadFormat(request.payload_format);
    if (payload_format != "yaml" && payload_format != "var" && payload_format != "cdr_hex")
        return Result::fail("unsupported payload format: " + payload_format);

    std::string topic_type;
    ::rclcpp::GenericPublisher::SharedPtr publisher;
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    std::shared_ptr<DynamicTypesupportBridge> bridge;
#endif

    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");

        topic_type = request.type.empty()
            ? inferTopicTypeLocked(request.topic)
            : request.type;
        if (topic_type.empty())
            return Result::fail("topic type is required");

        const int depth = request.qos.depth > 0 ? request.qos.depth : 10;
        const std::string pub_key = request.topic + "|" + topic_type + "|"
            + toLowerCopy(request.qos.reliability) + "|"
            + toLowerCopy(request.qos.durability) + "|"
            + toLowerCopy(request.qos.history) + "|" + std::to_string(depth);
        auto pub_it = _publishers.find(pub_key);
        if (pub_it != _publishers.end()) {
            publisher = pub_it->second;
        } else {
            try {
                publisher = _node->create_generic_publisher(
                    request.topic, topic_type, toRclcppQos(request.qos));
            } catch (const std::exception& e) {
                return Result::fail(e.what());
            }
            _publishers[pub_key] = publisher;
        }

#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
        if (payload_format != "cdr_hex") {
            auto bridge_it = _publisher_bridges.find(topic_type);
            if (bridge_it != _publisher_bridges.end()) {
                bridge = bridge_it->second;
            } else {
                bridge = std::make_shared<DynamicTypesupportBridge>();
                std::string error;
                if (!bridge->initialize(topic_type, error))
                    return Result::fail("failed to initialize dynamic bridge: " + error);
                _publisher_bridges[topic_type] = bridge;
            }
        }
#endif
    }

    ::rclcpp::SerializedMessage message;
    if (payload_format == "cdr_hex") {
        const std::string hex = request.payload.empty() && request.has_value
            ? request.value.toString()
            : request.payload;
        std::vector<uint8_t> bytes;
        if (!decodeHex(hex, bytes))
            return Result::fail("invalid cdr_hex payload");
        message.reserve(bytes.size());
        auto& raw = message.get_rcl_serialized_message();
        if (!bytes.empty())
            std::memcpy(raw.buffer, bytes.data(), bytes.size());
        raw.buffer_length = bytes.size();
    } else {
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
        Var payload_var;
        if (request.has_value) {
            payload_var = request.value.isNull() ? Var(Var::DictV{}) : request.value;
        } else if (payload_format == "var") {
            payload_var = request.value.isNull() ? Var(Var::DictV{}) : request.value;
        } else if (request.payload.empty()) {
            payload_var = Var(Var::DictV{});
        } else {
            std::string decode_err;
            if (!ros::yaml::decode(request.payload, payload_var, decode_err))
                return Result::fail("invalid yaml payload: " + decode_err);
        }

        std::string error;
        if (!bridge->serializeFromVar(payload_var, message, error))
            return Result::fail("failed to serialize payload: " + error);
#else
        return Result::fail(
            "dynamic typesupport not available on Foxy, use payload_format=cdr_hex");
#endif
    }

    try {
        publisher->publish(message);
    } catch (const std::exception& e) {
        return Result::fail(e.what());
    }

    if (out) {
        out->set("topic", Var(request.topic));
        out->set("type", Var(topic_type));
        out->set("size", Var(static_cast<int64_t>(message.size())));
        out->set("payload_format", Var(payload_format));
    }
    return Result::ok();
#endif
}

Result RclcppBackend::onceTopic(const ros::TopicOnceRequest& request, Data* out)
{
#ifndef VE_ROS_HAS_GENERIC_PUBSUB
    (void)request;
    (void)out;
    return Result::fail("GenericSubscription not available on Foxy, requires Galactic+");
#else
    if (request.topic.empty())
        return Result::fail("topic is required");

    ::rclcpp::Node::SharedPtr node;
    std::string topic_type = request.type;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");
        node = _node;
        if (topic_type.empty())
            topic_type = inferTopicTypeLocked(request.topic);
    }
    if (topic_type.empty())
        return Result::fail("topic type is required");

    const std::string payload_format = normalizedPayloadFormat(request.payload_format);
    if (payload_format != "yaml" && payload_format != "var" && payload_format != "cdr_hex")
        return Result::fail("unsupported payload format: " + payload_format);

#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    auto bridge = std::make_shared<DynamicTypesupportBridge>();
    std::string bridge_error;
    if (payload_format != "cdr_hex" && !bridge->initialize(topic_type, bridge_error))
        return Result::fail("failed to initialize dynamic bridge: " + bridge_error);
#else
    auto bridge = std::shared_ptr<void>{};
    if (payload_format != "cdr_hex")
        return Result::fail("dynamic typesupport not available on Foxy, use payload_format=cdr_hex");
#endif

    const int timeout_ms = request.timeout_ms > 0 ? request.timeout_ms : 3000;
    auto temp = std::make_shared<Data>("temp");
    auto promise = std::make_shared<std::promise<Result>>();
    auto future = promise->get_future();
    auto delivered = std::make_shared<std::atomic<bool>>(false);

    ::rclcpp::GenericSubscription::SharedPtr subscription;
    try {
        subscription = node->create_generic_subscription(
            request.topic,
            topic_type,
            toRclcppQos(request.qos),
            [promise, delivered, temp, topic = request.topic, type = topic_type, payload_format, bridge]
            (std::shared_ptr<::rclcpp::SerializedMessage> message) {
                if (delivered->exchange(true))
                    return;
                promise->set_value(decodedMessageResult(*message, topic, type, payload_format, bridge, temp.get()));
            });
    } catch (const std::exception& e) {
        return Result::fail(e.what());
    }

    const auto status = future.wait_for(std::chrono::milliseconds(timeout_ms));
    subscription.reset();
    if (status != std::future_status::ready)
        return Result::fail("topic once timeout");

    auto res = future.get();
    if (res && !request.target_node.empty()) {
        ve::d(request.target_node)->copy(temp.get(), Data::COPY_STRICT);
        temp->set("target_node", Var(request.target_node));
    }
    if (out)
        out->copy(temp.get());
    return res;
#endif
}

Var::ListV RclcppBackend::listServices(const std::string& filter) const
{
    std::lock_guard<std::mutex> lock(_mu);
    if (!_node)
        return {};

    Var::ListV items;
    const auto services = _node->get_service_names_and_types();
    for (const auto& [name, types] : services) {
        if (!containsFilter(name, filter))
            continue;

        Var::DictV item;
        item["name"] = Var(name);
#ifdef VE_ROS_HAS_GENERIC_PUBSUB
        item["server_count"] = Var(static_cast<int64_t>(_node->count_services(name)));
        item["client_count"] = Var(static_cast<int64_t>(_node->count_clients(name)));
#else
        item["server_count"] = Var(static_cast<int64_t>(0));
        item["client_count"] = Var(static_cast<int64_t>(0));
#endif

        Var::ListV type_list;
        for (const auto& type : types)
            type_list.push_back(Var(type));
        item["types"] = Var(std::move(type_list));
        items.push_back(Var(std::move(item)));
    }
    return items;
}

Result RclcppBackend::serviceInfo(const std::string& service, Data* out) const
{
    if (!out)
        return Result::fail("no output node");

    std::lock_guard<std::mutex> lock(_mu);
    if (!_node)
        return Result::fail("rclcpp backend is not started");

    const auto services = _node->get_service_names_and_types();
    auto it = services.find(service);
    if (it == services.end())
        return Result::fail("service not found");

    out->set("service", Var(service));

    Var::ListV type_list;
    for (const auto& type : it->second)
        type_list.push_back(Var(type));
    schema::VarS::toData(out->at("types"), Var(std::move(type_list)));

#ifdef VE_ROS_HAS_GENERIC_PUBSUB
    out->set("server_count", Var(static_cast<int64_t>(_node->count_services(service))));
    out->set("client_count", Var(static_cast<int64_t>(_node->count_clients(service))));
#else
    out->set("server_count", Var(static_cast<int64_t>(0)));
    out->set("client_count", Var(static_cast<int64_t>(0)));
#endif
    return Result::ok();
}

Result RclcppBackend::callService(const ros::ServiceCallRequest& request, Data* out)
{
    ::rclcpp::Node::SharedPtr node;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");
        node = _node;
    }

    const std::string& service = request.service;
    if (service.empty())
        return Result::fail("service name is required");

    std::string type = request.type;
    if (type.empty()) {
        const auto services = node->get_service_names_and_types();
        auto it = services.find(service);
        if (it == services.end() || it->second.empty())
            return Result::fail("service type not found for: " + service);
        type = it->second.front();
    }

    const std::string fmt = normalizedPayloadFormat(request.payload_format);
#ifndef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    (void)out;
    return Result::fail("dynamic typesupport is unavailable; service calls require Galactic+");
#elif !defined(VE_ROS_HAS_GENERIC_SERVICE)
    (void)out;
    return Result::fail("GenericClient is unavailable; service calls require Jazzy (rclcpp 28+)");
#else
    if (fmt == "cdr_hex")
        return Result::fail("cdr_hex payload format is not supported for service calls; use yaml or var");
    if (fmt != "yaml" && fmt != "var")
        return Result::fail("unsupported payload format: " + fmt);

    auto bridge = std::make_shared<DynamicTypesupportBridge>();
    std::string bridge_error;
    if (!bridge->initializeService(type, bridge_error))
        return Result::fail("failed to initialize dynamic bridge: " + bridge_error);

    Var request_var;
    if (request.has_value) {
        request_var = request.value.isNull() ? Var(Var::DictV{}) : request.value;
    } else if (request.request.empty()) {
        request_var = Var(Var::DictV{});
    } else {
        std::string decode_err;
        if (!ros::yaml::decode(request.request, request_var, decode_err))
            return Result::fail("invalid yaml request: " + decode_err);
    }

    auto request_msg = bridge->requestFromVar(request_var, bridge_error);
    if (!request_msg)
        return Result::fail("failed to build request: " + bridge_error);

    ::rclcpp::GenericClient::SharedPtr client;
    try {
        client = node->create_generic_client(service, type);
    } catch (const std::exception& e) {
        return Result::fail(e.what());
    }

    const int wait_ms = request.timeout_wait_ms > 0 ? request.timeout_wait_ms : 5000;
    const int resp_ms = request.timeout_response_ms > 0 ? request.timeout_response_ms : 10000;
    if (!client->wait_for_service(std::chrono::milliseconds(wait_ms)))
        return Result::fail("service not available: " + service);

    auto future_and_id = client->async_send_request(request_msg.get());
    if (future_and_id.future.wait_for(std::chrono::milliseconds(resp_ms)) != std::future_status::ready)
        return Result::fail("service call timeout");

    auto response_shared = future_and_id.future.get();
    Var response_var;
    if (!bridge->responseToVar(response_shared.get(), response_var, bridge_error))
        return Result::fail("failed to deserialize response: " + bridge_error);

    if (out) {
        out->set("service", Var(service));
        out->set("type", Var(type));
        out->set("payload_format", Var(fmt));
        schema::VarS::toData(out->at("response"), response_var);
        if (fmt == "yaml")
            out->set("yaml", Var(ros::yaml::encode(response_var)));
    }
    return Result::ok();
#endif
}

Result RclcppBackend::listParams(const std::string& node_name, Data* out) const
{
    if (!out)
        return Result::fail("no output node");

    ::rclcpp::Node::SharedPtr node;
    std::string own_full_name;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");
        node = _node;
        own_full_name = _node_full_name;
    }

    if (!node_name.empty()) {
        const std::string remote_name = normalizeRemoteNodeName(node_name);
        auto client = paramClient(node, remote_name);
        if (!client)
            return Result::fail("parameter service not ready");

        auto list_future = client->list_parameters({}, 0);
        if (list_future.wait_for(std::chrono::milliseconds(1000)) != std::future_status::ready)
            return Result::fail("param list timeout");

        Var::ListV param_names;
        std::vector<std::string> names_to_get;
        for (const auto& name : list_future.get().names) {
            if (!isInternalParamName(name)) {
                param_names.push_back(Var(name));
                names_to_get.push_back(name);
            }
        }

        out->set("node", Var(remote_name));
        schema::VarS::toData(out->at("params"), Var(std::move(param_names)));

        if (!names_to_get.empty()) {
            auto get_future = client->get_parameters(names_to_get);
            if (get_future.wait_for(std::chrono::milliseconds(2000)) == std::future_status::ready) {
                const auto values = get_future.get();
                auto* vals = out->at("values");
                for (std::size_t i = 0; i < values.size() && i < names_to_get.size(); ++i) {
                    schema::VarS::toData(
                        vals->at(names_to_get[i]),
                        parameterValueToVar(values[i].get_parameter_value()),
                        Data::COPY_STRICT);
                }
            }
        }
        return Result::ok();
    }

    Var::ListV nodes_list;
    for (const auto& [name, ns] : node->get_node_graph_interface()->get_node_names_and_namespaces()) {
        const std::string full = fqNodeName(name, ns);
        if (full == own_full_name)
            continue;
        nodes_list.push_back(Var(full));
    }
    schema::VarS::toData(out->at("nodes"), Var(std::move(nodes_list)));
    return Result::ok();
}

Result RclcppBackend::getParam(const std::string& node_name, const std::string& name, Data* out) const
{
    if (!out)
        return Result::fail("no output node");

    ::rclcpp::Node::SharedPtr node;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");
        node = _node;
    }

    const std::string remote_name = normalizeRemoteNodeName(node_name);
    if (remote_name.empty() || name.empty())
        return Result::fail("node/name is required");

    auto client = paramClient(node, remote_name);
    if (!client)
        return Result::fail("parameter service not ready");

    auto future = client->get_parameters({name});
    if (future.wait_for(std::chrono::milliseconds(1000)) != std::future_status::ready)
        return Result::fail("param get timeout");

    const auto params = future.get();
    if (params.empty())
        return Result::fail("parameter not found");

    out->set("node", Var(remote_name));
    out->set("name", Var(name));
    schema::VarS::toData(
        out->at("value"),
        parameterValueToVar(params.front().get_parameter_value()),
        Data::COPY_STRICT);
    return Result::ok();
}

Result RclcppBackend::setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out) const
{
    ::rclcpp::Node::SharedPtr node;
    {
        std::lock_guard<std::mutex> lock(_mu);
        if (!_node)
            return Result::fail("rclcpp backend is not started");
        node = _node;
    }

    const std::string remote_name = normalizeRemoteNodeName(node_name);
    if (remote_name.empty() || name.empty())
        return Result::fail("node/name is required");

    ::rclcpp::ParameterValue parameter_value;
    std::string error;
    if (!varToParameterValue(value, parameter_value, error))
        return Result::fail(error);

    auto client = paramClient(node, remote_name);
    if (!client)
        return Result::fail("parameter service not ready");

    auto future = client->set_parameters({::rclcpp::Parameter(name, parameter_value)});
    if (future.wait_for(std::chrono::milliseconds(1000)) != std::future_status::ready)
        return Result::fail("param set timeout");

    const auto results = future.get();
    if (results.empty() || !results.front().successful)
        return Result::fail(results.empty() ? "parameter set failed" : results.front().reason);

    if (out) {
        out->set("node", Var(remote_name));
        out->set("name", Var(name));
        schema::VarS::toData(out->at("value"), value, Data::COPY_STRICT);
    }
    return Result::ok();
}

std::string RclcppBackend::inferTopicTypeLocked(const std::string& topic_name) const
{
    const auto topics = _node->get_topic_names_and_types();
    auto it = topics.find(topic_name);
    if (it == topics.end() || it->second.empty())
        return "";
    return it->second.front();
}

std::shared_ptr<::rclcpp::AsyncParametersClient> RclcppBackend::paramClient(
    const ::rclcpp::Node::SharedPtr& node,
    const std::string& remote_node_name) const
{
    {
        std::lock_guard<std::mutex> lock(_param_clients_mu);
        auto it = _param_clients.find(remote_node_name);
        if (it != _param_clients.end())
            return it->second;
    }

    auto client = std::make_shared<::rclcpp::AsyncParametersClient>(node, remote_node_name);
    if (!client->wait_for_service(std::chrono::milliseconds(1000)))
        return nullptr;

    {
        std::lock_guard<std::mutex> lock(_param_clients_mu);
        _param_clients[remote_node_name] = client;
    }
    return client;
}

ros::Backend* createRclcppBackend()
{
    return new RclcppBackend();
}

} // namespace ve::ros2
