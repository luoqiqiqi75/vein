#pragma once

#include "ve/core/var.h"

#include <rclcpp/serialized_message.hpp>

namespace ve::ros2 {

class DynamicTypesupportBridge
{
public:
    DynamicTypesupportBridge() = default;
    explicit DynamicTypesupportBridge(const std::string& type, std::string& error);

    bool initialize(const std::string& type, std::string& error);
    bool initializeService(const std::string& srv_type, std::string& error);
    bool isReady() const { return _ready; }
    bool isService() const { return _is_service; }
    const std::string& type() const { return _type; }

    bool deserializeToVar(const ::rclcpp::SerializedMessage& message,
                          Var& out,
                          std::string& error) const;
    bool serializeFromVar(const Var& value,
                          ::rclcpp::SerializedMessage& out,
                          std::string& error) const;

    std::shared_ptr<void> requestFromVar(const Var& value,
                                         std::string& error) const;
    bool responseToVar(const void* response,
                       Var& out,
                       std::string& error) const;

private:
    bool _ready = false;
    bool _is_service = false;
    std::string _type;

    struct Private;
    std::shared_ptr<Private> _p;
};

} // namespace ve::ros2
