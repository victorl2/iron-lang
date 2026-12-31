# A lock that both sides take and that orders nothing (#4028): it is held only
# while a call starts a task, or each round of a loop makes another one.
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_start_lock_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/start_lock_matrix.py
                $<TARGET_FILE_DIR:ironc> -j 2
    )
    set_tests_properties(test_start_lock_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
