# =============================================================================
# cpp/test/CMakeLists.txt — ve_test executable (pure C++, no Qt)
# =============================================================================

message(STATUS "")
message(STATUS "[ve_test]  core unit tests")

file(GLOB_RECURSE _TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
list(FILTER _TEST_SOURCES EXCLUDE REGEX "/service/")
list(FILTER _TEST_SOURCES EXCLUDE REGEX "/runtime/")
if(VE_SANITIZE_THREAD)
    # 100k/1M-node benches are pointless and very slow under tsan
    list(FILTER _TEST_SOURCES EXCLUDE REGEX "/test_data_bench\\.cpp$")
    message(STATUS "test_data_bench.cpp skipped under ThreadSanitizer")
endif()

add_executable(ve_test ${_TEST_SOURCES})

target_include_directories(ve_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

option(VE_DATA_BENCH_LARGE "Enable extra-large JSON roundtrip benchmarks in ve_test (slow)" ON)
if(VE_DATA_BENCH_LARGE)
    target_compile_definitions(ve_test PRIVATE VE_DATA_BENCH_LARGE=1)
endif()

target_link_libraries(ve_test PRIVATE Vein::ve)

# Isolate startup configuration and default-pool lifecycle from other tests.
add_executable(ve_runtime_config_test runtime/test_runtime_config.cpp main.cpp)
target_include_directories(ve_runtime_config_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ve_runtime_config_test PRIVATE Vein::ve)
target_compile_definitions(ve_runtime_config_test PRIVATE VE_CONFIG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../program")
if(BUILD_SHARED_LIBS AND NOT CMAKE_CROSSCOMPILING)
    # The test host and a dynamically loaded module must share the same Data root.
    add_library(ve_version_probe MODULE runtime/version_probe.cpp)
    target_link_libraries(ve_version_probe PRIVATE Vein::ve)
    add_dependencies(ve_runtime_config_test ve_version_probe)
    target_compile_definitions(ve_runtime_config_test PRIVATE VE_VERSION_PROBE_PATH="$<TARGET_FILE:ve_version_probe>")
endif()
if(NOT "${VE_LOOP_POOL_THREADS}" STREQUAL "")
    target_compile_definitions(ve_runtime_config_test PRIVATE VE_LOOP_POOL_THREADS=${VE_LOOP_POOL_THREADS})
endif()

add_executable(ve_log_bench EXCLUDE_FROM_ALL runtime/bench_log.cpp)
target_link_libraries(ve_log_bench PRIVATE Vein::ve)

add_executable(ve_data_value_bench EXCLUDE_FROM_ALL runtime/bench_data_value.cpp)
target_link_libraries(ve_data_value_bench PRIVATE Vein::ve)

add_executable(ve_var_copy_bench EXCLUDE_FROM_ALL runtime/bench_var_copy.cpp)
target_link_libraries(ve_var_copy_bench PRIVATE Vein::ve)

add_executable(ve_terminal_test runtime/test_terminal_client.cpp)
target_link_libraries(ve_terminal_test PRIVATE Vein::ve ve_dep_libhv)

add_executable(ve_service_test service/test_connections.cpp)
target_link_libraries(ve_service_test PRIVATE Vein::ve ve_dep_libhv)

add_executable(ve_hosting_proxy_test service/test_hosting_proxy.cpp)
target_link_libraries(ve_hosting_proxy_test PRIVATE Vein::ve ve_dep_libhv)

if(UNIX AND NOT ANDROID)
    target_link_libraries(ve_test PRIVATE pthread dl)
    target_link_libraries(ve_runtime_config_test PRIVATE pthread)
    target_link_libraries(ve_log_bench PRIVATE pthread)
    target_link_libraries(ve_data_value_bench PRIVATE pthread)
    target_link_libraries(ve_var_copy_bench PRIVATE pthread)
elseif(ANDROID)
    target_link_libraries(ve_test PRIVATE dl)
endif()

message(STATUS "")

add_test(NAME core COMMAND ve_test)
add_test(NAME runtime_config COMMAND ve_runtime_config_test)
add_test(NAME terminal_client COMMAND ve_terminal_test)
add_test(NAME terminal_remote COMMAND ve_terminal_test tcp)
add_test(NAME terminal_configured COMMAND ve_terminal_test configured)
add_test(NAME terminal_excluded COMMAND ve_terminal_test excluded)
add_test(NAME terminal_conflict COMMAND ve_terminal_test conflict)
set_tests_properties(terminal_client terminal_remote terminal_configured terminal_excluded terminal_conflict
    PROPERTIES TIMEOUT 10 FAIL_REGULAR_EXPRESSION "command queue timeout|unknown: help|unknown: plugin")
add_test(NAME service COMMAND ve_service_test)
add_test(NAME service_shutdown COMMAND ve_service_test --entry-shutdown)
add_test(NAME service_standalone COMMAND ve_service_test --standalone)
add_test(NAME hosting_proxy COMMAND ve_hosting_proxy_test)
set_tests_properties(service service_shutdown service_standalone hosting_proxy PROPERTIES TIMEOUT 90)
