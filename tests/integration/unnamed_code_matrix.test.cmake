# What a function reads and writes through code it does not name (a drop block, a
# copy block, the hash and equals of a key), beside code that uses the same
# object (#3934).
if(UNIX AND Python3_EXECUTABLE)
    add_test(
        NAME test_unnamed_code_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/unnamed_code_matrix.py
                $<TARGET_FILE:ironc> -j 2
    )
    set_tests_properties(test_unnamed_code_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2)
endif()
