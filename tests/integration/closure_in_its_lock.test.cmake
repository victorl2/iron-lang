if(NOT WIN32)
    add_test(NAME test_closure_in_its_lock
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/closure_in_its_lock.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_closure_in_its_lock PROPERTIES
        LABELS "integration;memcheck" TIMEOUT 1200)
endif()
