add_test(NAME test_explicit_init
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/explicit_init.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_explicit_init PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
