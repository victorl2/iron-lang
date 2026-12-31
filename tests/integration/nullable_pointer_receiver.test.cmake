add_test(NAME test_nullable_pointer_receiver
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/nullable_pointer_receiver.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_nullable_pointer_receiver PROPERTIES LABELS "integration;codegen" TIMEOUT 600)
