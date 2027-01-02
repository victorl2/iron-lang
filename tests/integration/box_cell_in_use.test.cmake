# The box an operation has the address in is freed by a later operand (#4363).
if(Python3_EXECUTABLE)
    add_test(NAME test_box_cell_in_use
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/box_cell_in_use/matrix.py
            $<TARGET_FILE:ironc> -j 2)
    set_tests_properties(test_box_cell_in_use PROPERTIES
        LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 300
        PASS_REGULAR_EXPRESSION "box_cell_in_use OK")
endif()
