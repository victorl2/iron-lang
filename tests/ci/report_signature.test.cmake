if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME test_report_signature
        COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/test_report_signature.py")
    set_tests_properties(test_report_signature PROPERTIES LABELS "unit")
endif()
