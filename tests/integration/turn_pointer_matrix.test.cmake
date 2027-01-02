# The turns of a parallel `for` are followed through a checked pointer that has a name (#4354).
foreach(part 0 1)
    add_test(NAME test_turn_pointer_matrix_${part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_pointer_matrix.py $<TARGET_FILE:ironc> --part ${part}/2)
    set_tests_properties(test_turn_pointer_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "turn_pointer_matrix OK")
endforeach()
