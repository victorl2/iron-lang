# A task whose handle a function given to a method of a list returns (#4127).
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_returned_handle_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/returned_handle_matrix.py
                $<TARGET_FILE_DIR:ironc> -j 2
    )
    set_tests_properties(test_returned_handle_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
