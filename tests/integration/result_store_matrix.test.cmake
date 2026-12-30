# A handle stored in the object that a call gives back (#4024): `k().a = v`,
# where `k` returns `h`, by the way to the object, the way to store and where
# the object is used after. Each half is a test of its own.
if(UNIX AND Python3_EXECUTABLE)
    foreach(part RANGE 1)
        add_test(NAME test_result_store_matrix_${part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/result_store_matrix.py
                $<TARGET_FILE:ironc> --jobs 4 --part ${part}/2)
        set_tests_properties(test_result_store_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
            PASS_REGULAR_EXPRESSION "result_store_matrix OK")
    endforeach()
endif()
