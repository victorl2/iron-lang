if(Python3_EXECUTABLE)
    add_test(NAME comment_fuzz_fixtures
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/test_comment_fuzz.py)
    set_tests_properties(comment_fuzz_fixtures PROPERTIES LABELS "unit")
endif()
