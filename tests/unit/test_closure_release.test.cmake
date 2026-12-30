# The env of a closure is looked at only while the releasing thread still
# holds its share (#3870).
add_executable(test_closure_release ${CMAKE_CURRENT_LIST_DIR}/test_closure_release.c)
target_link_libraries(test_closure_release iron_runtime unity)
add_test(NAME test_closure_release COMMAND test_closure_release)
set_tests_properties(test_closure_release PROPERTIES LABELS "unit" TIMEOUT 60)
