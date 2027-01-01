# An operand and a change of what may be the same place (#1540): accepted where
# the operand is kept by a retain or the two places are known to be two,
# E0377 where the change would stop the program.
if(Python3_FOUND)
    set(IRON_POSSIBLE_CHANGE ${CMAKE_SOURCE_DIR}/tests/integration/operand_possible_change)
    add_test(NAME test_operand_possible_change_matrix
        COMMAND ${Python3_EXECUTABLE} ${IRON_POSSIBLE_CHANGE}/matrix.py $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_operand_possible_change_matrix PROPERTIES
        LABELS "integration" TIMEOUT 300 PASS_REGULAR_EXPRESSION "128 cells, 0 wrong")
    add_test(NAME test_operand_possible_change_exact
        COMMAND ${Python3_EXECUTABLE} ${IRON_POSSIBLE_CHANGE}/exact.py $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_operand_possible_change_exact PROPERTIES
        LABELS "integration" TIMEOUT 300 PASS_REGULAR_EXPRESSION " 0 failures")
    find_program(IRON_POSSIBLE_CHANGE_VALGRIND valgrind)
    if(IRON_POSSIBLE_CHANGE_VALGRIND)
        add_test(NAME test_operand_possible_change_memcheck
            COMMAND ${Python3_EXECUTABLE} ${IRON_POSSIBLE_CHANGE}/matrix.py $<TARGET_FILE:ironc>
                --jobs 2 --memcheck)
        set_tests_properties(test_operand_possible_change_memcheck PROPERTIES
            LABELS "integration" TIMEOUT 600 PASS_REGULAR_EXPRESSION "55 cells, 0 wrong")
    endif()
endif()
