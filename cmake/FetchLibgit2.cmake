# Keep libgit2's build options and compiler flags out of Tortilla's scope.
#
# tortilla_fetch_libgit2(SHA256) builds it with libgit2's experimental
# SHA-256 object format (EXPERIMENTAL_SHA256): git_oid grows a type and room
# for 32 bytes, and the oid parsers take the type, so everything that
# includes git2.h must agree. GIT_EXPERIMENTAL_SHA256 is therefore part of
# the target's interface (libgit2's in-tree experimental.h, which the source
# include directory below brings in, leaves it undefined). Such a libgit2 is
# not ABI-compatible with a distribution's, so it is always linked
# statically.
function(tortilla_fetch_libgit2)
    cmake_parse_arguments(ARG "SHA256" "" "" ${ARGN})
    include(FetchContent)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
    # Its feature checks (e.g. nanosecond stat times) need the platform's
    # extensions to see what its own build, with _GNU_SOURCE, will.
    set(CMAKE_C_EXTENSIONS ON)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTS OFF)
    set(BUILD_CLI OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_FUZZERS OFF)
    set(USE_SSH OFF)
    set(USE_HTTP_PARSER builtin)
    set(USE_BUNDLED_ZLIB ON)
    if(WIN32)
        set(USE_HTTPS WinHTTP)
        set(REGEX_BACKEND builtin)
    else()
        # Tortilla leaves the network to git itself: no TLS library (and
        # with it no NTLM), and SHA-256 hashed by libgit2's own code.
        set(USE_HTTPS OFF)
        set(USE_SHA256 builtin)
        set(USE_GSSAPI OFF)
        set(REGEX_BACKEND builtin)
    endif()
    if(MSVC)
        # Match Tortilla's CMAKE_MSVC_RUNTIME_LIBRARY, including Debug.
        set(STATIC_CRT ON)
    endif()
    set(EXPERIMENTAL_SHA256 ${ARG_SHA256})

    # Same release and archive hash as vcpkg baseline 40a678a's libgit2 port.
    FetchContent_Declare(tortilla_libgit2
        URL https://github.com/libgit2/libgit2/archive/refs/tags/v1.9.7.tar.gz
        URL_HASH SHA512=96924a4fd87669ad91d40669946cd249b646f3ce85380fc12b553b6c20338ff3c1df5faa6f168b2ca12ed20c8309116a05021f9710ee7ff61e5b8a249172b0ba
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(tortilla_libgit2)
    # Upstream's static package target only exports its installed includes.
    target_include_directories(libgit2package SYSTEM INTERFACE
        "$<BUILD_INTERFACE:${tortilla_libgit2_SOURCE_DIR}/include>")
    if(ARG_SHA256)
        target_compile_definitions(libgit2package INTERFACE GIT_EXPERIMENTAL_SHA256=1)
    endif()
    add_library(libgit2::libgit2package ALIAS libgit2package)
endfunction()
