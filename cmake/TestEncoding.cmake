# Every test's Python reads and writes text as UTF-8 on Windows (#2025).
#
# The sources are UTF-8. Python opens a text file in the locale's encoding
# unless told otherwise, and on Windows that is the ANSI code page of the
# machine: UTF-8 on the hosted runner, Windows-1252 on an ordinary
# installation, where reading src/stdlib/raylib.iron fails on a byte of a
# box-drawing character in a comment and writing a fixture with an emoji
# fails too. Seven tests failed that way on a Windows 11 machine while CI
# passed them. PYTHONUTF8=1 is Python's UTF-8 mode (PEP 540): open(),
# Path.read_text() and the standard streams default to UTF-8 whatever the
# code page, so a test does not depend on each of its several hundred
# open() calls naming an encoding.
#
# Applied to every registered test, after all of them are registered: a
# test that is a compiled program ignores the variable, and one that starts
# Python from a script inherits it. Included at the end of the top-level
# CMakeLists.txt, like cmake/TestTimeouts.cmake.
if(WIN32)
    function(_iron_test_utf8_dir dir)
        get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
        foreach(_test IN LISTS _tests)
            set_property(TEST "${_test}" DIRECTORY "${dir}"
                APPEND PROPERTY ENVIRONMENT "PYTHONUTF8=1")
        endforeach()
        get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
        foreach(_subdir IN LISTS _subdirs)
            _iron_test_utf8_dir("${_subdir}")
        endforeach()
    endfunction()
    _iron_test_utf8_dir("${CMAKE_SOURCE_DIR}")
endif()
