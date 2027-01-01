if(NOT WIN32)
    # The bounds check of an index runs before every access it covers
    # (#2958): each first read by each later read by what holds the elements
    # stops at the line of the first read, prints the right value with an
    # index in range, and no line of the C checks an index beside a use of it.
    add_test(NAME test_bounds_order_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/bounds_order/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/bounds_order_matrix -j 4)
    set_tests_properties(test_bounds_order_matrix PROPERTIES
        LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "bounds_order_matrix OK")
endif()
