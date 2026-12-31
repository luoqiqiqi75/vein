# =============================================================================
# adapters/qt/base/CMakeLists.txt — Vein::veqt (module ve.qt)
# =============================================================================

find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core)

option(VE_BUILD_QT_GUI "Enable QGuiApplication support in ve.qt (needs Qt Gui)" ON)

ve_resolve_library_target_name(VE_QT_LIBRARY veqt)
add_library(${VE_QT_LIBRARY})
add_library(Vein::veqt ALIAS ${VE_QT_LIBRARY})

target_compile_definitions(${VE_QT_LIBRARY} PRIVATE VE_QT_LIBRARY)
if(APPLE)
    set_target_properties(${VE_QT_LIBRARY} PROPERTIES INSTALL_RPATH "@loader_path")
elseif(UNIX)
    set_target_properties(${VE_QT_LIBRARY} PROPERTIES INSTALL_RPATH "\$ORIGIN")
endif()

file(GLOB_RECURSE _VE_QT_BASE_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h")
file(GLOB_RECURSE _VE_QT_BASE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
target_sources(${VE_QT_LIBRARY} PRIVATE ${_VE_QT_BASE_HEADERS} ${_VE_QT_BASE_SOURCES})
ve_embed_files(${VE_QT_LIBRARY} PREFIX ve/qt FILES ${CMAKE_CURRENT_SOURCE_DIR}/res/cmd.json)
target_include_directories(${VE_QT_LIBRARY} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(${VE_QT_LIBRARY} PUBLIC Vein::ve Qt${QT_VERSION_MAJOR}::Core)

if(VE_BUILD_QT_GUI)
    find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Gui)
    if(TARGET Qt${QT_VERSION_MAJOR}::Gui)
        target_link_libraries(${VE_QT_LIBRARY} PRIVATE Qt${QT_VERSION_MAJOR}::Gui)
        target_compile_definitions(${VE_QT_LIBRARY} PRIVATE VE_QT_HAS_GUI)
        message(STATUS "  + veqt (ve.qt: Core + optional Gui)")
    else()
        message(STATUS "  + veqt (ve.qt: Core only; Qt${QT_VERSION_MAJOR} Gui not found)")
    endif()
else()
    message(STATUS "  + veqt (ve.qt: Core only)")
endif()

if(MSVC)
    target_compile_options(${VE_QT_LIBRARY} PRIVATE /bigobj)
endif()
if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(${VE_QT_LIBRARY} PRIVATE dl)
endif()

if(VE_BUILD_TEST)
    add_subdirectory(test)
endif()

if(VE_INSTALL)
    install(TARGETS ${VE_QT_LIBRARY} RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
    install(DIRECTORY include/ DESTINATION include FILES_MATCHING PATTERN "*.h")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/veqt.cmake.in" "${CMAKE_CURRENT_BINARY_DIR}/veqt.cmake" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/veqt.cmake" DESTINATION lib/cmake/Vein/adapters)
endif()
