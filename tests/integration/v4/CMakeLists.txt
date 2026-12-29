# v4-acceptance positive corpus: §3-§8 spec examples plus 5+ programs per
# closed-set policy / checked-pointer / unchecked / readonly / drop-copy /
# arena scenario. Phase 15 baseline = 0% PASS (every fixture XFAIL because
# no v4 implementation exists yet). Each subsequent phase increases the pass
# count by >= N (N set per phase based on the corpus subset that phase enables).
find_package(Python3 COMPONENTS Interpreter QUIET)

if(NOT WIN32)
    # Independent serial shards let CTest show corpus progress and name the
    # failing slice. CTest supplies the parallelism, so each shard runs one
    # compiler at a time and the total stays inside its -j budget.
    foreach(_shard RANGE 1 8)
        add_test(
            NAME test_v4_acceptance_${_shard}
            COMMAND ${CMAKE_SOURCE_DIR}/tests/run_tests.sh
                    v4
                    ${CMAKE_BINARY_DIR}/iron
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        )
        # Wire the configured phase gate into the harness: run_tests.sh falls
        # back to 15 when absent, which would decouple this aggregate from the
        # per-fixture rows.
        set_tests_properties(test_v4_acceptance_${_shard} PROPERTIES
            LABELS "v4-acceptance"
            ENVIRONMENT "IRON_CURRENT_PHASE=${IRON_CURRENT_PHASE};IRON_TEST_SHARD=${_shard}/8;IRON_TEST_JOBS=1"
            PROCESSORS 1
            TIMEOUT 7200)
    endforeach()
endif()

# Optimizer parity oracle: every runnable v4 / algorithms fixture must behave
# the same when built with and without --no-optimize (see
# tests/oracles/opt_parity.sh). The two pipelines implement one language, so a
# difference is a compiler bug even when the optimized build matches .expected.
if(NOT WIN32)
    add_test(
        NAME test_opt_parity
        COMMAND ${CMAKE_SOURCE_DIR}/tests/oracles/opt_parity.sh
                ${IRON_ORACLE_IRONC}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    # Not in the v4-acceptance label: it builds every fixture twice, which
    # pushed that 30-minute gate over its limit. The full test jobs run it.
    # These exhaustive oracles each run an internal worker pool. Reserve a
    # four-core runner and serialize them with one another so ctest -j4 does
    # not multiply that parallelism into timeouts.
    set_tests_properties(test_opt_parity PROPERTIES
        LABELS "oracle;ordering"
        ENVIRONMENT "PARITY_JOBS=${IRON_TEST_JOBS}"
        PROCESSORS ${IRON_TEST_JOBS}
        RESOURCE_LOCK iron_exhaustive_corpus
        TIMEOUT 7200)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_EXECUTABLE)
        add_test(
            NAME test_opt_parity_scheduler_contract
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/integration/v4/test_scheduler_contract.py
                    ${CMAKE_CTEST_COMMAND}
                    ${CMAKE_BINARY_DIR}
                    ${IRON_TEST_JOBS}
        )
        set_tests_properties(test_opt_parity_scheduler_contract PROPERTIES
            LABELS "oracle;unit")
    endif()
endif()

# Differential oracle for dropping run-time checks (#1133): every runnable
# fixture built as a release build with every check and with
# --elide-checks must behave the same. Runs the measurement compiler with
# every rule taken as eligible, so the elision pass is exercised while no
# rule is eligible in ironc (tests/oracles/elide_parity.sh).
if(NOT WIN32)
    add_test(
        NAME test_elide_parity
        COMMAND ${CMAKE_SOURCE_DIR}/tests/oracles/elide_parity.sh
                ${IRON_ORACLE_ELIDE}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_elide_parity PROPERTIES
        LABELS "oracle;ordering"
        ENVIRONMENT "PARITY_JOBS=${IRON_TEST_JOBS}"
        PROCESSORS ${IRON_TEST_JOBS}
        RESOURCE_LOCK iron_exhaustive_corpus
        TIMEOUT 3600)
endif()

# fill(n, v) of numbers is a block fill.
if(NOT WIN32)
    add_test(
        NAME test_fill_numbers_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/fill_numbers_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_fill_numbers_smoke PROPERTIES LABELS "integration")
endif()

if(NOT WIN32)
    # A value given to a call by copy leaves its place unaddressed (#3404).
    add_test(
        NAME test_value_argument_address_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/value_argument_address_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_value_argument_address_smoke PROPERTIES LABELS "integration" TIMEOUT 600)
endif()

