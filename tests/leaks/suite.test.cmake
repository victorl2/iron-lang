# Keep the self-test in the first part and the iteration count and
# valgrind check of --suite in every part (#2513). Network programs
# compete for loopback ports. Only run one part at a time on a host.
if(Python3_EXECUTABLE AND NOT WIN32)
    set(_leak_parts 20)
    foreach(k RANGE 1 ${_leak_parts})
        set(_leak_self "")
        if(k EQUAL 1)
            set(_leak_self --self-test)
        endif()
        add_test(NAME test_leak_programs_${k}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/leak_run.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/leak_programs_${k}
                ${_leak_self} --suite-part ${k}/${_leak_parts} -j 4)
        set_tests_properties(test_leak_programs_${k} PROPERTIES
            LABELS "leak;memcheck" PROCESSORS 4 TIMEOUT 3600
            RESOURCE_LOCK leak_network
            PASS_REGULAR_EXPRESSION "leak_run OK")
    endforeach()
endif()
