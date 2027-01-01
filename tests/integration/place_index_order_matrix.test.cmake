# The index of an element that an operation is given by its place is the value
# it had where the place is written, whatever the arguments change (#4083).
add_test(NAME test_place_index_order_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/place_index_order_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_place_index_order_matrix PROPERTIES
    LABELS "integration;codegen" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "place_index_order_matrix OK")
