if(Python3_EXECUTABLE)
    # Tasks that a call leaves running, whose lock no caller can name (#3702).
    add_test(NAME left_lock_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/left_lock_fuzz.py
                $<TARGET_FILE:ironc> 1 400 -j2)
    set_tests_properties(left_lock_fuzz PROPERTIES
        LABELS "fuzz"
        PASS_REGULAR_EXPRESSION "left_lock_fuzz OK"
        PROCESSORS 2
        TIMEOUT 300)
endif()
