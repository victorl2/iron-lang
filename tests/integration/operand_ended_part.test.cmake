# A part with a `drop` block, replaced while the value that holds it is lent
# to a call: the checker refuses what the run stops and nothing else (#2581).
# One test for each half of the places.
if(Python3_FOUND)
    foreach(_part 0 1)
        set(_name test_operand_ended_part_matrix_${_part})
        add_test(NAME ${_name}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/operand_ended_part_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/operand_ended_part_matrix_${_part} -j 2 --part ${_part}/2)
        set_tests_properties(${_name} PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 2 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "operand_ended_part_matrix OK")
    endforeach()
endif()
