# Storage that ends beside tasks that read it (#2339): random programs, held
# against a model of what each task reads on each path.
add_test(NAME task_loans_fuzz
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/task_loans_fuzz.py
        $<TARGET_FILE:ironc> 1 1500 --run 10 --jobs 2)
set_tests_properties(task_loans_fuzz PROPERTIES
    LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
    PASS_REGULAR_EXPRESSION "1500 programs: .* 0 judged wrong")
