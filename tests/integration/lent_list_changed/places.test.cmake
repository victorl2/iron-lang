if(Python3_EXECUTABLE)
    # An interface value behind a pointer, in a field behind one, or lent to
    # the variable of a loop over a map, changed under a call that reads it
    # (#4346): 51 programs, 1,074 runs.
    add_test(NAME test_lent_places
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/places.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_places -j 4)
    set_tests_properties(test_lent_places PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_places OK")
    if(IRON_MATCHHELD_VALGRIND)
        # (one size: what is kept does not differ in kind)
        add_test(NAME test_lent_places_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/places.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_places_memcheck -j 4 --only _drop --valgrind)
        set_tests_properties(test_lent_places_memcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_places OK")
    endif()
endif()
