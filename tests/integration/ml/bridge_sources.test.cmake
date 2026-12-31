# A changed ml bridge raises its ABI number or says why not, and a package of
# other sources is refused (#4019). scripts/ci/quick.sh makes the first check
# on every pull request.
if(UNIX)
    add_test(NAME test_ml_bridge_sources
        COMMAND sh ${CMAKE_CURRENT_LIST_DIR}/bridge_sources_test.sh ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_bridge_sources PROPERTIES
        LABELS "integration;ml" PASS_REGULAR_EXPRESSION "bridge_sources OK" TIMEOUT 120)
endif()
