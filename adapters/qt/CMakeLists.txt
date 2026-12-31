# =============================================================================
# adapters/qt/CMakeLists.txt
# Modular Qt adapters for Vein — each module is self-contained (CMake, include,
# res, src, test) with strict module boundaries:
#   - base/    -> Vein::veqt      (ve.qt)         Core runtime + optional Gui
#   - qml/     -> Vein::veqtqml   (ve.qt.qml)     QML engine + import Vein 1.0
#   - browser/ -> veqtbrowser     (ve.qt.browser) Decoupled WebView shell plugin
# =============================================================================

find_package(QT NAMES Qt6 Qt5 QUIET COMPONENTS Core)
if(NOT QT_FOUND)
    message(STATUS "")
    message(STATUS "[SKIP] adapters/qt — Qt5/Qt6 Core not found")
    message(STATUS "       Set CMAKE_PREFIX_PATH to your Qt installation to enable.")
    message(STATUS "")
    return()
endif()

message(STATUS "")
message(STATUS "[adapters/qt]  Qt${QT_VERSION_MAJOR} ${QT_VERSION}")

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

add_subdirectory(base)
add_subdirectory(qml)
add_subdirectory(browser)

message(STATUS "")
