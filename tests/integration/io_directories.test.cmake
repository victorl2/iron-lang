if(UNIX)
    add_test(NAME test_io_directories
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/io_directories.py $<TARGET_FILE:ironc>)
    set_tests_properties(test_io_directories PROPERTIES LABELS "integration;stdlib" TIMEOUT 240)
endif()
