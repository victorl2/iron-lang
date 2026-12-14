# Tests that exist for the quick subset (#1730, docs/dev/quick-tests.md).
# Which tests carry the label `quick` is decided by tests/quick/tests.txt
# (cmake/QuickTests.cmake), not here.
# The sample of the build-and-run corpus is one fixture in this many of each
# directory. Raise it when the subset nears its limit: the corpus grows.
set(IRON_QUICK_SAMPLE 2)

if(NOT WIN32)
    # A sample of the build-and-run corpus: the first fixture of each
    # directory of tests/integration/v4 and every second after it, and the
    # pinned fixtures of fixtures.txt (one or two per list layout). Four
    # serial shards, as the acceptance shards: CTest owns the parallelism.
    foreach(_shard RANGE 1 4)
        add_test(
            NAME test_quick_fixtures_${_shard}
            COMMAND ${CMAKE_SOURCE_DIR}/tests/run_tests.sh
                    v4
                    ${CMAKE_BINARY_DIR}/iron
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_quick_fixtures_${_shard} PROPERTIES
            LABELS "integration"
            ENVIRONMENT "IRON_CURRENT_PHASE=${IRON_CURRENT_PHASE};IRON_TEST_SAMPLE=${IRON_QUICK_SAMPLE};IRON_TEST_SAMPLE_PINS=${CMAKE_CURRENT_SOURCE_DIR}/fixtures.txt;IRON_TEST_SHARD=${_shard}/4;IRON_TEST_JOBS=1"
            PROCESSORS 1
            # A hang guard: a shard takes 40 to 95 s without the record of
            # passes, by the machine (#1825).
            TIMEOUT 3600)
    endforeach()

    # The sample is what its rule says: every directory, the pins, a
    # partition into its shards, and an error for a pin that is gone.
    add_test(
        NAME test_quick_fixture_sample
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/fixture_sample.sh
                ${CMAKE_SOURCE_DIR} ${IRON_QUICK_SAMPLE}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_quick_fixture_sample PROPERTIES
        LABELS "integration" TIMEOUT 120)

    # One program through check, build, --release, --no-optimize and run.
    add_test(
        NAME test_quick_backend_paths
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/backend_paths.sh
                $<TARGET_FILE:ironc> $<TARGET_FILE:iron>
                ${CMAKE_SOURCE_DIR}/tests/composite/number_pipeline.iron
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_quick_backend_paths PROPERTIES
        LABELS "integration" TIMEOUT 300)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND AND NOT WIN32)
    # The guard on the limit: the recorded run of the subset is within five
    # minutes and is a record of the subset as it is now.
    add_test(
        NAME test_quick_budget
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/ci/quick_tools.py check
                ${CMAKE_CURRENT_SOURCE_DIR}/times.txt
                ${CMAKE_CTEST_COMMAND}
                ${CMAKE_BINARY_DIR}
    )
    set_tests_properties(test_quick_budget PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)
    # The guard itself: what it refuses and what it lets through.
    add_test(
        NAME test_quick_tools
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_quick_tools.py
                ${CMAKE_SOURCE_DIR}/scripts/ci/quick_tools.py
    )
    set_tests_properties(test_quick_tools PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)
    # The list in configurations that register fewer tests (#1789): the
    # sanitizer build and a build without the language server configure;
    # only IRON_QUICK_STRICT=ON refuses a name that is not registered.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_GENERATOR STREQUAL "Ninja")
        add_test(
            NAME test_quick_list_configs
            COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/test_quick_list_configs.sh
                    ${CMAKE_COMMAND} ${CMAKE_SOURCE_DIR}
                    ${CMAKE_CTEST_COMMAND} ${Python3_EXECUTABLE}
        )
        set_tests_properties(test_quick_list_configs PROPERTIES
            LABELS "unit;ci" TIMEOUT 300
            PASS_REGULAR_EXPRESSION "quick_list_configs OK")
    endif()
    # The file-list check of quick.sh (#1778): a tree of an older main
    # committed on top of the new one is refused, a rebased change is not.
    find_package(Git QUIET)
    if(Git_FOUND)
        add_test(
            NAME test_undo_check
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_undo_check.py
                    ${CMAKE_SOURCE_DIR}/scripts/ci/undo_check.py
        )
        set_tests_properties(test_undo_check PROPERTIES
            LABELS "unit;ci" TIMEOUT 120)
    endif()
endif()
