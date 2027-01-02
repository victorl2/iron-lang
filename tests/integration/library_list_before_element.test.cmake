if(UNIX)
    add_test(NAME test_library_list_before_element
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/library_list_before_element.sh $<TARGET_FILE:iron>)
    set_tests_properties(test_library_list_before_element PROPERTIES
        LABELS "integration;codegen" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "library_list_before_element OK")
endif()
