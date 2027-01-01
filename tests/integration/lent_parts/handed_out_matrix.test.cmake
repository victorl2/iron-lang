# The object a call was lent a copy of is handed out of its place under the
# call and changed where it goes (#4254): ways out by ways on by kinds of the
# object, many cells to a program.
add_test(NAME test_handed_out_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_parts/handed_out_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/handed_out_matrix -j 4)
set_tests_properties(test_handed_out_matrix PROPERTIES
    LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 900
    PASS_REGULAR_EXPRESSION "handed_out_matrix OK")
