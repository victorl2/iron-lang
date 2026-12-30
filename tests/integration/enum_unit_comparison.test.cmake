add_test(NAME test_enum_unit_comparison
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/enum_unit_comparison.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_enum_unit_comparison PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
