# The matrix of #3852: a task calls a function or a method that reads through
# a `shared` handle in what it is given, by every way to hold the handle and
# to come to it, beside a function that writes the object.
if(UNIX AND Python3_EXECUTABLE)
    add_test(NAME test_callee_reads_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/callee_reads_matrix.py $<TARGET_FILE:ironc>)
    set_tests_properties(test_callee_reads_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "callee_reads_matrix OK")
endif()
