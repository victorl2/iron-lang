# The value of a turn of `for (k, v) in m` is the one of its entry, also when
# the `copy` block of the key makes the copy another key (#4081). In parts
# that can run at the same time.
foreach(part 1 2 3)
    add_test(NAME test_map_loop_entry_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/map_loop_entry_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/3)
    set_tests_properties(test_map_loop_entry_matrix_${part} PROPERTIES
        LABELS "integration;codegen" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "map_loop_entry OK")
endforeach()
