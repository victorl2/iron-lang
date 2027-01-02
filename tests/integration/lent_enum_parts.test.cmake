# A value lent to a call whose part (an enum with cells, an interface value)
# gets another value under the call (#2974): what the part is, how the value
# has it, where the value is read from, the change and the reason the value
# is kept for, under valgrind where it is installed.
if(NOT WIN32)
    add_test(NAME test_lent_enum_parts_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/lent_enum_parts/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_enum_parts_matrix -j 4)
    set_tests_properties(test_lent_enum_parts_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "lent_enum_parts_matrix OK")
endif()
