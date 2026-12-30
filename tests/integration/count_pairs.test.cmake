# A handle an object or a list has counted, then held for a call: the count
# of the owner is not paired with the end of the hold (#3930).
find_program(IRON_COUNT_PAIRS_VALGRIND valgrind)
if(Python3_FOUND AND IRON_COUNT_PAIRS_VALGRIND)
    add_test(NAME test_count_pairs_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/count_pairs_matrix.py
            $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_count_pairs_matrix PROPERTIES
        LABELS "codegen" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "count_pairs OK")
endif()
