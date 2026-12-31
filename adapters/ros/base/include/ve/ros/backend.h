// ----------------------------------------------------------------------------
// backend.h — Backend-neutral ROS backend interface and Factory helpers
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/command.h"
#include "ve/core/factory.h"
#include "ve/ros/global.h"
#include "ve/ros/types.h"

namespace ve::ros {

struct BackendMeta
{
    std::string display_name;
    std::string transport;
    int         priority = 100;
    std::string summary;
};

class VE_ROS_API Backend
{
public:
    virtual ~Backend();

    virtual std::string key() const = 0;
    virtual std::string displayName() const { return key(); }
    virtual std::string transport() const { return {}; }
    virtual int         priority() const { return 100; }
    virtual bool        isAvailable() const { return true; }
    virtual std::string summary() const { return {}; }
    virtual Var::DictV  details() const { return {}; }

    virtual bool start(const Data* config_d, Data* runtime_d, std::string& error) = 0;
    virtual void stop() = 0;
    virtual bool isStarted() const = 0;

    virtual Var::ListV listNodes(const std::string& filter = "") const = 0;
    virtual Var::ListV listTopics(const std::string& filter = "") const = 0;
    virtual Result     topicInfo(const std::string& topic, Data* out) const = 0;
    virtual Result     subscribeTopic(const TopicSubscriptionConfig& config, Data* out) = 0;
    virtual Result     unsubscribeTopic(const std::string& name, Data* out) = 0;
    virtual Result     publishTopic(const TopicPublishRequest& request, Data* out) = 0;
    virtual Result     onceTopic(const TopicOnceRequest& request, Data* out) = 0;
    virtual Var::ListV listServices(const std::string& filter = "") const = 0;
    virtual Result     serviceInfo(const std::string& service, Data* out) const = 0;
    virtual Result     callService(const ServiceCallRequest& request, Data* out) = 0;
    virtual Result     listParams(const std::string& node_name, Data* out) const = 0;
    virtual Result     getParam(const std::string& node_name, const std::string& name, Data* out) const = 0;
    virtual Result     setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out) const = 0;

    void info(Data* out) const;
};

using BackendPtr       = std::shared_ptr<Backend>;
using BackendFactoryFn = std::function<Backend*()>;

VE_ROS_API Factory&   backendFactory();
VE_ROS_API Data*      registerBackend(const std::string& key, BackendFactoryFn creator, const BackendMeta& meta = {});
VE_ROS_API bool       unregisterBackend(const std::string& key);
VE_ROS_API BackendPtr createBackend(const std::string& key);
VE_ROS_API BackendPtr activeBackend();

VE_ROS_API std::string env(const std::string& name, const std::string& def = "");
VE_ROS_API void        envInfo(Data* out);

} // namespace ve::ros
