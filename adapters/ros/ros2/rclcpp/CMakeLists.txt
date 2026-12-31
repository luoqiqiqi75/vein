# =============================================================================
# adapters/ros/ros2/rclcpp/CMakeLists.txt — Vein::veros2rclcpp (ve.ros2.rclcpp)
# =============================================================================

option(VE_BUILD_ROS2_RCLCPP "Build ve.ros2.rclcpp backend module (needs ROS 2 rclcpp)" ON)
if(NOT VE_BUILD_ROS2_RCLCPP)
    return()
endif()

if(NOT TARGET Vein::veros)
    message(STATUS "  - Skip veros2rclcpp (Vein::veros target not available)")
    return()
endif()

find_package(Python3 QUIET COMPONENTS Interpreter)
find_package(ament_cmake QUIET)
if(Python3_FOUND AND ament_cmake_FOUND)
    find_package(rclcpp QUIET)
endif()

if(NOT Python3_FOUND OR NOT ament_cmake_FOUND OR NOT rclcpp_FOUND)
    message(STATUS "  - Skip veros2rclcpp (ROS 2 ament_cmake / rclcpp not found)")
    return()
endif()

ve_resolve_library_target_name(VE_ROS2_RCLCPP_LIBRARY veros2rclcpp)
add_library(${VE_ROS2_RCLCPP_LIBRARY})
add_library(Vein::veros2rclcpp ALIAS ${VE_ROS2_RCLCPP_LIBRARY})

target_compile_features(${VE_ROS2_RCLCPP_LIBRARY} PUBLIC cxx_std_17)
target_compile_definitions(${VE_ROS2_RCLCPP_LIBRARY} PRIVATE
    VE_ROS2_RCLCPP_LIBRARY
    VE_ROS2_RCLCPP_VERSION="${rclcpp_VERSION}"
)

if(APPLE)
    set_target_properties(${VE_ROS2_RCLCPP_LIBRARY} PROPERTIES INSTALL_RPATH "@loader_path")
elseif(UNIX)
    set_target_properties(${VE_ROS2_RCLCPP_LIBRARY} PROPERTIES INSTALL_RPATH "\$ORIGIN")
endif()

file(GLOB_RECURSE _VE_ROS2_RCLCPP_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/ve/ros2/*.h"
)

set(_VE_ROS2_RCLCPP_SOURCES
    src/rclcpp_module.cpp
    src/rclcpp_backend.h
    src/rclcpp_backend.cpp
)

if(NOT rclcpp_VERSION VERSION_LESS "3.0.0")
    list(APPEND _VE_ROS2_RCLCPP_SOURCES
        src/dynamic_typesupport_bridge.h
        src/dynamic_typesupport_bridge.cpp
    )
    target_compile_definitions(${VE_ROS2_RCLCPP_LIBRARY} PRIVATE
        VE_ROS_HAS_DYNAMIC_TYPESUPPORT=1
        VE_ROS_HAS_GENERIC_PUBSUB=1
    )
    if(NOT rclcpp_VERSION VERSION_LESS "28.0.0")
        target_compile_definitions(${VE_ROS2_RCLCPP_LIBRARY} PRIVATE
            VE_ROS_HAS_GENERIC_SERVICE=1
        )
    else()
        message(STATUS "  - rclcpp ${rclcpp_VERSION} < 28.0: GenericClient service calls unavailable")
    endif()
else()
    message(STATUS "  - rclcpp ${rclcpp_VERSION} < 3.0: dynamic typesupport & generic pub/sub unavailable")
endif()

target_sources(${VE_ROS2_RCLCPP_LIBRARY} PRIVATE
    ${_VE_ROS2_RCLCPP_HEADERS}
    ${_VE_ROS2_RCLCPP_SOURCES}
)

target_include_directories(${VE_ROS2_RCLCPP_LIBRARY} PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_include_directories(${VE_ROS2_RCLCPP_LIBRARY} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(${VE_ROS2_RCLCPP_LIBRARY} PUBLIC Vein::veros)
ament_target_dependencies(${VE_ROS2_RCLCPP_LIBRARY} PUBLIC rclcpp)

add_custom_command(
    TARGET ${VE_ROS2_RCLCPP_LIBRARY} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/ros.json"
        "$<TARGET_FILE_DIR:${VE_ROS2_RCLCPP_LIBRARY}>/ros.json"
    COMMENT "Copy ros.json next to ${VE_ROS2_RCLCPP_LIBRARY}"
)

message(STATUS "  + veros2rclcpp (ve.ros2.rclcpp: rclcpp ${rclcpp_VERSION})")

if(VE_BUILD_TEST)
    add_subdirectory(test)
endif()

if(VE_INSTALL)
    install(TARGETS ${VE_ROS2_RCLCPP_LIBRARY}
        RUNTIME DESTINATION bin
        LIBRARY DESTINATION lib
        ARCHIVE DESTINATION lib
    )
    install(DIRECTORY include/ DESTINATION include FILES_MATCHING PATTERN "*.h")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/veros2rclcpp.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/veros2rclcpp.cmake"
        @ONLY
    )
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/veros2rclcpp.cmake"
        DESTINATION lib/cmake/Vein/adapters
    )
endif()
