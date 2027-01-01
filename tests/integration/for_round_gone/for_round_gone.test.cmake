# The part of a `for` variable that lies in a bounded vector, used after the
# round shortened that vector in the list (#2361).
foreach(shard RANGE 0 3)
    add_test(NAME test_for_round_gone_${shard}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_CURRENT_BINARY_DIR}/for_round_gone_${shard}
                -j 1 --shard ${shard}/4)
    set_tests_properties(test_for_round_gone_${shard} PROPERTIES LABELS "integration;borrow" TIMEOUT 900)
endforeach()
