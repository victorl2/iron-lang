# Every program directly in tests/integration. Only the jobs of CI ran it, so
# a change that broke it was found a day after the merge (#3252).
if(UNIX)
    add_test(NAME test_integration_programs
        COMMAND bash ${CMAKE_CURRENT_LIST_DIR}/run_integration.sh $<TARGET_FILE:iron>)
    set_tests_properties(test_integration_programs PROPERTIES LABELS "integration" TIMEOUT 300
        PASS_REGULAR_EXPRESSION "Results: [1-9][0-9]* passed, 0 failed")
endif()
