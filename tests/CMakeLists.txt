add_executable(test_unit test_unit.c)
target_link_libraries(test_unit PRIVATE mtgrepcore)
add_test(NAME unit COMMAND test_unit)

add_executable(test_fuzz test_fuzz.c)
target_link_libraries(test_fuzz PRIVATE mtgrepcore)
add_test(NAME fuzz_smoke COMMAND test_fuzz)

find_program(PYTHON3_EXE python3)
find_program(MTGREP_RG_EXE NAMES rg HINTS /opt/code/C/tools/ripgrep)
find_program(MTGREP_GREP_EXE NAMES grep)
if(NOT MTGREP_RG_EXE)
    set(MTGREP_RG_EXE "/opt/code/C/tools/ripgrep/rg")
endif()
if(NOT MTGREP_GREP_EXE)
    set(MTGREP_GREP_EXE "/usr/bin/grep")
endif()
if(PYTHON3_EXE)
    add_test(NAME integration
             COMMAND ${PYTHON3_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/test_integration.py
                     --mtgrep $<TARGET_FILE:mtgrep>
                     --rg ${MTGREP_RG_EXE}
                     --grep ${MTGREP_GREP_EXE})
    set_tests_properties(integration PROPERTIES TIMEOUT 300)
    add_test(NAME release
             COMMAND ${PYTHON3_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/test_release.py
                     --mtgrep $<TARGET_FILE:mtgrep>
                     --source-dir ${CMAKE_SOURCE_DIR})
    set_tests_properties(release PROPERTIES TIMEOUT 60)
endif()
