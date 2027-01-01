if(UNIX)
    add_test(NAME test_borrow_cache_driver
        COMMAND bash ${CMAKE_CURRENT_LIST_DIR}/borrow_cache_driver.sh)
    set_tests_properties(test_borrow_cache_driver PROPERTIES LABELS "integration" TIMEOUT 120)
endif()
