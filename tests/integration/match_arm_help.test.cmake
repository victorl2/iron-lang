add_test(NAME test_match_arm_help
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/match_arm_help.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_match_arm_help PROPERTIES LABELS "integration;diagnostics" TIMEOUT 120)
