# An object that a task's callee uses through a field of what it is given,
# beside a call that uses the object of a global (#3872, #3873): the ways to
# hold it, for it to get to the global or to stay the function's own, and to
# use it.
if(UNIX AND Python3_EXECUTABLE)
    foreach(part RANGE 1 2)
        add_test(
            NAME test_held_object_matrix_${part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/held_object_matrix.py
                    $<TARGET_FILE_DIR:ironc> -j 2 --part ${part}/2
        )
        set_tests_properties(test_held_object_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
    endforeach()
endif()
