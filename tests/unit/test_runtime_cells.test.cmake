# The allocator of the small cells of recursive enums (#3375), and the same
# with every cell a block of the C library.
add_executable(test_runtime_cells ${CMAKE_CURRENT_LIST_DIR}/test_runtime_cells.c)
target_link_libraries(test_runtime_cells iron_runtime unity)
add_test(NAME test_runtime_cells COMMAND test_runtime_cells)
set_tests_properties(test_runtime_cells PROPERTIES LABELS "unit" TIMEOUT 300)
add_test(NAME test_runtime_cells_off COMMAND test_runtime_cells)
set_tests_properties(test_runtime_cells_off PROPERTIES
    LABELS "unit" TIMEOUT 300 ENVIRONMENT "IRON_CELLS=off")
