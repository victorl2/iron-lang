# Phase 6 Plan 06-01 Task 2 (EXT-01, EXT-03, D-02, D-14): CTest wiring for
# grammar invariants — TextMate ReDoS lint + snapshot corpus. The two
# keyword-drift tests live in the root CMakeLists.txt (they only need
# `cmake -E compare_files`; no Node tooling required). This file is
# gated on `npm` + `node` availability — missing tooling produces SKIP
# shim tests rather than configure-time failures, so the grammar CI gate
# degrades gracefully on hosts without Node.
#
# After Plan 06-02 this file expands with tree-sitter corpus runners.
# Task 3 wires tests/editors/ as a nested add_subdirectory so the
# shared diag_error.iron sanity test lands here too.

find_program(IRON_NPM_EXECUTABLE npm)
find_program(IRON_NODE_EXECUTABLE node)

set(_gr_tm_dir "${CMAKE_SOURCE_DIR}/tests/grammars/textmate")
set(_gr_tm_committed "${CMAKE_SOURCE_DIR}/grammars/textmate/iron.tmLanguage.json")

# The grammars are the same on every platform and the Linux and macOS jobs
# check them; on Windows `npm` resolves to the POSIX shell script rather
# than npm.cmd, and `bash` can be WSL's, so these take the SKIP shims there.
if(IRON_BUILD_GRAMMARS AND IRON_NPM_EXECUTABLE AND IRON_NODE_EXECUTABLE AND NOT WIN32)
    # Setup fixture: install Node dev deps once per build. Subsequent tests
    # depend on this via FIXTURES_REQUIRED so npm install runs once and is
    # reused. --prefer-offline keeps CI green in cache-hit scenarios.
    add_test(NAME test_grammars_npm_install
        COMMAND ${IRON_NPM_EXECUTABLE} install
                --no-audit --no-fund --prefer-offline
        WORKING_DIRECTORY "${_gr_tm_dir}")
    set_tests_properties(test_grammars_npm_install PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_SETUP grammars_node_deps
        TIMEOUT 180)

    add_test(NAME test_grammar_redos_clean
        COMMAND ${IRON_NODE_EXECUTABLE}
                "${_gr_tm_dir}/redos_check.js"
                "${_gr_tm_committed}"
        WORKING_DIRECTORY "${_gr_tm_dir}")
    set_tests_properties(test_grammar_redos_clean PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED grammars_node_deps)

    add_test(NAME test_grammar_textmate_snapshot
        COMMAND ${IRON_NODE_EXECUTABLE}
                "${_gr_tm_dir}/snapshot.test.js"
        WORKING_DIRECTORY "${_gr_tm_dir}")
    set_tests_properties(test_grammar_textmate_snapshot PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED grammars_node_deps
        SKIP_RETURN_CODE 77)
else()
    # SKIP shim: record why the tests were not registered so CI log tells
    # the reviewer which tool is missing. Exit 77 is CTest's SKIP code.
    add_test(NAME test_grammar_redos_clean
        COMMAND ${CMAKE_COMMAND} -E echo
                "SKIPPED: npm and/or node not found on PATH (Phase 6 ReDoS lint)")
    set_tests_properties(test_grammar_redos_clean PROPERTIES
        LABELS "phase-m5-invariant"
        SKIP_REGULAR_EXPRESSION "SKIPPED")

    add_test(NAME test_grammar_textmate_snapshot
        COMMAND ${CMAKE_COMMAND} -E echo
                "SKIPPED: npm and/or node not found on PATH (Phase 6 snapshot)")
    set_tests_properties(test_grammar_textmate_snapshot PROPERTIES
        LABELS "phase-m5-invariant"
        SKIP_REGULAR_EXPRESSION "SKIPPED")
endif()

# ─ Tree-sitter corpus + integration-corpus parse gates (Plan 06-02) ─────
#
# Two CTests added here, both under phase-m5-invariant:
#   - test_tree_sitter_corpus              — validates the hand-curated
#                                            >= 20-fixture corpus under
#                                            grammars/tree-sitter/iron/test/
#                                            corpus/ against the grammar
#   - test_tree_sitter_parses_integration_corpus — structural parity fence
#                                            (D-12): every tests/integration/
#                                            *.iron parses with zero
#                                            ERROR/MISSING nodes (with a
#                                            documented known-skip list)
#
# Both gate on tree-sitter-cli availability. The local node_modules install
# uses the package.json pin (tree-sitter-cli@0.25.10 for glibc 2.34+);
# CI installs 0.26.x globally via the tree-sitter-wasm job (Plan 06-02
# Task 3). Tests degrade gracefully (exit 77 SKIP) when the CLI is absent.

