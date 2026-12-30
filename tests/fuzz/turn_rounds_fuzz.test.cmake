# Rounds in no order that is known, which tell each other something (#3937),
# held against what they do when the program runs.
add_test(NAME turn_rounds_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_rounds_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_rounds_fuzz --seed 1 --count 10 --jobs 2)
set_tests_properties(turn_rounds_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_rounds_fuzz OK")
