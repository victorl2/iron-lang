# The programs of lent_names_fuzz_renamed whose other side reads in a function
# or a method that is given a value with the handle in it (#3852).
if(UNIX AND Python3_EXECUTABLE)
    add_test(NAME lent_names_fuzz_callees
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_names_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_names_fuzz_callees 1 2000 -j2 --callees)
    set_tests_properties(lent_names_fuzz_callees PROPERTIES
        LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_names_fuzz OK")
endif()
