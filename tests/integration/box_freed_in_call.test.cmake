# A function frees the box its receiver or its `var` parameter lies in (#4368).
if(Python3_EXECUTABLE)
    foreach(part 0 1 2 3)
        add_test(NAME test_box_freed_in_call_${part}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/box_freed_in_call/matrix.py
                $<TARGET_FILE:ironc> -j 2 --part ${part}/4)
        set_tests_properties(test_box_freed_in_call_${part} PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 300
            PASS_REGULAR_EXPRESSION "box_freed_in_call OK")
    endforeach()
endif()
