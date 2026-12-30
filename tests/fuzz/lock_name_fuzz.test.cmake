# Random functions that put objects in locks and then use them by name (#3866),
# against the races of a run with the real objects: no race is accepted, and a
# correct program is refused only for a reason the generator lists. 600 seeds.
add_test(NAME test_lock_name_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lock_name_fuzz.py
        run $<TARGET_FILE:ironc> 1 600 -j4)
set_tests_properties(test_lock_name_fuzz PROPERTIES
    LABELS "integration;borrow;fuzz" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "lock_name_fuzz OK")
# ... through a channel and a second lock of the function (#3890).
add_test(NAME test_lock_name_fuzz_ways
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lock_name_fuzz.py
        run $<TARGET_FILE:ironc> 1 600 -j4 --ways)
set_tests_properties(test_lock_name_fuzz_ways PROPERTIES
    LABELS "integration;borrow;fuzz" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "lock_name_fuzz OK")
