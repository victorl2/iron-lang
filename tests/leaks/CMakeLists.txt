# The leak programs (#1785): generated loops of create, use, store, replace
# and drop over every kind of value, run for the resident memory, the count
# of drop blocks and (with valgrind) what is still allocated at exit.
# tests/leaks/leak_gen.py generates them, tests/leaks/leak_run.py runs
# them; docs/dev/leak-programs.md says how to read a failure.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(NOT WIN32 AND Python3_EXECUTABLE)
    # What every pull request runs (tests/quick/tests.txt): the runner's
    # self-test (a leak written on purpose must be reported) and six
    # programs, without valgrind. Short runs: the drop counts are exact,
    # resident memory shows a leak of about 500 bytes an iteration or more.
    add_test(NAME test_leak_programs_quick
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/leak_run.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/leak_programs_quick
            --self-test --quick --no-valgrind -j 4)
    set_tests_properties(test_leak_programs_quick PROPERTIES
        LABELS "leak" PROCESSORS 4
        PASS_REGULAR_EXPRESSION "leak_run OK")

    # The full suite: every fixed program, a short native run and a run
    # under valgrind, which names a single lost block. Without valgrind the
    # runner says so and checks the counts and the resident memory only.
    add_test(NAME test_leak_programs
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/leak_run.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/leak_programs
            --self-test --suite -j 4)
    set_tests_properties(test_leak_programs PROPERTIES
        LABELS "leak;memcheck" PROCESSORS 4 TIMEOUT 3600
        PASS_REGULAR_EXPRESSION "leak_run OK")

    # The long run: 200000 iterations of every fixed program and of forty
    # random kinds, several million create and drop steps for each family
    # of scenarios, with the resident memory compared between a quarter of
    # the run and its end. More than an hour (the network programs run one
    # at a time and take 70 minutes), so it is
    # registered for the configuration `Nightly` only:
    #   ctest --test-dir build -C Nightly -R test_leak_programs_nightly
    add_test(NAME test_leak_programs_nightly
        CONFIGURATIONS Nightly
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/leak_run.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/leak_programs_nightly
            --nightly -j 6)
    set_tests_properties(test_leak_programs_nightly PROPERTIES
        LABELS "leak;memcheck;nightly" PROCESSORS 6 TIMEOUT 14400
        PASS_REGULAR_EXPRESSION "leak_run OK")
endif()
