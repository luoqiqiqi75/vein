# =============================================================================
# qt/CMakeLists.txt
# VE + Qt - builds libveqt from include/ + src/, plus module DLLs in program/
#
# Self-checks: probes for Qt5/Qt6, returns early if not found.
# =============================================================================

# --- Probe for Qt ---
find_package(QT NAMES Qt6 Qt5 QUIET COMPONENTS Core)
if(NOT QT_FOUND)
    message(STATUS "")
    message(STATUS "[SKIP] libveqt — Qt5/Qt6 not found")
    message(STATUS "       Set CMAKE_PREFIX_PATH to your Qt installation to enable.")
    message(STATUS "")
    return()
endif()

set(VE_QT_COMPONENTS Core Widgets)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS ${VE_QT_COMPONENTS})

message(STATUS "")
message(STATUS "[libveqt]  Qt${QT_VERSION_MAJOR} ${Qt${QT_VERSION_MAJOR}_VERSION}")

# --- Qt auto-processors ---
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# --- Build options ---
option(VE_BUILD_QT_QML     "Build QML bridge (needs Qt Qml)"              ON)
option(VE_BUILD_QT_BROWSER "Build veqtbrowser module DLL (WebView)"       ON)

# --- Output library name ---
ve_resolve_library_target_name(VE_QT_LIBRARY veqt)

# ==========================================================
# Create the single library target (SHARED on desktop, STATIC on iOS)
# ==========================================================
add_library(${VE_QT_LIBRARY})

add_library(Vein::veqt ALIAS ${VE_QT_LIBRARY})
target_compile_definitions(${VE_QT_LIBRARY} PRIVATE VE_QT_LIBRARY)
if(APPLE)
    set_target_properties(${VE_QT_LIBRARY} PROPERTIES INSTALL_RPATH "@loader_path")
elseif(UNIX)
    set_target_properties(${VE_QT_LIBRARY} PROPERTIES INSTALL_RPATH "\$ORIGIN")
endif()
target_link_libraries(${VE_QT_LIBRARY}
    PUBLIC Vein::ve Qt${QT_VERSION_MAJOR}::Core
    PRIVATE Qt${QT_VERSION_MAJOR}::Widgets
)

# ==========================================================
# Public headers — single unified include/
# ==========================================================
target_include_directories(${VE_QT_LIBRARY} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# ==========================================================
# QML bridge probe (before ve_collect to decide source filtering)
# ==========================================================
set(_VE_QT_HAS_QML OFF)
if(VE_BUILD_QT_QML OR VE_BUILD_QT_BROWSER)
    find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Qml)
    if(TARGET Qt${QT_VERSION_MAJOR}::Qml)
        set(_VE_QT_HAS_QML ON)
    endif()
endif()

# ==========================================================
# Library sources
# ==========================================================
ve_collect(${CMAKE_CURRENT_SOURCE_DIR} _QT)

# quick_data.cpp is core Qt bridge (no Qml dependency), always built.
# qml_register.cpp and qt_launch_module.cpp require Qt::Qml, filter them out if not available.
if(NOT _VE_QT_HAS_QML)
    list(FILTER _QT_ALL EXCLUDE REGEX ".*/src/qml/(qml_register|qt_launch_module)\\.cpp$")
endif()

target_sources(${VE_QT_LIBRARY} PRIVATE ${_QT_ALL})

if(MSVC)
    target_compile_options(${VE_QT_LIBRARY} PRIVATE /bigobj)
endif()

# --- Platform libs ---
if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(${VE_QT_LIBRARY} PRIVATE dl)
endif()

# ==========================================================
# QML bridge (conditional)
# ==========================================================
if(_VE_QT_HAS_QML)
    target_link_libraries(${VE_QT_LIBRARY} PUBLIC Qt${QT_VERSION_MAJOR}::Qml)
    message(STATUS "  + QML bridge")
elseif(VE_BUILD_QT_QML)
    message(STATUS "  - Skip QML bridge (Qt${QT_VERSION_MAJOR} Qml not found)")
endif()

# ==========================================================
# Module DLLs (loaded at runtime by ve.exe)
# ==========================================================
if(VE_BUILD_QT_BROWSER)
    if(NOT _VE_QT_HAS_QML)
        message(STATUS "  - Skip veqtbrowser (requires Qt${QT_VERSION_MAJOR} Qml)")
    else()
        find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Quick WebView)
        if(TARGET Qt${QT_VERSION_MAJOR}::Quick AND TARGET Qt${QT_VERSION_MAJOR}::WebView)
            add_subdirectory(program/browser)
            message(STATUS "  + veqtbrowser (module DLL)")
        else()
            message(STATUS "  - Skip veqtbrowser (Qt${QT_VERSION_MAJOR} Quick/WebView not found)")
        endif()
    endif()
endif()

message(STATUS "")

if(VE_BUILD_TEST)
    add_subdirectory(test)
endif()

if(VE_INSTALL)
    install(TARGETS ${VE_QT_LIBRARY} RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
    if(_VE_QT_HAS_QML)
        install(DIRECTORY include/ DESTINATION include)
    else()
        install(DIRECTORY include/ DESTINATION include
            REGEX "qml/qml_register\\.h$" EXCLUDE
        )
    endif()
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/veqt.cmake.in" "${CMAKE_CURRENT_BINARY_DIR}/veqt.cmake" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/veqt.cmake" DESTINATION lib/cmake/Vein/adapters)
endif()
