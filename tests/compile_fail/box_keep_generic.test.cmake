if(NOT WIN32)
    add_test(NAME test_box_keep_generic_positions
        COMMAND ${CMAKE_CURRENT_LIST_DIR}/keep_nocopy_positions.sh
                $<TARGET_FILE:ironc> box_keep_generic)
    set_tests_properties(test_box_keep_generic_positions PROPERTIES
        LABELS "integration;compile-fail" TIMEOUT 120)
endif()
