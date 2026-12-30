add_test(NAME test_enum_payload_scope
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/enum_payload_scope.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_enum_payload_scope PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
