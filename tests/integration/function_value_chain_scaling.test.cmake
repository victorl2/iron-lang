# A `var` function value copied to a `val` and assigned back, step after step
# (#4200): a ratio of instruction counts, not a time.
if(NOT IRON_ENABLE_SANITIZERS AND UNIX)
    add_test(NAME test_function_value_chain_scaling
        COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/function_value_chain_scaling.sh
                   $<TARGET_FILE:ironc>)
    set_tests_properties(test_function_value_chain_scaling PROPERTIES
        LABELS "integration;borrow" SKIP_RETURN_CODE 77 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "function_value_chain_scaling OK")
endif()
