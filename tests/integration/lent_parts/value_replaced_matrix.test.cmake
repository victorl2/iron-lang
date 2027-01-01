# The value a call was lent a copy of is replaced, cleared or thrown away
# under the call, and the value that lies there next is changed (#2577):
# places by ways by kinds of the object in it, each program under valgrind.
if(IRON_MATCHHELD_VALGRIND)
    add_test(NAME test_value_replaced_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_parts/value_replaced_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/value_replaced_matrix -j 4)
    set_tests_properties(test_value_replaced_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "value_replaced_matrix (OK|SKIPPED)")
endif()
