# =============================================================================
# adapters/qt/browser/CMakeLists.txt — veqtbrowser (module ve.qt.browser)
# =============================================================================
#
# Loaded by ve.exe via plugins (browser.json). QML is started by ve.qt.qml.
# Zero CMake/compile/link coupling to veqt or veqtqml — coordinates via ve::Data.

option(VE_BUILD_QT_BROWSER "Build veqtbrowser / ve.qt.browser plugin (needs WebView)" ON)
if(NOT VE_BUILD_QT_BROWSER)
    return()
endif()

find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Quick WebView)
if(NOT TARGET Qt${QT_VERSION_MAJOR}::Quick OR NOT TARGET Qt${QT_VERSION_MAJOR}::WebView)
    message(STATUS "  - Skip veqtbrowser (Qt${QT_VERSION_MAJOR} Quick/WebView not found)")
    return()
endif()

option(VE_QT_BROWSER_DEPLOY_WEBAPP "Copy built-in res/webapp/ next to veqtbrowser on each build" ON)

set(_BROWSER_SOURCES
    src/BrowserModule.cpp
    src/BrowserModule.h
    res/browser.qrc
)

file(GLOB_RECURSE _BROWSER_QML CONFIGURE_DEPENDS res/qml/*.qml)

add_library(veqtbrowser ${_BROWSER_SOURCES} ${_BROWSER_QML})

ve_embed_files(veqtbrowser
    PREFIX ve/qt/browser
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/res/cmd.json
)

target_link_libraries(veqtbrowser PRIVATE
    Vein::ve
    Qt${QT_VERSION_MAJOR}::Quick
    Qt${QT_VERSION_MAJOR}::WebView
)

target_include_directories(veqtbrowser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_custom_command(
    TARGET veqtbrowser POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/browser.json
        $<TARGET_FILE_DIR:veqtbrowser>/browser.json
    COMMENT "Copy browser.json next to veqtbrowser"
)

if(VE_QT_BROWSER_DEPLOY_WEBAPP)
    set_property(TARGET veqtbrowser APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/res/webapp/index.html"
        "${PROJECT_SOURCE_DIR}/js/veservice.js")
    add_custom_command(
        TARGET veqtbrowser POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/res/webapp
            $<TARGET_FILE_DIR:veqtbrowser>/webapp
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${PROJECT_SOURCE_DIR}/js/veservice.js
            $<TARGET_FILE_DIR:veqtbrowser>/webapp/veservice.js
        COMMENT "Copy webapp/ and veservice.js next to veqtbrowser"
    )
endif()

message(STATUS "  + veqtbrowser (ve.qt.browser)")

if(VE_BUILD_TEST)
    add_subdirectory(test)
endif()
