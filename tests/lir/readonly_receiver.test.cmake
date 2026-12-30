add_test(NAME test_readonly_receiver
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/readonly_receiver.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_readonly_receiver PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
