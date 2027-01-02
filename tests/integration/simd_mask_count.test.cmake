if(CMAKE_C_COMPILER_ID STREQUAL "Clang" AND NOT WIN32)
    add_test(NAME test_simd_mask_count
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/simd_mask_count.py
                ${CMAKE_C_COMPILER} ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_simd_mask_count PROPERTIES LABELS "integration;codegen" TIMEOUT 30 SKIP_RETURN_CODE 77)
endif()
