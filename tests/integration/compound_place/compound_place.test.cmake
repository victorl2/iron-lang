# The place of `place op= value` is found once, before the value: an index, a
# handle or a view that the value changes (#4035).
add_test(NAME test_compound_place_matrix
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/compound_place/matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/compound_place_matrix -j 2)
set_tests_properties(test_compound_place_matrix PROPERTIES
    LABELS "integration;codegen" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "compound_place_matrix OK")
