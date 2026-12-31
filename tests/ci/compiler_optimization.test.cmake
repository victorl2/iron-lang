add_test(NAME test_default_compiler_optimization
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/compiler_optimization.cmake")
set_tests_properties(test_default_compiler_optimization PROPERTIES LABELS "unit;ci")
