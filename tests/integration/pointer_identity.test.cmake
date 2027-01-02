# Two pointers to one element of an array are equal, whatever holds the
# array and however the pointers are made (#4308).
if(NOT WIN32)
    add_test(NAME test_pointer_identity_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/pointer_identity/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/pointer_identity -j 4)
    set_tests_properties(test_pointer_identity_matrix PROPERTIES
        LABELS "integration;codegen;borrow" PROCESSORS 4 TIMEOUT 300
        PASS_REGULAR_EXPRESSION "pointer_identity OK")
endif()

# A `val` has storage of its own, whatever it is a copy of (#4322).
if(NOT WIN32)
    add_test(NAME test_val_copies_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/pointer_identity/copies.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/val_copies -j 4)
    set_tests_properties(test_val_copies_matrix PROPERTIES
        LABELS "integration;codegen;borrow" PROCESSORS 4 TIMEOUT 300
        PASS_REGULAR_EXPRESSION "val_copies OK")
endif()
