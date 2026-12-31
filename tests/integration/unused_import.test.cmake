add_test(NAME test_unused_import
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/unused_import.py
            $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
set_tests_properties(test_unused_import PROPERTIES LABELS "integration;diagnostics" TIMEOUT 120)
