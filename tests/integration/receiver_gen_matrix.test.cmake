# A pointer a method makes into `self`, by the place of the receiver, the way
# the method is called and what ends the storage, in one source and against a
# library (#2125).
if(UNIX)
    foreach(how one library)
        add_test(NAME test_receiver_gen_matrix_${how}
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/receiver_gen_matrix.py $<TARGET_FILE:ironc>
                    --build ${how} --jobs 2)
        set_tests_properties(test_receiver_gen_matrix_${how} PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "receiver_gen_matrix OK")
    endforeach()
endif()
