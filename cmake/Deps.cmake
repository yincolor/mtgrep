# Third-party dependency management for mtgrep.
#
# By default PCRE2, zlib, and liblzma are built from pinned upstream sources
# via FetchContent so that Windows/MSVC builds do not need pkg-config or
# pre-installed libraries.  Set -DMTGREP_USE_SYSTEM_DEPS=ON to use system
# libraries instead (useful for Linux distribution packaging).
#
# For offline builds, point FETCHCONTENT_SOURCE_DIR_<NAME> at a local source
# tree, e.g. -DFETCHCONTENT_SOURCE_DIR_PCRE2=/path/to/pcre2-10.44.

include(FetchContent)

# Newer CMake versions warn when third-party projects do not set policies
# introduced after their cmake_minimum_required().  Enable the normalized
# install() behavior when the policy exists; older CMake simply skips this.
if(POLICY CMP0177)
    cmake_policy(SET CMP0177 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0177 NEW)
endif()

option(MTGREP_USE_SYSTEM_DEPS
       "Use system PCRE2/liblzma/zlib instead of FetchContent" OFF)

if(MTGREP_USE_SYSTEM_DEPS)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
    pkg_check_modules(LZMA REQUIRED IMPORTED_TARGET liblzma)
    find_package(ZLIB REQUIRED)

    set(MT_PCRE2_TARGET PkgConfig::PCRE2)
    set(MT_LZMA_TARGET  PkgConfig::LZMA)
    set(MT_ZLIB_TARGET  ZLIB::ZLIB)
    set(MT_BUNDLED_DEPS  OFF)
