if(Python3_EXECUTABLE)
    # What a function of C writes into a value a running call reads (#4334):
    # kinds of value by ways C is given the memory, with C that writes and
    # the same C that only reads, and programs of their own.
    add_test(NAME test_lent_list_outside
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/outside.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_outside -j 4 --cc ${CMAKE_C_COMPILER})
    set_tests_properties(test_lent_list_outside PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_outside OK")
    if(IRON_MATCHHELD_VALGRIND)
        # One run in four here; the whole matrix when iron_lent_c_* changes.
        add_test(NAME test_lent_list_outside_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/outside.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_outside_memcheck -j 4
                --cc ${CMAKE_C_COMPILER} --valgrind --part 0/4)
        set_tests_properties(test_lent_list_outside_memcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_list_outside OK")
    endif()
endif()
