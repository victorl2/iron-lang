add_test(NAME test_extern_interface_argument
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/extern_interface_argument.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_extern_interface_argument PROPERTIES LABELS "integration;codegen" TIMEOUT 600)
