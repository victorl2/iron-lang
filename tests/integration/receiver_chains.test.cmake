add_test(NAME test_receiver_chains
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/receiver_chains.py
            $<TARGET_FILE:ironc>)
set_tests_properties(test_receiver_chains PROPERTIES LABELS "integration" TIMEOUT 90)
