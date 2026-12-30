if(Python3_EXECUTABLE)
    # A value given to an operation where a lock or an atomic orders the
    # write of another task (#3098): the operation is given a copy. One
    # program in five of the group here, and a few under valgrind; the
    # whole group (matrix.py --only order_, and with --valgrind) when
    # copy_lent_where_ordered, iron_lir_order_compute or the walk of
    # emit_lent_copy_value changes.
    add_test(NAME test_lent_ordered_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_ordered_matrix -j 4 --only order_ --stride 5)
    set_tests_properties(test_lent_ordered_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_changed_matrix OK")
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_lent_ordered_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_ordered_memcheck -j 4 --only order_ --stride 17 --valgrind)
        set_tests_properties(test_lent_ordered_memcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_list_changed_matrix OK")
    endif()
    # What a program does not use does not decide it.
    add_test(NAME test_lent_unused_code
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/unused_code.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_unused_code)
    set_tests_properties(test_lent_unused_code PROPERTIES
        LABELS "codegen;borrow" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "lent_unused_code OK")
    # The same over values of random types.
    add_test(NAME lent_ordered_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_ordered_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_ordered_fuzz 1 80 -j2)
    set_tests_properties(lent_ordered_fuzz PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_ordered_fuzz OK")
endif()
