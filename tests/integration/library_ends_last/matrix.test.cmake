# A library ends after the program that uses it, and a `drop` block that runs
# then calls a function value of the program (#3220): every kind of global by
# the ways back into the program, against the same program built from the
# library's source, under valgrind.
foreach(_part 0 1)
    add_test(NAME test_library_ends_last_matrix_${_part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/library_ends_last_matrix_${_part}
            -j 1 --shard ${_part}/2)
    set_tests_properties(test_library_ends_last_matrix_${_part} PROPERTIES
        LABELS "codegen;borrow" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "library_ends_last_matrix (OK|SKIPPED)")
endforeach()
