if(UNIX)
    add_test(NAME test_prog_fuzz_timeout
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/test_pf_watch.py)
    set_tests_properties(test_prog_fuzz_timeout PROPERTIES LABELS "codegen" TIMEOUT 120)
endif()
