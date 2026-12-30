# Random loops that send objects (#4026), against the same loop run in the
# generator: one that sends an object twice is refused, and no more correct ones
# than now are.
add_test(NAME test_sent_turns_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/sent_turns_fuzz.py
        $<TARGET_FILE:ironc> --seeds 1-1500 --jobs 4 --over 50)
set_tests_properties(test_sent_turns_fuzz PROPERTIES
    LABELS "integration;borrow;fuzz" TIMEOUT 300 PROCESSORS 4)

# The same with functions, methods, every change of a list, and objects that lead
# to others.
add_test(NAME test_sent_turns_more_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/sent_turns_fuzz.py
        $<TARGET_FILE:ironc> --more --seeds 1-1500 --jobs 4 --over 210)
set_tests_properties(test_sent_turns_more_fuzz PROPERTIES
    LABELS "integration;borrow;fuzz" TIMEOUT 300 PROCESSORS 4)
