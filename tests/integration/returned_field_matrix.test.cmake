# An object that a function value returns out of what it captured (#3970):
# `app(func() -> shared Acc { return b.a })`, by what `app` does with it, where
# the call is and what is beside it. Each half is a test of its own.
if(UNIX AND Python3_EXECUTABLE)
    foreach(part RANGE 1)
        add_test(NAME test_returned_field_matrix_${part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/returned_field_matrix.py
                $<TARGET_FILE:ironc> --jobs 4 --part ${part}/2)
        set_tests_properties(test_returned_field_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
            PASS_REGULAR_EXPRESSION "returned_field_matrix OK")
    endforeach()
endif()
