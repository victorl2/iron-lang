# A task that was running already frees the box that holds a place a call of
# another task has pinned (#4373).
if(Python3_EXECUTABLE)
    foreach(part 0 1)
        add_test(NAME test_pin_in_freed_box_${part}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/pin_in_freed_box/matrix.py
                $<TARGET_FILE:ironc> -j 2 --part ${part}/2)
        set_tests_properties(test_pin_in_freed_box_${part} PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 300
            PASS_REGULAR_EXPRESSION "pin_in_freed_box OK")
    endforeach()
endif()
if(NOT WIN32)
    foreach(kind address thread)
        add_test(NAME test_pin_in_freed_box_${kind}
            COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/pin_in_freed_box/stress.sh
                $<TARGET_FILE:ironc> ${kind})
        set_tests_properties(test_pin_in_freed_box_${kind} PROPERTIES
            LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 300
            PASS_REGULAR_EXPRESSION "stress OK"
            SKIP_REGULAR_EXPRESSION "stress SKIP")
    endforeach()
endif()
