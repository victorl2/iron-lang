if(UNIX)
    add_test(NAME test_http_crud_read
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_LIST_DIR}/http_crud_read.py"
                $<TARGET_FILE:ironc> "${CMAKE_SOURCE_DIR}/examples/http_crud")
    set_tests_properties(test_http_crud_read PROPERTIES LABELS "integration" TIMEOUT 120)
endif()
