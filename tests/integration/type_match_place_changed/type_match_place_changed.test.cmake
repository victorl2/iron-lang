# A type match on a place that is not a local, whose arm changes the
# value where it lies and reads its binding (#2584): the kinds of place
# by the ways to change it, in the three modes; what is refused is
# stale when it is built without the checker, what is accepted prints
# what is expected.
add_test(NAME test_type_match_place_changed
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/type_match_place_changed/matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/type_match_place_changed -j 4)
set_tests_properties(test_type_match_place_changed PROPERTIES
    LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 900
    PASS_REGULAR_EXPRESSION "type_match_place_changed OK")
