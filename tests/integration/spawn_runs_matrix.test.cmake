# Two runs of one task at once, one of which takes a global's object out of a
# channel (#4048).
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_spawn_runs_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/spawn_runs_matrix.py
                $<TARGET_FILE_DIR:ironc> -j 2
    )
    set_tests_properties(test_spawn_runs_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
