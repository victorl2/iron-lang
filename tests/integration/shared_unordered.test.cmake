add_test(NAME test_shared_unordered
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/shared_unordered.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_shared_unordered PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
