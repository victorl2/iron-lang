# What a task shares through a handle to an object of `val` fields, by what
# the fields hold and by what a function given the handle returns (#1839,
# #4169).
add_test(NAME test_val_field_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/val_field_matrix.py
        $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_val_field_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "val_field_matrix OK")
