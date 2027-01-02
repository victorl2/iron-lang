add_test(NAME test_no_effect_statement
    COMMAND bash ${CMAKE_CURRENT_LIST_DIR}/diagnostics/no_effect.sh $<TARGET_FILE:ironc>)
set_tests_properties(test_no_effect_statement PROPERTIES LABELS "integration" TIMEOUT 120)
