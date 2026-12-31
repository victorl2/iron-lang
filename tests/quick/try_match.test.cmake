# Exercise the manual's expression grammar in quick, including the two
# nestings of try and a match that gives a value (#2174).
if(Python3_EXECUTABLE)
    set(_integration "${CMAKE_SOURCE_DIR}/tests/integration")
    add_test(NAME test_grammar_try_match
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/grammar_check.py"
            --manual "${CMAKE_SOURCE_DIR}/docs/language_definition.md"
            "${_integration}/v4/try/try_basic.iron"
            "${_integration}/v4/try/try_forms.iron"
            "${_integration}/v4/try/try_positions.iron"
            "${_integration}/v4/try/try_in_match_value.iron"
            "${_integration}/match_value/accept/positions.iron"
            "${_integration}/match_value/accept/subjects.iron")
    set_tests_properties(test_grammar_try_match PROPERTIES
        LABELS "spec" FAIL_REGULAR_EXPRESSION "FAIL |[1-9][0-9]* parked fixtures skipped")
    unset(_integration)
endif()
