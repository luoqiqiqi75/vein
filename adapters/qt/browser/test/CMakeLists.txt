# =============================================================================
# adapters/qt/browser/test/CMakeLists.txt — veqtbrowser_test (ve.qt.browser)
# =============================================================================

message(STATUS "    + veqtbrowser_test")

add_executable(veqtbrowser_test
    main.cpp
    test_qt_browser.cpp
)

target_include_directories(veqtbrowser_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/cpp/test
)

target_link_libraries(veqtbrowser_test PRIVATE Vein::ve Qt${QT_VERSION_MAJOR}::Core)
target_compile_definitions(veqtbrowser_test PRIVATE
    VE_QT_BROWSER_PLUGIN_FILE="$<TARGET_FILE:veqtbrowser>"
)
add_dependencies(veqtbrowser_test veqtbrowser)
add_test(NAME veqtbrowser_test COMMAND veqtbrowser_test)

if(UNIX AND NOT ANDROID)
    target_link_libraries(veqtbrowser_test PRIVATE pthread dl)
elseif(ANDROID)
    target_link_libraries(veqtbrowser_test PRIVATE dl)
endif()
