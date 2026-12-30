add_test(NAME test_narrow_local
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/narrow_local.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_narrow_local PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
