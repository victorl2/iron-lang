add_test(NAME test_describe_errors
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/describe_errors.py $<TARGET_FILE:ironc>)
set_tests_properties(test_describe_errors PROPERTIES LABELS "integration" TIMEOUT 1200)
