# An object that a callee takes out of a channel (#3968), where the other side
# is another turn of a parallel for, a task that a callee starts, or code that
# has the object as a parameter, or a function that is given (#4015): the ways to take it by the ways to meet it.
if(UNIX AND Python3_EXECUTABLE)
    foreach(part 1 2 3)
        add_test(
            NAME test_received_places_matrix_${part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/received_places_matrix.py
                    $<TARGET_FILE_DIR:ironc> -j 2 --part ${part}/3
        )
        set_tests_properties(test_received_places_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
    endforeach()
endif()
