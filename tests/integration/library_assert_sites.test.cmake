if(UNIX)
    add_test(NAME test_library_assert_sites
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/library_assert_sites.sh $<TARGET_FILE:ironc>)
    set_tests_properties(test_library_assert_sites PROPERTIES
        LABELS "integration;codegen" TIMEOUT 180)
endif()
