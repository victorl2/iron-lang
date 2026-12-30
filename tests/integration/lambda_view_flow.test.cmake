add_test(NAME test_lambda_view_flow
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lambda_view_flow.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_lambda_view_flow PROPERTIES LABELS "integration;borrow" TIMEOUT 120)
