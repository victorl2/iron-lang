# The box an operation has the address in is freed by a later operand (#4363).
if(Python3_EXECUTABLE)
    add_test(NAME test_pointer_into_list
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/pointer_into_list/matrix.py
            $<TARGET_FILE:ironc> -j 2)
    set_tests_properties(test_pointer_into_list PROPERTIES
        LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 300
        PASS_REGULAR_EXPRESSION "pointer_into_list OK")
endif()
