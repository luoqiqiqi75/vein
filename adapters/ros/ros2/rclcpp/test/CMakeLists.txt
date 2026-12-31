# =============================================================================
# adapters/ros/ros2/rclcpp/test/CMakeLists.txt — veros2rclcpp_test
# =============================================================================

message(STATUS "    + veros2rclcpp_test")

set(_VEROS2RCLCPP_TEST_SOURCES
    main.cpp
    test_dynamic_service_bridge.cpp
    test_rclcpp_integration.cpp
)

if(NOT rclcpp_VERSION VERSION_LESS "28.0.0")
    list(APPEND _VEROS2RCLCPP_TEST_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/dynamic_typesupport_bridge.cpp
    )
endif()

add_executable(veros2rclcpp_test ${_VEROS2RCLCPP_TEST_SOURCES})

target_compile_features(veros2rclcpp_test PRIVATE cxx_std_17)
target_include_directories(veros2rclcpp_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${PROJECT_SOURCE_DIR}/cpp/test
)

if(NOT rclcpp_VERSION VERSION_LESS "3.0.0")
    target_compile_definitions(veros2rclcpp_test PRIVATE
        VE_ROS_HAS_DYNAMIC_TYPESUPPORT=1
        VE_ROS_HAS_GENERIC_PUBSUB=1
    )
endif()
if(NOT rclcpp_VERSION VERSION_LESS "28.0.0")
    target_compile_definitions(veros2rclcpp_test PRIVATE
        VE_ROS_HAS_GENERIC_SERVICE=1
    )
endif()

target_link_libraries(veros2rclcpp_test PRIVATE Vein::veros2rclcpp)

find_package(rcl_interfaces QUIET)
if(rcl_interfaces_FOUND)
    ament_target_dependencies(veros2rclcpp_test PUBLIC rcl_interfaces)
endif()

add_test(NAME veros2rclcpp_test COMMAND veros2rclcpp_test)
