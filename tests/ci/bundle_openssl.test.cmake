if(UNIX)
    add_test(NAME test_bundle_openssl
        COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/test_bundle_openssl.sh")
    set_tests_properties(test_bundle_openssl PROPERTIES LABELS "unit;ci")
endif()
