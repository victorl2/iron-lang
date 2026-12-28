# Unit tests: C test executables linked against iron_compiler, iron_runtime,
# iron_stdlib, and the Unity test framework.
# All tests are labelled "unit" for ctest -L unit filtering.

# ── Compiler unit tests ──────────────────────────────────────────────────────
add_executable(test_arena test_arena.c)
target_link_libraries(test_arena iron_compiler unity)
add_test(NAME test_arena COMMAND test_arena)
set_tests_properties(test_arena PROPERTIES LABELS "unit")

add_executable(test_diagnostics test_diagnostics.c)
target_link_libraries(test_diagnostics iron_compiler unity)
add_test(NAME test_diagnostics COMMAND test_diagnostics)
set_tests_properties(test_diagnostics PROPERTIES LABELS "unit")

add_executable(test_lexer test_lexer.c)
target_link_libraries(test_lexer iron_compiler unity)
add_test(NAME test_lexer COMMAND test_lexer)
set_tests_properties(test_lexer PROPERTIES LABELS "unit")

add_executable(test_parser test_parser.c)
target_link_libraries(test_parser iron_compiler unity)
add_test(NAME test_parser COMMAND test_parser)
set_tests_properties(test_parser PROPERTIES LABELS "unit")

add_executable(test_parser_errors test_parser_errors.c)
target_link_libraries(test_parser_errors iron_compiler unity)
add_test(NAME test_parser_errors COMMAND test_parser_errors)
set_tests_properties(test_parser_errors PROPERTIES LABELS "unit")

# Phase 16 Wave 0: v4 keyword tokenization (RED until Plan 16-02 lands lexer additions).
add_executable(test_lexer_v4_keywords test_lexer_v4_keywords.c)
target_link_libraries(test_lexer_v4_keywords iron_compiler unity)
add_test(NAME test_lexer_v4_keywords COMMAND test_lexer_v4_keywords)
set_tests_properties(test_lexer_v4_keywords PROPERTIES LABELS "unit")

add_executable(test_c_name_mangling test_c_name_mangling.c)
target_link_libraries(test_c_name_mangling iron_compiler unity)
add_test(NAME test_c_name_mangling COMMAND test_c_name_mangling)
set_tests_properties(test_c_name_mangling PROPERTIES LABELS "unit")

# Phase 16 Wave 0: v4 keyword binding-position rejection (RED until Plan 16-02 lands parser helper).
add_executable(test_parser_v4_keyword_rejection test_parser_v4_keyword_rejection.c)
target_link_libraries(test_parser_v4_keyword_rejection iron_compiler unity)
add_test(NAME test_parser_v4_keyword_rejection COMMAND test_parser_v4_keyword_rejection)
set_tests_properties(test_parser_v4_keyword_rejection PROPERTIES LABELS "unit")

# Phase 17 Wave 0: VAL-01 (bare local) + VAL-02 (bare field) parser rejection.
# RED until Plan 17-01 lands IRON_ERR_MISSING_VAL_VAR=176 + parser lookahead.
add_executable(test_parser_val_var_required test_parser_val_var_required.c)
target_link_libraries(test_parser_val_var_required iron_compiler unity)
add_test(NAME test_parser_val_var_required COMMAND test_parser_val_var_required)
set_tests_properties(test_parser_val_var_required PROPERTIES
    LABELS "unit;phase17-invariant")

# Phase 17 Wave 0 (Plan 02): VAL-03 init-context check + VAL-04 var-field
# reassignability. RED until Plan 17-02 lands IRON_ERR_VAL_FIELD_REASSIGN=265
# and extends typecheck.c:3924-3969 with the non-pub val branch.
add_executable(test_analyzer_val_field_reassign test_analyzer_val_field_reassign.c)
target_link_libraries(test_analyzer_val_field_reassign iron_compiler unity)
add_test(NAME test_analyzer_val_field_reassign COMMAND test_analyzer_val_field_reassign)
set_tests_properties(test_analyzer_val_field_reassign PROPERTIES
    LABELS "unit;phase17-invariant")

# Phase 17 Wave 0 (Plan 02): VAL-05 + VAL-06 unused-var pass.
# RED until Plan 17-02 lands IRON_WARN_UNUSED_VAR=613 +
# IRON_WARN_UNUSED_VAR_PARAM=614 + src/analyzer/unused_var.c pass +
# src/analyzer/analyzer.c dispatcher insertion between Step 3.5 and Step 4.
add_executable(test_analyzer_unused_var test_analyzer_unused_var.c)
target_link_libraries(test_analyzer_unused_var iron_compiler unity)
add_test(NAME test_analyzer_unused_var COMMAND test_analyzer_unused_var)
set_tests_properties(test_analyzer_unused_var PROPERTIES
    LABELS "unit;phase17-invariant")

# Interface default bodies copied as an AST clone, not printed and reparsed
# (#1385).
add_executable(test_iface_default_clone test_iface_default_clone.c)
target_link_libraries(test_iface_default_clone iron_compiler unity)
add_test(NAME test_iface_default_clone COMMAND test_iface_default_clone)
set_tests_properties(test_iface_default_clone PROPERTIES LABELS "unit")

# Phase 18 Wave 0 (Plan 01): PARM-01 read-only parameter mutation rejection
# + PARM-02 var-opt-in sanity. RED until Plan 18-01 lands
# IRON_ERR_PARM_READ_ONLY=266 in src/diagnostics/diagnostics.h and
# extends typecheck.c IRON_NODE_ASSIGN handler with sym_kind == IRON_SYM_PARAM
# branch.
add_executable(test_analyzer_parm_read_only test_analyzer_parm_read_only.c)
target_link_libraries(test_analyzer_parm_read_only iron_compiler unity)
add_test(NAME test_analyzer_parm_read_only COMMAND test_analyzer_parm_read_only)
set_tests_properties(test_analyzer_parm_read_only PROPERTIES
    LABELS "unit;phase18-invariant")

# Phase 18 Wave 0 (Plan 01): VAL-06 false-positive regression test.
# RED until Plan 18-01 extends src/analyzer/unused_var.c scan_for_writes
# to mark FIELD_ACCESS-rooted IDENTs as written.
add_executable(test_analyzer_unused_var_param_field_write
    test_analyzer_unused_var_param_field_write.c)
target_link_libraries(test_analyzer_unused_var_param_field_write iron_compiler unity)
add_test(NAME test_analyzer_unused_var_param_field_write
    COMMAND test_analyzer_unused_var_param_field_write)
set_tests_properties(test_analyzer_unused_var_param_field_write PROPERTIES
    LABELS "unit;phase18-invariant")

# Phase 18 Wave 0 (Plan 02): PARM-03 read-only-arg-to-var-slot rejection
# covering BOTH IRON_NODE_CALL (free-function) AND IRON_NODE_METHOD_CALL
# (method-call) paths. RED until Plan 18-02 lands
# IRON_ERR_PARM_VAR_SLOT_NEEDS_MUT=267 in src/diagnostics/diagnostics.h
# AND extends typecheck.c IRON_NODE_CALL handler at lines 2204-2226
# + IRON_NODE_METHOD_CALL handler at line 2286+ with the per-arg PARM-03
# check using the static helper arg_source_is_mutable.
add_executable(test_analyzer_parm_var_slot test_analyzer_parm_var_slot.c)
target_link_libraries(test_analyzer_parm_var_slot iron_compiler unity)
add_test(NAME test_analyzer_parm_var_slot COMMAND test_analyzer_parm_var_slot)
set_tests_properties(test_analyzer_parm_var_slot PROPERTIES
    LABELS "unit;phase18-invariant")

# Phase 18 Wave 0 (Plan 02): PARM-04 method receiver tier regression-anchor
# (NOT a Wave 0 RED gate — Plan 18-02 leaves the existing Phase 84
# IRON_ERR_READONLY_WRITE_SELF=238 enforcement untouched). 3 RUN_TESTs
# verify default-mutable receiver works + readonly opt-out continues to
# emit E0238 + CONTEXT.md "reuse 265" amendment lock (KEEP 238 dedicated).
add_executable(test_analyzer_method_receiver test_analyzer_method_receiver.c)
target_link_libraries(test_analyzer_method_receiver iron_compiler unity)
add_test(NAME test_analyzer_method_receiver COMMAND test_analyzer_method_receiver)
set_tests_properties(test_analyzer_method_receiver PROPERTIES
    LABELS "unit;phase18-invariant")

add_executable(test_method_index test_method_index.c)
target_link_libraries(test_method_index iron_compiler unity)
add_test(NAME test_method_index COMMAND test_method_index)
set_tests_properties(test_method_index PROPERTIES LABELS "unit")

add_executable(test_interp test_interp.c)
target_link_libraries(test_interp iron_compiler unity)
add_test(NAME test_interp COMMAND test_interp)
set_tests_properties(test_interp PROPERTIES LABELS "unit")

add_executable(test_printer test_printer.c)
target_link_libraries(test_printer iron_compiler unity)
add_test(NAME test_printer COMMAND test_printer)
set_tests_properties(test_printer PROPERTIES LABELS "unit")

add_executable(test_types test_types.c)
target_link_libraries(test_types iron_compiler unity)
add_test(NAME test_types COMMAND test_types)
set_tests_properties(test_types PROPERTIES LABELS "unit")

add_executable(test_resolver test_resolver.c)
target_link_libraries(test_resolver iron_compiler unity)
add_test(NAME test_resolver COMMAND test_resolver)
set_tests_properties(test_resolver PROPERTIES LABELS "unit")

add_executable(test_typecheck test_typecheck.c)
target_link_libraries(test_typecheck iron_compiler unity)
add_test(NAME test_typecheck COMMAND test_typecheck)
set_tests_properties(test_typecheck PROPERTIES LABELS "unit")

add_executable(test_escape test_escape.c)
target_link_libraries(test_escape iron_compiler unity)
add_test(NAME test_escape COMMAND test_escape)
set_tests_properties(test_escape PROPERTIES LABELS "unit")

add_executable(test_concurrency test_concurrency.c)
target_link_libraries(test_concurrency iron_compiler unity)
add_test(NAME test_concurrency COMMAND test_concurrency)
set_tests_properties(test_concurrency PROPERTIES LABELS "unit")

add_executable(test_init_check test_init_check.c)
target_link_libraries(test_init_check iron_compiler unity)
add_test(NAME test_init_check COMMAND test_init_check)
set_tests_properties(test_init_check PROPERTIES LABELS "unit")

add_executable(test_comptime test_comptime.c)
target_link_libraries(test_comptime iron_compiler unity)
add_test(NAME test_comptime COMMAND test_comptime)
set_tests_properties(test_comptime PROPERTIES LABELS "unit")

# The comptime fmod (#505) against the C library's: this test, unlike the
# compiler, links libm.
add_executable(test_comptime_fmod test_comptime_fmod.c)
target_link_libraries(test_comptime_fmod iron_compiler unity)
if(NOT WIN32)
    target_link_libraries(test_comptime_fmod m)
endif()
add_test(NAME test_comptime_fmod COMMAND test_comptime_fmod)
set_tests_properties(test_comptime_fmod PROPERTIES LABELS "unit")

