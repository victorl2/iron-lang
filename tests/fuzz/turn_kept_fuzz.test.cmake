# Random turns whose calls are given values that something changes on the way
# (#4357), held against what each of them writes when it runs.
add_test(NAME turn_kept_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_kept_fuzz.py $<TARGET_FILE:ironc> --seeds 1-120)
set_tests_properties(turn_kept_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 600 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "turn_kept_fuzz OK")
