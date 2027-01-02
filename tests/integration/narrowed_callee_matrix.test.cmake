# The function a null check found is called, whatever an argument does to the
# place it was found in (#4337). In parts that can run at the same time.
foreach(part 1 2)
    add_test(NAME test_narrowed_callee_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/narrowed_callee_matrix.py
            $<TARGET_FILE:ironc> --part ${part}/2)
    set_tests_properties(test_narrowed_callee_matrix_${part} PROPERTIES
        LABELS "integration;codegen;memcheck" TIMEOUT 300
        PASS_REGULAR_EXPRESSION "narrowed_callee OK")
endforeach()
