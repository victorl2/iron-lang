add_test(NAME test_missing_method_receivers
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/missing_method_receivers.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_missing_method_receivers PROPERTIES LABELS "integration;diagnostics" TIMEOUT 600)
