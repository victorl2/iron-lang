# The connections of http and websocket send at once, and a WebSocket frame
# is one write (#1948). The test stands in for the system's `send`.
if(NOT WIN32)
    add_executable(test_socket_writes ${CMAKE_CURRENT_LIST_DIR}/test_socket_writes.c)
    target_link_libraries(test_socket_writes iron_stdlib iron_runtime unity)
    add_test(NAME test_socket_writes COMMAND test_socket_writes)
    set_tests_properties(test_socket_writes PROPERTIES
        LABELS "unit;networking;websocket" TIMEOUT 300)
endif()
