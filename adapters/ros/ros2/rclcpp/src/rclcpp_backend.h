#pragma once

#include "ve/ros2/rclcpp.h"

#include <rclcpp/parameter_client.hpp>

#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
#include "dynamic_typesupport_bridge.h"
#endif

namespace ve::ros2 {

class RclcppBackend : public ros::Backend
{
public:
    ~RclcppBackend() override;

    std::string key() const override;
    std::string displayName() const override;
    std::string transport() const override;
    int priority() const override;
    bool isAvailable() const override;
    std::string summary() const override;
    Var::DictV details() const override;

    bool start(const Data* config_d, Data* runtime_d, std::string& error) override;
    void stop() override;
    bool isStarted() const override;

    Var::ListV listNodes(const std::string& filter = "") const override;
    Var::ListV listTopics(const std::string& filter = "") const override;
    Result topicInfo(const std::string& topic, Data* out) const override;
    Result subscribeTopic(const ros::TopicSubscriptionConfig& config, Data* out) override;
    Result unsubscribeTopic(const std::string& name, Data* out) override;
    Result publishTopic(const ros::TopicPublishRequest& request, Data* out) override;
    Result onceTopic(const ros::TopicOnceRequest& request, Data* out) override;
    Var::ListV listServices(const std::string& filter = "") const override;
    Result serviceInfo(const std::string& service, Data* out) const override;
    Result callService(const ros::ServiceCallRequest& request, Data* out) override;
    Result listParams(const std::string& node_name, Data* out) const override;
    Result getParam(const std::string& node_name, const std::string& name, Data* out) const override;
    Result setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out) const override;

    ::rclcpp::Context::SharedPtr context() const;
    ::rclcpp::Node::SharedPtr node() const;
    ::rclcpp::Executor::SharedPtr executor() const;

private:
    struct SubscriptionState {
        std::mutex mu;
        bool alive = true;
    };

    struct SubscriptionInfo {
        ros::TopicSubscriptionConfig config;
        std::string target_node;
        std::shared_ptr<SubscriptionState> state;
#ifdef VE_ROS_HAS_GENERIC_PUBSUB
        ::rclcpp::GenericSubscription::SharedPtr subscription;
#endif
    };

    std::string inferTopicTypeLocked(const std::string& topic_name) const;
    std::shared_ptr<::rclcpp::AsyncParametersClient> paramClient(
        const ::rclcpp::Node::SharedPtr& node,
        const std::string& remote_node_name) const;

    mutable std::mutex _mu;
    mutable std::mutex _param_clients_mu;
    ::rclcpp::Context::SharedPtr _context;
    ::rclcpp::Node::SharedPtr _node;
    ::rclcpp::Executor::SharedPtr _executor;
    std::thread _spin_thread;
    Data* _runtime_d = nullptr;
    int _domain_id = -1;
    std::string _node_name;
    std::string _node_namespace;
    std::string _node_full_name;
    std::unordered_map<std::string, SubscriptionInfo> _subscriptions;
#ifdef VE_ROS_HAS_GENERIC_PUBSUB
    std::unordered_map<std::string, ::rclcpp::GenericPublisher::SharedPtr> _publishers;
#ifdef VE_ROS_HAS_DYNAMIC_TYPESUPPORT
    std::unordered_map<std::string, std::shared_ptr<DynamicTypesupportBridge>> _publisher_bridges;
#endif
#endif
    mutable std::unordered_map<std::string, std::shared_ptr<::rclcpp::AsyncParametersClient>> _param_clients;
};

ros::Backend* createRclcppBackend();

} // namespace ve::ros2
