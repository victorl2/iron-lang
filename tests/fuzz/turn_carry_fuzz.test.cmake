# Random long loops of main that lend values while they change, call themselves,
# run list stages and fill maps with objects (#4030), and that calculate in the
# narrow whole number types, held against what each of them comes to when it runs.
add_test(NAME turn_carry_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_carry_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_carry_fuzz --seed 1 --count 60 --jobs 2)
set_tests_properties(turn_carry_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_carry_fuzz OK")
