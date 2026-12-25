cmake_minimum_required(VERSION 3.16)
cmake_policy(SET CMP0077 NEW)

project(hv VERSION 1.3.4 LANGUAGES C CXX)

option(WITH_EVPP        "compile evpp"        ON)
option(WITH_HTTP        "compile http"        ON)
option(WITH_HTTP_SERVER "compile http/server" ON)
option(WITH_HTTP_CLIENT "compile http/client" ON)
option(ENABLE_UDS       "Unix Domain Socket"  OFF)
option(USE_MULTIMAP     "MultiMap"            OFF)
option(WITH_OPENSSL     "with openssl library" OFF)
option(WITH_GNUTLS      "with gnutls library"  OFF)
option(WITH_MBEDTLS     "with mbedtls library" OFF)

if(WIN32 OR MINGW)
    option(WITH_WEPOLL "compile event/wepoll -> use iocp" ON)
endif()

set(CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake;${CMAKE_MODULE_PATH}")
include(utils)
include(vars)

check_header("stdbool.h")
check_header("stdint.h")
check_header("stdatomic.h")
check_header("sys/types.h")
check_header("sys/stat.h")
check_header("sys/time.h")
check_header("fcntl.h")
check_header("pthread.h")
check_header("endian.h")
check_header("sys/endian.h")

if(NOT MSVC)
    set(CMAKE_REQUIRED_LIBRARIES "-pthread")
endif()
check_function("gettid" "unistd.h")
check_function("strlcpy" "string.h")
check_function("strlcat" "string.h")
check_function("clock_gettime" "time.h")
check_function("gettimeofday" "sys/time.h")
check_function("pthread_spin_lock" "pthread.h")
check_function("pthread_mutex_timedlock" "pthread.h")
check_function("sem_timedwait" "semaphore.h")
check_function("pipe" "unistd.h")
check_function("socketpair" "sys/socket.h")
check_function("eventfd" "sys/eventfd.h")
check_function("setproctitle" "unistd.h")

if(NOT HAVE_CLOCK_GETTIME)
    include(CheckLibraryExists)
    check_library_exists(rt clock_gettime "" HAVE_CLOCK_GETTIME_IN_RT)
    if(HAVE_CLOCK_GETTIME_IN_RT)
        set(HAVE_CLOCK_GETTIME ${HAVE_CLOCK_GETTIME_IN_RT})
    endif()
endif()

set(HV_GEN_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/include")
file(MAKE_DIRECTORY "${HV_GEN_INCLUDE_DIR}/hv")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/hconfig.h.in"
    "${HV_GEN_INCLUDE_DIR}/hv/hconfig.h"
)

set(LIBS "")
set(HV_PUBLIC_DEFS HV_STATICLIB WITHOUT_HTTP_CONTENT)
set(HV_PRIVATE_DEFS "")

if(ENABLE_UDS)
    list(APPEND HV_PUBLIC_DEFS ENABLE_UDS)
endif()
if(USE_MULTIMAP)
    list(APPEND HV_PUBLIC_DEFS USE_MULTIMAP)
endif()
if(WITH_OPENSSL)
    list(APPEND HV_PUBLIC_DEFS WITH_OPENSSL)
    if(NOT TARGET OpenSSL::SSL)
        find_package(OpenSSL REQUIRED)
    endif()
    list(APPEND LIBS OpenSSL::SSL OpenSSL::Crypto)
endif()
if(WITH_GNUTLS)
    list(APPEND HV_PUBLIC_DEFS WITH_GNUTLS)
    list(APPEND LIBS gnutls)
endif()
if(WITH_MBEDTLS)
    list(APPEND HV_PUBLIC_DEFS WITH_MBEDTLS)
    list(APPEND LIBS mbedtls mbedx509 mbedcrypto)
endif()

if(WIN32 OR MINGW)
    list(APPEND HV_PRIVATE_DEFS WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0600)
    list(APPEND LIBS secur32 crypt32 winmm iphlpapi ws2_32)
endif()

if(ANDROID)
    list(APPEND LIBS log)
elseif(UNIX AND NOT MINGW)
    list(APPEND LIBS pthread m dl)
    find_library(RT_LIBRARY rt)
    if(RT_LIBRARY)
        list(APPEND LIBS rt)
    endif()
endif()

if(APPLE)
    list(APPEND LIBS "-framework CoreFoundation" "-framework Security")
endif()

set(CORE_SRCDIRS . base ssl event)
if((WIN32 OR MINGW) AND WITH_WEPOLL)
    list(APPEND CORE_SRCDIRS event/wepoll)
endif()

set(LIBHV_SRCDIRS ${CORE_SRCDIRS} util)
set(LIBHV_HEADERS hv.h hexport.h ${BASE_HEADERS} ${SSL_HEADERS} ${EVENT_HEADERS} ${UTIL_HEADERS})

if(WITH_EVPP)
    list(APPEND LIBHV_HEADERS ${CPPUTIL_HEADERS} ${EVPP_HEADERS})
    list(APPEND LIBHV_SRCDIRS cpputil evpp)
    if(WITH_HTTP)
        list(APPEND LIBHV_HEADERS ${HTTP_HEADERS})
        list(APPEND LIBHV_SRCDIRS http)
        if(WITH_HTTP_SERVER)
            list(APPEND LIBHV_HEADERS ${HTTP_SERVER_HEADERS})
            list(APPEND LIBHV_SRCDIRS http/server)
        endif()
        if(WITH_HTTP_CLIENT)
            list(APPEND LIBHV_HEADERS ${HTTP_CLIENT_HEADERS})
            list(APPEND LIBHV_SRCDIRS http/client)
        endif()
    endif()
endif()

list_source_directories(LIBHV_SRCS ${LIBHV_SRCDIRS})

# Stage public headers into the binary tree so the source tree stays clean.
foreach(_hdr ${LIBHV_HEADERS})
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/${_hdr}"
        "${HV_GEN_INCLUDE_DIR}/hv/${_hdr}"
        COPYONLY
    )
    get_filename_component(_hdr_name "${_hdr}" NAME)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/${_hdr}"
        "${HV_GEN_INCLUDE_DIR}/hv/${_hdr_name}"
        COPYONLY
    )
endforeach()

add_library(hv_static STATIC ${LIBHV_SRCS})
set_target_properties(hv_static PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_definitions(hv_static
    PUBLIC  ${HV_PUBLIC_DEFS}
    PRIVATE ${HV_PRIVATE_DEFS}
)
target_include_directories(hv_static
    PRIVATE
        "${HV_GEN_INCLUDE_DIR}/hv"
        ${LIBHV_SRCDIRS}
    PUBLIC
        "${HV_GEN_INCLUDE_DIR}"
)
target_link_libraries(hv_static PUBLIC ${LIBS})

if(MSVC)
    target_compile_options(hv_static PRIVATE /W0)
else()
    target_compile_options(hv_static PRIVATE -w)
endif()
