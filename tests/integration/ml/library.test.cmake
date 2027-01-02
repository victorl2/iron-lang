# A package of type = "lib" that imports ml (#4206).
if(UNIX)
    add_test(NAME test_ml_library
        COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/library.sh
                $<TARGET_FILE:iron> $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_library PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "ml_library OK"
        TIMEOUT 1800 PROCESSORS 2)
endif()
