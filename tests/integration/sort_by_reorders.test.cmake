if(UNIX)
    # What holds an element goes with it, and a list kept in columns is
    # sorted by its columns (#4113).
    add_test(NAME test_sort_by_reorders
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/sort_by_reorders.py $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_sort_by_reorders PROPERTIES
        LABELS "integration;borrow;codegen" TIMEOUT 900 PROCESSORS 4)
endif()
