add_test(NAME test_interface_layout_hints
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/interface_layout_hints.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_interface_layout_hints PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
