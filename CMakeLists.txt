cmake_minimum_required(VERSION 3.16)
project(mtgrep VERSION 0.1.0 LANGUAGES C)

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

add_executable(mtgrep src/main.c)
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