else()
    set(MT_BUNDLED_DEPS ON)

    # Dependencies must not register their own tests/examples into our CTest
    # suite.  Save the user's BUILD_TESTING value and restore it below.
    if(DEFINED BUILD_TESTING)
        set(_MT_BUILD_TESTING_SAVED "${BUILD_TESTING}")
    else()
        set(_MT_BUILD_TESTING_SAVED "ON")
    endif()
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF)

    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.28")
        set(MT_FC_EXCLUDE EXCLUDE_FROM_ALL)
    else()
        set(MT_FC_EXCLUDE "")
    endif()

    # Keep all bundled libraries static.
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

    # ---- PCRE2 (8-bit library only) ----
    set(PCRE2_BUILD_PCRE2_8       ON  CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2_16      OFF CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2_32      OFF CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2GREP     OFF CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_TESTS         OFF CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_JIT         ON  CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_UNICODE     ON  CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_LIBZ        OFF CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_LIBBZ2      OFF CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_LIBEDIT     OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(pcre2
        GIT_REPOSITORY https://github.com/PCRE2Project/pcre2.git
        GIT_TAG        pcre2-10.44
        GIT_SHALLOW    TRUE
        ${MT_FC_EXCLUDE})

    # ---- zlib (gzread/gzclose only) ----
    set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_SHARED  OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC  ON  CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_MINIZIP OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(zlib
        GIT_REPOSITORY https://github.com/madler/zlib.git
        GIT_TAG        v1.3.1
        GIT_SHALLOW    TRUE
        ${MT_FC_EXCLUDE})

    # ---- xz / liblzma (single-threaded stream decoder only) ----
    set(XZ_TOOLS   OFF CACHE BOOL "" FORCE)
    set(XZ_DOC     OFF CACHE BOOL "" FORCE)
    # xz uses ENABLE_NLS (not XZ_NLS).  Preserve any user-provided value.
    if(DEFINED ENABLE_NLS)
        set(_MT_ENABLE_NLS_SAVED "${ENABLE_NLS}")
        set(_MT_ENABLE_NLS_WAS_DEFINED ON)
    else()
        set(_MT_ENABLE_NLS_WAS_DEFINED OFF)
    endif()
    set(ENABLE_NLS OFF CACHE BOOL "" FORCE)
    set(ENABLE_NLS OFF)
    set(XZ_SCRIPTS OFF CACHE BOOL "" FORCE)
    set(XZ_TESTS   OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(xz
        GIT_REPOSITORY https://github.com/tukaani-project/xz.git
        GIT_TAG        v5.6.3
        GIT_SHALLOW    TRUE
        ${MT_FC_EXCLUDE})

    # PCRE2 10.44 still declares cmake_minimum_required(VERSION 3.5), which
    # triggers a deprecation warning on CMake 4.x.  Suppress deprecation
    # warnings only while configuring the vendored dependencies, then restore
    # the caller's setting.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "4.0")
        # CMAKE_WARN_DEPRECATED is consulted as a cache variable by
        # cmake_minimum_required(), so modify the cache entry and restore it.
        if(DEFINED CMAKE_WARN_DEPRECATED)
            set(_MT_WARN_DEPRECATED_SAVED "${CMAKE_WARN_DEPRECATED}")
            set(_MT_WARN_DEPRECATED_WAS_DEFINED ON)
        else()
            set(_MT_WARN_DEPRECATED_WAS_DEFINED OFF)
        endif()
        if(DEFINED CACHE{CMAKE_WARN_DEPRECATED})
            set(_MT_WARN_DEPRECATED_CACHE_SAVED "$CACHE{CMAKE_WARN_DEPRECATED}")
            set(_MT_WARN_DEPRECATED_CACHE_DEFINED ON)
        else()
            set(_MT_WARN_DEPRECATED_CACHE_DEFINED OFF)
        endif()
        set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "" FORCE)
        set(CMAKE_WARN_DEPRECATED OFF)
    endif()

    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.28")
        FetchContent_MakeAvailable(pcre2 zlib xz)
    else()
        # add_subdirectory(EXCLUDE_FROM_ALL) keeps third-party install rules
        # out of the mtgrep install/package tree on older CMake versions too.
        foreach(_mt_dep pcre2 zlib xz)
            FetchContent_GetProperties(${_mt_dep})
            if(NOT ${_mt_dep}_POPULATED)
                FetchContent_Populate(${_mt_dep})
            endif()
            add_subdirectory("${${_mt_dep}_SOURCE_DIR}"
                             "${${_mt_dep}_BINARY_DIR}"
                             EXCLUDE_FROM_ALL)
        endforeach()
    endif()

    if(CMAKE_VERSION VERSION_GREATER_EQUAL "4.0")
        if(_MT_WARN_DEPRECATED_CACHE_DEFINED)
            set(CMAKE_WARN_DEPRECATED "${_MT_WARN_DEPRECATED_CACHE_SAVED}"
                CACHE BOOL "" FORCE)
        else()
            unset(CMAKE_WARN_DEPRECATED CACHE)
        endif()
        if(_MT_WARN_DEPRECATED_WAS_DEFINED)
            set(CMAKE_WARN_DEPRECATED "${_MT_WARN_DEPRECATED_SAVED}")
        else()
            unset(CMAKE_WARN_DEPRECATED)
        endif()
        unset(_MT_WARN_DEPRECATED_SAVED)
        unset(_MT_WARN_DEPRECATED_WAS_DEFINED)
        unset(_MT_WARN_DEPRECATED_CACHE_SAVED)
        unset(_MT_WARN_DEPRECATED_CACHE_DEFINED)
    endif()

    if(_MT_ENABLE_NLS_WAS_DEFINED)
        set(ENABLE_NLS "${_MT_ENABLE_NLS_SAVED}" CACHE BOOL "" FORCE)
        set(ENABLE_NLS "${_MT_ENABLE_NLS_SAVED}")
    else()
        unset(ENABLE_NLS CACHE)
        unset(ENABLE_NLS)
    endif()
    unset(_MT_ENABLE_NLS_SAVED)
    unset(_MT_ENABLE_NLS_WAS_DEFINED)

    # Restore for mtgrep's own tests (include(CTest) happens later).
    set(BUILD_TESTING "${_MT_BUILD_TESTING_SAVED}" CACHE BOOL "Build tests" FORCE)
    set(BUILD_TESTING "${_MT_BUILD_TESTING_SAVED}")
    unset(_MT_BUILD_TESTING_SAVED)

    # Target names differ slightly between releases / build modes.
    if(TARGET PCRE2::8BIT)
        set(MT_PCRE2_TARGET PCRE2::8BIT)
    elseif(TARGET pcre2-8)
        set(MT_PCRE2_TARGET pcre2-8)
    elseif(TARGET PCRE2::PCRE2-8)
        set(MT_PCRE2_TARGET PCRE2::PCRE2-8)
    else()
        message(FATAL_ERROR "Unable to locate the PCRE2 8-bit target")
    endif()

    if(TARGET liblzma::liblzma)
        set(MT_LZMA_TARGET liblzma::liblzma)
    elseif(TARGET liblzma)
        set(MT_LZMA_TARGET liblzma)
    else()
        message(FATAL_ERROR "Unable to locate the liblzma target")
    endif()

    if(TARGET ZLIB::ZLIB)
        set(MT_ZLIB_TARGET ZLIB::ZLIB)
    elseif(TARGET zlibstatic)
        set(MT_ZLIB_TARGET zlibstatic)
    elseif(TARGET zlib)
        set(MT_ZLIB_TARGET zlib)
    else()
        message(FATAL_ERROR "Unable to locate the zlib target")
    endif()
endif()

add_library(mtgrep_deps INTERFACE)
target_link_libraries(mtgrep_deps INTERFACE
    ${MT_PCRE2_TARGET}
    ${MT_LZMA_TARGET}
    ${MT_ZLIB_TARGET})

if(MT_BUNDLED_DEPS)
    # liblzma's CMake target does not export its API include directory in the
    # build tree, and zlib/pcre2 generated headers may live beside the source.
    FetchContent_GetProperties(pcre2)
    FetchContent_GetProperties(zlib)
    FetchContent_GetProperties(xz)
    target_include_directories(mtgrep_deps INTERFACE
        "${pcre2_SOURCE_DIR}/src"
        "${zlib_SOURCE_DIR}"
        "${zlib_BINARY_DIR}"
        "${xz_SOURCE_DIR}/src/liblzma/api")
endif()

if(MT_BUNDLED_DEPS AND WIN32)
    # Bundled PCRE2 is static; avoid dllimport decorations in pcre2.h.
    target_compile_definitions(mtgrep_deps INTERFACE PCRE2_STATIC)
endif()
