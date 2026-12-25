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
