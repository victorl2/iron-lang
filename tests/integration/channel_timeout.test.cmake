if(UNIX)
    add_test(NAME test_channel_timeout
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/channel_timeout.py $<TARGET_FILE:ironc>)
    set_tests_properties(test_channel_timeout PROPERTIES
        LABELS "integration;stdlib;threads" TIMEOUT 300)
endif()
