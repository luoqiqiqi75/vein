# =============================================================================
# adapters/ros/base/test/CMakeLists.txt — veros_test (ve.ros unit tests)
# =============================================================================

message(STATUS "    + veros_test")

add_executable(veros_test
    main.cpp
    test_yaml_schema.cpp
    test_ros_module.cpp
)

target_include_directories(veros_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/cpp/test
)

target_link_libraries(veros_test PRIVATE Vein::veros)
add_test(NAME veros_test COMMAND veros_test)

if(UNIX AND NOT ANDROID)
    target_link_libraries(veros_test PRIVATE pthread dl)
elseif(ANDROID)
    target_link_libraries(veros_test PRIVATE dl)
endif()
