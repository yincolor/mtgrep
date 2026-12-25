cmake_minimum_required(VERSION 3.16)
project(mtgrep VERSION 1.0.0 LANGUAGES C HOMEPAGE_URL "https://github.com/yincolor/mtgrep")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(MSVC)
    set(CMAKE_C_EXTENSIONS OFF)
else()
    set(CMAKE_C_EXTENSIONS ON)
endif()

option(MTGREP_ASAN "Enable ASan/UBSan/LSan" OFF)
option(MTGREP_TSAN "Enable TSan" OFF)
option(MTGREP_SIMD "Enable runtime SIMD dispatch" ON)

include(cmake/Deps.cmake)

option(MTGREP_FORCE_VENDORED_REGEX
       "Use bundled gnulib GNU regex instead of libc's implementation" OFF)
include(CheckSymbolExists)
if(MTGREP_FORCE_VENDORED_REGEX OR WIN32)
    set(MTGREP_HAVE_GNU_REGEX 0)
else()
    set(CMAKE_REQUIRED_DEFINITIONS "-D_GNU_SOURCE")
    check_symbol_exists(re_compile_pattern "regex.h" MTGREP_HAVE_GNU_REGEX)
    unset(CMAKE_REQUIRED_DEFINITIONS)
endif()

add_library(mtgrep_platform STATIC)
if(WIN32)
    target_sources(mtgrep_platform PRIVATE
        src/platform/mt_thread_win32.c
        src/platform/mt_platform_win32.c
        src/platform/mt_iconv_win32.c)
    if(MSVC)
        target_compile_definitions(mtgrep_platform PRIVATE
            _CRT_SECURE_NO_WARNINGS)
        target_compile_options(mtgrep_platform PRIVATE /W3 /utf-8)
    else()
        target_compile_definitions(mtgrep_platform PRIVATE _GNU_SOURCE)
        target_compile_options(mtgrep_platform PRIVATE
            -Wall -Wextra -Wno-unused-parameter)
    endif()
else()
    find_package(Threads REQUIRED)
    target_sources(mtgrep_platform PRIVATE
        src/platform/mt_thread_posix.c
        src/platform/mt_platform_posix.c)
    target_link_libraries(mtgrep_platform PUBLIC Threads::Threads)
    target_compile_definitions(mtgrep_platform PUBLIC _GNU_SOURCE)
endif()
target_include_directories(mtgrep_platform PUBLIC src)

set(MTGREP_CORE_SOURCES
    src/util.c
    src/simd.c
    src/glob.c
    src/regex.c
    src/engine.c
    src/unicode_tables.c
    src/ignore.c
    src/output.c
    src/search.c
    src/cli.c
    src/traverse.c
)

if(NOT MTGREP_HAVE_GNU_REGEX)
    add_library(mtgrep_gnulib_regex STATIC
        third_party/gnulib_regex/mt_gnulib_regex.c)
    target_include_directories(mtgrep_gnulib_regex SYSTEM PUBLIC
        third_party/gnulib_regex)
    if(MSVC)
        target_compile_definitions(mtgrep_gnulib_regex PRIVATE
            _CRT_SECURE_NO_WARNINGS)
        target_compile_options(mtgrep_gnulib_regex PRIVATE /W0)
    else()
        target_compile_options(mtgrep_gnulib_regex PRIVATE -w)
        target_compile_definitions(mtgrep_gnulib_regex PRIVATE _GNU_SOURCE)
    endif()
endif()

add_library(mtgrepcore STATIC ${MTGREP_CORE_SOURCES})
target_include_directories(mtgrepcore PUBLIC src)
if(NOT MTGREP_HAVE_GNU_REGEX)
    target_compile_definitions(mtgrepcore PRIVATE MTGREP_USE_VENDORED_REGEX=1)
    target_link_libraries(mtgrepcore PUBLIC mtgrep_gnulib_regex)
endif()
if(MSVC)
    target_compile_definitions(mtgrepcore PUBLIC
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN)
    target_compile_options(mtgrepcore PRIVATE /W3 /utf-8)
