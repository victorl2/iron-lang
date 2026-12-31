# What a `copy` block that changes only its own object leaves (#4115), also
# where the type has a `drop` block that others can see.
foreach(part 1 2)
    add_test(NAME test_turn_copy_count_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_count_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/2)
    add_test(NAME test_turn_copy_count_matrix_drop_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/turn_copy_count_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/2 --drop)
    set_tests_properties(test_turn_copy_count_matrix_${part} test_turn_copy_count_matrix_drop_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_copy_count_matrix OK")
endforeach()
