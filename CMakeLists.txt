cmake_minimum_required(VERSION 3.16)
project(mtgrep VERSION 0.1.0 LANGUAGES C HOMEPAGE_URL "https://github.com/yincolor/mtgrep")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

option(MTGREP_ASAN "Enable ASan/UBSan/LSan" OFF)
option(MTGREP_TSAN "Enable TSan" OFF)
option(MTGREP_SIMD "Enable runtime SIMD dispatch" ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
pkg_check_modules(LZMA REQUIRED IMPORTED_TARGET liblzma)
find_package(ZLIB REQUIRED)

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

add_library(mtgrepcore STATIC ${MTGREP_CORE_SOURCES})
target_include_directories(mtgrepcore PUBLIC src)
target_compile_definitions(mtgrepcore PUBLIC _GNU_SOURCE)
target_compile_options(mtgrepcore PRIVATE -Wall -Wextra -Wno-unused-parameter -g)
target_link_libraries(mtgrepcore PUBLIC PkgConfig::PCRE2 PkgConfig::LZMA ZLIB::ZLIB Threads::Threads m ${CMAKE_DL_LIBS})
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
target_compile_options(mtgrep PRIVATE -Wall -Wextra -Wno-unused-parameter -g)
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
set(CPACK_GENERATOR "TGZ;DEB;RPM")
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
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libc6, libpcre2-8-0, liblzma5, zlib1g")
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
