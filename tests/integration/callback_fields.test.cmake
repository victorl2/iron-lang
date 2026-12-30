add_test(NAME test_callback_fields
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/callback_fields.py
            $<TARGET_FILE:iron> $<TARGET_FILE:ironc>)
set_tests_properties(test_callback_fields PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