find_program(BASH_EXECUTABLE bash)

if(IRON_BUILD_GRAMMARS AND IRON_NPM_EXECUTABLE AND IRON_NODE_EXECUTABLE AND BASH_EXECUTABLE AND NOT WIN32)
    set(_gr_ts_dir "${CMAKE_SOURCE_DIR}/grammars/tree-sitter/iron")

    # Setup fixture: install tree-sitter-cli locally via npm once per build.
    # Shared with test_tree_sitter_corpus + test_tree_sitter_parses_integration_corpus
    # via FIXTURES_REQUIRED so the install cost is amortized.
    add_test(NAME test_tree_sitter_npm_install
        COMMAND ${IRON_NPM_EXECUTABLE} install
                --no-audit --no-fund --prefer-offline
        WORKING_DIRECTORY "${_gr_ts_dir}")
    set_tests_properties(test_tree_sitter_npm_install PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_SETUP tree_sitter_deps
        TIMEOUT 180)

    # tree-sitter compiles the grammar into a library it caches per user
    # (~/.cache/tree-sitter/lib/iron.*), shared by every checkout: a run in
    # another worktree replaced it and these tests parsed with that
    # worktree's grammar. Each build directory keeps its own.
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tree-sitter-lib")
    set(_gr_ts_env "TREE_SITTER_LIBDIR=${CMAKE_BINARY_DIR}/tree-sitter-lib")
    # The first test that parses compiles iron.so into that directory, and a
    # test started beside it opened the library while it was being written
    # ("dlopen failed", in 0.06 s): the tests that use the directory run one
    # at a time (RESOURCE_LOCK tree_sitter_lib).

    add_test(NAME test_tree_sitter_corpus
        COMMAND ${BASH_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/run_corpus.sh")
    set_tests_properties(test_tree_sitter_corpus PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED tree_sitter_deps
        ENVIRONMENT "${_gr_ts_env}"
        RESOURCE_LOCK tree_sitter_lib
        SKIP_RETURN_CODE 77
        TIMEOUT 60)

    add_test(NAME test_tree_sitter_parses_integration_corpus
        COMMAND ${BASH_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/parse_fixtures.sh")
    set_tests_properties(test_tree_sitter_parses_integration_corpus PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED tree_sitter_deps
        ENVIRONMENT "${_gr_ts_env}"
        RESOURCE_LOCK tree_sitter_lib
        SKIP_RETURN_CODE 77
        TIMEOUT 120)

    # Phase 35 Plan 35-01 Task 3 (GRM-11): v4-rule coverage gate. Fails red
    # if any rule added by Plan 35-01 (weak_rc_expression, pointer_type,
    # bounded_vector_type, arena_block, drop_block, copy_block,
    # nocopy_modifier, leak_statement, plus rc_type/weak_rc_type and the
    # heap_options extension) breaks against the curated v4_* corpus
    # fixtures, OR if any of the 7 expected v4_*.txt files goes missing.
    # Sibling to test_tree_sitter_corpus — that one runs the whole corpus;
    # this one narrows the failure dimension to v4 surface for fast triage.
    add_test(NAME test_tree_sitter_v4_rules
        COMMAND ${BASH_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/run_v4_corpus.sh")
    set_tests_properties(test_tree_sitter_v4_rules PROPERTIES
        LABELS "phase-m5-invariant;phase35-invariant"
        FIXTURES_REQUIRED tree_sitter_deps
        ENVIRONMENT "${_gr_ts_env}"
        RESOURCE_LOCK tree_sitter_lib
        SKIP_RETURN_CODE 77
        TIMEOUT 60)

    # Every query file Neovim and Zed load compiles against the grammar,
    # and the editor copies match grammars/tree-sitter/iron/queries/.
    add_test(NAME test_tree_sitter_queries
        COMMAND ${BASH_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/check_queries.sh")
    set_tests_properties(test_tree_sitter_queries PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED tree_sitter_deps
        ENVIRONMENT "${_gr_ts_env}"
        RESOURCE_LOCK tree_sitter_lib
        SKIP_RETURN_CODE 77
        TIMEOUT 120)

    # The grammar accepts what the compiler's parser accepts, on generated
    # programs and mutants (tests/fuzz/ts_diff.py, fixed seed).
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_EXECUTABLE)
        add_test(NAME test_tree_sitter_query_cache_versioning
            COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/test_query_cache_versioning.py")
        set_tests_properties(test_tree_sitter_query_cache_versioning PROPERTIES
            LABELS "phase-m5-invariant;unit"
            TIMEOUT 60)

        add_test(NAME test_tree_sitter_differential
            COMMAND ${BASH_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/ts_differential.sh"
                    ${Python3_EXECUTABLE} $<TARGET_FILE:ironc>)
        set_tests_properties(test_tree_sitter_differential PROPERTIES
            PROCESSORS 4
            LABELS "phase-m5-invariant;fuzz"
            FIXTURES_REQUIRED tree_sitter_deps
            SKIP_RETURN_CODE 77
            # 15 s alone; 365 to 466 s with 10 to 14 busy loops on the four
            # processors the suite was held to (#1825).
            TIMEOUT 3600)
    endif()

    # The committed generated parser (read by Zed) matches grammar.js.
    add_test(NAME test_tree_sitter_parser_in_sync
        COMMAND ${BASH_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/check_parser_sync.sh")
    set_tests_properties(test_tree_sitter_parser_in_sync PROPERTIES
        LABELS "phase-m5-invariant"
        FIXTURES_REQUIRED tree_sitter_deps
        SKIP_RETURN_CODE 77
        TIMEOUT 120)
else()
    add_test(NAME test_tree_sitter_corpus
        COMMAND ${CMAKE_COMMAND} -E echo
                "SKIPPED: tree-sitter-cli pre-reqs missing (npm/node/bash)")
    set_tests_properties(test_tree_sitter_corpus PROPERTIES
        LABELS "phase-m5-invariant"
        SKIP_REGULAR_EXPRESSION "SKIPPED")

    add_test(NAME test_tree_sitter_parses_integration_corpus
        COMMAND ${CMAKE_COMMAND} -E echo
                "SKIPPED: tree-sitter-cli pre-reqs missing (npm/node/bash)")
    set_tests_properties(test_tree_sitter_parses_integration_corpus PROPERTIES
        LABELS "phase-m5-invariant"
        SKIP_REGULAR_EXPRESSION "SKIPPED")

    # Phase 35 Plan 35-01 Task 3 (GRM-11): SKIP shim mirroring the other
    # tree-sitter gates so missing tooling produces an audit-trail entry
    # rather than configure-time failure.
    add_test(NAME test_tree_sitter_v4_rules
        COMMAND ${CMAKE_COMMAND} -E echo
                "SKIPPED: tree-sitter-cli pre-reqs missing (npm/node/bash)")
    set_tests_properties(test_tree_sitter_v4_rules PROPERTIES
        LABELS "phase-m5-invariant;phase35-invariant"
        SKIP_REGULAR_EXPRESSION "SKIPPED")

    foreach(_ts_shim test_tree_sitter_queries test_tree_sitter_parser_in_sync)
        add_test(NAME ${_ts_shim}
            COMMAND ${CMAKE_COMMAND} -E echo
                    "SKIPPED: tree-sitter-cli pre-reqs missing (npm/node/bash)")
        set_tests_properties(${_ts_shim} PROPERTIES
            LABELS "phase-m5-invariant"
            SKIP_REGULAR_EXPRESSION "SKIPPED")
    endforeach()
endif()

# Nested add_subdirectory: the tests/editors/ subtree lands here instead of
# at the root CMakeLists.txt level so the whole Phase 6 test graph activates
# under IRON_BUILD_GRAMMARS. Plans 06-03..06-06 extend tests/editors/ with
# real e2e CI harnesses; Plan 06-01 only ships the shared diag_error.iron
# sanity gate (see tests/editors/CMakeLists.txt).
add_subdirectory(${CMAKE_SOURCE_DIR}/tests/editors
                 ${CMAKE_BINARY_DIR}/tests/editors)
