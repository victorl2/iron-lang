if(NOT WIN32)
    add_test(NAME test_local_shared
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/local_shared.py $<TARGET_FILE:ironc>)
    set_tests_properties(test_local_shared PROPERTIES LABELS "integration;codegen" TIMEOUT 300)
endif()
