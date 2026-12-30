if(NOT WIN32)
    add_test(NAME test_comptime_match
        COMMAND ${CMAKE_SOURCE_DIR}/tests/fuzz/cg_check.sh $<TARGET_FILE:ironc>
                ${CMAKE_CURRENT_LIST_DIR}/comptime_match.iron
                ${CMAKE_CURRENT_LIST_DIR}/comptime_match.expected
                ${CMAKE_BINARY_DIR}/cg_check/comptime_match)
    set_tests_properties(test_comptime_match PROPERTIES LABELS "integration;codegen" TIMEOUT 120)
endif()
