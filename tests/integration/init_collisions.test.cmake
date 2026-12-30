add_test(NAME test_init_collisions
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/init_collisions.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_init_collisions PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
