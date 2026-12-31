// ----------------------------------------------------------------------------
// test_dynamic_service_bridge.cpp — DynamicTypesupportBridge C++ service tests
// ----------------------------------------------------------------------------

#include "ve_test.h"

#ifdef VE_ROS_HAS_GENERIC_SERVICE

#include "dynamic_typesupport_bridge.h"

#include "ve/core/var.h"

#include <rcl_interfaces/srv/get_parameters.hpp>
#include <rcl_interfaces/srv/set_logger_levels.hpp>

using namespace ve;

VE_TEST(dynamic_service_bridge_nested_struct_and_strings) {
    using Bridge = ve::ros2::DynamicTypesupportBridge;
    using Service = rcl_interfaces::srv::SetLoggerLevels;

    Bridge bridge;
    std::string error;
    VE_ASSERT(bridge.initializeService("rcl_interfaces/srv/SetLoggerLevels", error));
    VE_ASSERT(bridge.isReady());
    VE_ASSERT(bridge.isService());

    Var::DictV logger;
    logger["name"] = Var("kinematics");
    logger["level"] = Var(static_cast<int64_t>(20));

    Var::ListV levels;
    levels.push_back(Var(std::move(logger)));

    Var::DictV request_value;
    request_value["levels"] = Var(std::move(levels));

    auto request = bridge.requestFromVar(Var(std::move(request_value)), error);
    VE_ASSERT(request != nullptr);
    if (!request) return;

    const auto* typed_request = static_cast<const Service::Request*>(request.get());
    VE_ASSERT_EQ(typed_request->levels.size(), static_cast<std::size_t>(1));
    VE_ASSERT_EQ(typed_request->levels[0].name, std::string("kinematics"));
    VE_ASSERT_EQ(static_cast<int>(typed_request->levels[0].level), 20);

    Service::Response response;
    rcl_interfaces::msg::SetLoggerLevelsResult result;
    result.successful = false;
    result.reason = "logger rejected";
    response.results.push_back(std::move(result));

    Var response_value;
    VE_ASSERT(bridge.responseToVar(&response, response_value, error));
    VE_ASSERT(response_value.isDict());

    const auto& results = response_value.toDict().value("results");
    VE_ASSERT(results.isList());
    VE_ASSERT_EQ(results.toList().size(), static_cast<std::size_t>(1));

    const auto& decoded = results.toList().front();
    VE_ASSERT(decoded.isDict());
    VE_ASSERT_EQ(decoded.toDict().value("successful").toBool(true), false);
    VE_ASSERT_EQ(decoded.toDict().value("reason").toString(), std::string("logger rejected"));
}

VE_TEST(dynamic_service_bridge_string_and_bool_sequences) {
    using Bridge = ve::ros2::DynamicTypesupportBridge;
    using ArrayService = rcl_interfaces::srv::GetParameters;

    Bridge array_bridge;
    std::string error;
    VE_ASSERT(array_bridge.initializeService("rcl_interfaces/srv/GetParameters", error));

    Var::ListV names;
    names.push_back(Var("first"));
    names.push_back(Var("second"));
    Var::DictV array_request_value;
    array_request_value["names"] = Var(std::move(names));

    auto array_request = array_bridge.requestFromVar(Var(std::move(array_request_value)), error);
    VE_ASSERT(array_request != nullptr);
    if (!array_request) return;

    const auto* typed_array_request =
        static_cast<const ArrayService::Request*>(array_request.get());
    VE_ASSERT_EQ(typed_array_request->names.size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(typed_array_request->names[0], std::string("first"));
    VE_ASSERT_EQ(typed_array_request->names[1], std::string("second"));

    ArrayService::Response array_response;
    rcl_interfaces::msg::ParameterValue parameter_value;
    parameter_value.string_array_value = {"first", "second"};
    parameter_value.bool_array_value = {true, false};
    array_response.values.push_back(std::move(parameter_value));

    Var array_response_value;
    VE_ASSERT(array_bridge.responseToVar(&array_response, array_response_value, error));

    const auto& values = array_response_value.toDict().value("values");
    VE_ASSERT(values.isList());
    VE_ASSERT_EQ(values.toList().size(), static_cast<std::size_t>(1));

    const auto& decoded_value = values.toList().front().toDict();
    const auto& decoded_strings = decoded_value.value("string_array_value");
    VE_ASSERT(decoded_strings.isList());
    VE_ASSERT_EQ(decoded_strings.toList().size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(decoded_strings.toList()[0].toString(), std::string("first"));
    VE_ASSERT_EQ(decoded_strings.toList()[1].toString(), std::string("second"));

    const auto& decoded_bools = decoded_value.value("bool_array_value");
    VE_ASSERT(decoded_bools.isList());
    VE_ASSERT_EQ(decoded_bools.toList().size(), static_cast<std::size_t>(2));
    VE_ASSERT_EQ(decoded_bools.toList()[0].toBool(false), true);
    VE_ASSERT_EQ(decoded_bools.toList()[1].toBool(true), false);
}

#endif // VE_ROS_HAS_GENERIC_SERVICE
