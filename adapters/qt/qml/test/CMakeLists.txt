# =============================================================================
# adapters/qt/qml/test/CMakeLists.txt — veqtqml_test (ve.qt.qml unit tests)
# =============================================================================

message(STATUS "    + veqtqml_test")

add_executable(veqtqml_test
    main.cpp
    test_qt_qml.cpp
)

target_include_directories(veqtqml_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/cpp/test
)

target_link_libraries(veqtqml_test PRIVATE Vein::veqtqml)
add_test(NAME veqtqml_test COMMAND veqtqml_test)

if(UNIX AND NOT ANDROID)
    target_link_libraries(veqtqml_test PRIVATE pthread dl)
elseif(ANDROID)
    target_link_libraries(veqtqml_test PRIVATE dl)
endif()
