# The release of a closure that is stored in the lock or the channel it
# captured, with another thread in between (#2932).
add_executable(test_closure_in_handle ${CMAKE_CURRENT_LIST_DIR}/test_closure_in_handle.c)
target_link_libraries(test_closure_in_handle iron_runtime unity)
add_test(NAME test_closure_in_handle COMMAND test_closure_in_handle)
set_tests_properties(test_closure_in_handle PROPERTIES LABELS "unit" TIMEOUT 60)
