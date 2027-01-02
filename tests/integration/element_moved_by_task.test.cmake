# A task that was running already moves an element of a bounded vector that a
# call of another task is using (#4377).
if(Python3_EXECUTABLE)
    foreach(part 0 1)
        add_test(NAME test_element_moved_by_task_${part}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/element_moved_by_task/matrix.py
                $<TARGET_FILE:ironc> -j 2 --part ${part}/2)
        set_tests_properties(test_element_moved_by_task_${part} PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 2 TIMEOUT 300
            PASS_REGULAR_EXPRESSION "element_moved_by_task OK")
    endforeach()
endif()
# Correct programs of several tasks go on, and nothing is read in a race.
if(NOT WIN32)
    foreach(kind address thread)
        add_test(NAME test_element_moved_by_task_${kind}
            COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/pin_in_freed_box/stress.sh
                $<TARGET_FILE:ironc> ${kind}
                ${CMAKE_SOURCE_DIR}/tests/integration/element_moved_by_task/stress.iron
                "222500 222500 222500")
        set_tests_properties(test_element_moved_by_task_${kind} PROPERTIES
            LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 300
            PASS_REGULAR_EXPRESSION "stress OK"
            SKIP_REGULAR_EXPRESSION "stress SKIP")
    endforeach()
endif()
