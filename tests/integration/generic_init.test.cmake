add_test(NAME test_generic_init
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/generic_init.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_generic_init PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
