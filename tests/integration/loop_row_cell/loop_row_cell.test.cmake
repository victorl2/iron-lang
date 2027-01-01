# A cell of a row replaced under a `for` loop over the rows (#2331): what the
# loop is over, what holds the cells, their type, who replaces one and how
# the loop variable is read after it, in the three modes. What is accepted
# runs clean under valgrind and prints what the loop over indices prints.
if(NOT WIN32)
    add_test(NAME test_loop_row_cell
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/loop_row_cell/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/loop_row_cell -j 4)
    set_tests_properties(test_loop_row_cell PROPERTIES
        LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "loop_row_cell OK")
endif()
