# The time limit of every test is there to end a hang, and for nothing
# else (#1825, docs/dev/ci-gates.md "No test asserts on wall-clock time").
# A limit close to what a test usually takes fails the test on a machine
# that is busy with other work: the suite must pass when everything takes
# three times as long, and comfortably, so a limit is at least ten times
# the usual time.
#
# Two rules, applied here to every registered test, after all of them are
# registered:
#
#   - no test has a limit under IRON_TEST_TIMEOUT_FLOOR seconds (times
#     IRON_TEST_TIMEOUT_SCALE). A test that takes up to a tenth of the
#     floor needs no TIMEOUT of its own, and one that names a smaller
#     value gets the floor;
#   - a test that usually takes longer than a tenth of the floor names a
#     TIMEOUT of at least ten times its usual time where it is registered.
#     scripts/ci/timeout_margin.py reads the times of a run and names the
#     tests that came closer to their limit than that.
#
# Included at the end of the top-level CMakeLists.txt, like
# cmake/QuickTests.cmake. IRON_TEST_TIMEOUT_FLOOR is declared there, next to
# IRON_TEST_TIMEOUT_SCALE, before the tests that read it.
math(EXPR _iron_timeout_floor "${IRON_TEST_TIMEOUT_FLOOR} * ${IRON_TEST_TIMEOUT_SCALE}")

set(_iron_timeout_raised 0)
set(_iron_timeout_total 0)
function(_iron_timeout_floor_dir dir)
    get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
    foreach(_test IN LISTS _tests)
        get_property(_timeout TEST "${_test}" DIRECTORY "${dir}" PROPERTY TIMEOUT)
        math(EXPR _iron_timeout_total "${_iron_timeout_total} + 1")
        if("${_timeout}" STREQUAL "" OR _timeout LESS _iron_timeout_floor)
            set_property(TEST "${_test}" DIRECTORY "${dir}"
                PROPERTY TIMEOUT "${_iron_timeout_floor}")
            set(_timeout "${_iron_timeout_floor}")
            math(EXPR _iron_timeout_raised "${_iron_timeout_raised} + 1")
        endif()
        # The program generator watches its process group against the
        # final limit so no worker can hold CTest's output open (#2457).
        if(UNIX AND _test MATCHES "^prog_fuzz(_|$)")
            set_property(TEST "${_test}" DIRECTORY "${dir}" APPEND
                PROPERTY ENVIRONMENT "PF_CTEST_TIMEOUT=${_timeout}")
        endif()
    endforeach()
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_subdir IN LISTS _subdirs)
        _iron_timeout_floor_dir("${_subdir}")
    endforeach()
    set(_iron_timeout_total "${_iron_timeout_total}" PARENT_SCOPE)
    set(_iron_timeout_raised "${_iron_timeout_raised}" PARENT_SCOPE)
endfunction()
_iron_timeout_floor_dir("${CMAKE_SOURCE_DIR}")
message(STATUS
    "Test timeouts: ${_iron_timeout_raised} of ${_iron_timeout_total} tests take the floor of ${_iron_timeout_floor} s")
