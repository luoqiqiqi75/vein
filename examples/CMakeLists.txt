add_executable(ve_example_local local.cpp)
target_link_libraries(ve_example_local PRIVATE Vein::ve)

add_executable(ve_example_server server.cpp plugin/job.cpp)
ve_collect_resources(ve_example_server "${CMAKE_CURRENT_SOURCE_DIR}/plugin" PREFIX example)
target_link_libraries(ve_example_server PRIVATE Vein::ve)

if(VE_BUILD_TEST)
    add_test(NAME example_local COMMAND ve_example_local)
endif()
