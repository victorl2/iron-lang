if(Python3_EXECUTABLE)
    # Every statement that writes, or only seems to write, inside what a
    # lent interface value owns (#2878), what a function of C is given of
    # it, and the element of a list of interface values written by no
    # method of its own: 20 programs, one run for each statement.
    add_test(NAME test_lent_list_writes
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/writes.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_writes -j 4 --cc ${CMAKE_C_COMPILER})
    set_tests_properties(test_lent_list_writes PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_writes OK")
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_lent_list_writes_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/writes.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_writes_memcheck -j 4 --valgrind)
        set_tests_properties(test_lent_list_writes_memcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_list_writes OK")
    endif()
endif()
