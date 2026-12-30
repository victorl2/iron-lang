# An object that a task's callee takes out of a channel it is given, beside a
# call that uses the object of a global (#3898): the ways to take it, to use
# it, and for it to be the global's or the function's own.
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_received_object_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/received_object_matrix.py
                $<TARGET_FILE_DIR:ironc> -j 2
    )
    set_tests_properties(test_received_object_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
