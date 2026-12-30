# What a function does with the result of a function it is given (#3699, #3970):
# `f(k())`, `k().v += 1`, `k().v`. Each use of the result by each way to write
# the function that gives it, beside a task that reads or writes the object.
if(UNIX AND Python3_EXECUTABLE)
    add_test(NAME test_function_result_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/function_result_matrix.py $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_function_result_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "function_result_matrix OK")
endif()
