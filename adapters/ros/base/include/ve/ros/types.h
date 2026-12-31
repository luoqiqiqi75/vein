// ----------------------------------------------------------------------------
// types.h — Backend-neutral ROS value types
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/var.h"

namespace ve::ros {

struct QosProfile
{
    std::string reliability = "reliable";
    std::string durability  = "volatile";
    std::string history     = "keep_last";
    int         depth       = 10;
};

struct TopicSubscriptionConfig
{
    std::string name;
    std::string topic;
    std::string type;
    std::string target_node;
    std::string payload_format = "yaml";
    QosProfile  qos;
};

struct TopicPublishRequest
{
    std::string topic;
    std::string type;
    std::string payload;
    Var         value;
    bool        has_value      = false;
    std::string payload_format = "yaml";
    QosProfile  qos;
};

struct TopicOnceRequest
{
    std::string topic;
    std::string type;
    std::string target_node;
    std::string payload_format = "yaml";
    int         timeout_ms     = 3000;
    QosProfile  qos;
};

struct ServiceCallRequest
{
    std::string service;
    std::string type;
    std::string request;
    Var         value;
    bool        has_value           = false;
    std::string payload_format      = "yaml";
    int         timeout_wait_ms     = 5000;
    int         timeout_response_ms = 10000;
};

} // namespace ve::ros
