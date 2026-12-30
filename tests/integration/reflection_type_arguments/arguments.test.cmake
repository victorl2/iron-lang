if(NOT WIN32)
    add_test(NAME test_reflection_type_arguments
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/run_iron_fixtures.py
                $<TARGET_FILE:ironc> ${CMAKE_CURRENT_LIST_DIR})
    set_tests_properties(test_reflection_type_arguments PROPERTIES LABELS "integration")
endif()
