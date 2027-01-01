# A `drop` block that holds a view of its receiver while the global that is
# ending is changed (#2566): 266 programs, by where the value lies, what
# changes it and how the view is held.
if(NOT WIN32)
    foreach(_part 0 1 2 3)
        add_test(NAME test_view_value_pins_drop_block_${_part}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_value_pins/drop_block.py
                $<TARGET_FILE:ironc> --jobs 1 --shard ${_part}/4)
        set_tests_properties(test_view_value_pins_drop_block_${_part} PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
    endforeach()
endif()
