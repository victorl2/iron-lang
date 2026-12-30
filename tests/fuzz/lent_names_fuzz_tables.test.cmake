# The programs of lent_names_fuzz_renamed with their values in shared maps,
# read with the methods of a map (#3706).
if(UNIX AND Python3_EXECUTABLE)
    add_test(NAME lent_names_fuzz_tables
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_names_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_names_fuzz_tables 1 2000 -j2 --tables)
    set_tests_properties(lent_names_fuzz_tables PROPERTIES
        LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_names_fuzz OK")
endif()
