# =============================================================================
# adapters/qt/qml/CMakeLists.txt — Vein::veqtqml (module ve.qt.qml)
# =============================================================================

option(VE_BUILD_QT_QML "Build veqtqml / ve.qt.qml module (needs Qt Qml)" ON)
if(NOT VE_BUILD_QT_QML)
    return()
endif()

find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Qml)
if(NOT TARGET Vein::veqt OR NOT TARGET Qt${QT_VERSION_MAJOR}::Qml)
    message(STATUS "  - Skip veqtqml (requires Vein::veqt and Qt${QT_VERSION_MAJOR} Qml)")
    return()
endif()

ve_resolve_library_target_name(VE_QT_QML_LIBRARY veqtqml)
add_library(${VE_QT_QML_LIBRARY})
add_library(Vein::veqtqml ALIAS ${VE_QT_QML_LIBRARY})

target_compile_definitions(${VE_QT_QML_LIBRARY} PRIVATE VE_QT_QML_LIBRARY)
if(APPLE)
    set_target_properties(${VE_QT_QML_LIBRARY} PROPERTIES INSTALL_RPATH "@loader_path")
elseif(UNIX)
    set_target_properties(${VE_QT_QML_LIBRARY} PROPERTIES INSTALL_RPATH "\$ORIGIN")
endif()

file(GLOB_RECURSE _VE_QT_QML_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h")
file(GLOB_RECURSE _VE_QT_QML_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
target_sources(${VE_QT_QML_LIBRARY} PRIVATE ${_VE_QT_QML_HEADERS} ${_VE_QT_QML_SOURCES})
ve_embed_files(${VE_QT_QML_LIBRARY} PREFIX ve/qt/qml FILES ${CMAKE_CURRENT_SOURCE_DIR}/res/cmd.json)
target_include_directories(${VE_QT_QML_LIBRARY} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(${VE_QT_QML_LIBRARY} PUBLIC Vein::veqt Qt${QT_VERSION_MAJOR}::Qml)

if(MSVC)
    target_compile_options(${VE_QT_QML_LIBRARY} PRIVATE /bigobj)
endif()

message(STATUS "  + veqtqml (ve.qt.qml)")

if(VE_BUILD_TEST)
    add_subdirectory(test)
endif()

if(VE_INSTALL)
    install(TARGETS ${VE_QT_QML_LIBRARY} RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
    install(DIRECTORY include/ DESTINATION include FILES_MATCHING PATTERN "*.h")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/veqtqml.cmake.in" "${CMAKE_CURRENT_BINARY_DIR}/veqtqml.cmake" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/veqtqml.cmake" DESTINATION lib/cmake/Vein/adapters)
endif()
