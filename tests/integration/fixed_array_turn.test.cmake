if(NOT WIN32)
    # A turn of a parallel `for` reads and writes its own element of an
    # array of fixed size where it lies (#2418, #2428): every place of the
    # array by kind of element and access, built with the thread sanitizer at
    # -O0 and run without a report, printing what the loop without `parallel`
    # prints. One program in five here; run the whole matrix (matrix.py
    # without --stride) when the lowering of an element access changes.
    add_test(NAME test_fixed_array_turn_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/fixed_array_turn/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/fixed_array_turn_matrix -j 4 --stride 5)
    set_tests_properties(test_fixed_array_turn_matrix PROPERTIES
        LABELS "integration;codegen;tsan" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "fixed_array_turn_matrix (OK|SKIPPED)")
    # The check of a list index in the place of such an array comes before
    # every later read that it covers: each program stops at the line of the
    # first read, at -O0 and at the default level.
    add_test(NAME test_fixed_array_order_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/fixed_array_place_check/order_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/fixed_array_order_matrix -j 4)
    set_tests_properties(test_fixed_array_order_matrix PROPERTIES
        LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "fixed_array_order_matrix OK")
    # An element of a captured array of fixed size or bounded vector, or of
    # one given as a parameter, read where the array lies (#1768, #2295,
    # #2330, #2428): every program of the issues builds, prints what it
    # should and runs clean under valgrind.
    add_test(NAME test_fixed_array_captured_memcheck
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/fixed_array_captured_memcheck.sh
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests)
    set_tests_properties(test_fixed_array_captured_memcheck PROPERTIES
        LABELS "integration;codegen" TIMEOUT 900
        PASS_REGULAR_EXPRESSION "fixed_array_captured_memcheck (OK|SKIPPED)")
endif()
