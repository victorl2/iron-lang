# A value that keeps lists in an array of fixed size or a bounded vector is
# lent with them, wherever the argument is read from (#2430). In parts that
# can run at the same time.
foreach(part 1 2 3)
    add_test(NAME test_array_of_lists_lent_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/array_of_lists_lent_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/3)
    set_tests_properties(test_array_of_lists_lent_matrix_${part} PROPERTIES
        LABELS "integration;codegen" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "array_of_lists_lent OK")
endforeach()