else()
    target_compile_definitions(mtgrepcore PUBLIC _GNU_SOURCE)
    target_compile_options(mtgrepcore PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
target_link_libraries(mtgrepcore PUBLIC mtgrep_platform mtgrep_deps)
if(UNIX)
    target_link_libraries(mtgrepcore PUBLIC m ${CMAKE_DL_LIBS})
endif()
if(MTGREP_SIMD)
    target_compile_definitions(mtgrepcore PUBLIC MTGREP_ENABLE_SIMD=1)
endif()

# Embed the man page and completion scripts so --generate output always matches
# the files installed by this build tree.  The header is regenerated at build
# time whenever any embedded source file changes.
set(MTGREP_EMBED_HEADER "${CMAKE_CURRENT_BINARY_DIR}/mtgrep_embedded.h")
add_custom_command(
    OUTPUT "${MTGREP_EMBED_HEADER}"
    COMMAND ${CMAKE_COMMAND}
            -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUTPUT=${MTGREP_EMBED_HEADER}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedFiles.cmake
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedFiles.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/docs/mtgrep.1
        ${CMAKE_CURRENT_SOURCE_DIR}/completions/mtgrep.bash
        ${CMAKE_CURRENT_SOURCE_DIR}/completions/_mtgrep
        ${CMAKE_CURRENT_SOURCE_DIR}/completions/mtgrep.fish
    VERBATIM)
add_custom_target(mtgrep_embed DEPENDS "${MTGREP_EMBED_HEADER}")

add_executable(mtgrep src/main.c)
add_dependencies(mtgrep mtgrep_embed)
target_include_directories(mtgrep PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(mtgrep PRIVATE /W3 /utf-8)
else()
    target_compile_options(mtgrep PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
target_link_libraries(mtgrep PRIVATE mtgrepcore)

if(MTGREP_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()
if(MTGREP_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

include(GNUInstallDirs)
install(TARGETS mtgrep RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES docs/mtgrep.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
install(FILES completions/mtgrep.bash
        DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions)
install(FILES completions/_mtgrep
        DESTINATION ${CMAKE_INSTALL_DATADIR}/zsh/site-functions)
install(FILES completions/mtgrep.fish
        DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)
install(FILES README.md TODO.md CHANGELOG.md NOTICE LICENSE
        DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(FILES bench/README.md bench/baseline_quick.json bench/baseline_full.json
        DESTINATION ${CMAKE_INSTALL_DOCDIR}/bench OPTIONAL)

set(CPACK_PACKAGE_NAME "mtgrep")
set(CPACK_PACKAGE_VENDOR "mtgrep")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Multi-threaded grep with grep and ripgrep compatible modes")
set(CPACK_PACKAGE_DESCRIPTION "mtgrep is a Linux C11 multi-threaded text search tool providing GNU grep and ripgrep compatible modes on one shared pipeline.")
set(CPACK_PACKAGE_CONTACT "mtgrep maintainers")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
set(CPACK_PACKAGE_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
set(CPACK_PACKAGE_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
else()
    set(CPACK_GENERATOR "TGZ;DEB;RPM")
endif()
set(CPACK_SOURCE_GENERATOR "TGZ")
set(CPACK_PACKAGE_CHECKSUM "SHA256")
set(CPACK_SOURCE_PACKAGE_CHECKSUM "SHA256")
set(CPACK_SOURCE_IGNORE_FILES
    "/\\.git/"
    "/build[^/]*/"
    "/dist/"
    "/bench/.*\\.json\\.tmp$"
    "/\\.cache/"
    "/__pycache__/"
    "\\.pyc$"
    "\\.o$")
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "mtgrep maintainers")
if(NOT MTGREP_USE_SYSTEM_DEPS)
    set(MTGREP_CPACK_DEPS "")
else()
    set(MTGREP_CPACK_DEPS "libc6, libpcre2-8-0, liblzma5, zlib1g")
endif()
set(CPACK_DEBIAN_PACKAGE_DEPENDS "${MTGREP_CPACK_DEPS}")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_RPM_PACKAGE_SUMMARY "${CPACK_PACKAGE_DESCRIPTION_SUMMARY}")
set(CPACK_RPM_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
set(CPACK_RPM_PACKAGE_LICENSE "AGPL-3.0-or-later")
set(CPACK_RPM_PACKAGE_GROUP "Applications/System")
set(CPACK_RPM_PACKAGE_RELEASE "1")
set(CPACK_RPM_PACKAGE_VENDOR "${CPACK_PACKAGE_VENDOR}")
set(CPACK_RPM_PACKAGE_URL "${PROJECT_HOMEPAGE_URL}")
set(CPACK_RPM_FILE_NAME "RPM-DEFAULT")
include(CPack)
