# What a closure reads of a `var` it captured is what the `var` holds when the
# closure runs (#2338). In parts that can run at the same time.
foreach(part 1 2)
    add_test(NAME test_closure_shared_var_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/closure_shared_var_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/2)
    set_tests_properties(test_closure_shared_var_matrix_${part} PROPERTIES
        LABELS "integration" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "closure_shared_var OK")
endforeach()
