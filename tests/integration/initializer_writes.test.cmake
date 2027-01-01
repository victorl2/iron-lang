if(NOT WIN32)
    add_test(NAME test_initializer_writes
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/initializer_writes.py
                $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_initializer_writes PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300
        PASS_REGULAR_EXPRESSION "initializer_writes OK")
endif()
