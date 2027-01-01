# An element of a list in columns lent by value (#3240): the callee reads the
# row in the columns, so each program does what it does with the list in rows,
# and no memory error under valgrind.
if(NOT WIN32)
    foreach(shard 1 2 3 4)
        add_test(NAME test_columns_lent_matrix_${shard}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/columns_lent/matrix.py
                $<TARGET_FILE:ironc> --jobs 2 --shard ${shard}/4)
        set_tests_properties(test_columns_lent_matrix_${shard} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 2
            PASS_REGULAR_EXPRESSION "columns_lent matrix OK")
    endforeach()
endif()
