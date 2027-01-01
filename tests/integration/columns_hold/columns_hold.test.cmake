# A list kept in columns changes while something holds an element of it, or a
# part of one (#2757, #2917): each program does what it does with the list in
# rows, and no memory error and no leak under valgrind.
if(NOT WIN32)
    foreach(shard 1 2 3 4)
        add_test(NAME test_columns_hold_matrix_${shard}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/integration/columns_hold/matrix.py
                $<TARGET_FILE:ironc> --jobs 2 --shard ${shard}/4)
        set_tests_properties(test_columns_hold_matrix_${shard} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 2
            PASS_REGULAR_EXPRESSION "columns_hold matrix OK")
    endforeach()
endif()
