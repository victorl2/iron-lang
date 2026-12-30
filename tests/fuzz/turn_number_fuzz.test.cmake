# Random loops that only calculate with numbers (#3901), in variables, fields
# and lists (#3937), and that make objects, lists, maps and views (#4012), held
# against what each of them comes to when it runs.
add_test(NAME turn_number_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_number_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_number_fuzz --seed 1 --count 24 --jobs 2)
set_tests_properties(turn_number_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_number_fuzz OK")
