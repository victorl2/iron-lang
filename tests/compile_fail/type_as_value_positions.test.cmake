# A type written as a value is refused beside a generic instance too (#4272).
add_test(
    NAME test_type_as_value_positions
    COMMAND ${CMAKE_SOURCE_DIR}/tests/compile_fail/type_as_value_positions.sh
            ${CMAKE_BINARY_DIR}/ironc
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_type_as_value_positions PROPERTIES
    LABELS "integration;compile-fail")
