if(Python3_EXECUTABLE)
    add_test(NAME shared_place_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/shared_place_fuzz.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(shared_place_fuzz PROPERTIES LABELS "fuzz;codegen" TIMEOUT 600 PROCESSORS 4)
endif()
