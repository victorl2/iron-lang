add_test(NAME test_generic_optional
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/generic_optional.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_generic_optional PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
