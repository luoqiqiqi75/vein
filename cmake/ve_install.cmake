# =============================================================================
# ve_install.cmake — Install rules for Vein (when VE_INSTALL=ON)
# =============================================================================
# Installs: libve, public headers, and CMake config for find_package(Vein).
# Consumers: target_link_libraries(mytarget PRIVATE Vein::ve)
# No EXPORT used so we avoid exporting build-tree deps (ve_dep_libhv etc.).
# =============================================================================

# --- Config version (so find_package(Vein 2.0) works) ---
include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VeinConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VeinConfigVersion.cmake"
    DESTINATION lib/cmake/Vein
)

# --- Config.cmake (creates Vein::ve imported target) ---
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VeinConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/VeinConfig.cmake"
    INSTALL_DESTINATION lib/cmake/Vein
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/VeinConfig.cmake"
    DESTINATION lib/cmake/Vein
)

# --- CMake helpers usable by consumers (ve_collect_resources / ve_embed_files) ---
# Config includes this so downstream targets can embed res/ into their binaries.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ve_common.cmake"
    DESTINATION lib/cmake/Vein
)

# --- Optional pure-stdlib Python veservice client install (python3 -B -S compatible) ---
option(VE_INSTALL_PYTHON_CLIENT "Install standalone pure-stdlib Python veservice client" OFF)
set(VE_PYTHON_INSTALL_DIR "lib/python" CACHE STRING "Install destination for py/veservice")
if(VE_INSTALL_PYTHON_CLIENT)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/py/veservice"
        DESTINATION "${VE_PYTHON_INSTALL_DIR}"
        FILES_MATCHING PATTERN "*.py"
    )
endif()
