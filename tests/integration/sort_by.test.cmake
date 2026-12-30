if(UNIX)
    add_test(NAME test_sort_by
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/sort_by.py $<TARGET_FILE:ironc>)
    set_tests_properties(test_sort_by PROPERTIES LABELS "integration;stdlib;codegen" TIMEOUT 300)
endif()
