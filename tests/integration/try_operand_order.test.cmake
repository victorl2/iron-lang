# An operand before a `try` is read, and kept, before the `try` runs (#4359).
# In parts that can run at the same time.
if(Python3_EXECUTABLE)
    foreach(part 1 2 3 4)
        add_test(NAME test_try_operand_order_${part}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/try_operand_order/matrix.py
                $<TARGET_FILE:ironc> -j 2 --part ${part}/4)
        set_tests_properties(test_try_operand_order_${part} PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "try_operand_order OK")
    endforeach()
endif()
