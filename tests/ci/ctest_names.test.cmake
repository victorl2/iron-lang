if(Python3_EXECUTABLE)
    add_test(NAME test_ctest_names
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/test_ctest_names.py"
                "${CMAKE_COMMAND}" "${CMAKE_SOURCE_DIR}/cmake/QuickTests.cmake")
    set_tests_properties(test_ctest_names PROPERTIES LABELS "unit;ci")
endif()
