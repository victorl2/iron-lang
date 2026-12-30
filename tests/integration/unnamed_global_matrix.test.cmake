# An object that a call reaches through a global, by the kind of global, the
# way to it and its use beside a task, from source and from the stub of a
# library (#3856, #3855).
add_test(
    NAME test_unnamed_global_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/unnamed_global_matrix.py
            $<TARGET_FILE_DIR:iron> -j 4
)
set_tests_properties(test_unnamed_global_matrix PROPERTIES TIMEOUT 600 LABELS "integration")
