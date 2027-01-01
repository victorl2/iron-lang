# A `for` loop over what a map lends pins the map, so a change of it in the
# body, a `put` of a key that is there as well, is E0377 (#1627). In parts
# that can run at the same time.
foreach(part 1 2 3 4)
    add_test(NAME test_map_lends_loop_matrix_${part}
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/map_lends_loop_matrix.py
            $<TARGET_FILE:ironc> --jobs 2 --part ${part}/4)
    set_tests_properties(test_map_lends_loop_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "map_lends_loop OK")
endforeach()
