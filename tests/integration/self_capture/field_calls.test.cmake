# A method called on a part of a captured `self`, inlined into the closure, task
# or parallel for (#1896): bodies by kinds of method, with the default options,
# without the checker, with --no-optimize and with --debug.
if(NOT WIN32)
    add_test(NAME test_self_field_calls
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/field_calls.py
                $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_self_field_calls PROPERTIES
        LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 600
        PASS_REGULAR_EXPRESSION "self_field_calls OK")
endif()
