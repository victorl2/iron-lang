# Which function a function value is, wherever it is held (#4022): each way to
# hold one by what the function does. A race is E0379 or E0380 with `on` and
# `strict`; the correct twins are accepted but for which_function_refused.txt.
foreach(part 0 1 2)
    add_test(NAME test_which_function_matrix_${part}
        COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/which_function_matrix.py
            $<TARGET_FILE:ironc> --jobs 4 --part ${part}/3)
    set_tests_properties(test_which_function_matrix_${part} PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "matrix OK")
endforeach()
