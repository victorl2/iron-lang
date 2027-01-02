# The inventory service is accepted in every mode, without the MySQL server
# that running it needs (#4340).
add_test(NAME test_inventory_check
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/inventory_check.py
            $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}/apps/inventory)
set_tests_properties(test_inventory_check PROPERTIES LABELS "integration;borrow" TIMEOUT 300)
