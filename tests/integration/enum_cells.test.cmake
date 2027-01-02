# The cells of a recursive enum come from the runtime's allocator of small
# cells (#3375).
if(NOT WIN32)
    add_test(
        NAME test_enum_cells
        COMMAND ${CMAKE_CURRENT_LIST_DIR}/enum_cells.sh ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_enum_cells PROPERTIES LABELS "integration;codegen" TIMEOUT 600)
endif()
