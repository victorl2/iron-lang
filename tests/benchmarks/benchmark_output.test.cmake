if(UNIX)
    add_test(NAME test_benchmark_output
        COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/test_benchmark_output.sh")
    set_tests_properties(test_benchmark_output PROPERTIES LABELS "unit")
endif()
