add_test(NAME test_qualified_type_match
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/qualified_type_match.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_qualified_type_match PROPERTIES LABELS "integration;diagnostics" TIMEOUT 120)
