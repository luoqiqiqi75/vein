// ----------------------------------------------------------------------------
// rclcpp.h — Public C++ bridge for native ROS 2 rclcpp business modules
// ----------------------------------------------------------------------------
#pragma once

#include "ve/ros.h"
#include "ve/ros2/rclcpp/global.h"

#include <rclcpp/rclcpp.hpp>

namespace ve::ros2 {

VE_ROS2_RCLCPP_API ::rclcpp::Context::SharedPtr context();
VE_ROS2_RCLCPP_API ::rclcpp::Node::SharedPtr node();
VE_ROS2_RCLCPP_API ::rclcpp::Executor::SharedPtr executor();

VE_ROS2_RCLCPP_API ::rclcpp::QoS toRclcppQos(const ros::QosProfile& qos);
VE_ROS2_RCLCPP_API Var parameterValueToVar(const ::rclcpp::ParameterValue& value);
VE_ROS2_RCLCPP_API bool varToParameterValue(const Var& value,
                                           ::rclcpp::ParameterValue& out,
                                           std::string& error);

} // namespace ve::ros2
