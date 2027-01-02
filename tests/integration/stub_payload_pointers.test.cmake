# A pointer into an interface value that a library made, judged by its stub
# as by its source (#2278).
add_test(NAME test_stub_payload_pointers
    COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_payload_pointers.sh $<TARGET_FILE:iron>)
set_tests_properties(test_stub_payload_pointers PROPERTIES
    LABELS "integration;borrow" TIMEOUT 300
    PASS_REGULAR_EXPRESSION "stub_payload_pointers OK")
