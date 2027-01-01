# A pointer a library function returns through a lambda, in its stub (#4122).
add_test(NAME test_stub_result_through_lambda
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/stub_result_through_lambda.py
            ${CMAKE_BINARY_DIR} -j 4)
set_tests_properties(test_stub_result_through_lambda PROPERTIES
    LABELS "integration" TIMEOUT 300 PROCESSORS 4
    PASS_REGULAR_EXPRESSION "stub_result_through_lambda OK")
