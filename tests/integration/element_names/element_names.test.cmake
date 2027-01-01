# Holders of two element types that have one C type (#4151).
add_test(NAME test_element_names
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py $<TARGET_FILE:ironc>)
set_tests_properties(test_element_names PROPERTIES LABELS "integration;codegen" TIMEOUT 300)
find_program(IRON_ELEMENT_NAMES_VALGRIND valgrind)
if(IRON_ELEMENT_NAMES_VALGRIND)
    add_test(NAME test_element_names_memcheck
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/matrix.py $<TARGET_FILE:ironc>
                --valgrind)
    set_tests_properties(test_element_names_memcheck PROPERTIES
        LABELS "integration;codegen" TIMEOUT 600)
endif()
