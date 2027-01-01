# Random turns that copy values with `copy` blocks (#4049): the same turns run
# one after the other say which of them meet.
add_test(NAME turn_copy_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_copy_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_copy_fuzz 0 400 -j2)
set_tests_properties(turn_copy_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_copy_fuzz OK")
