# An arm of a type match that changes what the match keeps in place
# (#2411): the kinds of place by the changes an arm can make, in the three
# modes. What the checker refuses stops when it is built without it, and
# what it accepts runs.
foreach(part 1 2)
    add_test(NAME test_type_match_pin_${part}
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/type_match_pin/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/type_match_pin_${part} -j 2 --part ${part}/2)
    set_tests_properties(test_type_match_pin_${part} PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 2 TIMEOUT 600
        PASS_REGULAR_EXPRESSION "programs as expected"
        FAIL_REGULAR_EXPRESSION "FAIL")
endforeach()
