# A pointer into the value of an interface place that another function made
# or left in a field, by every way to it and every change after it (#2278).
add_test(NAME test_iface_pointer_route_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/iface_pointer_route_matrix.py
        $<TARGET_FILE:ironc>)
set_tests_properties(test_iface_pointer_route_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION " 0 wrong")
