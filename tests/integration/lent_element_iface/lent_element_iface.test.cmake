# A list changed by a method called through an interface while a call holds
# an element of it (#2788): every place by every route by every change, with
# the interface and with the object type, checked in the three modes and run
# without the checker. One pair in seven here; the whole matrix (matrix.py
# without --stride) when the rule for a held element changes.
add_test(NAME test_lent_element_iface_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_element_iface_matrix -j 4 --stride 7)
set_tests_properties(test_lent_element_iface_matrix PROPERTIES
    LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 900
    PASS_REGULAR_EXPRESSION "lent_element_iface_matrix OK")
