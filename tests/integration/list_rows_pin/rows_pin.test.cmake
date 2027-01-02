# A call that is lent an element of a list pins the list only where its callee
# may change a list of such elements (#3648).
add_test(NAME test_list_rows_pin
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/list_rows_pin/rows_pin.py
        $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/list_rows_pin)
set_tests_properties(test_list_rows_pin PROPERTIES
    LABELS "integration;codegen" TIMEOUT 1200 PASS_REGULAR_EXPRESSION "rows_pin OK")
