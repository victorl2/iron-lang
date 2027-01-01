# An object assigned through a `var` parameter of an interface type (#3823):
# what is in use of it, by where it lies and how it is assigned, under
# valgrind.
foreach(part RANGE 0 2)
    add_test(NAME test_iface_var_assign_matrix_${part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/iface_var_assign_matrix.py
                $<TARGET_FILE:ironc> --jobs 4 --part ${part}/3)
    set_tests_properties(test_iface_var_assign_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4)
endforeach()
