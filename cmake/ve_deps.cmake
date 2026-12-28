# Vendored sources are self-contained. VE_DEPS_ROOT may point to a local mirror.
if(NOT DEFINED VE_DEPS_ROOT)
  set(VE_DEPS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/cpp/deps")
endif()

# =============================================================================
# 内置依赖 (shipped in cpp/deps/)
# =============================================================================

# --- spdlog (header-only, includes bundled fmt) ---
set(VE_DEPS_SPDLOG_ROOT "${VE_DEPS_ROOT}/spdlog")
add_library(ve_dep_spdlog INTERFACE)
target_include_directories(ve_dep_spdlog INTERFACE "${VE_DEPS_SPDLOG_ROOT}/include")

# --- OpenSSL (optional, enables HTTPS/WSS in libhv) ---
if(NOT TARGET OpenSSL::SSL AND NOT DEFINED VE_ENABLE_SSL)
    find_package(OpenSSL QUIET)
endif()
if(TARGET OpenSSL::SSL)
    option(VE_ENABLE_SSL "Enable HTTPS/WSS via OpenSSL in libhv" ON)
else()
    option(VE_ENABLE_SSL "Enable HTTPS/WSS via OpenSSL in libhv" OFF)
endif()
if(VE_ENABLE_SSL AND NOT TARGET OpenSSL::SSL)
    find_package(OpenSSL REQUIRED)
endif()
message(STATUS "TLS/SSL (OpenSSL): ${VE_ENABLE_SSL}")

# --- libhv (static .a/.lib into libve, BSD-3, C/C++ network & HTTP/WS stack) ---
set(VE_DEPS_LIBHV_ROOT "${VE_DEPS_ROOT}/libhv")
if(NOT EXISTS "${VE_DEPS_LIBHV_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "Bundled libhv missing: ${VE_DEPS_LIBHV_ROOT}\n"
        "Place the libhv source tree at cpp/deps/libhv (with top-level CMakeLists.txt).")
endif()

set(_VE_DEPS_LIBHV_SAVE_BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
set(WITH_EVPP        ON  CACHE BOOL "libhv: compile evpp"        FORCE)
set(WITH_HTTP        ON  CACHE BOOL "libhv: compile http"        FORCE)
set(WITH_HTTP_SERVER ON  CACHE BOOL "libhv: compile http/server" FORCE)
set(WITH_HTTP_CLIENT ON  CACHE BOOL "libhv: compile http/client" FORCE)
set(WITH_OPENSSL     ${VE_ENABLE_SSL} CACHE BOOL "libhv: OpenSSL support" FORCE)
add_subdirectory("${VE_DEPS_LIBHV_ROOT}" "${CMAKE_BINARY_DIR}/_deps/libhv")
set(BUILD_SHARED_LIBS "${_VE_DEPS_LIBHV_SAVE_BUILD_SHARED_LIBS}")
unset(_VE_DEPS_LIBHV_SAVE_BUILD_SHARED_LIBS)

add_library(ve_dep_libhv INTERFACE)
target_link_libraries(ve_dep_libhv INTERFACE hv_static)
if(VE_ENABLE_SSL)
    target_compile_definitions(ve_dep_libhv INTERFACE VE_ENABLE_SSL=1)
endif()

# --- simdjson (sources under deps/simdjson, static .a/.lib into libve) ---
set(VE_DEPS_SIMDJSON_ROOT "${VE_DEPS_ROOT}/simdjson")
if(NOT EXISTS "${VE_DEPS_SIMDJSON_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "Bundled simdjson missing: ${VE_DEPS_SIMDJSON_ROOT}\n"
        "Place the simdjson source tree at cpp/deps/simdjson (with top-level CMakeLists.txt).")
endif()

set(_VE_DEPS_SIMDJSON_SAVE_BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
set(SIMDJSON_BUILD_STATIC_LIB OFF CACHE BOOL "simdjson: main target is static; skip simdjson_static" FORCE)
set(SIMDJSON_INSTALL OFF CACHE BOOL "simdjson: no install rules when bundled in libve" FORCE)
add_subdirectory("${VE_DEPS_SIMDJSON_ROOT}" "${CMAKE_BINARY_DIR}/_deps/simdjson")
if(TARGET simdjson)
  set_target_properties(simdjson PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
if(TARGET simdjson_static)
  set_target_properties(simdjson_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
set(BUILD_SHARED_LIBS "${_VE_DEPS_SIMDJSON_SAVE_BUILD_SHARED_LIBS}")
unset(_VE_DEPS_SIMDJSON_SAVE_BUILD_SHARED_LIBS)

add_library(ve_dep_simdjson INTERFACE)
target_link_libraries(ve_dep_simdjson INTERFACE simdjson::simdjson)

# --- pugixml (XML; deps/pugixml by default, static .a/.lib into libve) ---
# Override with VE_DEP_pugixml in cmake/_local.cmake.
set(VE_DEPS_PUGIXML_ROOT "${VE_DEPS_ROOT}/pugixml")
if(DEFINED VE_DEP_pugixml AND EXISTS "${VE_DEP_pugixml}/CMakeLists.txt")
    set(_VE_PUGIXML_SRC_ROOT "${VE_DEP_pugixml}")
elseif(EXISTS "${VE_DEPS_PUGIXML_ROOT}/CMakeLists.txt")
    set(_VE_PUGIXML_SRC_ROOT "${VE_DEPS_PUGIXML_ROOT}")
else()
    message(FATAL_ERROR
        "pugixml not found. Expected ${VE_DEPS_PUGIXML_ROOT} or set VE_DEP_pugixml in cmake/_local.cmake")
endif()
set(VE_DEPS_PUGIXML_ROOT "${_VE_PUGIXML_SRC_ROOT}")

set(_VE_DEPS_PUGIXML_SAVE_BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
set(PUGIXML_BUILD_TESTS OFF CACHE BOOL "pugixml: skip tests when built as VE subdir" FORCE)
set(PUGIXML_INSTALL OFF CACHE BOOL "pugixml: no install rules when bundled in libve" FORCE)

# Performance optimizations for pugixml:
# - Default mode (non-COMPACT) for best performance
# - Disable XPath support (not used in VE schema serialization)
# - Enable locale-independent <charconv> float parsing/formatting when supported
# - Keep exceptions and STL for compatibility with VE
set(PUGIXML_NO_XPATH ON CACHE BOOL "pugixml: disable XPath (not used in VE)" FORCE)
include(CheckCXXSourceCompiles)
check_cxx_source_compiles([[
    #include <charconv>
    int main() {
        char buf[64];
        double v = 3.14;
        auto r1 = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, 6);
        auto r2 = std::from_chars(buf, r1.ptr, v);
        return (r1.ec == std::errc() && r2.ec == std::errc()) ? 0 : 1;
    }
]] VE_PUGIXML_HAS_CHARCONV_FLOAT)
if(VE_PUGIXML_HAS_CHARCONV_FLOAT)
    set(PUGIXML_CHARCONV_FLOAT ON CACHE BOOL "pugixml: use C++17 <charconv> for floats" FORCE)
else()
    set(PUGIXML_CHARCONV_FLOAT OFF CACHE BOOL "pugixml: use C++17 <charconv> for floats" FORCE)
endif()

add_subdirectory("${_VE_PUGIXML_SRC_ROOT}" "${CMAKE_BINARY_DIR}/_deps/pugixml")
set(BUILD_SHARED_LIBS "${_VE_DEPS_PUGIXML_SAVE_BUILD_SHARED_LIBS}")
unset(_VE_DEPS_PUGIXML_SAVE_BUILD_SHARED_LIBS)

# PIC required for linking static lib into shared libve on Linux/macOS
if(TARGET pugixml-static)
    set_target_properties(pugixml-static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(MSVC)
        target_compile_options(pugixml-static PRIVATE $<$<CONFIG:Release>:/O2 /Ob2>)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(pugixml-static PRIVATE $<$<CONFIG:Release>:-O3>)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i686")
            target_compile_options(pugixml-static PRIVATE $<$<CONFIG:Release>:-march=native>)
        endif()
    endif()
endif()

add_library(ve_dep_pugixml INTERFACE)
target_link_libraries(ve_dep_pugixml INTERFACE pugixml::pugixml)

# --- msgpack-c (header-only, C++17 serialization) ---
add_library(ve_dep_msgpack INTERFACE)
target_include_directories(ve_dep_msgpack INTERFACE "${VE_DEPS_ROOT}/msgpack-c/include")

# =============================================================================
# Summary
# =============================================================================

message(STATUS "")
message(STATUS "Bundled dependencies:")
message(STATUS "  spdlog    (${VE_DEPS_SPDLOG_ROOT})")
message(STATUS "  libhv     (${VE_DEPS_LIBHV_ROOT})")
message(STATUS "  simdjson  (${VE_DEPS_SIMDJSON_ROOT})")
message(STATUS "  pugixml   (${VE_DEPS_PUGIXML_ROOT})")
message(STATUS "  msgpack-c (${VE_DEPS_ROOT}/msgpack-c)")
