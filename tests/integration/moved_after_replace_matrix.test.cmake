# What a round of a loop changes after it replaced elements of the list and
# then moved them (#4266).
add_test(NAME test_moved_after_replace_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/moved_after_replace_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/moved_after_replace_matrix -j 4)
set_tests_properties(test_moved_after_replace_matrix PROPERTIES
    LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4)
