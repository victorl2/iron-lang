# turn_table_key_matrix.py: see its head (#4115).
foreach(part 1 2)
    add_test(NAME test_turn_table_key_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/turn_table_key_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/2)
    set_tests_properties(test_turn_table_key_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_table_key_matrix OK")
endforeach()
