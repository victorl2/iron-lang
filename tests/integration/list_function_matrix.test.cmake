# What a named function given to `forEach`, `map`, `filter` or `reduce` does
# with the elements, beside code that uses the same object (#3897).
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_list_function_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/list_function_matrix.py
                $<TARGET_FILE:ironc> -j 2
    )
    set_tests_properties(test_list_function_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
