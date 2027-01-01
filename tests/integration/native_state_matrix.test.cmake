# Each type of the standard library that keeps its state in C: declared
# `threadsafe` where the C code locks it, and written otherwise (#4177).
add_test(NAME test_native_state_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/native_state_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/src/stdlib)
set_tests_properties(test_native_state_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "native_state_matrix OK")
