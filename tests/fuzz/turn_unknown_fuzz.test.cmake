# Random turns over one value whose contents are not known (#4135): which of them
# race is told by an interpreter, which is held against the compiled program.
add_test(NAME turn_unknown_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_unknown_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_unknown_fuzz 1 600 -j2)
set_tests_properties(turn_unknown_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_unknown_fuzz OK")
# The same with blocks that ask before they write, clocks, conditions that nothing
# tells, and turns that ask for an entry by its key (#4155).
add_test(NAME turn_unknown_fuzz_wide
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_unknown_fuzz.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_unknown_fuzz_wide 1 600 -j2 --wide)
set_tests_properties(turn_unknown_fuzz_wide PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "turn_unknown_fuzz --wide OK")
