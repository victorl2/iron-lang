# A value with a list of `nocopy` objects in an array, an optional or an enum,
# used by a round or a call that runs code: kept, never copied (#4238).
add_test(NAME test_nocopy_list_lent_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/nocopy_list_lent_matrix.py
            $<TARGET_FILE:ironc> --jobs 2)
set_tests_properties(test_nocopy_list_lent_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "nocopy_list_lent_matrix OK")
