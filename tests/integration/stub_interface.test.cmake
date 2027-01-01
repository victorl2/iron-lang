# The C interface of a library is the one on record for its version, and a
# stub that states another version or none is refused (#2824). The layouts on
# record are those of Linux on x86-64.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(NAME test_stub_interface
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stub_interface.py
            $<TARGET_FILE:iron> $<TARGET_FILE:ironc> ${CMAKE_C_COMPILER} ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_stub_interface PROPERTIES
        LABELS "integration;stdlib" TIMEOUT 300)
endif()
