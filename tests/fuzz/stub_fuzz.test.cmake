# A seed builds a library and checks the consumer against the stub and
# its source. Keep the number per test bounded as the suites grow (#2513).
# Windows has no archive step for a library package yet.
if(Python3_EXECUTABLE AND NOT WIN32)
    function(iron_stub_parts driver group count timeout)
        foreach(first RANGE 1 ${count} 25)
            math(EXPR last "${first} + 24")
            if(last GREATER count)
                set(last ${count})
            endif()
            set(name "${driver}${group}_${first}_${last}")
            add_test(NAME ${name}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${driver}.py
                    $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/${name} ${first} ${last} ${ARGN})
            set_tests_properties(${name} PROPERTIES
                LABELS "borrow" TIMEOUT ${timeout}
                PASS_REGULAR_EXPRESSION "${driver} OK")
        endforeach()
    endfunction()

    iron_stub_parts(stub_thread_fuzz "" 400 600)
    iron_stub_parts(stub_thread_fuzz _same_name 400 600 --same-name)
    # Changes read from a stub (#1635), including generic implementors,
    # default methods and blocks of types hidden in the library (--far).
    iron_stub_parts(stub_changes_fuzz "" 400 900)
    iron_stub_parts(stub_changes_fuzz _far 400 900 --far)
    iron_stub_parts(stub_changes_fuzz _globals 400 900 --globals)
    # Functions used in loops over a list the given function changes (#1723).
    iron_stub_parts(stub_changes_fuzz _loops 300 900 --loops)
endif()
