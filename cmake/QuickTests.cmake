# The quick subset (#1730): the tests named in tests/quick/tests.txt carry
# the CTest label `quick`, on top of the labels they already have. This is
# the subset that runs on every pull request before it merges, held to
# five minutes by its record (docs/dev/quick-tests.md).
#
# Included at the end of the top-level CMakeLists.txt, after every test is
# registered: a set_tests_properties(... LABELS ...) that ran later would
# replace the label instead of adding to it.
#
# A name in the list that is not a registered test is an error in the
# configuration where the subset is defined and measured: the one
# scripts/ci/quick.sh configures, which sets IRON_QUICK_STRICT=ON (on
# Linux). Every other configuration registers fewer tests and passes a
# missing name over with a note (#1789): the sanitizer builds leave out the
# cost tests, a build without pytest-lsp or without the language server
# leaves out the LSP tests, and the shell tests are not registered on
# Windows. Those configurations must still configure.
option(IRON_QUICK_STRICT
    "Fail the configure step when tests/quick/tests.txt names a test that is not registered"
    OFF)

set(IRON_QUICK_TESTS_FILE "${CMAKE_SOURCE_DIR}/tests/quick/tests.txt")
set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY
    CMAKE_CONFIGURE_DEPENDS "${IRON_QUICK_TESTS_FILE}")

# Every test with the directory that registered it: a test's properties
# can only be set from, or by naming, that directory.
function(_iron_quick_collect_tests dir)
    get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
    foreach(_test IN LISTS _tests)
        # CTest allows the same name in different directories. A retry
        # selects by name and cannot tell those tests apart (#1759).
        get_property(_first GLOBAL PROPERTY "_iron_quick_dir_${_test}")
        if(_first)
            message(FATAL_ERROR
                "Duplicate CTest name '${_test}' registered in ${_first} and ${dir}")
        endif()
        set_property(GLOBAL PROPERTY "_iron_quick_dir_${_test}" "${dir}")
    endforeach()
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_subdir IN LISTS _subdirs)
        _iron_quick_collect_tests("${_subdir}")
    endforeach()
endfunction()
_iron_quick_collect_tests("${CMAKE_SOURCE_DIR}")

file(STRINGS "${IRON_QUICK_TESTS_FILE}" _iron_quick_lines)
set(_iron_quick_seen "")
set(_iron_quick_missing "")
set(_iron_quick_count 0)
foreach(_line IN LISTS _iron_quick_lines)
    string(REGEX REPLACE "#.*$" "" _name "${_line}")
    string(STRIP "${_name}" _name)
    if(_name STREQUAL "")
        continue()
    endif()
    if(NOT _name MATCHES "^[A-Za-z0-9_.-]+$")
        message(FATAL_ERROR
            "${IRON_QUICK_TESTS_FILE}: '${_name}' is not a test name (one name per line)")
    endif()
    if(_name IN_LIST _iron_quick_seen)
        message(FATAL_ERROR "${IRON_QUICK_TESTS_FILE}: '${_name}' is listed twice")
    endif()
    list(APPEND _iron_quick_seen "${_name}")
    get_property(_dir GLOBAL PROPERTY "_iron_quick_dir_${_name}")
    if(NOT _dir)
        list(APPEND _iron_quick_missing "${_name}")
        continue()
    endif()
    set_property(TEST "${_name}" DIRECTORY "${_dir}" APPEND PROPERTY LABELS quick)
    math(EXPR _iron_quick_count "${_iron_quick_count} + 1")
endforeach()

# The names passed over, one per line, for the guard on the recorded run
# (scripts/ci/quick_tools.py check): a recorded test that this
# configuration does not register has not left the subset.
list(JOIN _iron_quick_missing "\n" _iron_quick_missing_lines)
file(WRITE "${CMAKE_BINARY_DIR}/quick-passed-over.txt" "${_iron_quick_missing_lines}\n")

if(_iron_quick_missing)
    list(JOIN _iron_quick_missing ", " _iron_quick_missing_text)
    if(IRON_QUICK_STRICT AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR
            "${IRON_QUICK_TESTS_FILE} names tests that are not registered: "
            "${_iron_quick_missing_text}. Remove the name, or fix it if the test was renamed. "
            "(The LSP tests of the list need pytest-lsp: pip install --pre 'pytest-lsp>=1.0.0b1'.)")
    endif()
    message(STATUS
        "Quick subset: not registered in this configuration and passed over: "
        "${_iron_quick_missing_text}")
endif()
message(STATUS "Quick subset: ${_iron_quick_count} tests carry the label 'quick'")
