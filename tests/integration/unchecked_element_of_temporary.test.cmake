if(NOT WIN32)
    add_test(NAME test_unchecked_element_of_temporary
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/unchecked_element_of_temporary.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_unchecked_element_of_temporary PROPERTIES
        LABELS "integration;memcheck" TIMEOUT 1200)
endif()
