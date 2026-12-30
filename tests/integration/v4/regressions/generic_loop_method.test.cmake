if(NOT WIN32)
    add_test(NAME test_generic_loop_method
        COMMAND ${CMAKE_SOURCE_DIR}/tests/fuzz/cg_check.sh $<TARGET_FILE:ironc>
                ${CMAKE_CURRENT_LIST_DIR}/generic_loop_method.iron
                ${CMAKE_CURRENT_LIST_DIR}/generic_loop_method.expected
                ${CMAKE_BINARY_DIR}/cg_check/generic_loop_method)
    set_tests_properties(test_generic_loop_method PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
endif()
