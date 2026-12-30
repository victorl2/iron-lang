# Many programs checked by one process, as the language server does (#3707).
add_executable(test_borrow_many_programs ${CMAKE_SOURCE_DIR}/tests/unit/test_borrow_many_programs.c)
target_link_libraries(test_borrow_many_programs iron_compiler unity pthread)
add_test(NAME test_borrow_many_programs COMMAND test_borrow_many_programs
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(test_borrow_many_programs PROPERTIES LABELS "unit" TIMEOUT 300)
