if(NOT WIN32)
    add_test(NAME test_pure_static
        COMMAND ${CMAKE_SOURCE_DIR}/tests/fuzz/cg_check.sh $<TARGET_FILE:ironc>
                ${CMAKE_CURRENT_LIST_DIR}/pure_static.iron
                ${CMAKE_CURRENT_LIST_DIR}/pure_static.expected
                ${CMAKE_BINARY_DIR}/cg_check/pure_static)
    set_tests_properties(test_pure_static PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
endif()
