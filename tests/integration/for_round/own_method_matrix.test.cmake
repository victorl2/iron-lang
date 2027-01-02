# A `for` loop over objects that hold an interface value, started inside a
# method of one of those values that replaces a part of its receiver (#2504):
# the variable reads the value the round started with, or the program stops.
# Under valgrind with the checker off; E0377 with it on. Every 37th program
# of 8640, which takes some of every pair of the axes.
if(NOT WIN32)
    add_test(NAME test_for_round_own_method_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/own_method_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_own_method_matrix -j 4 --stride 37)
    set_tests_properties(test_for_round_own_method_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        PASS_REGULAR_EXPRESSION "for_round_own_method_matrix (OK|SKIPPED)")
endif()
