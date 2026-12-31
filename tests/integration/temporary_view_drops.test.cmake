if(NOT WIN32)
    add_test(NAME test_temporary_view_drops
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/temporary_view_drops.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_temporary_view_drops PROPERTIES
        LABELS "integration;memcheck" TIMEOUT 1200)
endif()
