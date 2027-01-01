if(UNIX)
    add_test(NAME test_library_prelude
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/library_prelude.sh $<TARGET_FILE:iron>)
    set_tests_properties(test_library_prelude PROPERTIES
        LABELS "integration;codegen" TIMEOUT 600)
endif()
