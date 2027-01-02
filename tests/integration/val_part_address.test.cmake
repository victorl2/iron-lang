# The address of a `val` copied from a place, and of a part of it (#4298).
add_test(NAME test_val_part_address
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/val_part_address.py $<TARGET_FILE:ironc>)
set_tests_properties(test_val_part_address PROPERTIES LABELS "integration;codegen" TIMEOUT 300)
