add_test(NAME test_nocopy_type_walk
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/nocopy_type_walk.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_nocopy_type_walk PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
