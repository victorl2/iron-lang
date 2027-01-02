# A copy of a global handle and the global are one object until the global is
# assigned (#1826): named shapes and random programs, held against what the
# program does.
add_test(NAME test_global_handle_copy_matrix
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/global_handle_copy_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/global_handle_copy_matrix -j2)
add_test(NAME test_global_handle_copy_random
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/global_handle_copy_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/global_handle_copy_random -j2 --random 0 120)
# (Under conditions that only later turns of a loop meet.)
add_test(NAME test_global_handle_copy_later
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/global_handle_copy_matrix.py
        $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/global_handle_copy_later -j2 --random 0 300 --later
        --gap-limit 0.30)
set_tests_properties(test_global_handle_copy_matrix test_global_handle_copy_random
    test_global_handle_copy_later PROPERTIES
    LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "global_handle_copy_matrix OK")
