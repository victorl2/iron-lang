if(NOT WIN32)
    add_test(NAME test_lend_list_part
        COMMAND ${CMAKE_SOURCE_DIR}/tests/fuzz/cg_check.sh $<TARGET_FILE:ironc>
                ${CMAKE_CURRENT_LIST_DIR}/lend_list_part.iron
                ${CMAKE_CURRENT_LIST_DIR}/lend_list_part.expected
                ${CMAKE_BINARY_DIR}/cg_check/lend_list_part)
    set_tests_properties(test_lend_list_part PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
endif()
