if(UNIX)
    add_test(NAME test_native_cache
        COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/native_cache.sh" $<TARGET_FILE:ironc>)
    set_tests_properties(test_native_cache PROPERTIES
        LABELS "integration" TIMEOUT 600 SKIP_RETURN_CODE 77)
endif()
