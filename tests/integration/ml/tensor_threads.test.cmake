# Tensors and models that two threads use at once (#4184): races are E0379 and
# their correct twins are accepted, and the facts the rule believes of the
# native entries. Neither needs the backend package.
foreach(part 1 2 3 4 5 6)
    add_test(NAME test_ml_tensor_threads_${part}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tensor_threads.py $<TARGET_FILE:ironc>
                --part ${part}/6)
    set_tests_properties(test_ml_tensor_threads_${part} PROPERTIES
        LABELS "integration;borrow;ml" TIMEOUT 300 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "tensor_threads OK")
endforeach()
add_test(NAME test_ml_native_facts
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/native_facts.py)
set_tests_properties(test_ml_native_facts PROPERTIES
    LABELS "integration;borrow;ml" TIMEOUT 60
    PASS_REGULAR_EXPRESSION "native facts: OK")
