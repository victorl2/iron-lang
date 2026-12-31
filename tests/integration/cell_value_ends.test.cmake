if(NOT WIN32)
    add_test(NAME test_cell_value_ends
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/cell_value_ends.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_cell_value_ends PROPERTIES
        LABELS "integration;memcheck" TIMEOUT 1200)
endif()
