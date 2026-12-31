// ----------------------------------------------------------------------------
// rclcpp_module.cpp — ve::ros2::Ros2RclcppModule (ve.ros2.rclcpp)
// ----------------------------------------------------------------------------

#include "rclcpp_backend.h"

#include "ve/core/module.h"

#ifndef VE_ROS2_RCLCPP_VERSION
#define VE_ROS2_RCLCPP_VERSION ""
#endif

namespace ve::ros2 {

class Ros2RclcppModule : public Module
{
public:
    ~Ros2RclcppModule() override
    {
        if (_registered) {
            ros::unregisterBackend("ros2.rclcpp");
            _registered = false;
        }
    }

protected:
    void init() override
    {
        ros::BackendMeta meta;
        meta.display_name = "ROS 2 rclcpp";
        meta.transport = "rmw";
        meta.priority = 20;
        meta.summary = "Primary ROS 2 backend using rclcpp and the active RMW implementation.";

        ros::registerBackend("ros2.rclcpp", createRclcppBackend, meta);
        _registered = true;

        Data* rt = data()->at("runtime");
        rt->set("registered", true);
        rt->set("rclcpp_version", std::string(VE_ROS2_RCLCPP_VERSION));
#ifdef VE_ROS_HAS_GENERIC_PUBSUB
        rt->set("has_generic_pubsub", true);
#else
        rt->set("has_generic_pubsub", false);
#endif
#ifdef VE_ROS_HAS_GENERIC_SERVICE
        rt->set("has_generic_service", true);
#else
        rt->set("has_generic_service", false);
#endif
    }

    void deinit() override
    {
        if (_registered) {
            ros::unregisterBackend("ros2.rclcpp");
            _registered = false;
        }
        data()->at("runtime")->set("registered", false);
    }

private:
    bool _registered = false;
};

} // namespace ve::ros2

VE_REGISTER_PRIORITY_MODULE(ve.ros2.rclcpp, ve::ros2::Ros2RclcppModule, 35, 1)
