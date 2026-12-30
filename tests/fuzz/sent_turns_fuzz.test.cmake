# Random loops that send objects (#4026), against the same loop run in the
# generator: one that sends an object twice is refused, and no more correct ones
# than now are.
add_test(NAME test_sent_turns_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/sent_turns_fuzz.py
        $<TARGET_FILE:ironc> --seeds 1-1500 --jobs 4 --over 60)
set_tests_properties(test_sent_turns_fuzz PROPERTIES
    LABELS "integration;borrow;fuzz" TIMEOUT 300 PROCESSORS 4)
