# Two tasks answer on one HttpsConnection: each response arrives whole (#4177).
add_test(NAME test_https_two_senders
    COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/integration/https_two_senders.py
        $<TARGET_FILE:ironc>)
set_tests_properties(test_https_two_senders PROPERTIES
    LABELS "integration;stdlib" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "https_two_senders OK")
