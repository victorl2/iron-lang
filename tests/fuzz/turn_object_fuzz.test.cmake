# Objects that turns take out of a channel and that a global has too (#4029),
# held against a model of every order.
add_test(NAME turn_object_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_object_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_object_fuzz 1 60 -j2)
set_tests_properties(turn_object_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_object_fuzz OK")
