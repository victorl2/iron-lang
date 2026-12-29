# Tests registered next to their sources (#3802). A file `tests/**/*.test.cmake`
# holds the add_test() and set_tests_properties() of one test, or of one
# family, and is read here. The top-level CMakeLists.txt was the one place
# for them, and two pull requests that each added a test met at its last
# lines.
#
# Included from the top-level CMakeLists.txt after the tests it registers
# itself and before the quick subset. The files are read in its directory
# scope: its variables, targets and functions (iron_perf_manual_test) can be
# used as they are there, and ${CMAKE_CURRENT_LIST_DIR} is the directory of
# the file. They are read in the order of their paths, and no file may count
# on another one.
#
# CONFIGURE_DEPENDS: a build looks for new and removed files by itself.
file(GLOB_RECURSE _iron_test_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/*.test.cmake")
foreach(_iron_test_file IN LISTS _iron_test_files)
    include("${_iron_test_file}")
endforeach()
unset(_iron_test_file)
unset(_iron_test_files)
