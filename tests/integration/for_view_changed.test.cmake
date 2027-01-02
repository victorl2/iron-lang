# The round of a `for` loop over a view reads an element whose part was
# changed where it is and then replaced (#2774): what the value owns, where
# the element has it, the change and the replacement, compared with the loop
# over the array itself, under valgrind where it is installed.
if(NOT WIN32)
    add_test(NAME test_for_view_changed_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/for_view_changed/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_changed_matrix -j 4)
    set_tests_properties(test_for_view_changed_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "for_view_changed_matrix OK")
endif()
