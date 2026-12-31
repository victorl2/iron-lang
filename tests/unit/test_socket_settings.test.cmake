# A socket whose settings the system refuses is not handed out (#1907). The
# test stands in for the system's setsockopt and fcntl.
if(NOT WIN32)
    add_executable(test_socket_settings ${CMAKE_CURRENT_LIST_DIR}/test_socket_settings.c)
    target_link_libraries(test_socket_settings iron_stdlib iron_runtime unity
        ${CMAKE_DL_LIBS})
    add_test(NAME test_socket_settings COMMAND test_socket_settings)
    set_tests_properties(test_socket_settings PROPERTIES
        LABELS "unit;networking" TIMEOUT 300)
endif()
