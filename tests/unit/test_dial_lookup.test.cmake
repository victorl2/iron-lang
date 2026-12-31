# The timeout of a dial covers looking the name up (#1906). The test stands
# in for the system's `getaddrinfo`.
if(NOT WIN32)
    add_executable(test_dial_lookup ${CMAKE_CURRENT_LIST_DIR}/test_dial_lookup.c)
    target_link_libraries(test_dial_lookup iron_stdlib iron_runtime unity ${CMAKE_DL_LIBS})
    add_test(NAME test_dial_lookup COMMAND test_dial_lookup)
    set_tests_properties(test_dial_lookup PROPERTIES
        LABELS "unit;networking" TIMEOUT 300)
endif()
