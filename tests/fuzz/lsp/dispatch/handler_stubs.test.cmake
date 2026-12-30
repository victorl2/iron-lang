add_test(NAME test_lsp_dispatch_stubs
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/check_stubs.cmake")
set_tests_properties(test_lsp_dispatch_stubs PROPERTIES LABELS "unit;lsp")
