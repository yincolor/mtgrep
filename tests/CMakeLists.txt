add_executable(test_unit test_unit.c)
target_link_libraries(test_unit PRIVATE mtgrepcore)
add_test(NAME unit COMMAND test_unit)

add_executable(test_fuzz test_fuzz.c)
target_link_libraries(test_fuzz PRIVATE mtgrepcore)
add_test(NAME fuzz_smoke COMMAND test_fuzz)

find_program(PYTHON3_EXE python3)
if(PYTHON3_EXE)
    add_test(NAME integration
             COMMAND ${PYTHON3_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/test_integration.py
                     --mtgrep $<TARGET_FILE:mtgrep>
                     --rg /opt/code/C/tools/ripgrep/rg
                     --grep /usr/bin/grep)
    set_tests_properties(integration PROPERTIES TIMEOUT 300)
endif()
