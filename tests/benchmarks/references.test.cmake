if(UNIX)
    add_test(NAME test_benchmark_references
        COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/test_benchmark_references.sh" $<TARGET_FILE:ironc>)
    set_tests_properties(test_benchmark_references PROPERTIES LABELS "unit")
endif()
