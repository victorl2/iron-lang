if(UNIX)
    add_test(NAME test_cli_args_smoke
        COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/cli_args_smoke.sh" $<TARGET_FILE:iron>)
    set_tests_properties(test_cli_args_smoke PROPERTIES LABELS "integration;cli" TIMEOUT 600)
endif()
