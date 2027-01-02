if(NOT WIN32)
    add_test(NAME test_closure_stores_itself
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/closure_stores_itself.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_closure_stores_itself PROPERTIES
        LABELS "integration;tsan" TIMEOUT 2400)
endif()
