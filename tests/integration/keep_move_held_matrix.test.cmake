# A copy a caller makes for the callee's sake is handed over only if it
# stays in the program (#4253).
find_program(IRON_KEEP_MOVE_HELD_VALGRIND valgrind)
if(Python3_FOUND AND IRON_KEEP_MOVE_HELD_VALGRIND)
    add_test(NAME test_keep_move_held_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/keep_move_held_matrix.py
            $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_keep_move_held_matrix PROPERTIES
        LABELS "codegen;integration;memcheck" TIMEOUT 600)
endif()
