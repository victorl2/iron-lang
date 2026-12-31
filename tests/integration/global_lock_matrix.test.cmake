# An object of a global that is in a lock too (#3972): the locks a function
# makes and those of globals, by the ways to put it there and to use it.
if(UNIX AND Python3_EXECUTABLE)
    foreach(part 1 2)
        add_test(
            NAME test_global_lock_matrix_${part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/global_lock_matrix.py
                    $<TARGET_FILE_DIR:ironc> -j 2 --part ${part}/2
        )
        set_tests_properties(test_global_lock_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
    endforeach()
endif()
