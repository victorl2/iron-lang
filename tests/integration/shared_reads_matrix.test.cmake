# The matrix of #3706: a task reads what a `shared` handle shares, by every
# method that only reads and every way to have the handle, beside a function
# that writes the object of the global.
if(UNIX AND Python3_EXECUTABLE)
    add_test(NAME test_shared_reads_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/shared_reads_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_shared_reads_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "shared_reads_matrix OK")
endif()
