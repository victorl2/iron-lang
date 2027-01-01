# A connection given back to an HttpClient wakes one waiting task (#3701).
# The test stands in for pthread_cond_timedwait, which ThreadSanitizer does
# too, and only one of them can.
if(NOT WIN32 AND NOT IRON_SANITIZER STREQUAL "thread")
    add_executable(test_http_client_waiters ${CMAKE_CURRENT_LIST_DIR}/test_http_client_waiters.c)
    target_link_libraries(test_http_client_waiters iron_stdlib iron_runtime unity
        ${CMAKE_DL_LIBS})
    add_test(NAME test_http_client_waiters COMMAND test_http_client_waiters)
    set_tests_properties(test_http_client_waiters PROPERTIES
        LABELS "unit;networking" TIMEOUT 300)
endif()