# Arena cleanup hooks: scopes and the interface registry release their
# heap maps with the arena. Leak detection is on for this test in Linux
# sanitizer builds (LeakSanitizer is unsupported on macOS), although the
# suite as a whole runs with detect_leaks=0.
add_executable(test_arena_hooks test_arena_hooks.c)
target_link_libraries(test_arena_hooks iron_compiler unity)
add_test(NAME test_arena_hooks COMMAND test_arena_hooks)
set_tests_properties(test_arena_hooks PROPERTIES LABELS "unit")
if(IRON_ENABLE_SANITIZERS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_tests_properties(test_arena_hooks PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1")
endif()

# ── Phase 01 M0 Plan 01 (HARD-01): iron_analyze_buffer API smoke test ──────
add_executable(test_analyze_buffer_basic test_analyze_buffer_basic.c)
target_link_libraries(test_analyze_buffer_basic iron_compiler unity)
add_test(NAME test_analyze_buffer_basic COMMAND test_analyze_buffer_basic)
set_tests_properties(test_analyze_buffer_basic PROPERTIES LABELS "unit;phase-m0-invariant")

# ── Phase 01 M0 Plan 02 (HARD-04): ErrorNode-tolerance invariant ───────────
add_executable(test_analyzer_errornode test_analyzer_errornode.c)
target_link_libraries(test_analyzer_errornode iron_compiler unity)
add_test(NAME test_analyzer_errornode COMMAND test_analyzer_errornode)
set_tests_properties(test_analyzer_errornode PROPERTIES LABELS "unit;phase-m0-invariant")

# ── Phase 01 M0 Plan 02 (HARD-03): no-short-circuit invariant ──────────────
add_executable(test_analyzer_no_short_circuit test_analyzer_no_short_circuit.c)
target_link_libraries(test_analyzer_no_short_circuit iron_compiler unity)
add_test(NAME test_analyzer_no_short_circuit COMMAND test_analyzer_no_short_circuit)
set_tests_properties(test_analyzer_no_short_circuit PROPERTIES LABELS "unit;phase-m0-invariant")

# ── Phase 01 M0 Plan 03 (HARD-05): cancel_flag latency invariant ───────────
add_executable(test_cancel_latency test_cancel_latency.c)
target_link_libraries(test_cancel_latency iron_compiler unity pthread)
add_test(NAME test_cancel_latency COMMAND test_cancel_latency)
set_tests_properties(test_cancel_latency PROPERTIES LABELS "unit;phase-m0-invariant" TIMEOUT 30)

# ── Phase 01 M0 Plan 03 (HARD-06): per-request arena RSS stability ─────────
add_executable(test_arena_scoping_stress test_arena_scoping_stress.c)
target_link_libraries(test_arena_scoping_stress iron_compiler unity)
add_test(NAME test_arena_scoping_stress COMMAND test_arena_scoping_stress)
set_tests_properties(test_arena_scoping_stress PROPERTIES LABELS "unit;phase-m0-invariant" TIMEOUT 120)

# ── Phase 01 M0 Plan 04 (HARD-07): pthread_once thread-safe types init ─────
add_executable(test_types_init_once test_types_init_once.c)
target_link_libraries(test_types_init_once iron_compiler unity pthread)
add_test(NAME test_types_init_once COMMAND test_types_init_once)
set_tests_properties(test_types_init_once PROPERTIES LABELS "unit;phase-m0-invariant" TIMEOUT 60)

# Independent hash maps created from several threads at once (#1481).
# A data race report in a ThreadSanitizer build.
add_executable(test_stb_ds_concurrent_maps test_stb_ds_concurrent_maps.c)
target_link_libraries(test_stb_ds_concurrent_maps iron_runtime unity pthread)
add_test(NAME test_stb_ds_concurrent_maps COMMAND test_stb_ds_concurrent_maps)
set_tests_properties(test_stb_ds_concurrent_maps PROPERTIES LABELS "unit" TIMEOUT 120)

# ── Phase 01 M0 Plan 04 (HARD-08): parser recursion-depth guard ─────────────
add_executable(test_parser_recursion_guard test_parser_recursion_guard.c)
target_link_libraries(test_parser_recursion_guard iron_compiler unity)
add_test(NAME test_parser_recursion_guard COMMAND test_parser_recursion_guard)
set_tests_properties(test_parser_recursion_guard PROPERTIES LABELS "unit;phase-m0-invariant" TIMEOUT 60)

# ── Phase 01 M0 Plan 05 (HARD-02): LSP-mode comptime FS-gating invariant ───
add_executable(test_analyze_buffer_mode_lsp test_analyze_buffer_mode_lsp.c)
target_link_libraries(test_analyze_buffer_mode_lsp iron_compiler unity)
add_test(NAME test_analyze_buffer_mode_lsp COMMAND test_analyze_buffer_mode_lsp)
set_tests_properties(test_analyze_buffer_mode_lsp PROPERTIES LABELS "unit;phase-m0-invariant" TIMEOUT 30)

# ── Runtime unit tests ───────────────────────────────────────────────────────
add_executable(test_runtime_string test_runtime_string.c)
target_link_libraries(test_runtime_string iron_runtime unity)
add_test(NAME test_runtime_string COMMAND test_runtime_string)
set_tests_properties(test_runtime_string PROPERTIES LABELS "unit")

# Float as text (#1820): -0 keeps its sign, every Float reads back from its
# text, Float.to_fixed is exact (compared with the C library where that is).
add_executable(test_float_text test_float_text.c)
target_link_libraries(test_float_text iron_runtime unity)
if(NOT WIN32)
    target_link_libraries(test_float_text m)
endif()
add_test(NAME test_float_text COMMAND test_float_text)
set_tests_properties(test_float_text PROPERTIES LABELS "unit")

# Phase 96 STR-01: Unity tests for the iron_string_concat runtime helper
# (NULL-safety, SSO + heap thresholds, chained calls).
add_executable(test_string_concat test_string_concat.c)
target_link_libraries(test_string_concat iron_runtime unity)
add_test(NAME test_string_concat COMMAND test_string_concat)
set_tests_properties(test_string_concat PROPERTIES LABELS "unit")

add_executable(test_runtime_threads test_runtime_threads.c)
target_link_libraries(test_runtime_threads iron_runtime unity)
add_test(NAME test_runtime_threads COMMAND test_runtime_threads)
set_tests_properties(test_runtime_threads PROPERTIES LABELS "unit;ordering")

add_executable(test_runtime_deadline test_runtime_deadline.c)
target_link_libraries(test_runtime_deadline iron_runtime unity)
add_test(NAME test_runtime_deadline COMMAND test_runtime_deadline)
set_tests_properties(test_runtime_deadline PROPERTIES LABELS "unit")

add_executable(test_runtime_elastic_pool test_runtime_elastic_pool.c)
target_link_libraries(test_runtime_elastic_pool iron_runtime unity)
add_test(NAME test_runtime_elastic_pool COMMAND test_runtime_elastic_pool)
set_tests_properties(test_runtime_elastic_pool PROPERTIES LABELS "unit")

# The worker pools at program end while a task is still running (#2049).
add_executable(test_runtime_shutdown_with_task test_runtime_shutdown_with_task.c)
target_link_libraries(test_runtime_shutdown_with_task iron_runtime unity)
add_test(NAME test_runtime_shutdown_with_task COMMAND test_runtime_shutdown_with_task)
set_tests_properties(test_runtime_shutdown_with_task PROPERTIES LABELS "unit" TIMEOUT 120)

add_executable(test_runtime_net_init test_runtime_net_init.c)
target_link_libraries(test_runtime_net_init iron_runtime unity)
add_test(NAME test_runtime_net_init COMMAND test_runtime_net_init)
set_tests_properties(test_runtime_net_init PROPERTIES LABELS "unit")

add_executable(test_runtime_collections test_runtime_collections.c)
target_link_libraries(test_runtime_collections iron_runtime unity)
add_test(NAME test_runtime_collections COMMAND test_runtime_collections)
set_tests_properties(test_runtime_collections PROPERTIES LABELS "unit")

# ── Phase 67-02: FIX-01 rank 1 + 2 OOM guard regression tests ───────────────
# Exercise the iron_oom_abort capacity-overflow paths in IRON_LIST_IMPL _push
# and IRON_MAP_IMPL _put. Fork-based so the child's abort() does not kill the
# test binary; parent verifies SIGABRT + stderr diagnostic message.
# fork() and waitpid() have no Windows equivalent; POSIX hosts only.
if(NOT WIN32)
    add_executable(test_alloc_list_push_oom test_alloc_list_push_oom.c)
    target_link_libraries(test_alloc_list_push_oom iron_runtime unity)
    add_test(NAME test_alloc_list_push_oom COMMAND test_alloc_list_push_oom)
    set_tests_properties(test_alloc_list_push_oom PROPERTIES LABELS "unit")
endif()

# os.iron (#1876): a signal handler the system refuses and a variable
# whose copy cannot be allocated stop the program. POSIX hosts only.
if(NOT WIN32)
    add_executable(test_runtime_os_failure test_runtime_os_failure.c)
    target_link_libraries(test_runtime_os_failure iron_runtime unity)
    add_test(NAME test_runtime_os_failure COMMAND test_runtime_os_failure)
    set_tests_properties(test_runtime_os_failure PROPERTIES LABELS "unit" TIMEOUT 120)
endif()

# A thread the system refuses is reported with the system's reason and the
# task or pool name, not as out of memory, and a channel capacity below 1
# or above the C int range is a panic (#1878). The test defines
# pthread_create to refuse on demand and forks for each abort; POSIX only.
if(NOT WIN32)
    add_executable(test_runtime_concurrency_failure test_runtime_concurrency_failure.c)
    target_link_libraries(test_runtime_concurrency_failure iron_runtime unity ${CMAKE_DL_LIBS})
    add_test(NAME test_runtime_concurrency_failure COMMAND test_runtime_concurrency_failure)
    set_tests_properties(test_runtime_concurrency_failure PROPERTIES LABELS "unit")
endif()

# fork() and waitpid() have no Windows equivalent; POSIX hosts only.
if(NOT WIN32)
    add_executable(test_runtime_hash test_runtime_hash.c)
    target_link_libraries(test_runtime_hash iron_runtime unity)
    add_test(NAME test_runtime_hash COMMAND test_runtime_hash)
    set_tests_properties(test_runtime_hash PROPERTIES LABELS "unit")
endif()

# ── Stdlib unit test ─────────────────────────────────────────────────────────
add_executable(test_stdlib test_stdlib.c)
target_link_libraries(test_stdlib iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib COMMAND test_stdlib)
set_tests_properties(test_stdlib PROPERTIES LABELS "unit")

# Time: an unreadable clock stops the program, and a trapped signal ends a
# sleep early (#1877). fork, pipe and signals: POSIX only.
if(NOT WIN32)
    add_executable(test_stdlib_time_failure test_stdlib_time_failure.c)
    target_link_libraries(test_stdlib_time_failure iron_stdlib iron_runtime unity)
    add_test(NAME test_stdlib_time_failure COMMAND test_stdlib_time_failure)
    set_tests_properties(test_stdlib_time_failure PROPERTIES LABELS "unit;stdlib" TIMEOUT 60)
endif()

# ── Phase 59 01d: tuple binary-layout lock ──────────────────────────────────
add_executable(test_tuple_codegen test_tuple_codegen.c)
target_link_libraries(test_tuple_codegen iron_stdlib iron_runtime unity)
add_test(NAME test_tuple_codegen COMMAND test_tuple_codegen)
set_tests_properties(test_tuple_codegen PROPERTIES LABELS "unit")

# ── Phase 59 02: TCP stdlib Unity tests ─────────────────────────────────────
add_executable(test_stdlib_net_tcp test_stdlib_net_tcp.c)
target_link_libraries(test_stdlib_net_tcp iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib_net_tcp COMMAND test_stdlib_net_tcp)
set_tests_properties(test_stdlib_net_tcp PROPERTIES LABELS "unit")

# ── Phase 59 03: UDP + IP address stdlib Unity tests ────────────────────────
add_executable(test_stdlib_net_udp test_stdlib_net_udp.c)
target_link_libraries(test_stdlib_net_udp iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib_net_udp COMMAND test_stdlib_net_udp)
set_tests_properties(test_stdlib_net_udp PROPERTIES LABELS "unit")

add_executable(test_stdlib_net_ip test_stdlib_net_ip.c)
target_link_libraries(test_stdlib_net_ip iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib_net_ip COMMAND test_stdlib_net_ip)
set_tests_properties(test_stdlib_net_ip PROPERTIES LABELS "unit")

# ── Phase 59 04: DNS stdlib Unity tests ────────────────────────────────────
add_executable(test_stdlib_net_dns test_stdlib_net_dns.c)
target_link_libraries(test_stdlib_net_dns iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib_net_dns COMMAND test_stdlib_net_dns)
set_tests_properties(test_stdlib_net_dns PROPERTIES LABELS "unit")

# ── Phase 59 06: Cross-platform networking battery ─────────────────────────
# Exercises the full C-level networking surface (TCP loopback + UDP loopback +
# IPv4/IPv6 parse/format + localhost DNS) in a single binary. Runs identically
# on ubuntu-latest, macos-latest, and windows-latest so Windows CI can catch
# regressions across the entire net stack with one test executable.
add_executable(test_stdlib_net_cross_platform test_stdlib_net_cross_platform.c)
target_link_libraries(test_stdlib_net_cross_platform iron_stdlib iron_runtime unity)
if(WIN32)
    target_link_libraries(test_stdlib_net_cross_platform ws2_32 iphlpapi)
endif()
add_test(NAME test_stdlib_net_cross_platform COMMAND test_stdlib_net_cross_platform)
set_tests_properties(test_stdlib_net_cross_platform PROPERTIES LABELS "unit")

# HTTP/1.1 models, REST/webpage roundtrips, chunked decoding, and concurrency.
add_executable(test_stdlib_http test_stdlib_http.c)
target_link_libraries(test_stdlib_http iron_stdlib iron_runtime unity)
if(WIN32)
    target_link_libraries(test_stdlib_http ws2_32 iphlpapi)
endif()
add_test(NAME test_stdlib_http COMMAND test_stdlib_http)
set_tests_properties(test_stdlib_http PROPERTIES LABELS "unit;networking")

add_executable(test_stdlib_mysql test_stdlib_mysql.c)
target_link_libraries(test_stdlib_mysql iron_stdlib iron_runtime unity)
if(WIN32)
    target_link_libraries(test_stdlib_mysql ws2_32 iphlpapi)
endif()
add_test(NAME test_stdlib_mysql COMMAND test_stdlib_mysql)
set_tests_properties(test_stdlib_mysql PROPERTIES LABELS "unit;networking;mysql" TIMEOUT 120)

add_executable(test_mysql_conformance ${CMAKE_SOURCE_DIR}/tests/mysql/conformance.c)
target_link_libraries(test_mysql_conformance iron_stdlib iron_runtime unity)
if(OpenSSL_FOUND)
    target_compile_definitions(test_mysql_conformance PRIVATE IRON_HAVE_OPENSSL=1)
endif()
if(WIN32)
    target_link_libraries(test_mysql_conformance ws2_32 iphlpapi)
endif()
add_test(NAME test_mysql_conformance COMMAND test_mysql_conformance)
set_tests_properties(test_mysql_conformance PROPERTIES
    LABELS "unit;mysql;conformance" TIMEOUT 180)

# What a failed MySQL operation leaves behind (#1915), in process.
add_executable(test_mysql_failures ${CMAKE_SOURCE_DIR}/tests/mysql/failures.c)
target_link_libraries(test_mysql_failures iron_stdlib iron_runtime unity)
if(WIN32)
    target_link_libraries(test_mysql_failures ws2_32 iphlpapi)
endif()
add_test(NAME test_mysql_failures COMMAND test_mysql_failures)
set_tests_properties(test_mysql_failures PROPERTIES
    LABELS "unit;mysql;networking" TIMEOUT 120)

add_executable(mysql_protocol_bench EXCLUDE_FROM_ALL
    ${CMAKE_SOURCE_DIR}/bench/mysql/bench.c)
target_link_libraries(mysql_protocol_bench iron_stdlib iron_runtime)
if(WIN32)
    target_link_libraries(mysql_protocol_bench ws2_32 iphlpapi)
endif()

# MySQL client against a live server: tests/mysql/run.sh skips (exit 77)
# unless IRON_MYSQL_URL names one. scripts/ci/local_ci.sh and ci.yml start a
# server for the Linux legs (a container, or scripts/ci/mysql_server.sh on the
# self-hosted runners: a server of the job's own without disk syncs, #1726).
# The tests use fixed table and user names, so one run per server at a time.
if(NOT WIN32)
    add_test(NAME test_mysql_integration
        COMMAND ${CMAKE_SOURCE_DIR}/tests/mysql/run.sh ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_mysql_integration PROPERTIES
        LABELS "integration;networking;mysql" TIMEOUT 1800 SKIP_RETURN_CODE 77
        RESOURCE_LOCK mysql_server)
    add_test(NAME test_mysql_differential
        COMMAND ${CMAKE_SOURCE_DIR}/tests/mysql/differential.py ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_mysql_differential PROPERTIES
        LABELS "integration;networking;mysql;differential" TIMEOUT 600 SKIP_RETURN_CODE 77
        RESOURCE_LOCK mysql_server)

    # apps/inventory, a complete service (HTTP server, upstream API client,
    # MySQL), built and driven by its integration suite against the same
    # server; skipped (77) without IRON_MYSQL_URL. A sanitizer build of the
    # compiler builds the service with ASan and UBSan as well.
    add_test(NAME test_inventory_service
        COMMAND ${CMAKE_SOURCE_DIR}/apps/inventory/tests/run.sh ${CMAKE_BINARY_DIR}/iron
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set(_inventory_env "")
    if(IRON_ENABLE_SANITIZERS)
        set(_inventory_env "INVENTORY_SANITIZE=1")
    endif()
    set_tests_properties(test_inventory_service PROPERTIES
        LABELS "integration;networking;mysql" TIMEOUT 1200 SKIP_RETURN_CODE 77
        ENVIRONMENT "${_inventory_env}"
        RESOURCE_LOCK mysql_server)

    # A sustained mixed workload must settle after warmup. RSS is a Linux
    # interface, and sanitizer allocators deliberately retain quarantine
    # memory, so this is a Release allocator check.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT IRON_ENABLE_SANITIZERS)
        add_test(NAME test_inventory_memory_bound
            COMMAND ${CMAKE_SOURCE_DIR}/apps/inventory/bench/memory_bound.sh ${CMAKE_BINARY_DIR}/iron
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_inventory_memory_bound PROPERTIES
            LABELS "integration;networking;mysql;memory" TIMEOUT 300 SKIP_RETURN_CODE 77
            RESOURCE_LOCK mysql_server)
    endif()
endif()

add_executable(test_stdlib_websocket test_stdlib_websocket.c)
target_link_libraries(test_stdlib_websocket iron_stdlib iron_runtime unity)
add_test(NAME test_stdlib_websocket COMMAND test_stdlib_websocket)
set_tests_properties(test_stdlib_websocket PROPERTIES
    LABELS "unit;networking;websocket" TIMEOUT 60)

add_executable(test_stdlib_crypto test_stdlib_crypto.c)
target_link_libraries(test_stdlib_crypto iron_stdlib iron_runtime unity)
if(OpenSSL_FOUND)
    target_compile_definitions(test_stdlib_crypto PRIVATE IRON_HAVE_OPENSSL=1)
endif()
if(WIN32)
    target_link_libraries(test_stdlib_crypto ws2_32 iphlpapi)
endif()
add_test(NAME test_stdlib_crypto COMMAND test_stdlib_crypto)
set_tests_properties(test_stdlib_crypto PROPERTIES LABELS "unit;crypto" TIMEOUT 120)

# The same module compiled without IRON_HAVE_OPENSSL, as a compiler built
# without OpenSSL 3 compiles it: the fallible calls fail with Unavailable.
# It takes its own copy of iron_crypto.c and so does not link iron_stdlib.
add_executable(test_stdlib_crypto_unavailable test_stdlib_crypto_unavailable.c
    ${CMAKE_SOURCE_DIR}/src/stdlib/iron_crypto.c)
target_link_libraries(test_stdlib_crypto_unavailable iron_runtime unity)
add_test(NAME test_stdlib_crypto_unavailable COMMAND test_stdlib_crypto_unavailable)
set_tests_properties(test_stdlib_crypto_unavailable PROPERTIES LABELS "unit;crypto" TIMEOUT 60)

if(OpenSSL_FOUND AND NOT WIN32)
    add_executable(test_stdlib_tls test_stdlib_tls.c)
    target_link_libraries(test_stdlib_tls iron_stdlib iron_runtime unity)
    add_test(
        NAME test_stdlib_tls
        COMMAND /bin/sh -c "set -e; d=\$(mktemp -d /tmp/iron_tls_XXXXXX); trap 'rm -rf \"\$d\"' EXIT; openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 1 -subj /CN=localhost -addext subjectAltName=DNS:localhost -addext basicConstraints=critical,CA:TRUE -keyout \"\$d/key.pem\" -out \"\$d/cert.pem\" >/dev/null 2>&1; IRON_TEST_TLS_CERT=\"\$d/cert.pem\" IRON_TEST_TLS_KEY=\"\$d/key.pem\" $<TARGET_FILE:test_stdlib_tls>"
    )
    set_tests_properties(test_stdlib_tls PROPERTIES
        LABELS "unit;networking;tls" TIMEOUT 60)
endif()

# What iron_tls.c reports for each cause of a failure (#1880), against
# stand-in peers on the loopback interface. The certificates are made by
# the test itself.
if(OpenSSL_FOUND AND NOT WIN32)
    add_executable(test_stdlib_tls_errors test_stdlib_tls_errors.c)
    target_link_libraries(test_stdlib_tls_errors iron_stdlib iron_runtime unity
        OpenSSL::SSL OpenSSL::Crypto)
    add_test(NAME test_stdlib_tls_errors COMMAND test_stdlib_tls_errors)
    set_tests_properties(test_stdlib_tls_errors PROPERTIES
        LABELS "unit;networking;tls" TIMEOUT 120)
endif()

# The same file built without OpenSSL, on every platform.
add_executable(test_stdlib_tls_unavailable test_stdlib_tls_unavailable.c
    ${CMAKE_SOURCE_DIR}/src/stdlib/iron_tls.c)
target_include_directories(test_stdlib_tls_unavailable PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_stdlib_tls_unavailable iron_runtime unity)
add_test(NAME test_stdlib_tls_unavailable COMMAND test_stdlib_tls_unavailable)
set_tests_properties(test_stdlib_tls_unavailable PROPERTIES
    LABELS "unit;networking;tls" TIMEOUT 60)

if(NOT WIN32)
    add_test(
        NAME test_http_iron_concurrency
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_http_XXXXXX) && ASAN_OPTIONS=detect_leaks=0 ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/http_concurrency\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/http_concurrency.iron && actual=\$(\"\$d/http_concurrency\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/http_concurrency.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_http_iron_concurrency PROPERTIES
        LABELS "integration;networking;v4-acceptance" TIMEOUT 60 PROCESSORS 4)

    add_test(
        NAME test_websocket_iron_roundtrip
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_ws_XXXXXX) && ASAN_OPTIONS=detect_leaks=0 ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/websocket_roundtrip\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/websocket_roundtrip.iron && actual=\$(\"\$d/websocket_roundtrip\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/websocket_roundtrip.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_websocket_iron_roundtrip PROPERTIES
        LABELS "integration;networking;websocket;v4-acceptance" TIMEOUT 60 PROCESSORS 4)

    add_test(
        NAME test_file_operations_iron_roundtrip
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_file_ops_XXXXXX) && ASAN_OPTIONS=detect_leaks=0 ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/file_operations_roundtrip\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/file_operations_roundtrip.iron && actual=\$(\"\$d/file_operations_roundtrip\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/file_operations_roundtrip.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_file_operations_iron_roundtrip PROPERTIES
        LABELS "integration;file-io;v4-acceptance" TIMEOUT 60 PROCESSORS 4)

    add_test(
        NAME test_http_example_check
        COMMAND /bin/sh -c "set -e && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/rest_server.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/https_server.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/https_client.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/websocket_echo_server.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/websocket_echo_secure_server.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/websocket_client.iron 2>&1) && [ -z \"\$output\" ] && output=\$(${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/examples/networking/file_operations.iron 2>&1) && [ -z \"\$output\" ]"
    )
    set_tests_properties(test_http_example_check PROPERTIES
        LABELS "integration;networking;v4-acceptance" TIMEOUT 30)

    add_test(
        NAME test_udp_iron_payload_roundtrip
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_udp_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/udp_payload\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/udp_payload_roundtrip.iron && actual=\$(\"\$d/udp_payload\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/udp_payload_roundtrip.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_udp_iron_payload_roundtrip PROPERTIES
        LABELS "integration;networking;v4-acceptance" TIMEOUT 60 PROCESSORS 4)
endif()

# ── Phase 2 (CLI + TOML scaffold) tests ──────────────────────────────────────
# test_toml_web compiles src/cli/toml.c directly because toml.c is not currently
# part of any static library (it's linked straight into the ironc executable in
# the root CMakeLists.txt). A future refactor could extract an iron_cli_toml
# library, but for Phase 2 this direct-compile approach keeps the diff minimal.
add_executable(test_toml_web
    test_toml_web.c
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
    # Phase 5 Plan 05-01 fix: toml.c calls iron_fmt_options_default()
    ${CMAKE_SOURCE_DIR}/src/fmt/options.c
)
target_include_directories(test_toml_web PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_toml_web unity)
add_test(NAME test_toml_web COMMAND test_toml_web)
set_tests_properties(test_toml_web PROPERTIES LABELS "unit")

# iron.toml legacy [dependencies] detection (Iron has no package manager)
add_executable(test_toml_legacy_deps
    test_toml_legacy_deps.c
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
    ${CMAKE_SOURCE_DIR}/src/fmt/options.c
)
target_include_directories(test_toml_legacy_deps PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_toml_legacy_deps unity)
add_test(NAME test_toml_legacy_deps COMMAND test_toml_legacy_deps)
set_tests_properties(test_toml_legacy_deps PROPERTIES LABELS "unit")

# Phase 95 PIN: semver constraint parser tests
add_executable(test_semver
    test_semver.c
    ${CMAKE_SOURCE_DIR}/src/cli/semver.c
)
target_include_directories(test_semver PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_semver unity)
add_test(NAME test_semver COMMAND test_semver)
set_tests_properties(test_semver PROPERTIES LABELS "unit")

# The quoting of a Windows command line argument (toolchain.h).
add_executable(test_quote_arg
    test_quote_arg.c
    ${CMAKE_SOURCE_DIR}/src/cli/quote_arg.c
)
target_include_directories(test_quote_arg PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_quote_arg unity)
add_test(NAME test_quote_arg COMMAND test_quote_arg)
set_tests_properties(test_quote_arg PROPERTIES LABELS "unit")

# Phase 95 PIN-01: [package].iron field parser tests
add_executable(test_toml_iron_field
    test_toml_iron_field.c
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
    ${CMAKE_SOURCE_DIR}/src/fmt/options.c
)
target_include_directories(test_toml_iron_field PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_toml_iron_field unity)
add_test(NAME test_toml_iron_field COMMAND test_toml_iron_field)
set_tests_properties(test_toml_iron_field PROPERTIES LABELS "unit")

# Borrow-check enforcement switches (#955)
add_executable(test_toml_borrow_check
    test_toml_borrow_check.c
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
    ${CMAKE_SOURCE_DIR}/src/fmt/options.c
)
target_include_directories(test_toml_borrow_check PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_toml_borrow_check unity)
add_test(NAME test_toml_borrow_check COMMAND test_toml_borrow_check)
set_tests_properties(test_toml_borrow_check PROPERTIES LABELS "unit")

# Borrow-check stamps and --report-borrow (#956)
add_executable(test_borrow_stamps test_borrow_stamps.c)
target_link_libraries(test_borrow_stamps iron_compiler unity)
add_test(NAME test_borrow_stamps COMMAND test_borrow_stamps)
set_tests_properties(test_borrow_stamps PROPERTIES LABELS "unit")

# Borrow-check dataflow engine (#958)
add_executable(test_borrow_flow test_borrow_flow.c)
target_link_libraries(test_borrow_flow iron_compiler unity)
add_test(NAME test_borrow_flow COMMAND test_borrow_flow)
set_tests_properties(test_borrow_flow PROPERTIES LABELS "unit")

# Borrow check: B2 (#960)
add_executable(test_borrow_consume test_borrow_consume.c)
target_link_libraries(test_borrow_consume iron_compiler unity)
add_test(NAME test_borrow_consume COMMAND test_borrow_consume)
set_tests_properties(test_borrow_consume PROPERTIES LABELS "unit")

# Borrow check: loans and B1 (#961)
add_executable(test_borrow_loans test_borrow_loans.c)
target_link_libraries(test_borrow_loans iron_compiler unity)
add_test(NAME test_borrow_loans COMMAND test_borrow_loans)
set_tests_properties(test_borrow_loans PROPERTIES LABELS "unit")

add_executable(test_borrow_places test_borrow_places.c)
target_link_libraries(test_borrow_places iron_compiler unity)
add_test(NAME test_borrow_places COMMAND test_borrow_places)
set_tests_properties(test_borrow_places PROPERTIES LABELS "unit")

if(UNIX)
    add_executable(test_borrow_allocation test_borrow_allocation.c)
    target_link_libraries(test_borrow_allocation iron_compiler unity)
    add_test(NAME test_borrow_allocation COMMAND test_borrow_allocation)
endif()

# Borrow check: B3 (#962)
add_executable(test_borrow_structural test_borrow_structural.c)
target_link_libraries(test_borrow_structural iron_compiler unity)
add_test(NAME test_borrow_structural COMMAND test_borrow_structural)
set_tests_properties(test_borrow_structural PROPERTIES LABELS "unit")
# What a check leaves on its thread (#1466): the structural rule's method
# index and effect table, and the prelude's registry. Leak detection is on
# for these tests in Linux sanitizer builds, as for test_arena_hooks.
add_executable(test_check_leaks test_check_leaks.c)
target_link_libraries(test_check_leaks iron_compiler unity pthread)
add_test(NAME test_check_leaks COMMAND test_check_leaks)
set_tests_properties(test_check_leaks PROPERTIES LABELS "unit")
if(IRON_ENABLE_SANITIZERS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_tests_properties(test_check_leaks test_borrow_structural test_method_index PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1")
endif()
# Borrow check: B7, threads (#967)
add_executable(test_borrow_threads test_borrow_threads.c)
target_link_libraries(test_borrow_threads iron_compiler unity)
add_test(NAME test_borrow_threads COMMAND test_borrow_threads)
set_tests_properties(test_borrow_threads PROPERTIES LABELS "unit")

# Borrow check: summaries (#964)
add_executable(test_borrow_summary test_borrow_summary.c)
target_link_libraries(test_borrow_summary iron_compiler unity)
add_test(NAME test_borrow_summary COMMAND test_borrow_summary)
set_tests_properties(test_borrow_summary PROPERTIES LABELS "unit")

# Borrow check: summaries of the built-in methods (#969)
add_executable(test_borrow_builtins test_borrow_builtins.c)
target_link_libraries(test_borrow_builtins iron_compiler unity)
add_test(NAME test_borrow_builtins COMMAND test_borrow_builtins)
set_tests_properties(test_borrow_builtins PROPERTIES LABELS "unit")
# Borrow check: the result cache (#959)
add_executable(test_borrow_cache test_borrow_cache.c)
target_link_libraries(test_borrow_cache iron_compiler unity)
add_test(NAME test_borrow_cache COMMAND test_borrow_cache)
set_tests_properties(test_borrow_cache PROPERTIES LABELS "unit")

# Borrow check: stamps and summaries in library stubs (#965)
add_executable(test_borrow_stub test_borrow_stub.c)
target_link_libraries(test_borrow_stub iron_compiler unity)
add_test(NAME test_borrow_stub COMMAND test_borrow_stub)
set_tests_properties(test_borrow_stub PROPERTIES LABELS "unit")

# Borrow check: fully verified and strict mode (#966)
add_executable(test_borrow_reach test_borrow_reach.c)
target_link_libraries(test_borrow_reach iron_compiler unity)
add_test(NAME test_borrow_reach COMMAND test_borrow_reach)
set_tests_properties(test_borrow_reach PROPERTIES LABELS "unit")

add_executable(test_borrow_elide test_borrow_elide.c)
target_link_libraries(test_borrow_elide iron_compiler unity)
add_test(NAME test_borrow_elide COMMAND test_borrow_elide)
set_tests_properties(test_borrow_elide PROPERTIES LABELS "unit")

add_executable(test_borrow_config test_borrow_config.c)
target_link_libraries(test_borrow_config iron_compiler unity)
add_test(NAME test_borrow_config COMMAND test_borrow_config)
set_tests_properties(test_borrow_config PROPERTIES LABELS "unit")

# The one list of places where code runs unseen (#2219): every kind of
# node is classified.
add_executable(test_unseen_code test_unseen_code.c)
target_link_libraries(test_unseen_code iron_compiler unity)
add_test(NAME test_unseen_code COMMAND test_unseen_code)
set_tests_properties(test_unseen_code PROPERTIES LABELS "unit")

# Phase 97 HELP-04: central help registry tests
add_executable(test_help_registry
    test_help_registry.c
    ${CMAKE_SOURCE_DIR}/src/cli/help_registry.c
)
target_include_directories(test_help_registry PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(test_help_registry unity)
add_test(NAME test_help_registry COMMAND test_help_registry)
set_tests_properties(test_help_registry PROPERTIES LABELS "unit")

# ── Phase 5 plan-03: web_main_loop_split pass test (WEB-EMIT-01..04) ─────────
add_executable(test_web_main_loop_split test_web_main_loop_split.c)
target_link_libraries(test_web_main_loop_split iron_compiler unity)
add_test(NAME test_web_main_loop_split COMMAND test_web_main_loop_split)
set_tests_properties(test_web_main_loop_split PROPERTIES LABELS "unit")

# ── Phase 6 plan-03: emit_web_module snapshot test (WEB-EMIT-05..08) ─────────
add_executable(test_emit_web test_emit_web.c)
target_link_libraries(test_emit_web iron_compiler unity)
target_compile_definitions(test_emit_web PRIVATE
    IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src"
)
add_test(NAME test_emit_web COMMAND test_emit_web)
set_tests_properties(test_emit_web PROPERTIES LABELS "unit")

# ── Phase 3 plan-03: web_await_check pass test (WEB-RUNTIME-04) ──────────────
add_executable(test_web_await_check test_web_await_check.c)
target_link_libraries(test_web_await_check iron_compiler unity)
add_test(NAME test_web_await_check COMMAND test_web_await_check)
set_tests_properties(test_web_await_check PROPERTIES LABELS "unit")

# ── Phase 10 plan-03: web_top_level_loader_check pass test (WEB-ASSET-03) ────
add_executable(test_web_top_level_loader_check test_web_top_level_loader_check.c)
target_link_libraries(test_web_top_level_loader_check iron_compiler unity)
add_test(NAME test_web_top_level_loader_check COMMAND test_web_top_level_loader_check)
set_tests_properties(test_web_top_level_loader_check PROPERTIES LABELS "unit")

# ── Phase 3 plan-01: intern table tsan stress test (WEB-RUNTIME-01) ──────────
# Runs under ThreadSanitizer on Linux only. macOS tsan is flaky and emcc has
# no tsan. Non-Linux builds still compile+run the test but without tsan
# instrumentation, giving at least a smoke-test signal.
add_executable(test_string_intern_race test_string_intern_race.c)
target_link_libraries(test_string_intern_race iron_runtime unity)
# TSan cannot combine with a global ASan/UBSan build (clang rejects
# -fsanitize=address with -fsanitize=thread on one target). Under
# IRON_ENABLE_SANITIZERS=ON with the address flavour the test compiles
# uninstrumented -- the same smoke-test fallback as non-Linux builds.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT (IRON_ENABLE_SANITIZERS AND IRON_SANITIZER STREQUAL "address"))
    target_compile_options(test_string_intern_race PRIVATE -fsanitize=thread -g -O1)
    target_link_options(test_string_intern_race PRIVATE -fsanitize=thread)
endif()
add_test(NAME test_string_intern_race COMMAND test_string_intern_race)
set_tests_properties(test_string_intern_race PROPERTIES
    LABELS "unit;tsan"
    TIMEOUT 30
    FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer"
)

# ── Phase 13: WEB-TEST-06 shell template substitution assertions ─────────────
add_executable(test_shell_subst test_shell_subst.c)
target_include_directories(test_shell_subst PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_shell_subst unity)
add_test(NAME test_shell_subst COMMAND test_shell_subst)
set_tests_properties(test_shell_subst PROPERTIES LABELS "unit;phase13")

# ── Phase 13: WEB-TEST-05 asset path round-trip structural test ──────────────
add_executable(test_asset_path
    test_asset_path.c
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
    # Phase 5 Plan 05-01 fix: toml.c calls iron_fmt_options_default()
    ${CMAKE_SOURCE_DIR}/src/fmt/options.c
)
target_include_directories(test_asset_path PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_asset_path unity)
add_test(NAME test_asset_path COMMAND test_asset_path)
set_tests_properties(test_asset_path PROPERTIES LABELS "unit;phase13")

# ── Phase 69 Plan 04 (COV-05): coverage remediation tests ───────────────────
# Each test targets one or more files that Phase 69 Plan 03 flagged below 50%
# line coverage. Grouped by link-target (runtime / stdlib / compiler) to keep
# the number of test binaries small.
#
# Runtime: src/runtime/iron_oom.c (0%) + src/runtime/iron_string.c (36%)
# fork() and waitpid() have no Windows equivalent; POSIX hosts only.
if(NOT WIN32)
    add_executable(test_cov_runtime_string_oom test_cov_runtime_string_oom.c)
    target_link_libraries(test_cov_runtime_string_oom iron_runtime unity)
    add_test(NAME test_cov_runtime_string_oom COMMAND test_cov_runtime_string_oom)
    set_tests_properties(test_cov_runtime_string_oom PROPERTIES LABELS "unit;cov")
endif()

# Stdlib: src/stdlib/iron_io.h (0%) + src/stdlib/iron_io.c (22%)
add_executable(test_cov_stdlib_io test_cov_stdlib_io.c)
target_link_libraries(test_cov_stdlib_io iron_stdlib iron_runtime unity)
add_test(NAME test_cov_stdlib_io COMMAND test_cov_stdlib_io)
set_tests_properties(test_cov_stdlib_io PROPERTIES LABELS "unit;cov")

# Compiler printers + analyzer:
#   src/parser/printer.c          (32%)
#   src/hir/hir_print.c           (38%)
#   src/lir/print.c               (43%)
#   src/analyzer/web_await_check.c (49.66%)
add_executable(test_cov_compiler_printers test_cov_compiler_printers.c)
target_link_libraries(test_cov_compiler_printers iron_compiler iron_runtime unity)
add_test(NAME test_cov_compiler_printers COMMAND test_cov_compiler_printers)
set_tests_properties(test_cov_compiler_printers PROPERTIES LABELS "unit;cov")

# ── Phase 4 Plan 04-01 Task 01 (EDIT-07) — Wave 0 test targets ─────────────
# The `phase-m3-invariant` CTest label marks the M3 editing-assistance gate.
# Task 01 registers these targets; Task 02 flips the Wave-0 stubs to LIVE
# assertions. test_typo_candidate is LIVE from Task 01 (the helper is ready).
add_executable(test_typo_candidate test_typo_candidate.c)
target_link_libraries(test_typo_candidate iron_compiler iron_runtime unity)
add_test(NAME test_typo_candidate COMMAND test_typo_candidate)
set_tests_properties(test_typo_candidate PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_diag_suggestion_seeded test_diag_suggestion_seeded.c)
target_link_libraries(test_diag_suggestion_seeded iron_compiler iron_runtime unity)
add_test(NAME test_diag_suggestion_seeded COMMAND test_diag_suggestion_seeded)
set_tests_properties(test_diag_suggestion_seeded PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_unused_import_check test_unused_import_check.c)
target_link_libraries(test_unused_import_check iron_compiler iron_runtime unity)
add_test(NAME test_unused_import_check COMMAND test_unused_import_check)
set_tests_properties(test_unused_import_check PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_missing_return test_missing_return.c)
target_link_libraries(test_missing_return iron_compiler iron_runtime unity)
add_test(NAME test_missing_return COMMAND test_missing_return)
set_tests_properties(test_missing_return PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_redundant_cast test_redundant_cast.c)
target_link_libraries(test_redundant_cast iron_compiler iron_runtime unity)
add_test(NAME test_redundant_cast COMMAND test_redundant_cast)
set_tests_properties(test_redundant_cast PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_type_mismatch_literal test_type_mismatch_literal.c)
target_link_libraries(test_type_mismatch_literal iron_compiler iron_runtime unity)
add_test(NAME test_type_mismatch_literal COMMAND test_type_mismatch_literal)
set_tests_properties(test_type_mismatch_literal PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

add_executable(test_parity_ironc_lsp_suggestions test_parity_ironc_lsp_suggestions.c)
target_link_libraries(test_parity_ironc_lsp_suggestions iron_compiler iron_runtime unity)
add_test(NAME test_parity_ironc_lsp_suggestions COMMAND test_parity_ironc_lsp_suggestions)
set_tests_properties(test_parity_ironc_lsp_suggestions PROPERTIES
    LABELS "unit;phase-m3-invariant"
    TIMEOUT 30)

# ── Phase 4 Plan 04-02 Task 01 (EDIT-01, EDIT-06): completion classifier +
# keyword-mirror drift guard. Both tests link the completion TUs directly so
# they can exercise the internal API without booting the full ironls server.
if(IRON_BUILD_LSP)
    add_executable(test_completion_context_classify
        test_completion_context_classify.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/context_classify.c
    )
    target_include_directories(test_completion_context_classify PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_completion_context_classify
        iron_compiler iron_runtime unity)
    add_test(NAME test_completion_context_classify
        COMMAND test_completion_context_classify)
    set_tests_properties(test_completion_context_classify PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    add_executable(test_completion_keyword_mirror
        test_completion_keyword_mirror.c
    )
    target_include_directories(test_completion_keyword_mirror PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_completion_keyword_mirror
        iron_compiler iron_runtime unity)
    add_test(NAME test_completion_keyword_mirror
        COMMAND test_completion_keyword_mirror)
    set_tests_properties(test_completion_keyword_mirror PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-02 Task 02 (EDIT-01, D-01): 6-bucket builder tests.
    # Compiles the facade bucket TUs directly so the test can exercise the
    # internal API without booting ironls; links the fuzzy scorer + lexer
    # + parser + yyjson-ish deps via iron_compiler.
    add_executable(test_completion_buckets
        test_completion_buckets.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/context_classify.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/buckets.c
        # Phase 12 Plan 12-02 (KW-03): buckets.c references
        # ilsp_keyword_visible_at via emit_keywords; both buckets.c and
        # keyword_filter.c call ilsp_byte_of_line / ilsp_line_of_byte
        # for cursor (line, col) derivation.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/keyword_filter.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/fuzzy.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/visibility.c
    )
    target_include_directories(test_completion_buckets PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_completion_buckets
        iron_compiler iron_runtime unity m)
    add_test(NAME test_completion_buckets
        COMMAND test_completion_buckets)
    set_tests_properties(test_completion_buckets PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-03 Task 01 (EDIT-05, D-02): auto-import
    # additionalTextEdits builder. Fixture-driven Unity test --
    # parses small Iron sources in-process, walks the decl list for
    # top-of-file imports, and asserts insertion site / dedup / alias
    # honor / nested-path carve-out / PITFALL C error-recovery anchor
    # skip.
    add_executable(test_completion_auto_import
        test_completion_auto_import.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/auto_import.c
    )
    target_include_directories(test_completion_auto_import PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_completion_auto_import
        iron_compiler iron_runtime unity)
    add_test(NAME test_completion_auto_import
        COMMAND test_completion_auto_import)
    set_tests_properties(test_completion_auto_import PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-03 Task 02 (EDIT-04, D-15): snippet renderer.
    # Golden-string tests asserting the 5 template shapes (function /
    # method / object / match / import / enum-variant) and the LSP
    # Snippet-grammar escape logic for `$`, `}`, `\` per PITFALL D
    # (the `${USER}` variable-substitution leak).
    add_executable(test_completion_snippets
        test_completion_snippets.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/snippet.c
    )
    target_include_directories(test_completion_snippets PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_completion_snippets
        iron_compiler iron_runtime unity)
    add_test(NAME test_completion_snippets
        COMMAND test_completion_snippets)
    set_tests_properties(test_completion_snippets PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-04 Task 01 (EDIT-07, EDIT-08, D-06): code-action
    # registry + 5 P1 quickfix handler golden tests. Compiles the
    # registry TU + 5 quickfix TUs + lsp store modules directly so the
    # test can exercise the handler output shape without booting ironls.
    # Pulls in lsp store (document, line_index, utf, sha256) because
    # quickfix_missing_return derives indentation via ilsp_byte_of_line
    # and the shape tests construct real IronLsp_Document values with
    # ilsp_document_create.
    add_executable(test_codeaction_registry
        test_codeaction_registry.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/registry.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_undefined_var.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_unused_import.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_missing_return.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_type_mismatch_literal.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_redundant_cast.c
        # Phase 12 Plan 12-02 (QF-02): synthesize default init for code 264.
        # quickfix_object_no_init.c calls ilsp_facade_compile_for_nav, so
        # the test must additionally link compile.c + diagnostics.c +
        # nav/nav_common.c + nav/node_at.c + the transport + obs stack
        # (matches test_rename_prepare's link shape).
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_object_no_init.c
        # Phase 12 Plan 12-03 (QF-03): multi-edit handler for code 262.
        # Like quickfix_object_no_init.c, calls ilsp_facade_compile_for_nav
        # and re-tokenizes via iron_lex_all; same link-stack already in place.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_v3_inline_default.c
        # Phase 12 Plan 12-03 (QF-04): 2-action handler for code 238.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_readonly_write_self.c
        # Phase 12 Plan 12-03 (QF-05): 1-or-2 action handler for code 239.
        # Calls ilsp_nav_path_is_stdlib (already linked via nav_common.c).
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_readonly_calls_mutating.c
        # Phase 34 Plan 34-04 (LSP-06..09): 4 new single-action memory-model
        # quickfix handlers. test_table_sorted_asc_by_code references the
        # symbols so each TU must be compiled into this test binary.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_missing_val_var.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_forgotten_free.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_unused_var_alloc.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_borrow_raw.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_implicit_copy.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_borrow_verified.c
        # Phase 34 Plan 34-04 (LSP-10): two-action readonly-memory handler.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/quickfix_readonly_memory.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/compile.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/diagnostics.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/nav_common.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/node_at.c
        # Phase 12 Plan 12-01 (D-23): shared body-indent helper consumed
        # by quickfix_missing_return.c.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/codeaction_indent.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/span.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
        # compile.c + diagnostics.c pull in transport + obs deps.
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/json.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/writer.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/frame.c
        ${CMAKE_SOURCE_DIR}/src/lsp/obs/log.c
        ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c
    )
    set_source_files_properties(
        ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c
        PROPERTIES COMPILE_FLAGS "-Wno-error -w")
    target_include_directories(test_codeaction_registry PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_codeaction_registry
        iron_compiler iron_runtime unity)
    add_test(NAME test_codeaction_registry
        COMMAND test_codeaction_registry)
    set_tests_properties(test_codeaction_registry PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-06 Task 01 (EDIT-10, EDIT-12, D-09, D-10): rename
    # prepare + collision facade unit tests. prepare.c drives the full
    # cursor→ident→classification path (links document, compile facade,
    # nav plumbing); collision.c is a pure scope-walker (no document
    # needed), tested against hand-built Iron_Scope + Iron_Symbol values.

    add_executable(test_rename_prepare
        test_rename_prepare.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/rename/prepare.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/compile.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/span.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/diagnostics.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/nav_common.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/node_at.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
        # compile.c pulls in json + writer + frame + log; diagnostics.c
        # pulls in json. Link the full transport + obs stack.
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/json.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/writer.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/frame.c
        ${CMAKE_SOURCE_DIR}/src/lsp/obs/log.c
        ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c
    )
    target_include_directories(test_rename_prepare PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_compile_definitions(test_rename_prepare PRIVATE _GNU_SOURCE)
    target_link_libraries(test_rename_prepare
        iron_compiler iron_runtime iron_stdlib unity pthread m)
    set_source_files_properties(
        ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c
        PROPERTIES COMPILE_FLAGS "-Wno-error -w")
    add_test(NAME test_rename_prepare COMMAND test_rename_prepare)
    set_tests_properties(test_rename_prepare PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    add_executable(test_rename_collision
        test_rename_collision.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/rename/collision.c
    )
    target_include_directories(test_rename_collision PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_rename_collision
        iron_compiler iron_runtime unity)
    add_test(NAME test_rename_collision COMMAND test_rename_collision)
    set_tests_properties(test_rename_collision PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-05 Task 01 (EDIT-09, D-08): organizeImports facade
    # unit tests. Links the organize_imports facade TU directly alongside
    # the workspace-index store modules it consults (stdlib_cache for
    # classification). Uses pthread for
    # stdlib_cache's pthread_once singleton init.
    add_executable(test_organize_imports
        test_organize_imports.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/codeaction/organize_imports.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/stdlib_cache.c
    )
    target_include_directories(test_organize_imports PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_organize_imports
        iron_compiler iron_runtime unity pthread)
    target_compile_definitions(test_organize_imports PRIVATE
        IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src"
    )
    add_test(NAME test_organize_imports
        COMMAND test_organize_imports)
    set_tests_properties(test_organize_imports PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-07 Task 01 (EDIT-13, D-12) — documentHighlight.
    # Drives the classifier end-to-end through a real IronLsp_Document
    # and the compile facade (analyzer-backed — needs resolved_sym).
    # Links the full transport + observability stack because
    # ilsp_facade_compile_for_nav pulls in compile.c which pulls in
    # publishDiagnostics serialization.
    add_executable(test_document_highlight
        test_document_highlight.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/highlight.c
        # highlight.c names the declaration through ilsp_nav_decl_name_span.
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/nav_common.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/compile.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/span.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/diagnostics.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/nav/node_at.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/json.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/writer.c
        ${CMAKE_SOURCE_DIR}/src/lsp/transport/frame.c
        ${CMAKE_SOURCE_DIR}/src/lsp/obs/log.c
        ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c
    )
    target_include_directories(test_document_highlight PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_compile_definitions(test_document_highlight PRIVATE _GNU_SOURCE)
    target_link_libraries(test_document_highlight
        iron_compiler iron_runtime iron_stdlib unity pthread m)
    add_test(NAME test_document_highlight COMMAND test_document_highlight)
    set_tests_properties(test_document_highlight PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-07 Task 02 (EDIT-14, D-13) — foldingRange. Strict
    # parser-only — the facade links folding_range.c + the lsp store
    # document helpers only; NO compile.c, NO facade/diagnostics, NO
    # transport. The test fixtures include a syntactically broken
    # program to prove Iron_ErrorNode tolerance.
    add_executable(test_folding_range
        test_folding_range.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/folding_range.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
    )
    target_include_directories(test_folding_range PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_folding_range
        iron_compiler iron_runtime unity pthread m)
    add_test(NAME test_folding_range COMMAND test_folding_range)
    set_tests_properties(test_folding_range PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)

    # Phase 4 Plan 04-07 Task 03 (EDIT-15, D-14) — selectionRange.
    # Parser-only — links selection_range.c + document store only.
    # Covers 7-rung ladder construction, EOF handling, strict
    # containment invariant, Iron_ErrorNode tolerance, leaf literal
    # rung, and multiple positions in one call.
    add_executable(test_selection_range
        test_selection_range.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/selection_range.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/span.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
    )
    target_include_directories(test_selection_range PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_selection_range
        iron_compiler iron_runtime unity pthread m)
    add_test(NAME test_selection_range COMMAND test_selection_range)
    set_tests_properties(test_selection_range PROPERTIES
        LABELS "unit;phase-m3-invariant"
        TIMEOUT 30)
endif()

# ── Phase 5 Plan 05-01 (FMT-01, FMT-05, D-01, D-02) — phase-m4-invariant ──
# Compiler-side foundations: src/fmt/ library + extended printer.
# Tests for the [fmt] toml parser scaffolded in Task 1; live assertions
# land in Task 2 once src/cli/toml.c gains the section==4 branch.

add_executable(test_fmt_options_defaults test_fmt_options_defaults.c)
target_link_libraries(test_fmt_options_defaults iron_compiler iron_runtime unity)
add_test(NAME test_fmt_options_defaults COMMAND test_fmt_options_defaults)
set_tests_properties(test_fmt_options_defaults PROPERTIES
    LABELS "unit;phase-m4-invariant"
    TIMEOUT 30)

add_executable(test_fmt_format_source_unit test_fmt_format_source_unit.c)
target_link_libraries(test_fmt_format_source_unit iron_compiler iron_runtime unity)
add_test(NAME test_fmt_format_source_unit COMMAND test_fmt_format_source_unit)
set_tests_properties(test_fmt_format_source_unit PROPERTIES
    LABELS "unit;phase-m4-invariant"
    TIMEOUT 30)

add_executable(test_fmt_options_honored test_fmt_options_honored.c)
target_link_libraries(test_fmt_options_honored iron_compiler iron_runtime unity)
add_test(NAME test_fmt_options_honored COMMAND test_fmt_options_honored)
set_tests_properties(test_fmt_options_honored PROPERTIES
    LABELS "unit;phase-m4-invariant"
    TIMEOUT 30)

add_executable(test_fmt_options_parse
    test_fmt_options_parse.c
    # Phase 5 Plan 05-01 fix: pull cli/toml.c directly (not in iron_compiler lib)
    ${CMAKE_SOURCE_DIR}/src/cli/toml.c
)
target_link_libraries(test_fmt_options_parse iron_compiler iron_runtime unity)
add_test(NAME test_fmt_options_parse COMMAND test_fmt_options_parse)
set_tests_properties(test_fmt_options_parse PROPERTIES
    LABELS "unit;phase-m4-invariant"
    TIMEOUT 30)

# Phase 5 Plan 05-03 Task 2 (FMT-03, D-04, D-06) -- decl-intersection
# unit test for ilsp_facade_format_range. Drives the facade with
# synthetic IronLsp_Document fixtures and asserts the returned
# TextEdit count / ordering on 5 boundary cases.
if(IRON_BUILD_LSP)
    add_executable(test_fmt_range_locator
        test_fmt_range_locator.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/fmt/format.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/fmt/range_format.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
    )
    target_include_directories(test_fmt_range_locator PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_fmt_range_locator
        iron_compiler iron_runtime unity pthread m)
    add_test(NAME test_fmt_range_locator COMMAND test_fmt_range_locator)
    set_tests_properties(test_fmt_range_locator PROPERTIES
        LABELS "unit;phase-m4-invariant"
        TIMEOUT 30)
endif()

# Phase 5 Plan 05-04 Task 2 (FMT-04, D-05, D-06) -- on-type formatting
# block-finder + per-line indent emitter unit test for
# ilsp_facade_format_on_type. Drives the facade with 5 boundary cases
# (top-level fn, already-correct, string-literal, parse-error,
# non-brace trigger).
if(IRON_BUILD_LSP)
    add_executable(test_fmt_on_type_block_finder
        test_fmt_on_type_block_finder.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/fmt/format.c
        ${CMAKE_SOURCE_DIR}/src/lsp/facade/fmt/on_type_format.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/document.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/line_index.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/utf.c
        ${CMAKE_SOURCE_DIR}/src/lsp/store/sha256.c
    )
    target_include_directories(test_fmt_on_type_block_finder PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated
    )
    target_link_libraries(test_fmt_on_type_block_finder
        iron_compiler iron_runtime unity pthread m)
    add_test(NAME test_fmt_on_type_block_finder COMMAND test_fmt_on_type_block_finder)
    set_tests_properties(test_fmt_on_type_block_finder PROPERTIES
        LABELS "unit;phase-m4-invariant"
        TIMEOUT 30)
endif()

# ── Phase 7 Plan 07-01 Task 01 (HARD-14, D-02): crash-dump pipeline
#    Unity test. Labelled phase-m6-invariant. ─────────────────────────
if(IRON_BUILD_LSP)
    # fork() and waitpid() have no Windows equivalent; POSIX hosts only.
    if(NOT WIN32)
        add_executable(test_crash_ring_buffer
            lsp/obs/test_crash_ring_buffer.c
            ${CMAKE_SOURCE_DIR}/src/lsp/obs/crash_dump.c)
        target_include_directories(test_crash_ring_buffer PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/vendor
            ${CMAKE_BINARY_DIR}/generated)
        target_compile_definitions(test_crash_ring_buffer PRIVATE
            _GNU_SOURCE
            IRON_VERSION_STRING="${IRON_VERSION_FULL}")
        target_link_libraries(test_crash_ring_buffer
            iron_compiler iron_runtime unity pthread m)
        add_test(NAME test_crash_ring_buffer COMMAND test_crash_ring_buffer)
        set_tests_properties(test_crash_ring_buffer PROPERTIES
            LABELS "unit;phase-m6-invariant"
            TIMEOUT 60)
    endif()
endif()

# ── Phase 7 Plan 07-01 Task 02 (HARD-13, HARD-20, D-01, D-08): supervisor
#    + parent-death Unity tests. Task 01 added test_crash_ring_buffer
#    above; Task 02 adds the three tests below. ──────────────────────────
if(IRON_BUILD_LSP)
    # Test 2: parent_watch prctl (Linux-only; skipped on non-Linux).
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(test_parent_watch_prctl
            lsp/obs/test_parent_watch_prctl.c
            ${CMAKE_SOURCE_DIR}/src/lsp/obs/parent_watch.c
            ${CMAKE_SOURCE_DIR}/src/lsp/obs/log.c
            ${CMAKE_SOURCE_DIR}/src/lsp/transport/reader.c
            ${CMAKE_SOURCE_DIR}/src/lsp/transport/frame.c)
        target_include_directories(test_parent_watch_prctl PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/vendor
            ${CMAKE_BINARY_DIR}/generated)
        target_compile_definitions(test_parent_watch_prctl PRIVATE _GNU_SOURCE)
        target_link_libraries(test_parent_watch_prctl
            iron_compiler iron_runtime unity pthread m)
        add_test(NAME test_parent_watch_prctl COMMAND test_parent_watch_prctl)
        set_tests_properties(test_parent_watch_prctl PROPERTIES
            LABELS "unit;phase-m6-invariant"
            TIMEOUT 30)
    endif()

    # Test 3: supervisor backoff + 5-crash bailout (deterministic clock).
    add_executable(test_supervisor_backoff
        lsp/supervisor/test_supervisor_backoff.c
        ${CMAKE_SOURCE_DIR}/src/lsp/supervisor/supervisor.c)
    target_include_directories(test_supervisor_backoff PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/vendor
        ${CMAKE_BINARY_DIR}/generated)
    target_compile_definitions(test_supervisor_backoff PRIVATE
        _GNU_SOURCE
        ILSP_SUPERVISOR_TESTING=1)
    target_link_libraries(test_supervisor_backoff
        iron_compiler iron_runtime unity pthread m)
    add_test(NAME test_supervisor_backoff COMMAND test_supervisor_backoff)
    set_tests_properties(test_supervisor_backoff PROPERTIES
        LABELS "unit;phase-m6-invariant"
        TIMEOUT 30)

    # Test 4: supervisor proxy (byte-forwarder + synthetic showMessage).
    # POSIX pipes and fork; the Windows supervisor forwards over HANDLEs and has its own stdio smoke test.
    if(NOT WIN32)
        add_executable(test_supervisor_proxy
            lsp/supervisor/test_supervisor_proxy.c
            ${CMAKE_SOURCE_DIR}/src/lsp/supervisor/supervisor.c)
        target_include_directories(test_supervisor_proxy PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/vendor
            ${CMAKE_BINARY_DIR}/generated)
        target_compile_definitions(test_supervisor_proxy PRIVATE
            _GNU_SOURCE
            ILSP_SUPERVISOR_TESTING=1)
        target_link_libraries(test_supervisor_proxy
            iron_compiler iron_runtime unity pthread m)
        add_test(NAME test_supervisor_proxy COMMAND test_supervisor_proxy)
        set_tests_properties(test_supervisor_proxy PROPERTIES
            LABELS "unit;phase-m6-invariant"
            TIMEOUT 30)
    endif()
endif()

# ── Phase 7 Plan 07-02 Task 01 (HARD-15, D-03): RSS measurement + cap
#    Unity test. Mocks /proc/self/status + task_info via the testing
#    hooks exposed from rss.h; exercises cap-trip branch by injecting
#    a synthetic RSS reading. Labelled phase-m6-invariant. ────────────
if(IRON_BUILD_LSP)
    # Mocks /proc/self/status and task_info and _exits a child; POSIX hosts only.
    if(NOT WIN32)
        add_executable(test_rss_current_bytes
            lsp/obs/test_rss_current_bytes.c
            ${CMAKE_SOURCE_DIR}/src/lsp/obs/rss.c)
        target_include_directories(test_rss_current_bytes PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/vendor
            ${CMAKE_BINARY_DIR}/generated)
        target_compile_definitions(test_rss_current_bytes PRIVATE _GNU_SOURCE)
        target_link_libraries(test_rss_current_bytes
            iron_compiler iron_runtime unity pthread m)
        add_test(NAME test_rss_current_bytes COMMAND test_rss_current_bytes)
        set_tests_properties(test_rss_current_bytes PROPERTIES
            LABELS "unit;phase-m6-invariant"
            TIMEOUT 30)
    endif()
endif()

# ── Phase 19 plan-01: heap-tracker SAFE-01/02/05 ─────────────────────────────
# Generational pointer infrastructure runtime substrate. Both tests link
# iron_runtime (where iron_heap_track.c lives) + unity. The double-free
# panic test inside test_runtime_heap_free is TEST_IGNORE'd until Plan 19-02
# ships iron_panic_stale_pointer's body.
add_executable(test_runtime_heap_alloc test_runtime_heap_alloc.c)
target_link_libraries(test_runtime_heap_alloc iron_runtime unity)
add_test(NAME test_runtime_heap_alloc COMMAND test_runtime_heap_alloc)
set_tests_properties(test_runtime_heap_alloc PROPERTIES LABELS "unit;phase19-invariant")

add_executable(test_runtime_heap_free test_runtime_heap_free.c)
target_link_libraries(test_runtime_heap_free iron_runtime unity)
add_test(NAME test_runtime_heap_free COMMAND test_runtime_heap_free)
set_tests_properties(test_runtime_heap_free PROPERTIES LABELS "unit;phase19-invariant")

# ── Phase 19 plan-02: panic mechanism SAFE-03/04/06 ─────────────────────────
# Stale-pointer panic format + env-cached output channel + release-build
# symbol retention. Fork-per-case panic-capture pattern (POSIX). The
# release-mode sibling test compiles the same source with -DNDEBUG=1 -O2 to
# verify SAFE-04: no `--release-skip-checks` flag exists; the deref check
# and panic must survive in release-built iron_runtime.
add_executable(test_runtime_panic_stale test_runtime_panic_stale.c)
target_link_libraries(test_runtime_panic_stale iron_runtime unity)
add_test(NAME test_runtime_panic_stale COMMAND test_runtime_panic_stale)
set_tests_properties(test_runtime_panic_stale PROPERTIES
    LABELS "unit;phase19-invariant"
    TIMEOUT 30
)

# SAFE-04 release-build symbol presence — same source, Release-mode build.
add_executable(test_runtime_panic_stale_release test_runtime_panic_stale.c)
target_link_libraries(test_runtime_panic_stale_release iron_runtime unity)
target_compile_definitions(test_runtime_panic_stale_release PRIVATE NDEBUG=1)
target_compile_options(test_runtime_panic_stale_release PRIVATE -O2)
add_test(NAME test_runtime_panic_stale_release COMMAND test_runtime_panic_stale_release)
set_tests_properties(test_runtime_panic_stale_release PROPERTIES
    RUN_SERIAL TRUE
    LABELS "unit;phase19-invariant"
    TIMEOUT 30
)

# ── Phase 19 plan-03: thread-safety stress test SAFE-01/05 ───────────────────
# Counter atomicity (8 threads x 100k iterations alloc+free) + cross-thread
# free panic (fork-per-consumer SIGABRT capture) + cross-thread deref panic
# (fork-per-consumer SIGABRT capture). Mirrors the test_string_intern_race
# TSAN-gated pattern: -fsanitize=thread on Linux, FAIL_REGULAR_EXPRESSION
# converts any ThreadSanitizer warning into a test failure. POSIX-only;
# Win32 path emits TEST_IGNORE_MESSAGE.
add_executable(test_runtime_heap_concurrent test_runtime_heap_concurrent.c)
target_link_libraries(test_runtime_heap_concurrent iron_runtime unity)
# TSan/ASan coexistence: see test_string_intern_race above.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT (IRON_ENABLE_SANITIZERS AND IRON_SANITIZER STREQUAL "address"))
    target_compile_options(test_runtime_heap_concurrent PRIVATE -fsanitize=thread -g -O1)
    target_link_options(test_runtime_heap_concurrent PRIVATE -fsanitize=thread)
endif()
add_test(NAME test_runtime_heap_concurrent COMMAND test_runtime_heap_concurrent)
set_tests_properties(test_runtime_heap_concurrent PROPERTIES
    LABELS "unit;phase19-invariant;tsan"
    TIMEOUT 60
    FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer"
)

# ── Phase 20 plan-01 — checked pointer types: type-system surface ────────────
# PTR-01/11/12/13/14/15. Wave 0 RED: tests reference unallocated symbols
# (IRON_TYPE_PTR / iron_type_make_ptr / IRON_ERR_PTR_NO_ARITH /
#  Iron_TypeAnnotation.is_pointer/is_var_pointer/pointer_pointee). Build
# fails until Plan 20-01 lands the parser + analyzer + diagnostics changes.
add_executable(test_parser_ptr_type_annotation test_parser_ptr_type_annotation.c)
target_link_libraries(test_parser_ptr_type_annotation iron_compiler unity)
add_test(NAME test_parser_ptr_type_annotation COMMAND test_parser_ptr_type_annotation)
set_tests_properties(test_parser_ptr_type_annotation PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

add_executable(test_parser_amp_unary test_parser_amp_unary.c)
target_link_libraries(test_parser_amp_unary iron_compiler unity)
add_test(NAME test_parser_amp_unary COMMAND test_parser_amp_unary)
set_tests_properties(test_parser_amp_unary PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

add_executable(test_analyzer_ptr_distinct_types test_analyzer_ptr_distinct_types.c)
target_link_libraries(test_analyzer_ptr_distinct_types iron_compiler unity)
add_test(NAME test_analyzer_ptr_distinct_types COMMAND test_analyzer_ptr_distinct_types)
set_tests_properties(test_analyzer_ptr_distinct_types PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

add_executable(test_analyzer_ptr_nullability test_analyzer_ptr_nullability.c)
target_link_libraries(test_analyzer_ptr_nullability iron_compiler unity)
add_test(NAME test_analyzer_ptr_nullability COMMAND test_analyzer_ptr_nullability)
set_tests_properties(test_analyzer_ptr_nullability PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

# ── Phase 20 plan-02a — analyzer surface (PTR-06 / PTR-07 / PTR-10 compile) ──
# Wave 0 RED: tests reference unallocated symbols (Iron_FieldAccess.is_auto_deref,
# Iron_FuncDecl.takes_local_addr, iron_stack_gen, iron_check_stack_pointer_gen,
# IRON_HIR_EXPR_ADDR_OF, IRON_LIR_ADDR_OF). Build failed until Plan 20-02a Tasks
# 2-3 landed the analyzer surface; the two formerly-gated entries flipped
# GREEN once Plan 20-02b shipped HIR/LIR/codegen + runtime.
add_executable(test_analyzer_auto_deref_field test_analyzer_auto_deref_field.c)
target_link_libraries(test_analyzer_auto_deref_field iron_compiler unity)
add_test(NAME test_analyzer_auto_deref_field COMMAND test_analyzer_auto_deref_field)
set_tests_properties(test_analyzer_auto_deref_field PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

add_executable(test_analyzer_auto_address_call test_analyzer_auto_address_call.c)
target_link_libraries(test_analyzer_auto_address_call iron_compiler unity)
add_test(NAME test_analyzer_auto_address_call COMMAND test_analyzer_auto_address_call)
set_tests_properties(test_analyzer_auto_address_call PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

add_executable(test_analyzer_pointer_assignability test_analyzer_pointer_assignability.c)
target_link_libraries(test_analyzer_pointer_assignability iron_compiler unity)
add_test(NAME test_analyzer_pointer_assignability COMMAND test_analyzer_pointer_assignability)
set_tests_properties(test_analyzer_pointer_assignability PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

# Phase 20 Plan 02b — pending-LABEL dropped now that the HIR/LIR/codegen
# plumbing + runtime substrate (iron_stack_gen TLS slot,
# iron_check_stack_pointer_gen static-inline, iron_panic_stale_stack_pointer
# panic helper) have landed. These two tests now run under the default
# `ctest -L phase20-invariant` sweep alongside the other 7 Phase 20 entries
# (4 from 20-01 + 3 analyzer-pure from 20-02a) for a cumulative 9/9 GREEN.
add_executable(test_analyzer_addr_of_codegen test_analyzer_addr_of_codegen.c)
target_link_libraries(test_analyzer_addr_of_codegen iron_compiler unity)
add_test(NAME test_analyzer_addr_of_codegen COMMAND test_analyzer_addr_of_codegen)
set_tests_properties(test_analyzer_addr_of_codegen PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

# The generation table, arena segments, list pins and the stack scope
# registry: deep scopes, cross-thread checks, thread number reuse.
add_executable(test_runtime_gen_table test_runtime_gen_table.c)
target_link_libraries(test_runtime_gen_table iron_runtime unity)
add_test(NAME test_runtime_gen_table COMMAND test_runtime_gen_table)
set_tests_properties(test_runtime_gen_table PROPERTIES LABELS "unit" TIMEOUT 60)

# The holds a match arm has on the place its subject was read from (#1994):
# a release there waits for the last arm reading the value.
add_executable(test_runtime_lent_tasks test_runtime_lent_tasks.c)
target_link_libraries(test_runtime_lent_tasks iron_runtime unity)
add_test(NAME test_runtime_lent_tasks COMMAND test_runtime_lent_tasks)
set_tests_properties(test_runtime_lent_tasks PROPERTIES LABELS "unit" TIMEOUT 60)
add_executable(test_runtime_match_hold test_runtime_match_hold.c)
target_link_libraries(test_runtime_match_hold iron_runtime unity)
add_test(NAME test_runtime_match_hold COMMAND test_runtime_match_hold)
set_tests_properties(test_runtime_match_hold PROPERTIES LABELS "unit" TIMEOUT 60)

# The pin of a list while one of its elements is lent by value (#2310):
# it follows the buffer that grows and is let go by the address it was
# taken at, whatever lies there by then.
add_executable(test_runtime_grow_pin test_runtime_grow_pin.c)
target_link_libraries(test_runtime_grow_pin iron_runtime unity)
add_test(NAME test_runtime_grow_pin COMMAND test_runtime_grow_pin)
set_tests_properties(test_runtime_grow_pin PROPERTIES LABELS "unit" TIMEOUT 60)

# The lock of the runtime's own tables: it excludes, and a thread that waits
# for it sleeps (#2713).
add_executable(test_runtime_spin test_runtime_spin.c)
target_link_libraries(test_runtime_spin iron_runtime unity)
add_test(NAME test_runtime_spin COMMAND test_runtime_spin)
set_tests_properties(test_runtime_spin PROPERTIES LABELS "unit" TIMEOUT 120)

# The pins of a thread on the flag of an optional (#2336) and on an element
# of a bounded vector (#2483): when an entry is gone, which one the check
# names, the order pins are let go in, a nest deeper than the entries kept
# in place.
add_executable(test_runtime_opt_pin test_runtime_opt_pin.c)
target_link_libraries(test_runtime_opt_pin iron_runtime unity)
add_test(NAME test_runtime_opt_pin COMMAND test_runtime_opt_pin)
set_tests_properties(test_runtime_opt_pin PROPERTIES LABELS "unit" TIMEOUT 60)

# iron_thread_adopt: a foreign thread gives its stack scope number back at
# exit (#1100). Uses pthreads directly, as a native library's thread would.
if(NOT WIN32)
    add_executable(test_runtime_thread_adopt test_runtime_thread_adopt.c)
    target_link_libraries(test_runtime_thread_adopt iron_runtime unity)
    add_test(NAME test_runtime_thread_adopt COMMAND test_runtime_thread_adopt)
    set_tests_properties(test_runtime_thread_adopt PROPERTIES LABELS "unit" TIMEOUT 30)
endif()

add_executable(test_thread_adopt_failure test_thread_adopt_failure.c)
target_link_libraries(test_thread_adopt_failure iron_runtime)
add_test(NAME test_thread_adopt_failure COMMAND test_thread_adopt_failure)
set_tests_properties(test_thread_adopt_failure PROPERTIES LABELS "unit" TIMEOUT 30)

# A library loaded at run time (#1455): the guard, binding and close against a
# fake loader; supplies iron_os.c in place of its archive member. POSIX
# threads drive it; the Windows loader runs in test_windows_broker_standin.
if(NOT WIN32)
    find_package(Threads REQUIRED)
    add_executable(test_runtime_library test_runtime_library.c)
    target_link_libraries(test_runtime_library iron_runtime Threads::Threads)
    add_test(NAME test_runtime_library COMMAND test_runtime_library)
    set_tests_properties(test_runtime_library PROPERTIES LABELS "unit" TIMEOUT 300)
    add_executable(test_runtime_library_unsupported test_runtime_library_unsupported.c)
    target_link_libraries(test_runtime_library_unsupported iron_runtime)
    add_test(NAME test_runtime_library_unsupported COMMAND test_runtime_library_unsupported)
    set_tests_properties(test_runtime_library_unsupported PROPERTIES LABELS "unit" TIMEOUT 30)
endif()

add_executable(test_runtime_stack_pointer_dangling test_runtime_stack_pointer_dangling.c)
target_link_libraries(test_runtime_stack_pointer_dangling iron_runtime unity)
add_test(NAME test_runtime_stack_pointer_dangling COMMAND test_runtime_stack_pointer_dangling)
set_tests_properties(test_runtime_stack_pointer_dangling PROPERTIES
    LABELS "unit;phase20-invariant"
    TIMEOUT 30
)

# Phase 21 Plan 01 — Wave 0 RED -> GREEN
# POL-03 position locks + POL-04/05 identifier-only checks + DEFER-02 structural check
add_executable(test_heap_bad_position test_heap_bad_position.c)
target_link_libraries(test_heap_bad_position iron_compiler unity)
add_test(NAME test_heap_bad_position COMMAND test_heap_bad_position)
set_tests_properties(test_heap_bad_position PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

add_executable(test_free_leak_target_check test_free_leak_target_check.c)
target_link_libraries(test_free_leak_target_check iron_compiler unity)
add_test(NAME test_free_leak_target_check COMMAND test_free_leak_target_check)
set_tests_properties(test_free_leak_target_check PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

add_executable(test_defer_form_unsupported test_defer_form_unsupported.c)
target_link_libraries(test_defer_form_unsupported iron_compiler unity)
add_test(NAME test_defer_form_unsupported COMMAND test_defer_form_unsupported)
set_tests_properties(test_defer_form_unsupported PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

# Phase 21 Plan 02 — Wave 0 RED -> GREEN codegen migration + is_leaked
add_executable(test_heap_alloc_codegen test_heap_alloc_codegen.c)
target_link_libraries(test_heap_alloc_codegen iron_compiler unity)
add_test(NAME test_heap_alloc_codegen COMMAND test_heap_alloc_codegen)
set_tests_properties(test_heap_alloc_codegen PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

add_executable(test_leak_symbol_flag test_leak_symbol_flag.c)
target_link_libraries(test_leak_symbol_flag iron_compiler unity)
add_test(NAME test_leak_symbol_flag COMMAND test_leak_symbol_flag)
set_tests_properties(test_leak_symbol_flag PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

# Phase 21 Plan 03 — OQ-09 mechanical gate (B2 closure 2026-05-08)
# Verifies heap T(...) compiles cleanly AND rc T(...) is rejected (closed-
# policy enforcement), and that the asymmetry holds within a single function.
add_executable(test_oq09_no_promotion test_oq09_no_promotion.c)
target_link_libraries(test_oq09_no_promotion iron_compiler unity)
add_test(NAME test_oq09_no_promotion COMMAND test_oq09_no_promotion)
set_tests_properties(test_oq09_no_promotion PROPERTIES LABELS "unit;phase21-invariant" TIMEOUT 30)

# Phase 22 Plan 01 — Wave 0 RED -> GREEN (READ-02/04/05 body-violation + READ-09 §6 hints)
add_executable(test_readonly_param_mutation test_readonly_param_mutation.c)
target_link_libraries(test_readonly_param_mutation iron_compiler unity)
add_test(NAME test_readonly_param_mutation COMMAND test_readonly_param_mutation)
set_tests_properties(test_readonly_param_mutation PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

add_executable(test_readonly_io test_readonly_io.c)
target_link_libraries(test_readonly_io iron_compiler unity)
add_test(NAME test_readonly_io COMMAND test_readonly_io)
set_tests_properties(test_readonly_io PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

add_executable(test_readonly_heap_escape test_readonly_heap_escape.c)
target_link_libraries(test_readonly_heap_escape iron_compiler unity)
add_test(NAME test_readonly_heap_escape COMMAND test_readonly_heap_escape)
set_tests_properties(test_readonly_heap_escape PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

add_executable(test_readonly_body test_readonly_body.c)
target_link_libraries(test_readonly_body iron_compiler unity)
add_test(NAME test_readonly_body COMMAND test_readonly_body)
set_tests_properties(test_readonly_body PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

# Phase 22 Plan 02 — Wave 0 RED -> GREEN (READ-06 return-type whitelist + OQ-04 closure capture-purity)
add_executable(test_readonly_return_type test_readonly_return_type.c)
target_link_libraries(test_readonly_return_type iron_compiler unity)
add_test(NAME test_readonly_return_type COMMAND test_readonly_return_type)
set_tests_properties(test_readonly_return_type PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

add_executable(test_oq04_closure_readonly test_oq04_closure_readonly.c)
target_link_libraries(test_oq04_closure_readonly iron_compiler unity)
add_test(NAME test_oq04_closure_readonly COMMAND test_oq04_closure_readonly)
set_tests_properties(test_oq04_closure_readonly PROPERTIES LABELS "unit;phase22-invariant" TIMEOUT 30)

# Phase 23 VEC: bounded vector [T; <=N] type-level surface (Plan 23-01)
add_executable(test_bvec_type_assignability test_bvec_type_assignability.c)
target_link_libraries(test_bvec_type_assignability iron_compiler unity)
add_test(NAME test_bvec_type_assignability COMMAND test_bvec_type_assignability)
set_tests_properties(test_bvec_type_assignability PROPERTIES LABELS "unit;phase23-invariant" TIMEOUT 30)

add_executable(test_bvec_strict_mismatch test_bvec_strict_mismatch.c)
target_link_libraries(test_bvec_strict_mismatch iron_compiler unity)
add_test(NAME test_bvec_strict_mismatch COMMAND test_bvec_strict_mismatch)
set_tests_properties(test_bvec_strict_mismatch PROPERTIES LABELS "unit;phase23-invariant" TIMEOUT 30)

# Phase 23 VEC: bounded vector codegen + runtime bounds-check (Plan 23-02)
add_executable(test_bvec_basic test_bvec_basic.c)
target_link_libraries(test_bvec_basic iron_compiler iron_runtime unity)
add_test(NAME test_bvec_basic COMMAND test_bvec_basic)
set_tests_properties(test_bvec_basic PROPERTIES LABELS "unit;phase23-invariant" TIMEOUT 30)

add_executable(test_bvec_oob_panic test_bvec_oob_panic.c)
target_link_libraries(test_bvec_oob_panic iron_compiler iron_runtime unity)
add_test(NAME test_bvec_oob_panic COMMAND test_bvec_oob_panic)
set_tests_properties(test_bvec_oob_panic PROPERTIES LABELS "unit;phase23-invariant" TIMEOUT 30)

add_executable(test_codegen_byte_loops test_codegen_byte_loops.c)
target_link_libraries(test_codegen_byte_loops iron_compiler iron_runtime unity)
add_test(NAME test_codegen_byte_loops COMMAND test_codegen_byte_loops)
set_tests_properties(test_codegen_byte_loops PROPERTIES LABELS "unit" TIMEOUT 30)

# ── Phase 26 POL-06: rc policy refcount substrate (Plan 26-01) ───────────────
# Wave 0 RED → GREEN after Task 2 lands the iron_rc_alloc / iron_rc_retain /
# iron_rc_release implementation on Iron_RcHeader.
#
# test_rc_layout — ABI layout invariants (sizeof + offsetof) + alloc/release
#                  smoke. Locks the 16B header layout at runtime in addition
#                  to the _Static_assert at TU scope.
# test_rc_atomic_ordering — single-thread atomic ordering proof (retain
#                  monotonic, drop_fn invoked exactly once on final release,
#                  NULL drop_fn skipped cleanly).
# test_runtime_rc_concurrent — Linux+TSan 8-thread × 100k retain/release
#                  stress; SKIPs cleanly on macOS / non-TSan Linux.
add_executable(test_rc_layout test_rc_layout.c)
target_link_libraries(test_rc_layout iron_runtime unity)
add_test(NAME test_rc_layout COMMAND test_rc_layout)
set_tests_properties(test_rc_layout PROPERTIES
    LABELS "unit;phase26-invariant"
    TIMEOUT 30)

add_executable(test_rc_atomic_ordering test_rc_atomic_ordering.c)
target_link_libraries(test_rc_atomic_ordering iron_runtime unity)
add_test(NAME test_rc_atomic_ordering COMMAND test_rc_atomic_ordering)
set_tests_properties(test_rc_atomic_ordering PROPERTIES
    LABELS "unit;phase26-invariant"
    TIMEOUT 30)

add_executable(test_runtime_rc_concurrent test_runtime_rc_concurrent.c)
target_link_libraries(test_runtime_rc_concurrent iron_runtime unity)
# TSan/ASan coexistence: see test_string_intern_race above.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT (IRON_ENABLE_SANITIZERS AND IRON_SANITIZER STREQUAL "address"))
    target_compile_options(test_runtime_rc_concurrent PRIVATE -fsanitize=thread -g -O1)
    target_link_options(test_runtime_rc_concurrent PRIVATE -fsanitize=thread)
endif()
add_test(NAME test_runtime_rc_concurrent COMMAND test_runtime_rc_concurrent)
set_tests_properties(test_runtime_rc_concurrent PROPERTIES
    LABELS "unit;phase26-invariant;tsan"
    TIMEOUT 60
    FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer")

# ── Phase 26 POL-06 (Plan 26-03 Task 1): rc drop chain order codegen test ───
# Verifies emit_ensure_rc_drop trampoline synthesis + IRON_LIR_RC_ALLOC drop_fn
# wiring: type with user drop gets <TypeName>_rc_drop trampoline pointer, type
# without drop need passes NULL. Static dispatch (GA5 lock); no vtable.
add_executable(test_rc_drop_chain_order test_rc_drop_chain_order.c)
target_link_libraries(test_rc_drop_chain_order PRIVATE iron_compiler iron_runtime unity m pthread)
target_include_directories(test_rc_drop_chain_order PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/vendor)
add_test(NAME test_rc_drop_chain_order COMMAND test_rc_drop_chain_order)
set_tests_properties(test_rc_drop_chain_order PROPERTIES
    LABELS "unit;phase26-invariant"
    TIMEOUT 30)

# ── Phase 26 OQ-03 (Plan 26-03 Task 2): closure capture retain/release ──
# Verifies hir_to_lir.c IRON_HIR_EXPR_CLOSURE arm emits IRON_LIR_RC_RETAIN
# per rc-typed val capture AND emit_c.c IRON_LIR_MAKE_CLOSURE arm synthesizes
# <func_name>_env_drop companion releasing each rc env field. Major #5
# hardening: BOTH count(retain) >= 1 minimum AND count(retain) == count(release)
# 1:1 balance assertions.
add_executable(test_oq03_closure_rc_retain_release test_oq03_closure_rc_retain_release.c)
target_link_libraries(test_oq03_closure_rc_retain_release PRIVATE iron_compiler iron_runtime unity m pthread)
target_include_directories(test_oq03_closure_rc_retain_release PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/vendor)
add_test(NAME test_oq03_closure_rc_retain_release COMMAND test_oq03_closure_rc_retain_release)
set_tests_properties(test_oq03_closure_rc_retain_release PROPERTIES
    LABELS "unit;phase26-invariant"
    TIMEOUT 30)

# ── Phase 27 OQ-04 (Plan 27-03 Task 1): closure capture weak-rc retain/release ──
# Verifies hir_to_lir.c IRON_HIR_EXPR_CLOSURE arm emits IRON_LIR_WEAK_RC_RETAIN
# per weak-rc-typed val capture AND emit_c.c IRON_LIR_MAKE_CLOSURE arm
# extends the env_drop body to emit iron_weak_rc_release on each weak-rc env
# field (alongside the Phase 26 rc-side branch). Major #5 hardening (inherited
# from Phase 26): BOTH count(retain) >= 1 minimum AND
# count(release) == count(retain) + count(downgrade) balance assertions.
add_executable(test_oq04_closure_weak_rc_retain_release test_oq04_closure_weak_rc_retain_release.c)
target_link_libraries(test_oq04_closure_weak_rc_retain_release PRIVATE iron_compiler iron_runtime unity m pthread)
target_include_directories(test_oq04_closure_weak_rc_retain_release PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/vendor)
add_test(NAME test_oq04_closure_weak_rc_retain_release COMMAND test_oq04_closure_weak_rc_retain_release)
set_tests_properties(test_oq04_closure_weak_rc_retain_release PROPERTIES
    LABELS "unit;phase27-invariant"
    TIMEOUT 30)

# ── Phase 27 GA1 (Plan 27-01 Task 1): weak rc 24B header layout invariants ──
# test_weak_rc_layout — Wave 0 RED for Plan 27-01 Task 1; flips GREEN when
# Iron_RcHeader grows from 16B → 24B with weak_count at offset 16, and
# iron_rc_alloc zero-initialises the field per CONTEXT.md GA1 Pitfall 4.
add_executable(test_weak_rc_layout test_weak_rc_layout.c)
target_link_libraries(test_weak_rc_layout iron_runtime unity)
add_test(NAME test_weak_rc_layout COMMAND test_weak_rc_layout)
set_tests_properties(test_weak_rc_layout PROPERTIES
    LABELS "unit;phase27-invariant"
    TIMEOUT 30)

# ── Phase 27 GA1 (Plan 27-01 Task 2): weak rc atomic ordering invariants ───
# Exercises iron_weak_rc_retain/release + the extended iron_rc_release
# block-free guard. Single-thread proof of the deferred-free path: strong=0
# with weak alive defers block free; weak=0 with strong alive does NOT free;
# weak=0 with strong=0 completes the deferred free.
add_executable(test_weak_rc_atomic_ordering test_weak_rc_atomic_ordering.c)
target_link_libraries(test_weak_rc_atomic_ordering iron_runtime unity)
add_test(NAME test_weak_rc_atomic_ordering COMMAND test_weak_rc_atomic_ordering)
set_tests_properties(test_weak_rc_atomic_ordering PROPERTIES
    LABELS "unit;phase27-invariant"
    TIMEOUT 30)

# ── Phase 27 GA1 (Plan 27-01 Task 2): weak rc TSan concurrent stress ───────
# 8 threads × 100k iterations interleaving strong-retain/strong-release with
# weak-retain/weak-release; final counters must return to baseline. TSan-only.
# Known issue inheritance (Phase 26 Plan 03 SUMMARY #1): podman Rocky 9 may
# need libtsan.so symlink for TSan-instrumented binaries to run. SKIP on the
# non-TSan path keeps the phase27-invariant gate green.
add_executable(test_runtime_weak_rc_concurrent test_runtime_weak_rc_concurrent.c)
target_link_libraries(test_runtime_weak_rc_concurrent iron_runtime unity)
# TSan/ASan coexistence: see test_string_intern_race above.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT (IRON_ENABLE_SANITIZERS AND IRON_SANITIZER STREQUAL "address"))
    target_compile_options(test_runtime_weak_rc_concurrent PRIVATE -fsanitize=thread -g -O1)
    target_link_options(test_runtime_weak_rc_concurrent PRIVATE -fsanitize=thread)
endif()
add_test(NAME test_runtime_weak_rc_concurrent COMMAND test_runtime_weak_rc_concurrent)
set_tests_properties(test_runtime_weak_rc_concurrent PROPERTIES
    LABELS "unit;phase27-invariant;tsan"
    TIMEOUT 60
    FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer"
    SKIP_REGULAR_EXPRESSION "BAD_COMMAND")

# ── Phase 27 GA2 (Plan 27-01 Task 3): weak rc upgrade race coverage ────────
# Exercises iron_rc_downgrade + iron_rc_upgrade with the Rust Arc canonical
# CAS loop. The 4th test runs a 10000-iteration mid-destructor race using
# 2 pthread workers (drop-last-strong vs. attempt-upgrade) and asserts the
# CAS protocol prevents UAF on the upgrade path. NULL discipline + success
# path + post-strong-drop NULL covered by the first 3 tests.
add_executable(test_weak_rc_upgrade_race test_weak_rc_upgrade_race.c)
target_link_libraries(test_weak_rc_upgrade_race iron_runtime unity pthread)
add_test(NAME test_weak_rc_upgrade_race COMMAND test_weak_rc_upgrade_race)
set_tests_properties(test_weak_rc_upgrade_race PROPERTIES
    LABELS "unit;phase27-invariant"
    TIMEOUT 60)
# The same on one processor (#1825): there the thread that runs first
# finishes before the other starts, which no run on several processors
# shows. The test asserted an outcome of the race and failed here.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME test_weak_rc_upgrade_race_one_processor COMMAND test_weak_rc_upgrade_race)
    set_tests_properties(test_weak_rc_upgrade_race_one_processor PROPERTIES
        LABELS "unit;phase27-invariant"
        ENVIRONMENT "IRON_TEST_ONE_PROCESSOR=1"
        TIMEOUT 60)
endif()

# ── Phase 29 Plan 04 (OPT-08 input): opt-in rc-op counter ──────────────────
# iron_rc.c carries an IRON_RC_COUNT-guarded pair of _Atomic uint64_t counters
# that increment inside iron_rc_retain / iron_rc_release. The macro is OFF by
# default so normal builds (and the deterministic phase-invariant test counts)
# are unaffected.
#
# To exercise the ON path, this test compiles its OWN instrumented copy of
# iron_rc.c WITH -DIRON_RC_COUNT (target_compile_definitions reaches that TU
# because it is part of THIS executable's source list). The iron_runtime static
# archive is still linked for iron_runtime_init / iron_oom_abort / the atomic
# substrate, but its own (un-instrumented) iron_rc.o member is NOT pulled — the
# test object already resolves every iron_rc_* symbol, so the archive member
# stays dormant (standard static-archive symbol-resolution rule). The result:
# exactly one definition of the rc API, built with the counter ON. This is the
# verified data source the deferred OPT-08 `arc`-policy benchmark (OQ-07) reads.
add_executable(test_rc_op_counter
    test_rc_op_counter.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_rc.c)
target_link_libraries(test_rc_op_counter iron_runtime unity)
target_compile_definitions(test_rc_op_counter PRIVATE IRON_RC_COUNT)
add_test(NAME test_rc_op_counter COMMAND test_rc_op_counter)
set_tests_properties(test_rc_op_counter PROPERTIES
    LABELS "unit;phase29-invariant"
    TIMEOUT 30)

# ── Phase 30 OPT-08 input: opt-in generation-check counter ──────────────────
# iron_gencheck_count.c carries three IRON_GENCHECK_COUNT-guarded _Atomic
# uint64_t counters (heap/stack/arena) bumped inside the static-inline
# iron_check_*_pointer_gen guards in iron_runtime.h. The macro is OFF by default
# so normal builds (and the deterministic phase-invariant test counts) are
# unaffected. To exercise the ON path, this test compiles its OWN instrumented
# copy of iron_gencheck_count.c WITH -DIRON_GENCHECK_COUNT and includes the
# header with the macro defined so the inline bumps fire (its own TU resolves
# every iron_gencheck_* symbol, so the iron_runtime archive's un-instrumented
# member stays dormant — standard static-archive symbol-resolution rule). This
# is the verified data source the deferred OPT-08 elision-rate report (Phase 36)
# reads. Mirrors the Phase 29 test_rc_op_counter wiring.
add_executable(test_gencheck_counter
    test_gencheck_counter.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_gencheck_count.c)
target_link_libraries(test_gencheck_counter iron_runtime unity)
target_compile_definitions(test_gencheck_counter PRIVATE IRON_GENCHECK_COUNT)
add_test(NAME test_gencheck_counter COMMAND test_gencheck_counter)
set_tests_properties(test_gencheck_counter PROPERTIES
    LABELS "unit;phase30-invariant"
    TIMEOUT 30)

# ── Phase 31 Plan 31-01 (DBG-01/02/03/04): debug allocator + leak detection ──
# The debug allocator (poison-on-free, intrusive leak registry + atexit dump,
# double-free both-sites report) lives behind -DIRON_DEBUG_ALLOCATOR in
# src/runtime/iron_heap_track.c (+ iron_panic.c for iron_panic_double_free,
# + iron_string.c for the atexit(iron_leak_dump) registration in
# iron_runtime_init). The macro is OFF by default so the iron_runtime archive
# is compiled with the 16B release header.
#
# To exercise the ON path, these two tests compile their OWN copies of those
# three runtime TUs WITH -DIRON_DEBUG_ALLOCATOR (target_compile_definitions
# reaches them because they are part of THIS executable's source list, which
# turns the 64B debug header ON in the test TU). The iron_runtime archive is
# still linked for the rest of the runtime substrate (threads/net/oom/arena/
# atomics); its own un-instrumented iron_heap_track.o / iron_panic.o /
# iron_string.o members stay dormant because the listed TUs already resolve
# every symbol they define (standard static-archive symbol-resolution rule).
# Mirrors the Phase 29 test_rc_op_counter / Phase 30 test_gencheck_counter
# recompile-with-define wiring.
set(PHASE31_DEBUG_ALLOC_SRCS
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_heap_track.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_panic.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_string.c)

add_executable(test_debug_allocator
    test_debug_allocator.c
    ${PHASE31_DEBUG_ALLOC_SRCS})
target_link_libraries(test_debug_allocator iron_runtime unity)
target_compile_definitions(test_debug_allocator PRIVATE IRON_DEBUG_ALLOCATOR _GNU_SOURCE)
add_test(NAME test_debug_allocator COMMAND test_debug_allocator)
set_tests_properties(test_debug_allocator PROPERTIES
    LABELS "unit;phase31-invariant"
    TIMEOUT 30)

add_executable(test_double_free
    test_double_free.c
    ${PHASE31_DEBUG_ALLOC_SRCS})
target_link_libraries(test_double_free iron_runtime unity)
target_compile_definitions(test_double_free PRIVATE IRON_DEBUG_ALLOCATOR _GNU_SOURCE)
add_test(NAME test_double_free COMMAND test_double_free)
set_tests_properties(test_double_free PROPERTIES
    LABELS "unit;phase31-invariant"
    TIMEOUT 30)

# ── Phase 31 Plan 31-03 (DBG-07): release-build opt-in leak check ───────────
# IRON_LEAK_CHECK is the RELEASE escape hatch: the 16B release IronAllocHdr has
# no registry slots, so iron_leakcheck.c tracks live allocations in a side-table
# keyed by the user pointer, armed only when IRON_LEAK_CHECK=1 (read once at
# init). This test exercises the RELEASE path — it is compiled WITHOUT
# IRON_DEBUG_ALLOCATOR and lists iron_leakcheck.c + iron_heap_track.c +
# iron_string.c + iron_panic.c directly so its own (release) copies of those
# TUs resolve every symbol, leaving the iron_runtime archive members dormant
# (standard static-archive symbol-resolution rule). _GNU_SOURCE is needed for
# setenv/unsetenv in the env-on/off fork children. Covers env-on dump,
# env-off silent, and no-poison-in-release.
add_executable(test_leakcheck_release
    test_leakcheck_release.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_leakcheck.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_heap_track.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_string.c
    ${CMAKE_SOURCE_DIR}/src/runtime/iron_panic.c)
target_link_libraries(test_leakcheck_release iron_runtime unity)
target_compile_definitions(test_leakcheck_release PRIVATE _GNU_SOURCE)
add_test(NAME test_leakcheck_release COMMAND test_leakcheck_release)
set_tests_properties(test_leakcheck_release PROPERTIES
    LABELS "unit;phase31-invariant"
    TIMEOUT 30)

# ── Phase 28 GA1 (Plan 28-01 Task 1): arena runtime Wave 0 RED unit tests ───
# Three Unity tests written AGAINST the not-yet-existing arena runtime API
# (src/runtime/iron_arena_rt.{c,h}) + the arena-aware deref guard
# iron_check_arena_pointer_gen (static-inline in iron_runtime.h). They are the
# TDD RED anchor for Phase 28; Plan 28-02 lands the header + impl and flips
# them GREEN.
#
# Plan 28-02 landed src/runtime/iron_arena_rt.{c,h} + iron_check_arena_pointer_gen,
# so the Wave 0 header-existence guard is removed and these three tests are now
# an unconditional phase28-invariant gate.
#   test_arena_layout            — ABI lock mirror (IronArenaAllocHdr 16B + Iron_ArenaSave)
#   test_arena_rt                — happy-path bump/reset/save/restore + threadsafe variant
#   test_arena_gen_invalidation  — headline soundness: deref after reset/restore panics
add_executable(test_arena_layout test_arena_layout.c)
target_link_libraries(test_arena_layout iron_runtime unity)
add_test(NAME test_arena_layout COMMAND test_arena_layout)
set_tests_properties(test_arena_layout PROPERTIES
    LABELS "unit;phase28-invariant"
    TIMEOUT 30)

add_executable(test_arena_rt test_arena_rt.c)
target_link_libraries(test_arena_rt iron_runtime unity)
add_test(NAME test_arena_rt COMMAND test_arena_rt)
set_tests_properties(test_arena_rt PROPERTIES
    LABELS "unit;phase28-invariant"
    TIMEOUT 30)

add_executable(test_arena_gen_invalidation test_arena_gen_invalidation.c)
target_link_libraries(test_arena_gen_invalidation iron_runtime unity)
add_test(NAME test_arena_gen_invalidation COMMAND test_arena_gen_invalidation)
set_tests_properties(test_arena_gen_invalidation PROPERTIES
    LABELS "unit;phase28-invariant"
    TIMEOUT 30)

# Phase 33 Wave 0 RED anchors (OQ-01 generic constraints + STDLIB-02 element
# destructors). Both are intentionally RED placeholders (TEST_FAIL bodies) that
# compile + link clean today; their bodies become real assertions in Wave 2
# (Hashable resolution) and Wave 4 (container element-destructor codegen).
add_executable(test_constraints test_constraints.c)
target_link_libraries(test_constraints iron_compiler unity)
add_test(NAME test_constraints COMMAND test_constraints)
set_tests_properties(test_constraints PROPERTIES
    LABELS "unit;phase33-invariant"
    TIMEOUT 30)

add_executable(test_container_drop test_container_drop.c)
target_link_libraries(test_container_drop iron_compiler iron_runtime unity m pthread)
add_test(NAME test_container_drop COMMAND test_container_drop)
set_tests_properties(test_container_drop PROPERTIES
    LABELS "unit;phase33-invariant"
    TIMEOUT 30)

# ── Detector-probe tests vs sanitizer builds ─────────────────────────────────
# These rows validate Iron's OWN memory-error machinery: they deliberately
# double-free, leak, dereference stale pointers, or bound resident memory to
# prove the runtime's detectors fire. Under a global ASan/UBSan build the
# sanitizer's interposed allocator sees those same operations first (aborting,
# reporting leaks, or defeating the runtime's header heuristics), so the rows
# fail or hang by construction, not by regression. They remain fully exercised
# by every uninstrumented job; skip them when sanitizers are on. Out of memory
# probes do not belong here: a probe that needs malloc to return NULL sets
# allocator_may_return_null in its own __asan_default_options and
# __tsan_default_options, as test_runtime_hash does (#1527).
if(IRON_ENABLE_SANITIZERS)
    set_tests_properties(
        test_arena_scoping_stress
        test_runtime_heap_free
        test_runtime_panic_stale
        test_runtime_panic_stale_release
        test_runtime_heap_concurrent
        test_leakcheck_release
        PROPERTIES DISABLED TRUE)
endif()

# `//` comments, Go style documentation, directives, compiler hints and
# `fmt --migrate-comments` (manual section 1.2).
add_executable(test_comments test_comments.c)
target_link_libraries(test_comments iron_compiler unity)
add_test(NAME test_comments COMMAND test_comments)
set_tests_properties(test_comments PROPERTIES LABELS "unit")

# The decoders and encoders of the compress module on archives changed at
# random, with fixed seeds (#2694): tests/fuzz/compress/fuzz_compress.c
# built without libFuzzer. Every input is decoded whole, through a reader
# in pieces and by lines, the three must agree, and the input compressed
# as data must read back. The sanitizer builds run it instrumented.
if(NOT IRON_ENABLE_FUZZING)
    add_executable(test_compress_fuzz ${CMAKE_SOURCE_DIR}/tests/fuzz/compress/fuzz_compress.c)
    target_compile_definitions(test_compress_fuzz PRIVATE IRON_FUZZ_STANDALONE)
    target_link_libraries(test_compress_fuzz iron_compress iron_runtime)
    foreach(_fmt zstd gzip lz4)
        add_test(NAME compress_fuzz_${_fmt}
            COMMAND test_compress_fuzz ${_fmt} 6000 1
                ${CMAKE_SOURCE_DIR}/tests/integration/compress/fixtures)
        set_tests_properties(compress_fuzz_${_fmt} PROPERTIES
            LABELS "unit;stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "compress fuzz OK")
    endforeach()
endif()

# The engine of the regex module on patterns made at random (#3291):
# tests/fuzz/regex/fuzz_regex.c built without libFuzzer. The sanitizer
# builds run it instrumented.
if(NOT IRON_ENABLE_FUZZING)
    add_executable(test_regex_fuzz ${CMAKE_SOURCE_DIR}/tests/fuzz/regex/fuzz_regex.c)
    target_compile_definitions(test_regex_fuzz PRIVATE IRON_FUZZ_STANDALONE)
    target_link_libraries(test_regex_fuzz iron_regex iron_runtime)
    add_test(NAME regex_fuzz COMMAND test_regex_fuzz 400000 1)
    # The same with so little memory for the states of the automaton that it
    # runs out of them all the time.
    add_executable(test_regex_fuzz_small ${CMAKE_SOURCE_DIR}/tests/fuzz/regex/fuzz_regex.c
        ${CMAKE_SOURCE_DIR}/src/stdlib/iron_regex.c)
    target_include_directories(test_regex_fuzz_small PRIVATE ${CMAKE_SOURCE_DIR}/src/vendor)
    target_compile_definitions(test_regex_fuzz_small PRIVATE IRON_FUZZ_STANDALONE RX_DFA_BYTES=6000 RX_SAMPLE=24)
    target_link_libraries(test_regex_fuzz_small iron_runtime)
    add_test(NAME regex_fuzz_small COMMAND test_regex_fuzz_small 200000 2)
    # And with the search for literals of a processor without AVX2.
    set_tests_properties(regex_fuzz_small PROPERTIES ENVIRONMENT "IRON_CPU=baseline")
    set_tests_properties(regex_fuzz regex_fuzz_small PROPERTIES
        LABELS "unit;stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "regex fuzz OK")
endif()

# The unit tests that also hold an upper limit on a measured time (a timed
# wait that returns no later than so many milliseconds). The limit holds on
# an idle machine only, so the suite does not assert it (#1825): these rows
# run the same programs with IRON_PERF_ASSERT=1, by hand
# (scripts/perf_manual.sh).
foreach(_perf_unit test_runtime_deadline test_runtime_elastic_pool
                   test_stdlib_net_dns test_stdlib_net_udp test_stdlib_net_tcp)
    if(TARGET ${_perf_unit})
        iron_perf_manual_test(perf_${_perf_unit} LABELS unit COMMAND ${_perf_unit})
    endif()
endforeach()
