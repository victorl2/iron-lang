add_test(NAME test_narrow_branches
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/narrow_branches.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_narrow_branches PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
