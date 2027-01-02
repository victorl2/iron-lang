# The turns of a parallel `for` give a call what the program gives it (#4357),
# in four parts that run side by side.
foreach(part 0 1 2 3)
    add_test(NAME test_turn_kept_matrix_${part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/turn_kept_matrix.py $<TARGET_FILE:ironc> --part ${part}/4
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_turn_kept_matrix_${part} PROPERTIES 
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "turn_kept_matrix OK")
endforeach()
