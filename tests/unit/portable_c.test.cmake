add_test(NAME test_portable_c
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/portable_c.py ${CMAKE_SOURCE_DIR})
set_tests_properties(test_portable_c PROPERTIES LABELS "unit" TIMEOUT 60)
