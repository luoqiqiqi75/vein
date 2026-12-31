# =============================================================================
# adapters/qt/base/test/CMakeLists.txt — veqt_test (ve.qt unit tests)
# =============================================================================

message(STATUS "    + veqt_test")

add_executable(veqt_test
    main.cpp
    test_qt_data_bridge.cpp
    test_qt_loop.cpp
    test_qt_module.cpp
    test_qt_schema.cpp
)

target_include_directories(veqt_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/cpp/test
)

target_link_libraries(veqt_test PRIVATE Vein::veqt)
add_test(NAME veqt_test COMMAND veqt_test)

if(UNIX AND NOT ANDROID)
    target_link_libraries(veqt_test PRIVATE pthread dl)
elseif(ANDROID)
    target_link_libraries(veqt_test PRIVATE dl)
endif()
