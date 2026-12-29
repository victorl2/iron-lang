# The grammar check in quick covers both the generated keywords and a
# program whose decimals the editor and the manual must read alike (#2225).
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
    grammars/tree-sitter/iron/grammar.js "${GENERATED}"
    COMMAND_ERROR_IS_FATAL ANY)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(COMMAND "${Python3_EXECUTABLE}" scripts/grammar_check.py
    tests/integration/v4/regressions/float_exponents.iron
    COMMAND_ERROR_IS_FATAL ANY)
