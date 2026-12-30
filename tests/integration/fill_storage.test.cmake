add_test(NAME test_fill_storage
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/fill_storage.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_fill_storage PROPERTIES LABELS "integration;codegen" TIMEOUT 180)
