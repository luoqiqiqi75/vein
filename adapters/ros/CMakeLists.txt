# =============================================================================
# adapters/ros/CMakeLists.txt
# Modular ROS adapters for Vein — each module is self-contained (CMake, include,
# res, src, test) with strict module boundaries:
#   - base/        -> Vein::veros        (ve.ros)         Backend-neutral ROS facade + YamlS
#   - ros2/rclcpp/ -> Vein::veros2rclcpp (ve.ros2.rclcpp) ROS 2 rclcpp backend + C++ bridge
# =============================================================================

message(STATUS "")
message(STATUS "[adapters/ros]")

add_subdirectory(base)
add_subdirectory(ros2/rclcpp)

message(STATUS "")