# Generated C of byte scanning loops and constant tables (#658): inline
# len() and String byte accessors, unsigned bounds checks, static const
# tables.
if(NOT WIN32)
    add_test(
        NAME test_codegen_byte_loops_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/codegen_byte_loops_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_codegen_byte_loops_smoke PROPERTIES LABELS "integration")
    add_test(
        NAME test_codegen_field_element_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/codegen_field_element_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_codegen_field_element_smoke PROPERTIES LABELS "integration")

    # A branch hint is on the branch it is written in.
    add_test(
        NAME test_hint_branch_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/hint_branch_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_hint_branch_smoke PROPERTIES LABELS "integration")
    # A function that calls itself last with a small object is a loop (#3403).
    add_test(
        NAME test_small_object_tail_call_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/small_object_tail_call_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_small_object_tail_call_smoke PROPERTIES LABELS "integration" TIMEOUT 600)
    # Every way back into a function that has not read everything yet (#3453).
    add_test(
        NAME test_self_call_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/self_call_matrix.py
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_self_call_matrix PROPERTIES LABELS "integration;codegen" TIMEOUT 1800)
    # The bytes of a String literal are static data whatever its length
    # (#2714): the generated C, and an unoptimized build of the fixture.
    add_test(
        NAME test_literal_bytes_static
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/literal_bytes_static.sh
                ${CMAKE_BINARY_DIR}/ironc ${CMAKE_SOURCE_DIR}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_literal_bytes_static PROPERTIES LABELS "integration" TIMEOUT 300)
    # A view of a String, fixed array or bounded vector parameter is a view
    # of the caller's argument (#2781): the generated C, and the fixture
    # under AddressSanitizer with its check of the stack after a return.
    add_test(
        NAME test_view_of_parameter_place
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_of_parameter_place.sh
                ${CMAKE_BINARY_DIR}/ironc ${CMAKE_SOURCE_DIR}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_view_of_parameter_place PROPERTIES LABELS "integration" TIMEOUT 600)
    # The same for an array whose elements are or hold an object declared
    # `nocopy` (#3111). Every eleventh program; the whole matrix is
    # view_of_nocopy_array/matrix.py without --sample.
    add_test(
        NAME test_view_of_nocopy_array_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_of_nocopy_array/matrix.py
                ${CMAKE_BINARY_DIR}/ironc --sample 0/11 --jobs 2
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_view_of_nocopy_array_matrix PROPERTIES LABELS "integration" TIMEOUT 600 PROCESSORS 2)
    add_test(
        NAME test_dead_functions_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/dead_functions_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_dead_functions_smoke PROPERTIES LABELS "integration")
endif()

# Static calls into the standard library pass no receiver (#1122).
if(NOT WIN32)
    add_test(
        NAME test_stdlib_static_calls_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stdlib_static_calls_smoke.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_stdlib_static_calls_smoke PROPERTIES LABELS "integration")
endif()

# Phase 35 MIG-09: migrated-from-v3/ subdir hosts the hand-migrated v3 corpus.
add_subdirectory(migrated-from-v3)

# Leak oracle (#193): every Map / Set fixture runs under `leaks` (macOS) or
# valgrind (Linux) and must release everything it allocated. The containers
# allocate with malloc, which the runtime's own IRON_LEAK_CHECK tracker does
# not see. Skips itself when no detector is installed.
# Leak oracle (#231): every runnable fixture of the corpus runs under leaks
# (macOS) or valgrind (Linux); the few that leak on purpose carry a
# `-- @leaks-by-design` marker.
if(NOT WIN32)
    file(GLOB_RECURSE _leak_sources CONFIGURE_DEPENDS
        ${CMAKE_SOURCE_DIR}/tests/integration/v4/*.iron)
    set(_leak_shard 1)
    foreach(_leak_source IN LISTS _leak_sources)
        list(APPEND _leak_sources_${_leak_shard} "${_leak_source}")
        math(EXPR _leak_shard "(${_leak_shard} % 8) + 1")
    endforeach()
    foreach(_shard RANGE 1 8)
        if(_leak_sources_${_shard})
            add_test(
                NAME test_leak_check_${_shard}
                COMMAND ${CMAKE_SOURCE_DIR}/tests/oracles/leak_check.sh
                        ${IRON_ORACLE_IRON} ${_leak_sources_${_shard}}
                WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            )
            set_tests_properties(test_leak_check_${_shard} PROPERTIES
                LABELS "oracle;leak"
                ENVIRONMENT "LEAK_CHECK_JOBS=1"
                PROCESSORS 1
                TIMEOUT 7200)
        endif()
    endforeach()

    if(Python3_EXECUTABLE)
        add_test(
            NAME test_oracle_ctest_scheduling
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/test_oracle_ctest_scheduling.py
                    ${CMAKE_BINARY_DIR}
        )
        set_tests_properties(test_oracle_ctest_scheduling PROPERTIES
            LABELS "oracle;invariant"
            TIMEOUT 180)
    endif()
endif()

# Crypto cross-check: the crypto and encoding modules against Python's
# hashlib, hmac, base64 and (when installed) cryptography on a few thousand
# random inputs with a fresh seed each run (printed on failure).
if(NOT WIN32)
    if(Python3_FOUND)
        add_test(
            NAME test_crypto_crosscheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/oracles/crypto_crosscheck.py
                    ${CMAKE_BINARY_DIR}/iron --cases 3000
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_crypto_crosscheck PROPERTIES
            LABELS "oracle;crypto"
            TIMEOUT 600)
    endif()
endif()

# Freestanding oracle (#235): the C generated for every fixture compiles with
# -ffreestanding -nostdinc, seeing only clang's resource headers and the Iron
# source tree. Generated code may use nothing from the platform directly.
if(NOT WIN32)
    file(GLOB _fs_dirs LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/tests/integration/v4/*/ ${CMAKE_SOURCE_DIR}/tests/integration/v4/*/*/)
    add_test(
        NAME test_freestanding
        COMMAND ${CMAKE_SOURCE_DIR}/tests/oracles/freestanding.sh
                ${IRON_ORACLE_IRON} ${_fs_dirs}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_freestanding PROPERTIES
        LABELS "oracle"
        TIMEOUT 1800)
endif()
