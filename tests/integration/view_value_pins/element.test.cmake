# An element that a call was given through a view, by the way it is given and
# by the change, made by a function value or by a task (#3214): one program
# for each kind of list.
if(NOT WIN32)
    add_test(NAME test_view_value_pins_element
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/element.py $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_view_value_pins_element PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        PASS_REGULAR_EXPRESSION " 0 failed")
endif()
