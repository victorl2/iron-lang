cmake_minimum_required(VERSION 3.25)

# Iron is built with the toolchain it pins; this picks the C compiler and
# has to come before project().
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PinnedToolchain.cmake")

project(iron VERSION 10.0.0 LANGUAGES C)

include(cmake/IronVersion.cmake)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")
configure_file(cmake/version_json.h.in generated/version_json.h @ONLY)
include_directories("${CMAKE_BINARY_DIR}/generated")
set_source_files_properties(src/analyzer/borrow_cache.c PROPERTIES
    COMPILE_DEFINITIONS "IRON_VERSION_STRING=\"${IRON_VERSION_FULL}\"")

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(IRON_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer (requires Debug build)" OFF)
option(IRON_ENABLE_FUZZING "Build libFuzzer fuzz targets (requires clang)" OFF)
option(IRON_ENABLE_COVERAGE "Build with llvm-cov instrumentation (requires clang)" OFF)

# Phase 35 MIG-08: archived v3 integration corpus opt-in. Default OFF so the
# v3 fixtures (now under tests/integration/v3-archive/) do NOT run on default
# ctest invocations. Set ON for archeological diffs against v3-era compiler
# behavior; v3 fixtures are NOT expected to pass under the v4 compiler. The
# gated add_subdirectory(v3-archive) lives in tests/integration/CMakeLists.txt.
option(IRON_RUN_ARCHIVED_V3_CORPUS "Run archived v3 integration corpus (opt-in; off by default)" OFF)

# Phase 7 Plan 07-03 (HARD-17, D-05) -- IRON_SANITIZER selector.
# When IRON_ENABLE_SANITIZERS=ON, this selects which sanitizer flavour to use:
#   address  -- AddressSanitizer + UndefinedBehaviorSanitizer (existing default)
#   thread   -- ThreadSanitizer (TSAN) for the Phase 7 race-detection CI job
# TSAN and ASan/UBSan are compile-time mutually exclusive (shadow memory layout
# conflicts), so they MUST be separate build directories; the selector picks
# one flavour per IRON_ENABLE_SANITIZERS=ON build. TSAN is further excluded
# from IRON_ENABLE_FUZZING (libFuzzer + TSAN unsupported by clang -- libFuzzer
# already ships -fsanitize=fuzzer,address,undefined coverage instrumentation;
# adding -fsanitize=thread produces incompatible shadow-memory layouts). See
# .planning/phases/07-m6-production-hardening/07-RESEARCH.md §"TSAN + libFuzzer
# incompatibility" for verified clang-docs citations.
set(IRON_SANITIZER "address" CACHE STRING
    "Sanitizer flavour when IRON_ENABLE_SANITIZERS=ON: 'address' (ASan+UBSan, default) or 'thread' (TSAN).")
set_property(CACHE IRON_SANITIZER PROPERTY STRINGS address thread)

# Three-way mutex: at most one of SANITIZERS / FUZZING / COVERAGE may be ON.
# llvm-cov and libFuzzer profile formats conflict; sanitizer instrumentation
# distorts coverage line counts and fuzzer coverage metrics. Use separate
# build directories for each purpose. Evaluated BEFORE the per-option clang
# checks below so the fail-fast happens regardless of compiler detection.
if(IRON_ENABLE_COVERAGE AND IRON_ENABLE_FUZZING)
    message(FATAL_ERROR
        "IRON_ENABLE_COVERAGE and IRON_ENABLE_FUZZING are mutually exclusive "
        "(llvm-cov profile format conflicts with libFuzzer's coverage "
        "instrumentation). Use separate build directories.")
endif()
if(IRON_ENABLE_COVERAGE AND IRON_ENABLE_SANITIZERS)
    message(FATAL_ERROR
        "IRON_ENABLE_COVERAGE and IRON_ENABLE_SANITIZERS are mutually exclusive "
        "(ASan/UBSan instrumentation distorts llvm-cov line/branch counts). "
        "Use separate build directories.")
endif()
if(IRON_ENABLE_FUZZING AND IRON_ENABLE_SANITIZERS)
    # Phase 7 Plan 07-03 (HARD-17, D-05) extension: the message now names
    # `thread` explicitly so `-DIRON_SANITIZER=thread -DIRON_ENABLE_FUZZING=ON`
    # fails fast with a grep-matchable "thread" + "fuzzing" diagnostic.
    message(FATAL_ERROR
        "IRON_ENABLE_FUZZING and IRON_ENABLE_SANITIZERS (both 'address' and "
        "'thread' flavours) are mutually exclusive: libFuzzer ships its own "
        "sanitizer-equivalent instrumentation via -fsanitize=fuzzer,address,"
        "undefined, and thread sanitizer (TSAN) is incompatible with "
        "libFuzzer per clang docs. Use separate build directories.")
endif()

# Phase 7 Plan 07-03 (HARD-17, D-05) -- validate IRON_SANITIZER value and
# enforce TSAN-vs-fuzzing exclusion. The IRON_SANITIZER value is only
# meaningful when IRON_ENABLE_SANITIZERS=ON, but we validate early so that
# typos like -DIRON_SANITIZER=memory fail fast with a clear diagnostic.
if(IRON_ENABLE_SANITIZERS)
    if(NOT IRON_SANITIZER MATCHES "^(address|thread)$")
        message(FATAL_ERROR
            "IRON_SANITIZER must be 'address' or 'thread'; got '${IRON_SANITIZER}'. "
            "Allowed values: address (ASan+UBSan, default), thread (TSAN).")
    endif()
    if(IRON_SANITIZER STREQUAL "thread" AND IRON_ENABLE_FUZZING)
        # Belt-and-braces: the IRON_ENABLE_FUZZING + IRON_ENABLE_SANITIZERS
        # mutex above already catches this, but we surface a TSAN-specific
        # message so future maintainers understand why these can't combine.
        message(FATAL_ERROR
            "IRON_SANITIZER=thread is incompatible with IRON_ENABLE_FUZZING=ON "
            "(libFuzzer + TSAN unsupported by clang -- libFuzzer embeds "
            "-fsanitize=fuzzer,address,undefined and TSAN's shadow memory "
            "layout conflicts with ASan's). Use separate build directories.")
    endif()
endif()

if(WIN32)
    # The UCRT marks strcpy/fopen/getenv as deprecated (C4996) for every
    # compiler, clang included; the call sites are bounded. Keep the warning
    # level and -Werror of the compiler branch below.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
    # libm lives in the UCRT and threads come from util/pthread_compat.h, so
    # the `m` and `pthread` that test targets link on every platform are
    # empty here rather than missing m.lib / pthread.lib.
    add_library(m INTERFACE)
    add_library(pthread INTERFACE)
endif()
if(MSVC)
    add_compile_options(/W3 /WX)
    # Silence POSIX-deprecation warnings (C4996) for getenv, strdup, strerror,
    # strcpy, getcwd, etc. — these are used in cross-platform code in src/project/
    # and src/cli/toml.c and are already bounded-safe at the call site. Without
    # this define the /WX flag turns C4996 into an error and blocks the MSVC
    # build. Scoped to MSVC only so clang/gcc strictness is unchanged.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    add_compile_options(-Wall -Wextra -Werror -Wpedantic -Werror=switch-enum)
    # GCC's -Wtype-limits / -Wunused-value fire inside stb_ds.h macro expansions
    # (e.g. `stbds_arrcap(a) < (size_t)(n)` when n is a literal 0). Clang does
    # not warn on these. Scope-disable to unblock the Linux GCC build without
    # relaxing real-code warnings.
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        add_compile_options(
            -Wno-type-limits -Wno-unused-value -Wno-format-truncation
            -Wno-unused-but-set-variable
            # F10 Phase 8 rebase: GCC's -Wmisleading-indentation fires on
            # inline `case IRON_NODE_FOO: { ... } for (...) PUSH(x); break; }`
            # patterns in src/lsp/facade/nav/*.c and src/lsp/facade/edit/rename/
            # that clang accepts. These are not real bugs (the braces delimit
            # the case body correctly); Phase 9 AST-* can reformat at leisure.
            -Wno-misleading-indentation
        )
    endif()
    if(IRON_ENABLE_SANITIZERS)
        # Probe an executable at configure time. Compilers can accept the
        # instrumentation flag while their matching runtime archive is absent;
        # without this check that only surfaces after a long build at the first
        # link step (the former iron-lsp-build container failure mode).
        include(CheckCSourceCompiles)
        if(IRON_SANITIZER STREQUAL "thread")
            set(_iron_sanitizer_flags "-fsanitize=thread")
            set(_iron_sanitizer_probe IRON_TSAN_RUNTIME_LINKS)
            set(_iron_sanitizer_name "ThreadSanitizer")
        else()
            set(_iron_sanitizer_flags "-fsanitize=address,undefined")
            set(_iron_sanitizer_probe IRON_ASAN_UBSAN_RUNTIMES_LINK)
            set(_iron_sanitizer_name "AddressSanitizer/UndefinedBehaviorSanitizer")
        endif()
        set(_iron_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
        set(_iron_saved_required_link_options "${CMAKE_REQUIRED_LINK_OPTIONS}")
        set(CMAKE_REQUIRED_FLAGS
            "${CMAKE_REQUIRED_FLAGS} ${_iron_sanitizer_flags}")
        set(CMAKE_REQUIRED_LINK_OPTIONS "${_iron_sanitizer_flags}")
        unset(${_iron_sanitizer_probe} CACHE)
        check_c_source_compiles(
            "int main(void) { volatile int value = 0; return value; }"
            ${_iron_sanitizer_probe})
        set(CMAKE_REQUIRED_FLAGS "${_iron_saved_required_flags}")
        set(CMAKE_REQUIRED_LINK_OPTIONS "${_iron_saved_required_link_options}")
        if(NOT ${_iron_sanitizer_probe})
            message(FATAL_ERROR
                "Iron: ${_iron_sanitizer_name} was requested, but "
                "${CMAKE_C_COMPILER} cannot link its runtime. Install the "
                "sanitizer runtimes matching this compiler (Ubuntu/Debian "
                "Clang: libclang-rt-dev or libclang-rt-<version>-dev), or "
                "select a complete LLVM toolchain with -DCMAKE_C_COMPILER=clang.")
        endif()
        message(STATUS
            "Iron: ${_iron_sanitizer_name} runtime link probe passed")
        unset(_iron_sanitizer_flags)
        unset(_iron_sanitizer_probe)
        unset(_iron_sanitizer_name)
        unset(_iron_saved_required_flags)
        unset(_iron_saved_required_link_options)

        # Phase 7 Plan 07-03 (HARD-17, D-05) -- IRON_SANITIZER selector drives
        # which sanitizer flavour is installed. The IRON_SANITIZER value was
        # already validated against address|thread above; this block just maps
        # it to the corresponding clang flags.
        if(IRON_SANITIZER STREQUAL "thread")
            # TSAN needs -g for source-level race reports; -fno-omit-frame-pointer
            # keeps stack traces readable. Phase 7 invariant: zero
            # `WARNING: ThreadSanitizer:` lines in the 2-worker mini-soak stderr.
            add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
            add_link_options(-fsanitize=thread)
            message(STATUS "Iron: ThreadSanitizer ON (IRON_SANITIZER=thread)")
        else()
            # address|default: existing ASan+UBSan behaviour preserved
            # byte-for-byte from pre-Phase-7 CMakeLists.txt so all existing
            # sanitizer-based ctest invariants remain green.
            add_compile_options(-fsanitize=address,undefined)
            add_link_options(-fsanitize=address,undefined)
        endif()
    endif()
    if(IRON_ENABLE_FUZZING)
        if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
            message(FATAL_ERROR
                "IRON_ENABLE_FUZZING=ON requires clang (-fsanitize=fuzzer is a "
                "clang-only feature). Re-configure with -DCMAKE_C_COMPILER=clang. "
                "Linux: sudo apt-get install clang. macOS: clang ships with Xcode CLT.")
        endif()
    endif()
    if(IRON_ENABLE_COVERAGE)
        # Accept both "Clang" (upstream/Linux) and "AppleClang" (macOS Xcode CLT)
        # — both ship the -fprofile-instr-generate / -fcoverage-mapping pair and
        # llvm-profdata/llvm-cov tooling. GCC's gcov format is intentionally
        # rejected: llvm-cov cannot consume it.
        if(NOT (CMAKE_C_COMPILER_ID STREQUAL "Clang" OR CMAKE_C_COMPILER_ID STREQUAL "AppleClang"))
            message(FATAL_ERROR
                "IRON_ENABLE_COVERAGE=ON requires clang "
                "(-fprofile-instr-generate -fcoverage-mapping are clang-only). "
                "Re-configure with -DCMAKE_C_COMPILER=clang. "
                "Linux: sudo apt-get install clang. macOS: clang ships with Xcode CLT.")
        endif()
        add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
        add_link_options(-fprofile-instr-generate -fcoverage-mapping)
        message(STATUS "Iron: coverage instrumentation ON (clang llvm-cov)")
    endif()
endif()

# ── Unity test framework ────────────────────────────────────────────────────
include(FetchContent)
FetchContent_Declare(
    unity
    # Unity v2.6.1, fetched without an interactive Git credential prompt.
    URL https://codeload.github.com/ThrowTheSwitch/Unity/tar.gz/cbcd08fa7de711053a3deec6339ee89cad5d2697
    URL_HASH SHA256=a197ea06556f524e378861e503fcfe2fe040447c7b90540ad86b653b13245ae4
)
FetchContent_MakeAvailable(unity)
# Enable double-precision float assertions for all Unity test targets
target_compile_definitions(unity PUBLIC UNITY_INCLUDE_DOUBLE)
# Without this Unity includes <stdnoreturn.h> under clang on Windows, whose
# `noreturn` macro breaks every later __attribute__((noreturn)) and the
# UCRT's __declspec(noreturn).
target_compile_definitions(unity PUBLIC UNITY_NORETURN=_Noreturn)
# Tests include "support/posix_test.h" for the POSIX surface on Windows.
include_directories(${CMAKE_SOURCE_DIR}/tests)
if(WIN32)
    # IRON_TEST_TMP (tests/support/posix_test.h) replaces /tmp in tests.
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test-tmp")
    add_compile_definitions(IRON_TEST_TMP="${CMAKE_BINARY_DIR}/test-tmp")
endif()
# Unity is a third-party library — don't apply our /W3 /WX strictness to it.
# On MSVC, Unity's own source emits C4996 (POSIX deprecation) and C5045
# (Spectre mitigation hints) which our global /WX would promote to errors.
# Drop the strictness locally for the Unity target only.
if(MSVC)
    target_compile_options(unity PRIVATE /W0 /wd4996 /wd5045)
endif()

# ── iron_runtime static library ────────────────────────────────────────────
# stb_ds_impl.c lives here so runtime tests can link without iron_compiler.
add_library(iron_runtime STATIC
    src/util/stb_ds_impl.c
    src/runtime/iron_string.c
    src/runtime/iron_fmt.c
    src/runtime/iron_rc.c
    src/runtime/iron_builtins.c
    src/runtime/iron_threads.c
    src/runtime/iron_collections.c
    src/runtime/iron_net_init.c
    src/runtime/iron_oom.c
    src/runtime/iron_os.c
    src/runtime/iron_heap_track.c
    src/runtime/iron_panic.c
    src/runtime/iron_arena_rt.c
    src/runtime/iron_gencheck_count.c
    src/runtime/iron_leakcheck.c
)
target_include_directories(iron_runtime PUBLIC src src/vendor)
# Without optimization the analyzer's frames are several times larger, and
# the language server's threads, which this library starts, overflowed
# their 8 MB on an expression a release build handles
# (tests/lsp/smoke: test_deep_expression_analyzed). Such a build gets the
# stack the compiler's own thread has. See IRON_THREAD_STACK_SIZE.
target_compile_definitions(iron_runtime PRIVATE
    $<$<OR:$<CONFIG:Debug>,$<STREQUAL:$<CONFIG>,>>:IRON_UNOPTIMIZED_BUILD=1>)
if(NOT WIN32)
  target_link_libraries(iron_runtime pthread)
else()
  # ws2_32 needed for WSAStartup/WSACleanup/socket() in iron_net_init.c
  target_link_libraries(iron_runtime ws2_32)
endif()

# ── iron_compiler static library ───────────────────────────────────────────
# NOTE: More source files will be added in later plans.
add_library(iron_compiler STATIC
    src/util/io_record.c
    src/util/arena.c
    src/util/strbuf.c
    src/util/name_index.c
    src/diagnostics/diagnostics.c
    src/lexer/lexer.c
    src/parser/ast.c
    src/parser/parser.c
    src/parser/decl_text.c
    src/parser/printer.c
    src/analyzer/types.c
    src/analyzer/scope.c
    src/analyzer/resolve.c
    src/analyzer/library.c
    src/analyzer/typecheck.c
    src/analyzer/typo_candidate.c
    src/analyzer/stdlib_prepend.c
    src/analyzer/ml_prune.c
    src/analyzer/int_convert.c
    src/analyzer/stdlib_private.c
    src/analyzer/stdlib_reach.c
    src/analyzer/check_ifaces.c
    src/analyzer/check_reuse.c
    src/cli/iron_import_detect.c
    src/analyzer/escape.c
    src/analyzer/capture.c
    src/analyzer/concurrency.c
    src/analyzer/guard_rules.c
    src/analyzer/web_await_check.c
    src/analyzer/web_top_level_loader_check.c
    src/analyzer/init_check.c
    src/analyzer/take_check.c
    src/analyzer/must_end.c
    src/analyzer/match_value.c
    src/analyzer/global_order.c
    src/analyzer/list_ownership.c
    src/analyzer/view_check.c
    src/analyzer/borrow_config.c
    src/analyzer/borrow.c
    src/analyzer/borrow_raw.c
    src/analyzer/borrow_flow.c
    src/analyzer/borrow_empty.c
    src/analyzer/borrow_conditions.c
    src/analyzer/borrow_consume.c
    src/analyzer/borrow_rc.c
    src/analyzer/borrow_places.c
    src/analyzer/borrow_loans.c
    src/analyzer/borrow_structural.c
    src/analyzer/borrow_stretch.c
    src/analyzer/borrow_sure.c
    src/analyzer/borrow_operands.c
    src/analyzer/borrow_runs.c
    src/analyzer/borrow_origins.c
    src/analyzer/thread_safety.c
    src/analyzer/borrow_tasks.c
    src/analyzer/borrow_lent.c
    src/analyzer/borrow_threads.c
    src/analyzer/borrow_reach.c
    src/analyzer/borrow_entry.c
    src/analyzer/borrow_elide.c
    src/analyzer/borrow_summary.c
    src/analyzer/borrow_stub.c
    src/analyzer/borrow_contract.c
    src/analyzer/borrow_ratchet.c
    src/analyzer/borrow_infer.c
    src/analyzer/borrow_fields.c
    src/analyzer/borrow_callorder.c
    src/analyzer/borrow_handles.c
    src/analyzer/borrow_tensors.c
    src/analyzer/borrow_turn_facts.c
    src/analyzer/borrow_turn_numbers.c
    src/analyzer/borrow_turn_locks.c
    src/analyzer/borrow_turn_answers.c
    src/analyzer/borrow_turn_library.c
    src/analyzer/borrow_turn_run.c
    src/analyzer/borrow_takes.c
    src/analyzer/borrow_builtins.c
    src/analyzer/borrow_receiver.c
    src/analyzer/borrow_cache.c
    src/analyzer/borrow_fix.c
    src/analyzer/diag_fix.c
    src/analyzer/diag_json.c
    src/analyzer/borrow_why.c
    src/analyzer/unused_var.c
    src/analyzer/unread_result.c
    src/analyzer/no_effect.c
    src/analyzer/unseen_code.c
    src/analyzer/caps.c
    src/analyzer/effects.c
    src/analyzer/may.c
    src/analyzer/method_index.c
    src/analyzer/iface_collect.c
    src/analyzer/iface_defaults.c
    src/analyzer/generics.c
    src/analyzer/expand.c
    src/analyzer/analyzer.c
    src/comptime/comptime.c
    src/hir/hir.c
    src/hir/hir_print.c
    src/hir/hir_verify.c
    src/hir/hir_lower.c
    src/hir/hir_to_lir.c
    src/hir/stdlib_origin.c
    src/lir/lir.c
    src/lir/emit_c.c
    src/lir/emit_web.c
    src/lir/emit_helpers.c
    src/lir/c_names.c
    src/lir/emit_structs.c
    src/lir/emit_split.c
    src/lir/emit_native_rows.c
    src/lir/emit_fusion.c
    src/lir/fusion_safety.c
    src/lir/layout_analysis.c
    src/lir/value_range.c
    src/lir/overflow_ranges.c
    src/lir/print.c
    src/lir/verify.c
    src/lir/lir_optimize.c
    src/lir/lir_reach.c
    src/lir/elide_checks.c
    src/lir/func_summary.c
    src/lir/self_calls.c
    src/lir/keep_move.c
    src/lir/shared_change.c
    src/lir/web_main_loop_split.c
    # Phase 5 Plan 05-01 (FMT-01, FMT-05, D-01, D-02): src/fmt/ module.
    # Single library entry point for both `iron fmt` CLI and `ironls` LSP.
    src/fmt/format.c
    src/fmt/layout.c
    src/fmt/migrate.c
    src/fmt/options.c
    src/cli/toml.c        # the language server's facade reads `borrow_check`
    src/fmt/config_load.c
)
target_include_directories(iron_compiler PUBLIC src src/vendor)
# stdlib_prepend.c falls back to the source tree's stdlib in dev builds
set_source_files_properties(src/analyzer/stdlib_prepend.c PROPERTIES
    COMPILE_DEFINITIONS IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(iron_compiler iron_runtime m)   # borrow_turn_library.c calculates as the program does

# ── iron_stdlib static library ─────────────────────────────────────────────
add_library(iron_stdlib STATIC
    src/stdlib/iron_math.c
    src/stdlib/iron_io.c
    src/stdlib/iron_time.c
    src/stdlib/iron_log.c
    src/stdlib/iron_hint.c
    src/stdlib/iron_net.c
    src/stdlib/iron_http.c
    src/stdlib/iron_tls.c
    src/stdlib/iron_websocket.c
    src/stdlib/iron_json.c
    src/stdlib/iron_encoding.c
    src/stdlib/iron_testing.c
    src/stdlib/iron_crypto.c
    src/stdlib/iron_mysql.c
)
target_include_directories(iron_stdlib PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(iron_stdlib Threads::Threads)
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
  target_compile_definitions(iron_stdlib PRIVATE IRON_HAVE_OPENSSL=1)
  target_link_libraries(iron_stdlib OpenSSL::SSL OpenSSL::Crypto)
  if(WIN32)
    target_link_libraries(iron_stdlib crypt32)  # trusted roots from the system store
  endif()
  message(STATUS "Iron: HTTPS/TLS enabled with OpenSSL ${OPENSSL_VERSION}")
else()
  message(WARNING "Iron: OpenSSL development files not found; HTTPS returns TLS_UNAVAILABLE")
endif()
if(NOT WIN32)
  target_link_libraries(iron_stdlib iron_runtime m)  # -lm for math
else()
  # ws2_32 + iphlpapi for Winsock 2 + GetAdaptersAddresses (future Phase 59 UDP/DNS)
  target_link_libraries(iron_stdlib iron_runtime ws2_32 iphlpapi bcrypt)
endif()

# ── iron_compress static library ───────────────────────────────────────────
# The compress module (#2694): its glue and the vendored zstd, lz4 and zlib
# (src/vendor, see src/vendor/README.md), the units `ironc build` compiles
# into a program that imports compress (cli/build.c, k_sl_compress_rel).
# Built here as well so that every platform and every sanitizer build
# compiles them, and for the decoder tests of tests/fuzz/compress.
add_library(iron_compress STATIC
    src/stdlib/iron_compress.c
    src/stdlib/iron_compress_zstd.c
    src/stdlib/iron_compress_lz4.c
    src/stdlib/iron_compress_zlib.c
    src/stdlib/iron_compress_inflate.c
    src/stdlib/iron_compress_inftrees.c
    src/stdlib/iron_compress_inffast.c
)
target_include_directories(iron_compress PUBLIC src PRIVATE src/vendor)
target_link_libraries(iron_compress iron_runtime Threads::Threads)
# Third-party code is not held to this project's warnings.
if(MSVC)
    set(_iron_vendor_quiet "/W0")
else()
    set(_iron_vendor_quiet "-Wno-error -w")
endif()
set_source_files_properties(
    src/stdlib/iron_compress_zstd.c
    src/stdlib/iron_compress_lz4.c
    src/stdlib/iron_compress_zlib.c
    src/stdlib/iron_compress_inflate.c
    src/stdlib/iron_compress_inftrees.c
    src/stdlib/iron_compress_inffast.c
    PROPERTIES COMPILE_FLAGS "${_iron_vendor_quiet}")

# ── Fuzz targets (opt-in) ──────────────────────────────────────────────────
# Gated behind -DIRON_ENABLE_FUZZING=ON to keep normal developer builds
# hermetic. Not part of ctest — fuzz binaries are invoked directly from
# .github/workflows/fuzz.yml (see Phase 68 CONTEXT.md).
if(IRON_ENABLE_FUZZING)
    add_subdirectory(tests/fuzz)
    # Phase 7 Plan 07-05 (HARD-19): LSP-specific fuzz harnesses.
    # Mirrors the compiler-side fuzz subtree; same gating (requires
    # clang, enforced at CMakeLists.txt:129-133 above). Four targets:
    # fuzz_lsp_frame, fuzz_lsp_json, fuzz_lsp_dispatch, fuzz_lsp_didChange.
    add_subdirectory(tests/fuzz/lsp)
endif()

# ── ironls option (must be declared BEFORE tests/lsp subdirs that gate on it) ──
# F1 Phase 8 rebase: tests/lsp/invariant/CMakeLists.txt and
# tests/lsp/{unit,smoke,fmt}/CMakeLists.txt all gate on IRON_BUILD_LSP; the
# option() declaration was previously at line 334 (after add_subdirectory),
# leaving IRON_BUILD_LSP undefined when the test subdirs were processed and
# silently skipping every phase-m6-invariant test. Move the option up so
# test gates see the correct ON default.
option(IRON_BUILD_LSP "Build ironls (Iron language server)" ON)

# ── Tests ──────────────────────────────────────────────────────────────────
enable_testing()

# A TIMEOUT ends a hang; it is at least ten times what the test usually
# takes and never under the floor of cmake/TestTimeouts.cmake (#1825). A
# host that is slower still (a sanitizer build on a hosted Mac) scales
# every row uniformly with IRON_TEST_TIMEOUT_SCALE.
# Defining a wrapper at the command boundary avoids scattering arithmetic
# through hundreds of test declarations. CMake exposes the shadowed built-in
# command with an underscore prefix.
set(IRON_TEST_TIMEOUT_SCALE "$ENV{IRON_TEST_TIMEOUT_SCALE}" CACHE STRING
    "Positive integer multiplier applied to every CTest TIMEOUT")
if(IRON_TEST_TIMEOUT_SCALE STREQUAL "")
    set(IRON_TEST_TIMEOUT_SCALE 1 CACHE STRING
        "Positive integer multiplier applied to every CTest TIMEOUT" FORCE)
endif()

set(IRON_TEST_TIMEOUT_FLOOR 900 CACHE STRING
    "Smallest CTest TIMEOUT of any test, in seconds, before IRON_TEST_TIMEOUT_SCALE")
if(NOT IRON_TEST_TIMEOUT_FLOOR MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR
        "IRON_TEST_TIMEOUT_FLOOR must be a positive integer; got '${IRON_TEST_TIMEOUT_FLOOR}'")
endif()
set(IRON_TEST_JOBS "4" CACHE STRING
    "Worker budget reserved by internally parallel CTest rows")
if(NOT IRON_TEST_JOBS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "IRON_TEST_JOBS must be a positive integer")
endif()
if(NOT IRON_TEST_TIMEOUT_SCALE MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR
        "IRON_TEST_TIMEOUT_SCALE must be a positive integer; got '${IRON_TEST_TIMEOUT_SCALE}'")
endif()

function(set_tests_properties)
    set(_iron_call "_set_tests_properties(")
    set(_iron_next_is_timeout FALSE)
    math(EXPR _iron_last_arg "${ARGC} - 1")
    foreach(_iron_index RANGE ${_iron_last_arg})
        set(_iron_arg "${ARGV${_iron_index}}")
        if(_iron_next_is_timeout)
            math(EXPR _iron_arg "${_iron_arg} * ${IRON_TEST_TIMEOUT_SCALE}")
            set(_iron_next_is_timeout FALSE)
        elseif(_iron_arg STREQUAL "TIMEOUT")
            set(_iron_next_is_timeout TRUE)
        endif()
        string(APPEND _iron_call " [==[${_iron_arg}]==]")
    endforeach()
    string(APPEND _iron_call ")")
    cmake_language(EVAL CODE "${_iron_call}")
endfunction()

# No test of the suite passes or fails by a wall-clock time (#1825,
# docs/dev/ci-gates.md). The tests that do assert on an elapsed time, a
# ratio of times or a throughput are performance checks, run by hand now
# and then: they carry the label `perf-manual` and are registered only with
# -DIRON_PERF_TESTS=ON, so no ctest command of a workflow, of the quick
# subset or of a developer selects them by accident. scripts/perf_manual.sh
# is the one command that runs them. A script that has both kinds of check
# keeps its time limits behind IRON_PERF_ASSERT=1, which these tests set.
# The absolute instruction budgets are performance checks too (#2619,
# #2138): a count moves by about 0.1% with the layout of the binary and the
# path of the checkout, so a budget held to that margin fails correct
# changes. They are here, beside the time limits.
option(IRON_PERF_TESTS
    "Register the performance checks of the CTest label perf-manual (not a gate)" OFF)
# iron_perf_manual_test(<name> [LABELS l...] [TIMEOUT s] [PASS re] [FAIL re]
#                       [SKIP_RETURN_CODE n] [ENVIRONMENT e...] COMMAND cmd...)
function(iron_perf_manual_test name)
    if(NOT IRON_PERF_TESTS)
        return()
    endif()
    cmake_parse_arguments(_pm "" "TIMEOUT;PASS;FAIL;SKIP_RETURN_CODE" "LABELS;ENVIRONMENT;COMMAND" ${ARGN})
    if(NOT _pm_COMMAND)
        message(FATAL_ERROR "iron_perf_manual_test(${name}): no COMMAND")
    endif()
    if(NOT _pm_TIMEOUT)
        set(_pm_TIMEOUT 3600)
    endif()
    add_test(NAME ${name} COMMAND ${_pm_COMMAND})
    set(_pm_labels perf-manual ${_pm_LABELS})
    set(_pm_env IRON_PERF_ASSERT=1 ${_pm_ENVIRONMENT})
    # Timings: one at a time, so the tests do not slow each other.
    set_tests_properties(${name} PROPERTIES
        LABELS "${_pm_labels}"
        ENVIRONMENT "${_pm_env}"
        RUN_SERIAL TRUE
        TIMEOUT ${_pm_TIMEOUT})
    if(_pm_PASS)
        set_tests_properties(${name} PROPERTIES PASS_REGULAR_EXPRESSION "${_pm_PASS}")
    endif()
    if(_pm_FAIL)
        set_tests_properties(${name} PROPERTIES FAIL_REGULAR_EXPRESSION "${_pm_FAIL}")
    endif()
    if(_pm_SKIP_RETURN_CODE)
        set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE ${_pm_SKIP_RETURN_CODE})
    endif()
endfunction()

# The corpus oracles whose subject is the generated program or a result
# parity, not the compiler's own memory safety (leak_check, freestanding,
# opt_parity, elide_parity and the borrow result-cache parity over the
# corpora), run the iron, ironc and ironc_elide_measure found in
# IRON_ORACLE_BIN_DIR when it is set: a build of the same sources without
# sanitizers. The macOS sanitizer job uses it because a
# sanitized compiler process costs ten to twenty times more there than on
# Linux; the Linux sanitizer job leaves it empty, so these oracles still run
# a sanitized compiler in CI, and every other row (the v4 acceptance shards,
# the per-fixture rows, the fuzzers) keeps the compiler of this build.
set(IRON_ORACLE_BIN_DIR "" CACHE PATH
    "Directory holding the iron, ironc and ironc_elide_measure the corpus oracles run (default: this build)")
if(IRON_ORACLE_BIN_DIR STREQUAL "")
    set(IRON_ORACLE_IRON "${CMAKE_BINARY_DIR}/iron")
    set(IRON_ORACLE_IRONC "$<TARGET_FILE:ironc>")
    set(IRON_ORACLE_ELIDE "${CMAKE_BINARY_DIR}/ironc_elide_measure")
else()
    set(IRON_ORACLE_IRON "${IRON_ORACLE_BIN_DIR}/iron")
    set(IRON_ORACLE_IRONC "${IRON_ORACLE_BIN_DIR}/ironc")
    set(IRON_ORACLE_ELIDE "${IRON_ORACLE_BIN_DIR}/ironc_elide_measure")
    message(STATUS "Iron: corpus oracles run the compiler in ${IRON_ORACLE_BIN_DIR}")
endif()

# ── /tmp interpreter-hijack canary (2026-07 remediation) ────────────────────
# ROOT CAUSE (reproduced + proven): ctest resolves a bare `add_test` COMMAND
# name against the test's WORKING_DIRECTORY *before* falling back to PATH
# (cmCTestTestHandler::FindTheExecutable checks the bare filename relative to
# the cwd it has already chdir'd into and collapses it to an absolute path).
# `ctest -V` on a repro row literally prints
#     Test command: /tmp/sh "-c" ...
# when any file named `sh` exists in /tmp. A stray compiled fixture binary
# named /tmp/sh therefore silently replaced the shell for EVERY
# `COMMAND sh -c` row with WORKING_DIRECTORY /tmp: each row "passed" in 0.00s
# without running anything. Shell PATH lookup and execvp are NOT affected
# (container PATH has no `.`/empty entry) — this is purely ctest's resolution.
#
# Structural fix: every add_test row now spells `/bin/sh` absolutely (swept
# 2026-07). This canary row is the one DELIBERATE exception: it keeps a bare
# `sh` with WORKING_DIRECTORY /tmp so it stays sensitive to the exact
# mechanism. It passes only when the process that executes the script is a
# real system shell (checked via /proc/$$/exe with a /bin | /usr/bin
# allowlist, with a $0-based fallback for hosts without /proc, e.g. macOS)
# AND `command -v sh` resolves to /bin/sh or /usr/bin/sh. If a stray /tmp/sh
# exists, ctest execs it instead; the magic string is never printed and the
# row FAILS loudly — this failure class can never be silent again.
# PASS_REGULAR_EXPRESSION (not exit code) is the oracle so a hijacking binary
# that exits 0 still fails the row.
# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(NAME test_sh_hijack_canary
        COMMAND sh -c "p=$(readlink /proc/$$/exe 2>/dev/null || echo \"$0\"); case \"$p\" in /bin/*|/usr/bin/*|sh) ;; *) echo \"HIJACKED interpreter: $p\"; exit 1;; esac; r=$(command -v sh); case \"$r\" in /bin/sh|/usr/bin/sh) ;; *) echo \"HIJACKED PATH lookup: $r\"; exit 1;; esac; echo IRON_SH_CANARY_OK"
        WORKING_DIRECTORY /tmp)
    set_tests_properties(test_sh_hijack_canary PROPERTIES
        PASS_REGULAR_EXPRESSION "IRON_SH_CANARY_OK"
        LABELS "unit;hijack-canary"
        TIMEOUT 15)
endif()

# `ironc build` shells out to clang to compile the C it emits, so every row below
# that builds and runs a fixture needs a clang on PATH. Hosts that have one (CI,
# dev machines) run those rows for real; the check-only container has none, so
# they are DISABLED there and reported as not-run.
#
# These rows used to carry `WILL_FAIL YES` to stand in for "no clang here". That
# is an inversion, not a skip: on any clang-equipped host it flipped the moment a
# fixture actually built and ran, marking the row red *for passing* — and while a
# fixture was broken it reported green, hiding the breakage. Gate on the tool
# instead, so a missing clang skips the row and a present clang makes it a real
# assertion.
find_program(IRON_TEST_CLANG clang)
if(IRON_TEST_CLANG)
    set(IRON_SKIP_CLANG_ROWS NO)
else()
    set(IRON_SKIP_CLANG_ROWS YES)
    message(STATUS "clang not found — build+run fixture rows will be skipped")
endif()

# XFAIL for a per-fixture row, decided by the same rule tests/run_tests.sh uses
# for the aggregate test_v4_acceptance row: a fixture whose header carries
# `@expected-pass-after: phase-N` with N greater than IRON_CURRENT_PHASE is
# expected to fail. run_tests.sh reads that marker at run time; a ctest row
# cannot, so read it here at configure time and translate it to WILL_FAIL.
#
# Deriving both from the one marker is the point: the reason these rows drifted
# is that each hand-maintained its own idea of what was expected to fail, so a
# fixture could be XFAIL in the aggregate and required here (or vice versa), and
# a stale entry sat green while the fixture was broken. Now the fixture header is
# the single source of truth, and deleting a marker updates both at once.
# 2026-07 remediation: bumped 15 → 37. Everything shipped through phase 37 now
# genuinely passes; fixtures resting on missing surfaces carry phase-38 markers
# naming the gap (see docs/dev/REMEDIATION-PLAN-2026-07.md).
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/tests/current_phase.txt" _default_test_phase LIMIT_COUNT 1)
set(IRON_CURRENT_PHASE "${_default_test_phase}" CACHE STRING "Phase baseline for @expected-pass-after XFAIL gating")
function(iron_fixture_xfail out_var fixture_path)
    set(${out_var} NO PARENT_SCOPE)
    if(NOT EXISTS "${fixture_path}")
        return()
    endif()
    file(STRINGS "${fixture_path}" _lines LIMIT_COUNT 10)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "@expected-pass-after:[ \t]+phase-([0-9]+)")
            if(CMAKE_MATCH_1 GREATER IRON_CURRENT_PHASE)
                set(${out_var} YES PARENT_SCOPE)
            endif()
            return()
        endif()
    endforeach()
endfunction()

# The borrow-checker mode of a per-fixture row, by the rule of borrow_flag()
# in tests/support/borrow_mode.sh: `--borrow-check=off` for a fixture that
# test_borrow_corpora lists as one the checker refuses, nothing (the default,
# which is on) for every other one.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/borrow_corpora/rejections.txt" _iron_refused)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/borrow_corpora/traps.txt" _iron_refused_traps)
set(IRON_REFUSED_FIXTURES "\n${_iron_refused}\n${_iron_refused_traps}")
function(iron_fixture_borrow out_var fixture_path)
    file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}" "${fixture_path}")
    string(FIND "${IRON_REFUSED_FIXTURES}" "\n${_rel} |" _at)
    if(_at EQUAL -1)
        set(${out_var} "" PARENT_SCOPE)
    else()
        set(${out_var} "--borrow-check=off" PARENT_SCOPE)
    endif()
endfunction()

add_subdirectory(tests/unit)
add_subdirectory(tests/lir)
add_subdirectory(tests/hir)
add_subdirectory(tests/lsp)                 # Phase 1 Plan 05: parity harness
add_subdirectory(tests/integration)
add_subdirectory(tests/integration/v4)
add_subdirectory(tests/integration/v4-fail)

if(NOT WIN32)
    add_test(
        NAME reflection_codegen_is_static
        COMMAND ${CMAKE_SOURCE_DIR}/tests/oracles/reflection_codegen.sh
                $<TARGET_FILE:ironc>
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/regressions/reflection_fields.iron)
    set_tests_properties(reflection_codegen_is_static PROPERTIES
        LABELS "integration;oracle;reflection"
        TIMEOUT 60)

    # The derived hash equals the hand-written one. That it is no more
    # than twice as slow is a performance check (#1825): by hand, below.
    add_test(
        NAME reflection_hash_matches_manual
        COMMAND ${CMAKE_SOURCE_DIR}/tests/benchmark/run_reflection_hash_bench.sh
                $<TARGET_FILE:ironc>)
    set_tests_properties(reflection_hash_matches_manual PROPERTIES
        LABELS "integration;reflection"
        PASS_REGULAR_EXPRESSION "reflection hash matches manual hash")
    iron_perf_manual_test(reflection_hash_benchmark
        LABELS benchmark reflection
        PASS "best derived/manual slower-side ratio"
        COMMAND ${CMAKE_SOURCE_DIR}/tests/benchmark/run_reflection_hash_bench.sh
                $<TARGET_FILE:ironc>)
endif()
# Programs that check a time: by hand (tests/perf, #1825).
if(NOT WIN32)
    iron_perf_manual_test(perf_http_keep_alive_latency
        LABELS networking
        PASS "answered 400 of 400, connections 48"
        COMMAND ${CMAKE_SOURCE_DIR}/tests/perf/run_program.sh $<TARGET_FILE:ironc>
                ${CMAKE_SOURCE_DIR}/tests/perf/http_keep_alive_latency.iron)
endif()
add_subdirectory(tests/compile_fail)
add_subdirectory(tests/algorithms)
add_subdirectory(tests/composite)
add_subdirectory(tests/manual)
add_subdirectory(tests/json)
add_subdirectory(tests/http)
add_subdirectory(tests/leaks)
add_subdirectory(bench/http)

# ── ironc compiler executable ────────────────────────────────────────────────
# The CLI is compiled once, as objects, and linked into ironc and into
# ironc_elide_measure (below), which differ in src/cli/elide_force.c only.
add_library(ironc_cli OBJECT
    src/cli/main.c
    src/cli/build.c
    src/cli/build_manifest.c
    src/cli/borrow_audit.c
    src/cli/c_units.c
    src/cli/cc_cache.c
    src/cli/result_cache.c
    src/cli/debug_locations.c
    src/cli/build_web.c
    src/cli/check.c
    src/cli/diag_report.c
    src/cli/json_summary.c
    src/cli/extern_header.c
    src/cli/borrow_witness.c
    src/cli/fmt.c
    src/cli/test_runner.c
    src/cli/toml.c
    src/cli/semver.c
    src/cli/help_registry.c
    src/cli/toolchain.c
    src/cli/quote_arg.c
    src/cli/prereqs.c
    src/cli/target.c
    src/cli/rtbundle.c
    src/cli/ml_backend.c
    src/lsp/store/sha256.c
)
target_include_directories(ironc_cli PRIVATE src $<TARGET_PROPERTY:iron_compiler,INTERFACE_INCLUDE_DIRECTORIES>)
# Inject the absolute path to src/ so the CLI can find runtime sources at build time
target_compile_definitions(ironc_cli PRIVATE
    IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src"
    IRON_VERSION_STRING="${IRON_VERSION_FULL}"
    IRON_RELEASE_TAG="${IRON_RELEASE_TAG}"
    IRON_GIT_HASH="${IRON_GIT_HASH}"
    IRON_BUILD_DATE="${IRON_BUILD_DATE}"
    IRON_BINARY_NAME="ironc"
)
if(OpenSSL_FOUND)
  # The direct-source build path compiles iron_tls.c alongside generated C.
  # Preserve the exact installation CMake validated. OpenSSL is keg-only on
  # Homebrew, so plain -lssl/-lcrypto and the compiler default include paths
  # are insufficient for programs that ironc builds directly.
  target_compile_definitions(ironc_cli PRIVATE
      IRON_CLI_HAVE_OPENSSL=1
      IRON_CLI_OPENSSL_INCLUDE_DIR="${OPENSSL_INCLUDE_DIR}"
      IRON_CLI_OPENSSL_SSL_LIBRARY="${OPENSSL_SSL_LIBRARY}"
      IRON_CLI_OPENSSL_CRYPTO_LIBRARY="${OPENSSL_CRYPTO_LIBRARY}"
  )
endif()

add_executable(ironc $<TARGET_OBJECTS:ironc_cli> src/cli/elide_force.c)
target_include_directories(ironc PRIVATE src)
if(NOT WIN32)
  target_link_libraries(ironc iron_compiler iron_runtime iron_stdlib m pthread ${CMAKE_DL_LIBS})
else()
  target_link_libraries(ironc iron_compiler iron_runtime iron_stdlib ws2_32 iphlpapi)
endif()

# A compiler for measurement only (#1133): IRON_ELIDE_FORCE=rules takes
# every borrow rule as eligible to drop run-time checks, =all drops every
# check the pass knows. Used by tests/oracles/elide_parity.sh and
# scripts/bench_elide_checks.py; never installed or shipped.
if(NOT WIN32)
  add_executable(ironc_elide_measure $<TARGET_OBJECTS:ironc_cli> src/cli/elide_force.c)
  target_include_directories(ironc_elide_measure PRIVATE src)
  target_compile_definitions(ironc_elide_measure PRIVATE IRON_ELIDE_MEASURE=1)
  target_link_libraries(ironc_elide_measure iron_compiler iron_runtime iron_stdlib m pthread ${CMAKE_DL_LIBS})
endif()

# A compiler for one test only (#3515): it can make the keys of check_reuse.c
# without one of their parts (IRON_CHECK_REUSE_LEAVE_OUT), and the slices of
# check_ifaces.c without something they stand on (IRON_CHECK_IFACES_LEAVE_OUT),
# to see that the tests notice. Never installed or shipped.
if(NOT WIN32)
  add_executable(ironc_reuse_mutant $<TARGET_OBJECTS:ironc_cli> src/cli/elide_force.c
                 src/analyzer/check_reuse.c src/analyzer/check_ifaces.c)
  target_include_directories(ironc_reuse_mutant PRIVATE src)
  target_compile_definitions(ironc_reuse_mutant PRIVATE IRON_CHECK_REUSE_MUTANT=1)
  target_link_libraries(ironc_reuse_mutant iron_compiler iron_runtime iron_stdlib m pthread ${CMAKE_DL_LIBS})
endif()

# ── ironls language server executable (Phase 2 M1 LSP Core) ──────────────────
# Second binary next to ironc/iron. Links iron_compiler as a PUBLIC static
# lib so the LSP analyzer output never diverges from the compiler's. Platform
# posture follows the compiler: Linux + macOS in v1; Windows is hard-failed
# with a friendly FATAL_ERROR until the compiler's MSVC issues clear.
# option(IRON_BUILD_LSP) declared above before test subdirs (F1 Phase 8 rebase).


# ── Phase 4 Plan 04-02 Task 01 (EDIT-06): keyword mirror header ─────────────
# Extract the `kw_table` keyword strings from src/lexer/lexer.c at configure
# time and materialise them as a static const char *[] array in the
# generated keyword_mirror.h header consumed by the completion engine
# (src/lsp/facade/edit/complete/*). The drift-guard Unity test
# tests/unit/test_completion_keyword_mirror.c asserts byte-for-byte parity
# with the lexer's single-token API at run time. PITFALL H in 04-PATTERNS.md.
#
# Strategy: file(STRINGS) reads every line of lexer.c that looks like a
# kw_table entry ("kw", IRON_TOK_...), we regex-capture the quoted keyword
# and emit a comma-separated, C-quoted list into IRON_KEYWORD_LIST which
# feeds configure_file. No helper script — the CMake graph already depends
# on lexer.c via iron_compiler, and configure_file re-runs whenever any of
# its inputs (including lexer.c) change.
if(IRON_BUILD_LSP)
    set(_kw_table_src "${CMAKE_SOURCE_DIR}/src/lexer/lexer.c")
    file(STRINGS "${_kw_table_src}" _kw_lines
         REGEX "^[ \t]*\\{[ \t]*\"[a-zA-Z_]+\"[ \t]*,[ \t]*IRON_TOK_")
    set(IRON_KEYWORD_LIST "")
    foreach(_line IN LISTS _kw_lines)
        string(REGEX MATCH "\"([a-zA-Z_]+)\"" _m "${_line}")
        if(_m)
            set(_kw "${CMAKE_MATCH_1}")
            set(IRON_KEYWORD_LIST "${IRON_KEYWORD_LIST}    \"${_kw}\",\n")
        endif()
    endforeach()
    if(IRON_KEYWORD_LIST STREQUAL "")
        message(FATAL_ERROR
            "Phase 4 Plan 04-02 Task 01: failed to extract Iron keyword list "
            "from ${_kw_table_src} -- regex drift? The completion engine "
            "cannot build without the generated keyword_mirror.h header.")
    endif()
    configure_file(
        "${CMAKE_SOURCE_DIR}/src/lsp/facade/edit/complete/keyword_mirror.h.in"
        "${CMAKE_BINARY_DIR}/generated/keyword_mirror.h"
        @ONLY)
    message(STATUS "Phase 4 Plan 04-02: keyword_mirror.h generated")
endif()

# ── Phase 6 Plan 06-01 (EXT-01, EXT-03): grammar keyword drift-guard ────────
# IRON_BUILD_GRAMMARS gates the Phase 6 grammar-generation pipeline:
#   * IRON_BUILD_GRAMMARS=ON (default): keyword extractor + configure_file +
#     drift CTests + scripts/regenerate-grammars.sh target all active.
#   * IRON_BUILD_GRAMMARS=OFF: skips all grammar targets cleanly for hosts
#     without Node / tree-sitter-cli; existing ironc/ironls build unaffected.
#
# Reuses the Phase 4 extractor pattern above to produce TWO additional keyword
# fragments (IRON_KEYWORD_LIST_JSON for TextMate, IRON_KEYWORD_LIST_JS for
# tree-sitter) from the SAME single source of truth — src/lexer/lexer.c
# kw_table. The drift-guard CTests diff committed grammar files against the
# configure_file output; the regenerate-grammars custom target copies the
# generated files back to the working tree. Dual-labelled
# phase-m5-invariant + phase-m1-invariant per CONTEXT.md D-10.
option(IRON_BUILD_GRAMMARS "Build TextMate + tree-sitter grammars (Phase 6)" ON)

if(IRON_BUILD_GRAMMARS)
    # Re-read kw_table lines (do NOT reuse _kw_lines from Phase 4 block — that
    # block is gated on IRON_BUILD_LSP and may not have run).
    set(_kw_table_src "${CMAKE_SOURCE_DIR}/src/lexer/lexer.c")
    file(STRINGS "${_kw_table_src}" _kw_lines_gr
         REGEX "^[ \t]*\\{[ \t]*\"[a-zA-Z_]+\"[ \t]*,[ \t]*IRON_TOK_")
    # JSON alternation: kw1|kw2|...|kwN (for @IRON_KEYWORD_LIST_JSON@ inside
    # a "\\b(@IRON_KEYWORD_LIST_JSON@)\\b" TextMate match pattern).
    set(IRON_KEYWORD_LIST_JSON "")
    # JS choice args: 'kw1', 'kw2', ..., 'kwN' (for @IRON_KEYWORD_LIST_JS@
    # inside a tree-sitter `choice(@IRON_KEYWORD_LIST_JS@)` rule expression).
    set(IRON_KEYWORD_LIST_JS "")
    set(_gr_first TRUE)
    foreach(_line IN LISTS _kw_lines_gr)
        string(REGEX MATCH "\"([a-zA-Z_]+)\"" _m "${_line}")
        if(_m)
            set(_kw "${CMAKE_MATCH_1}")
            if(_gr_first)
                set(IRON_KEYWORD_LIST_JSON "${_kw}")
                set(IRON_KEYWORD_LIST_JS "'${_kw}'")
                set(_gr_first FALSE)
            else()
                set(IRON_KEYWORD_LIST_JSON "${IRON_KEYWORD_LIST_JSON}|${_kw}")
                set(IRON_KEYWORD_LIST_JS "${IRON_KEYWORD_LIST_JS}, '${_kw}'")
            endif()
        endif()
    endforeach()
    if(IRON_KEYWORD_LIST_JSON STREQUAL "" OR IRON_KEYWORD_LIST_JS STREQUAL "")
        message(FATAL_ERROR
            "Phase 6 Plan 06-01: failed to extract Iron keyword list from "
            "${_kw_table_src} for grammar substitution — regex drift? "
            "The TextMate + tree-sitter grammars cannot build without the "
            "generated alternation. Confirm kw_table structure matches the "
            "Phase 4 extractor regex: ^[ \\t]*\\{[ \\t]*\"[a-zA-Z_]+\"[ \\t]*,[ \\t]*IRON_TOK_")
    endif()

    # Paths used by configure_file + drift tests + regenerate custom target.
    set(_gr_tm_in_src  "${CMAKE_SOURCE_DIR}/grammars/textmate/iron.tmLanguage.json.in")
    set(_gr_tm_gen     "${CMAKE_BINARY_DIR}/generated/grammars/textmate/iron.tmLanguage.json")
    set(_gr_tm_committed "${CMAKE_SOURCE_DIR}/grammars/textmate/iron.tmLanguage.json")
    set(_gr_ts_in_src  "${CMAKE_SOURCE_DIR}/grammars/tree-sitter/iron/grammar.js.in")
    set(_gr_ts_gen     "${CMAKE_BINARY_DIR}/generated/grammars/tree-sitter/iron/grammar.js")
    set(_gr_ts_committed "${CMAKE_SOURCE_DIR}/grammars/tree-sitter/iron/grammar.js")

    # configure_file @ONLY — only @VAR@ substitutions expanded; ${...} left
    # verbatim (critical for JS regex patterns containing $ metacharacters).
    configure_file("${_gr_tm_in_src}" "${_gr_tm_gen}" @ONLY NEWLINE_STYLE UNIX)
    configure_file("${_gr_ts_in_src}" "${_gr_ts_gen}" @ONLY NEWLINE_STYLE UNIX)
    message(STATUS "Phase 6 Plan 06-01: grammar templates generated "
                   "(TextMate + tree-sitter; keyword count varies)")

    # Custom target: copy generated grammars back to the working tree. This
    # is the developer entry point (wrapped by scripts/regenerate-grammars.sh).
    add_custom_target(regenerate-grammars
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_gr_tm_gen}" "${_gr_tm_committed}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_gr_ts_gen}" "${_gr_ts_committed}"
        COMMENT "Phase 6 Plan 06-01: regenerating committed grammars from lexer.c kw_table"
        VERBATIM)

    # Drift-guard CTests: fail if committed != generated.
    # Dual-labelled phase-m5-invariant + phase-m1-invariant per CONTEXT D-10:
    # lexer changes (src/lexer/) surface via phase-m1 label; grammar changes
    # (grammars/) surface via phase-m5 label; both trigger the gate.
    # NEWLINE_STYLE UNIX above keeps the generated files LF on Windows too.
    add_test(NAME test_grammar_keyword_drift_textmate
        COMMAND ${CMAKE_COMMAND} -E compare_files
                "${_gr_tm_committed}" "${_gr_tm_gen}")
    set_tests_properties(test_grammar_keyword_drift_textmate PROPERTIES
        LABELS "phase-m5-invariant;phase-m1-invariant")

    add_test(NAME test_grammar_keyword_drift_tree_sitter
        COMMAND ${CMAKE_COMMAND} "-DGENERATED=${_gr_ts_gen}"
                -P "${CMAKE_SOURCE_DIR}/tests/grammars/tree_sitter/drift.cmake"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(test_grammar_keyword_drift_tree_sitter PROPERTIES
        LABELS "phase-m5-invariant;phase-m1-invariant")

    # Wire the tests/grammars/ subtree (registers the ReDoS lint +
    # TextMate snapshot invariants + nested add_subdirectory to
    # tests/editors/ for the diag_error sanity fixture).
    add_subdirectory(tests/grammars)
endif()

if(IRON_BUILD_LSP)
    add_executable(ironls
        src/lsp/main.c
        src/lsp/transport/frame.c
        src/lsp/transport/json.c
        src/lsp/transport/reader.c
        src/lsp/transport/writer.c
        # Phase 2 Plan 03: server subsystem (dispatcher, lifecycle FSM,
        # capabilities, dynamic registration, cancellation, lifecycle handlers).
        src/lsp/server/dispatch.c
        src/lsp/server/lifecycle.c
        src/lsp/server/capabilities.c
        src/lsp/server/dyn_register.c
        src/lsp/server/cancel.c
        src/lsp/server/handlers_lifecycle.c
        # Phase 2 Plan 04: document store (per-doc buffer, line_starts,
        # UTF math, SHA-256 drift detection, workspace root discovery,
        # didOpen/didChange/didClose/didSave/didChangeWatchedFiles).
        src/lsp/store/document.c
        src/lsp/store/line_index.c
        src/lsp/store/utf.c
        src/lsp/store/sha256.c
        src/lsp/store/workspace.c
        src/lsp/server/handlers_document.c
        # Phase 2 Plan 05: compilation pipeline (per-doc ASTWorker +
        # coalescing mailbox + 250ms debounce + SIGABRT boundary +
        # window/showMessage notifications + facade single call site).
        src/lsp/workers/mailbox.c
        src/lsp/workers/ast_worker.c
        src/lsp/obs/abort_handler.c
        src/lsp/server/notifications.c
        src/lsp/facade/compile.c
        src/lsp/facade/span.c
        src/lsp/facade/diagnostics.c
        # Phase 3 Plan 01: nav foundations (NAV-16). symbol_id derives
        # the (canonical_path, name_path, kind) identity triple used by
        # every hover/goto endpoint; node_at resolves LSP Position ->
        # AST Iron_Node by walking the sealed Iron_Program.
        src/lsp/facade/nav/symbol_id.c
        src/lsp/facade/nav/node_at.c
        # Phase 3 Plan 03 Task 01 (D-11): fzy-algorithm fuzzy scorer
        # shared by workspace/symbol + future completion ranking.
        src/lsp/facade/nav/fuzzy.c
        # Phase 3 Plan 03 Task 02/03: nav endpoints (definition,
        # declaration, typeDefinition, documentSymbol, workspaceSymbol)
        # and the shared nav_common helpers. handlers_nav.c is the
        # handler-table seam; it delegates to these facade TUs per the
        # Handler -> Facade -> iron_compiler hard rule.
        src/lsp/facade/nav/nav_common.c
        # Phase 10 Plan 10-01 (VIS-01..04, D-02): LSP-only visibility
        # adapter -- normalizes Iron_Field.is_pub vs Iron_FuncDecl/
        # MethodDecl.is_private into a single positive predicate plus a
        # cross-module gate with stdlib carve-out. Consumed by Plans
        # 10-02 (nav fan-out) and 10-03 (hover/completion/sig-help).
        src/lsp/facade/nav/visibility.c
        # Phase 11 Plan 11-01 (PATCH-01..05, D-15): patch_lookup helpers
        # consumed by implementation.c (PATCH-01), type_hierarchy.c
        # (PATCH-02), complete/buckets.c (PATCH-03), hover.c (PATCH-04),
        # references.c (PATCH-05). Cross-file iteration routes through
        # workspace_index per RESEARCH Conflict 1.
        src/lsp/facade/nav/patch_lookup.c
        src/lsp/facade/nav/definition.c
        src/lsp/facade/nav/declaration.c
        src/lsp/facade/nav/type_definition.c
        src/lsp/facade/nav/document_symbol.c
        src/lsp/facade/nav/workspace_symbol.c
        # Phase 3 Plan 04 Task 01/02/03: references + hover +
        # signatureHelp facade TUs + reverse-ref index.
        src/lsp/facade/nav/references_index.c
        src/lsp/facade/nav/references.c
        src/lsp/facade/hover.c
        src/lsp/facade/signature_help.c
        # Phase 3 Plan 05 Task 01/02: iface workspace aggregator +
        # implementation + typeHierarchy facade TUs.
        src/lsp/facade/nav/iface_workspace.c
        src/lsp/facade/nav/implementation.c
        src/lsp/facade/nav/type_hierarchy.c
        src/lsp/server/handlers_nav.c
        src/lsp/facade/nav/call_hierarchy.c
        # Phase 3 Plan 06 Task 01 (NAV-12, NAV-13, D-12): workspace/diagnostic
        # facade + pull handler + refresh push. Cache is keyed on
        # canonical_path; facade is a HandlerBridgeFacade delegate preserving
        # the single iron_analyze_buffer call site (CORE-22).
        src/lsp/facade/workspace_diagnostic.c
        src/lsp/server/document_uri.c
        src/lsp/server/handlers_workspace_diag.c
        # Phase 4 Plan 04-02 (EDIT-01, EDIT-02, EDIT-03, EDIT-06): completion
        # engine facade + handlers + capability shape override. Consumes the
        # configure_file-generated keyword_mirror.h for Bucket 6 (keywords).
        src/lsp/facade/edit/complete/context_classify.c
        src/lsp/facade/edit/complete/buckets.c
        src/lsp/facade/edit/complete/complete.c
        src/lsp/facade/edit/complete/resolve.c
        # Phase 12 Plan 12-02 (KW-03, D-04..D-10): per-keyword visibility
        # predicate consumed by Bucket 6 in buckets.c.
        src/lsp/facade/edit/complete/keyword_filter.c
        # Phase 4 Plan 04-03 (EDIT-04, EDIT-05, D-02, D-15):
        # auto-import additionalTextEdits builder (Task 01) + snippet
        # renderer (Task 02). Wired into complete.c's orchestrator
        # by Task 03; client snippetSupport cap gating lives in
        # handlers_edit.c + handlers_lifecycle.c.
        src/lsp/facade/edit/complete/auto_import.c
        src/lsp/facade/edit/complete/snippet.c
        # Phase 34 Plan 34-03 (LSP-04): `defer free <binding>` backward-scan
        # — collects up to 5 most-recent heap/rc-allocated bindings from
        # the cursor's enclosing function body. Called by complete.c's
        # emit_defer_free_snippets hook; consumes the Iron_Program from
        # the single ilsp_facade_compile_for_nav call (CORE-22 intact).
        src/lsp/facade/edit/complete/defer_free.c
        # Quick fixes: the compiler's fixes (src/analyzer/diag_fix.c) as code
        # actions. handlers_edit.c hosts textDocument/codeAction and
        # codeAction/resolve.
        src/lsp/facade/edit/codeaction/quickfix.c
        # Plan 04-04 Task 02: code-action orchestrator + codeAction/resolve
        # facade (lazy edit compute, version-gated per D-07).
        src/lsp/facade/edit/codeaction/codeaction.c
        src/lsp/facade/edit/codeaction/resolve.c
        # Plan 04-05 Task 01 (EDIT-09, D-08): source.organizeImports facade.
        # Classifies + sorts + dedups + optionally unused-removes the leading
        # Iron_ImportDecl run and emits a single TextEdit replacing its span.
        src/lsp/facade/edit/codeaction/organize_imports.c
        # "Rewrite with 'try'" (#2037): the refactoring offered on a
        # hand-written `match` that returns the Err of a Result.
        src/lsp/facade/edit/codeaction/rewrite_try.c
        # Phase 4 Plan 04-06 (EDIT-10, EDIT-11, EDIT-12, D-09, D-10, D-11):
        # rename surface. prepare.c classifies the cursor (6-category reject
        # + 4-category accept); collision.c wraps iron_scope_lookup + keyword
        # guard + same-name short-circuit; apply.c builds the WorkspaceEdit
        # (documentChanges vs changes, per-file DESC sort, cross-file ASC
        # sort, iface fan-out with stdlib/dep PITFALL B guard).
        src/lsp/facade/edit/rename/prepare.c
        src/lsp/facade/edit/rename/collision.c
        src/lsp/facade/edit/rename/apply.c
        # Phase 4 Plan 04-07 (EDIT-13, EDIT-14, EDIT-15, D-12, D-13, D-14):
        # parser-only "always-on" editing endpoints. highlight.c classifies
        # use-sites through the AST parent-kind table (needs analyzer for
        # resolved_sym — routes through ilsp_facade_compile_for_nav so
        # CORE-22 single-call-site invariant is preserved). folding_range.c
        # + selection_range.c are strict parse-only — fresh lexer+parser
        # walk, never hit iron_analyze_buffer so they keep working on
        # syntactically broken files.
        src/lsp/facade/edit/highlight.c
        src/lsp/facade/edit/folding_range.c
        src/lsp/facade/edit/selection_range.c
        src/lsp/server/handlers_edit.c
        # #311: semantic tokens + inlay hints (facade and handlers).
        src/lsp/facade/semantic.c
        # Phase 5 Plan 05-02 (FMT-02, D-10, D-11, D-12): formatting
        # facade + dispatch handlers. format.c is the SINGLE
        # iron_format_source( call site under src/lsp/ -- enforced by
        # test_fmt_single_call_site CTest grep-invariant. handlers_fmt.c
        # routes textDocument/formatting through ilsp_facade_format_full;
        # Plan 05-03 adds range_format.c which consumes the lex+parse-only
        # helper from format_internal.h (keeps single-call-site at 1).
        # Plan 05-04 adds on_type_format.c which also consumes the
        # lex+parse-only helper; iron_format_source grep still returns 1.
        src/lsp/facade/fmt/format.c
        src/lsp/facade/fmt/range_format.c
        src/lsp/facade/fmt/on_type_format.c
        src/lsp/server/handlers_fmt.c
        # Phase 3 Plan 02: workspace index + stdlib cache.
        # workspace_index.c owns per-file arena-scoped IndexEntry map and
        # reads iron.toml [fmt] via src/cli/toml.c; stdlib_cache.c is the
        # process-lifetime pre-parsed surface-file cache (pthread_once-guarded).
        src/lsp/store/workspace_index.c
        src/lsp/store/stdlib_cache.c
        src/cli/toml.c
        # Phase 2 Plan 06: observability (XDG JSON-line log sink,
        # in-memory trace histogram) used by main.c + transport threads.
        src/lsp/obs/log.c
        src/lsp/obs/trace.c
        # Phase 7 Plan 07-01 Task 01 (HARD-14, D-02): crash-dump pipeline
        # + SIGSEGV/SIGBUS handlers + in-flight ring buffer.
        src/lsp/obs/crash_dump.c
        # Phase 7 Plan 07-01 Task 02 (HARD-13, HARD-20, D-01, D-08):
        # supervisor fork/proxy + parent-death detection + centralised
        # argv parser.
        src/lsp/obs/parent_watch.c
        src/lsp/supervisor/supervisor.c
        src/lsp/cli/args.c
        # Phase 7 Plan 07-07 Task 01 (HARD-22, D-10): runtime accessor for
        # the compile-time IRON_VERSION_STRING define. Consumed by
        # src/lsp/main.c (--version flag) and src/lsp/server/handlers_lifecycle.c
        # (initialize response serverInfo.version) so both read the same bytes.
        src/lsp/cli/version.c
        # Phase 7 Plan 07-02 Task 01 (HARD-15, D-03): RSS measurement +
        # 5s sampler + 1 GiB default cap + _exit(42) self-restart.
        src/lsp/obs/rss.c
        src/vendor/yyjson/yyjson.c
    )
    target_include_directories(ironls PRIVATE
        src
        src/vendor
        "${CMAKE_BINARY_DIR}/generated"   # Plan 04-02: keyword_mirror.h
    )
    if(WIN32)
        target_link_libraries(ironls iron_compiler iron_runtime iron_stdlib ws2_32 iphlpapi)
    else()
        target_link_libraries(ironls iron_compiler iron_runtime iron_stdlib m pthread)
    endif()
    target_compile_definitions(ironls PRIVATE
        IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src"
        IRON_VERSION_STRING="${IRON_VERSION_FULL}"
        IRON_GIT_HASH="${IRON_GIT_HASH}"
        IRON_BUILD_DATE="${IRON_BUILD_DATE}"
        IRON_BINARY_NAME="ironls"
    )
    # yyjson is a third-party vendored C library; silence the specific
    # warnings it emits under our -Wall -Wextra -Werror -Wpedantic discipline.
    # The drop-in is reviewed at vendoring time (see Plan 02-01 SUMMARY); we
    # do not want it to hold back our own -Werror posture.
    set_source_files_properties(src/vendor/yyjson/yyjson.c PROPERTIES
        COMPILE_FLAGS "-Wno-error -w")
endif()

# ── iron project tool executable ────────────────────────────────────────────
# iron creates and builds iron.toml projects (init/build/run/check/test).
# There is no package manager: third-party code is vendored under vendor/.
# iron does NOT link iron_compiler or iron_runtime -- clean process boundary.
# It only spawns ironc as a subprocess.
add_executable(iron
    src/project/main.c
    src/project/init.c
    src/project/guide.c
    src/project/project_build.c
    src/cli/json_summary.c
    src/cli/toml.c
    # src/cli/toml.c calls iron_fmt_options_default() to initialize
    # IronProject.fmt; src/fmt/options.c is self-contained (no
    # iron_compiler/iron_runtime deps), safe to link into `iron`.
    src/fmt/options.c
    src/cli/semver.c
    src/cli/help_registry.c
    src/cli/toolchain.c
    src/cli/quote_arg.c
    src/cli/prereqs.c
    src/cli/target.c
    src/cli/rtbundle.c
    src/util/io_record.c
    src/lsp/store/sha256.c
)
target_include_directories(iron PRIVATE src)
target_compile_definitions(iron PRIVATE
    # `iron debug` finds the source tree's debugger formatters in dev builds.
    IRON_SOURCE_DIR="${CMAKE_SOURCE_DIR}/src"
    IRON_VERSION_STRING="${IRON_VERSION_FULL}"
    IRON_RELEASE_TAG="${IRON_RELEASE_TAG}"
    IRON_GIT_HASH="${IRON_GIT_HASH}"
    IRON_BUILD_DATE="${IRON_BUILD_DATE}"
)

# ── The documentation that ships with the compiler (#3247) ──────────────────
# `iron guide` and `iron explain` print it: from <build>/docs in a build tree,
# from <prefix>/lib/docs once installed.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    file(GLOB_RECURSE _iron_docs_sources CONFIGURE_DEPENDS
        ${CMAKE_SOURCE_DIR}/docs/*.md ${CMAKE_SOURCE_DIR}/src/stdlib/*.iron)
    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/docs/VERSION
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/build_docs.py
                --out ${CMAKE_BINARY_DIR}/docs --version ${IRON_VERSION_FULL}
        DEPENDS ${_iron_docs_sources}
                ${CMAKE_SOURCE_DIR}/VERSION
                ${CMAKE_SOURCE_DIR}/scripts/build_docs.py
                ${CMAKE_SOURCE_DIR}/scripts/build_llms.py
                ${CMAKE_SOURCE_DIR}/scripts/released_docs.py
                ${CMAKE_SOURCE_DIR}/scripts/split_manual.py
                ${CMAKE_SOURCE_DIR}/src/analyzer/stdlib_private.c
        COMMENT "Building the documentation of iron guide"
        VERBATIM)
    add_custom_target(iron_docs ALL DEPENDS ${CMAKE_BINARY_DIR}/docs/VERSION)
    add_dependencies(iron iron_docs)
    install(DIRECTORY ${CMAKE_BINARY_DIR}/docs/ DESTINATION lib/docs COMPONENT iron)
else()
    message(WARNING "Python 3 was not found: iron guide and iron explain will have no documentation to print.")
endif()

# ── CLI smoke tests ──────────────────────────────────────────────────────────
add_test(
    NAME test_ironc_help
    COMMAND ironc
)
set_tests_properties(test_ironc_help PROPERTIES
    PASS_REGULAR_EXPRESSION "Usage:\n  ironc"
)

add_test(
    NAME test_ironc_version
    COMMAND ironc --version
)
set_tests_properties(test_ironc_version PROPERTIES
    PASS_REGULAR_EXPRESSION "^ironc [0-9]"
)

# The fuzz token generator switches over every token kind. The fuzz
# targets only build in the nightly fuzz job, so compile the generator in
# every build too: a new keyword or token then fails here, under
# -Werror=switch-enum, instead of breaking the nightly run.
if(NOT IRON_ENABLE_FUZZING AND NOT MSVC)
    add_library(iron_fuzz_gen_check OBJECT tests/fuzz/iron_gen.c)
    target_include_directories(iron_fuzz_gen_check PRIVATE src tests/fuzz)
endif()

# Diagnostics propose a fix: every expected help line must appear.
add_test(NAME diag_c_logical_operators
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/c_logical_operators.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/c_logical_operators.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/c_logical_operators.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# The value argument of send / set: one diagnostic per mistake (#1213).
add_test(NAME diag_resource_value_argument
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/resource_value_argument.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/resource_value_argument.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/resource_value_argument.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# Instances of generic methods: named as declared, no readonly hint for a
# return type a readonly method cannot have.
add_test(NAME diag_generic_method_help
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_method_help.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_method_help.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_method_help.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# `//iron:<hint>` compiler hints: unknown or misplaced ones warn (W0617).
add_test(NAME diag_iron_hints
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/iron_hints.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/iron_hints.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/iron_hints.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
add_test(NAME diag_help_quality
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/help_quality.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/help_quality.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# Incomplete exponents and tuple positions: a help line, and no cascade.
add_test(NAME diag_literal_help
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/help_literals.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/help_literals.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/help_literals.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# W0616: a value that is never null compared with null warns; a binding
# narrowed by an outer check and a nullable element do not.
add_test(NAME diag_null_compare
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/null_compare.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/null_compare.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/null_compare.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# W0620: a Result used as a statement warns in every statement position; a
# value that is used, `val _ = ...`, an optional and another enum do not.
add_test(NAME diag_result_discarded
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/result_discarded.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/result_discarded.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/result_discarded.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# W0620 where the failure is held and never looked at (#3274): a task that
# nothing awaits, a name that is never read. result_unread.iron marks each
# line that must warn; no other line may. The language server agrees.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    add_test(NAME diag_result_unread
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/result_unread.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(diag_result_unread PROPERTIES
        PASS_REGULAR_EXPRESSION "result_unread OK" TIMEOUT 600)
endif()

# A call or field read on a receiver that already failed adds no error.
add_test(NAME diag_error_receiver
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/error_receiver.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/error_receiver.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/error_receiver.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

add_test(NAME diag_ownership_operations
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/ownership_operations.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/ownership_operations.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# A nocopy capture that is not a borrow (#512): labels, note and the rc help.
add_test(NAME diag_nocopy_capture
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/nocopy_capture.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/nocopy_capture.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# A declaration with a syntax error still binds its names (no undefined
# identifier cascade in `ironc check`).
add_test(NAME diag_broken_declaration
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/broken_declaration.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/broken_declaration.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/broken_declaration.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# A mutating call on a val suggests `readonly` when the method never
# changes self.
add_test(NAME diag_readonly_hint
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/readonly_hint.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/readonly_hint.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/readonly_hint.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# E0264 writes out the init the object needs.
add_test(NAME diag_init_help
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/init_help.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/init_help.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# `ironc check --target web` runs the web-only passes (it analyzed every
# file as native): await on the web target is E0501.
add_test(NAME check_web_await
    COMMAND $<TARGET_FILE:ironc> check --target web
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/web_await.iron)
set_tests_properties(check_web_await PROPERTIES
    PASS_REGULAR_EXPRESSION "error\\[E0501\\]")

# IO.read_line reads standard input and is null at its end (manual 9.5).
if(UNIX)
    add_test(NAME read_line_stdin
        COMMAND sh -c "printf 'hello\\nworld\\n' | \"$<TARGET_FILE:ironc>\" run \"${CMAKE_SOURCE_DIR}/tests/integration/stdin/read_line.iron\"")
    set_tests_properties(read_line_stdin PROPERTIES
        PASS_REGULAR_EXPRESSION "\\[hello\\] \\[world\\] \\[end of input\\] \\[end of input\\]")
endif()

# A program without main is reported by build, not by the linker.
add_test(NAME build_no_main
    COMMAND $<TARGET_FILE:ironc> build
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/no_main.iron
        --output ${CMAKE_BINARY_DIR}/no_main_bin)
set_tests_properties(build_no_main PROPERTIES
    PASS_REGULAR_EXPRESSION "has no `func main\\(\\)`"
    FAIL_REGULAR_EXPRESSION "Undefined symbols|undefined reference")

# #322: no cascade from a type named like a stdlib type, no suggestion of a
# compatibility no-op, and the help for changing a map's get() copy.
add_test(NAME diag_issue_322
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_322.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_322.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_322.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# #1592: a type name declared twice silences the missing fields and methods
# of that type, of an object named like an enum, an interface or a library
# type, and of nothing else.
add_test(NAME diag_issue_1592_duplicates
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_duplicates.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_duplicates.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_duplicates.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# #1592: a patch is not a second declaration: the patched object still gets
# "no field" and "no method", and a library private field stays private.
add_test(NAME diag_issue_1592_patch
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_patch.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_patch.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/issue_1592_patch.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# Generic instances are named as written in diagnostics.
add_test(NAME diag_generic_names
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_names.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_names.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_names.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# E0328 for a list passed to a var parameter and again in the same call.
add_test(NAME diag_var_list_alias
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/var_list_alias.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/var_list_alias.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# W0605 for arena objects whose fields own memory (#330).
add_test(NAME diag_arena_owned_fields
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/arena_owned_fields.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/arena_owned_fields.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/arena_owned_fields.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# W0613 for a var assigned only in `in a { }` or a deferred block.
add_test(NAME diag_var_assigned_in_arena_block
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/var_assigned_in_arena_block.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/var_assigned_in_arena_block.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/var_assigned_in_arena_block.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
add_test(NAME diag_index_non_indexable
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/index_non_indexable.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/index_non_indexable.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/index_non_indexable.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
add_test(NAME diag_constant_range
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/constant_range.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/constant_range.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/constant_range.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
add_test(NAME diag_comptime_unsupported
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_unsupported.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_unsupported.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_unsupported.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# Every construct compile-time evaluation leaves out is E0231.
add_test(NAME diag_comptime_boundary
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_boundary.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_boundary.expected_help
        -DFORBIDDEN=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/comptime_boundary.forbidden
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)
# A read-only pointer does not write its pointee; no implicit Int32 -> Int.
add_test(NAME diag_pointer_and_numeric_rules
    COMMAND ${CMAKE_COMMAND}
        -DIRONC=$<TARGET_FILE:ironc>
        -DSOURCE=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/pointer_and_numeric_rules.iron
        -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/pointer_and_numeric_rules.expected_help
        -P ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_help.cmake)

# A diagnostic is reported once even when two passes find it.
add_test(NAME diag_reported_once
    COMMAND $<TARGET_FILE:ironc> check
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/unknown_variant_once.iron)
set_tests_properties(diag_reported_once PROPERTIES
    PASS_REGULAR_EXPRESSION "E0228"
    FAIL_REGULAR_EXPRESSION "\\[E0228\\].*\\[E0228\\]")

# Under --no-optimize a pub getter inlined into a drop block or mutating
# method stored the receiver pointer into a value slot (C did not compile).
add_test(NAME no_optimize_getter_in_drop
    COMMAND $<TARGET_FILE:ironc> run --no-optimize
        ${CMAKE_SOURCE_DIR}/tests/integration/v4/regressions/no_optimize_getter_in_drop.iron)
set_tests_properties(no_optimize_getter_in_drop PROPERTIES
    PASS_REGULAR_EXPRESSION "bumped 4\n4\ndrop 4")

# A diagnostic inside a generic instance names the template's line (#594).
add_test(NAME diag_generic_instance_location
    COMMAND $<TARGET_FILE:ironc> check
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/generic_instance_location.iron)
set_tests_properties(diag_generic_instance_location PROPERTIES
    PASS_REGULAR_EXPRESSION "E0328[^\n]*\n[^\n]*generic_instance_location\\.iron:11:25")

# An `@file:` comment (the test harness's file marker) in user source is a
# plain comment: diagnostics after it keep this file's name and lines. Only
# multi-file test mode honors it.
add_test(NAME diag_file_marker_user_source
    COMMAND $<TARGET_FILE:ironc> check
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/file_marker_user_source.iron)
set_tests_properties(diag_file_marker_user_source PROPERTIES
    PASS_REGULAR_EXPRESSION "file_marker_user_source\\.iron:8:.*file_marker_user_source\\.iron:12:"
    FAIL_REGULAR_EXPRESSION "elsewhere\\.iron:[0-9]")
add_test(NAME diag_file_marker_build_user_source
    COMMAND $<TARGET_FILE:ironc> build
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/file_marker_user_source.iron
        -o ${CMAKE_BINARY_DIR}/file_marker_user_source.out)
set_tests_properties(diag_file_marker_build_user_source PROPERTIES
    PASS_REGULAR_EXPRESSION "file_marker_user_source\\.iron:8:.*file_marker_user_source\\.iron:12:"
    FAIL_REGULAR_EXPRESSION "elsewhere\\.iron:[0-9]")
add_test(NAME diag_file_marker_test_mode
    COMMAND $<TARGET_FILE:ironc> check
        ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/file_marker_user_source.iron)
set_tests_properties(diag_file_marker_test_mode PROPERTIES
    ENVIRONMENT "IRON_MULTI_FILE_TEST=1"
    PASS_REGULAR_EXPRESSION "--> elsewhere\\.iron:[0-9]+:.*--> quoted elsewhere\\.iron:2:"
    FAIL_REGULAR_EXPRESSION "file_marker_user_source\\.iron:[0-9]")

# An unknown command prints a short error and where to look, not the help.
add_test(NAME iron_unknown_command COMMAND $<TARGET_FILE:iron> bogus)
set_tests_properties(iron_unknown_command PROPERTIES
    WILL_FAIL FALSE
    PASS_REGULAR_EXPRESSION "unknown command 'bogus'.*Run 'iron --help'"
    FAIL_REGULAR_EXPRESSION "Subcommands")
# #312: stepping through a --debug build visits the Iron lines in order.
if(NOT WIN32)
  add_test(NAME debug_stepping_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_stepping_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_stepping_smoke PROPERTIES PROCESSORS 2 TIMEOUT 120)
endif()
# #595: a breakpoint stops when the program reaches its line, not earlier.
if(NOT WIN32)
  add_test(NAME debug_line_order_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_line_order_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_line_order_smoke PROPERTIES TIMEOUT 120)
endif()
# #312: `ironc build --debug` maps debug info to the .iron source.
if(NOT WIN32)
  add_test(NAME debug_info_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_info_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_info_smoke PROPERTIES PROCESSORS 2 TIMEOUT 120)
  # lib/debug's gdb and LLDB value formatters.
  add_test(NAME debug_values_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_values_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_values_smoke PROPERTIES PROCESSORS 2 TIMEOUT 120)
  add_test(NAME debug_c_reserved_names
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_c_reserved_names.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_c_reserved_names PROPERTIES TIMEOUT 120)
  # The list formatters gather the elements of a layout: soa list from its
  # columns.
  add_test(NAME debug_soa_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_soa_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_soa_smoke PROPERTIES TIMEOUT 120)
  # #388: the compiler's temporaries carry no debug info, so gdb and lldb
  # used directly list only Iron names (IRON_DEBUG_TEMPORARIES=1 keeps them).
  add_test(NAME debug_temporaries_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_temporaries_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_temporaries_smoke PROPERTIES PROCESSORS 2 TIMEOUT 180)
endif()

# `iron` started through a symlink (a bin/ link on PATH) still finds the
# ironc next to the real binary (macOS used to look next to the link).
if(NOT WIN32)
  add_test(NAME iron_through_symlink
           COMMAND sh -c "rm -rf \"$1\" && mkdir -p \"$1\" && ln -s \"$2\" \"$1/iron\" && \"$1/iron\" check \"$3\""
                   sh ${CMAKE_BINARY_DIR}/iron_link_bin $<TARGET_FILE:iron>
                   ${CMAKE_SOURCE_DIR}/tests/integration/check_only/nullable_type_args_ctor_elements.iron)
  set_tests_properties(iron_through_symlink PROPERTIES FAIL_REGULAR_EXPRESSION "failed to spawn")
endif()

add_test(NAME iron_new_hint COMMAND $<TARGET_FILE:iron> new demo)
set_tests_properties(iron_new_hint PROPERTIES
    PASS_REGULAR_EXPRESSION "iron init <name>")

# Programs that must type-check (`ironc check` exit 0) but do not build yet.
add_test(NAME check_only_nullable_type_args_ctor_elements
    COMMAND $<TARGET_FILE:ironc> check
        ${CMAKE_SOURCE_DIR}/tests/integration/check_only/nullable_type_args_ctor_elements.iron)

# `test "name" { ... }` blocks: ironc test builds them into one binary and
# runs each in its own process; iron test does the same for a project.
set(_tb "${CMAKE_SOURCE_DIR}/tests/integration/test_blocks")
add_test(NAME test_blocks_all_pass
         COMMAND ironc test "${_tb}/all_pass.iron")
set_tests_properties(test_blocks_all_pass PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 300)
add_test(NAME test_blocks_all_pass_counts
         COMMAND ironc test "${_tb}/all_pass.iron")
set_tests_properties(test_blocks_all_pass_counts PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 300
    PASS_REGULAR_EXPRESSION "6 passed, 0 failed")
add_test(NAME test_blocks_mixed_reports
         COMMAND ironc test "${_tb}/mixed.iron")
set_tests_properties(test_blocks_mixed_reports PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 300
    PASS_REGULAR_EXPRESSION "test add works \\.\\.\\. ok.*test add is wrong on purpose \\.\\.\\. FAILED.*assert_eq at [^\n]*mixed\\.iron:16: expected 5, got 4.*test index out of range \\.\\.\\. FAILED.*printed before the panic.*site: [^\n]*mixed\\.iron:23.*1 passed, 2 failed")
add_test(NAME test_blocks_mixed_fails
         COMMAND ironc test "${_tb}/mixed.iron")
set_tests_properties(test_blocks_mixed_fails PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 300 WILL_FAIL TRUE)
add_test(NAME test_blocks_filter
         COMMAND ironc test "${_tb}/mixed.iron" works)
set_tests_properties(test_blocks_filter PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 300
    PASS_REGULAR_EXPRESSION "1 passed, 0 failed, 2 filtered out")
add_test(NAME test_blocks_project
         COMMAND ${CMAKE_COMMAND} -DIRON=$<TARGET_FILE:iron>
                 -DWORK=${CMAKE_BINARY_DIR}/test_blocks_project
                 -P "${_tb}/project_test.cmake")
set_tests_properties(test_blocks_project PROPERTIES
    LABELS "integration;test-blocks" TIMEOUT 600)

# Phase 2 — CLI flag surface smoke tests

add_test(
    NAME test_ironc_usage_lists_target
    COMMAND ironc
)
set_tests_properties(test_ironc_usage_lists_target PROPERTIES
    PASS_REGULAR_EXPRESSION "--target"
)

add_test(
    NAME test_ironc_usage_lists_release
    COMMAND ironc
)
set_tests_properties(test_ironc_usage_lists_release PROPERTIES
    PASS_REGULAR_EXPRESSION "--release"
)

if(NOT WIN32)
    add_test(
        NAME test_ironc_target_unknown
        COMMAND /bin/sh -c "echo 'func main() {}' > /tmp/iron_test_target_unk.iron && OUT=$($<TARGET_FILE:ironc> build --target=bogus /tmp/iron_test_target_unk.iron 2>&1); RC=$?; if [ $RC -eq 0 ]; then echo 'FAIL: ironc should have exited non-zero'; exit 1; fi; echo \"$OUT\" | grep -q 'valid targets: native, web' || { echo 'FAIL: error message missing expected substring:'; echo \"$OUT\"; exit 1; }; echo OK; exit 0"
    )

    add_test(
        NAME test_ironc_target_web_smoke
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/web/modules.sh $<TARGET_FILE:ironc>
    )
endif()

# Phase 2 — emsdk pin-discipline invariants.
# src/cli/build_web.c and the new Phase 2 headers MUST NOT hard-code the
# version string "4.0.23" — the version is read from .emsdk-version at runtime.

# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(
        NAME test_emsdk_pin_discipline
        COMMAND /bin/sh -c "! grep -Fq '4.0.23' \"${CMAKE_SOURCE_DIR}/src/cli/build_web.c\""
    )
    set_tests_properties(test_emsdk_pin_discipline PROPERTIES
        LABELS "phase2-invariant"
    )
endif()

# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(
        NAME test_emsdk_pin_discipline_headers
        COMMAND /bin/sh -c "! grep -Fq '4.0.23' \"${CMAKE_SOURCE_DIR}/src/cli/build_web.h\" \"${CMAKE_SOURCE_DIR}/src/cli/web_config.h\""
    )
    set_tests_properties(test_emsdk_pin_discipline_headers PROPERTIES
        LABELS "phase2-invariant"
    )
endif()

# ── WEB-RUNTIME-07 portability grep invariant ──────────────────────────────
# Fails the local build if iron_rc.c / iron_builtins.c / iron_collections.c
# gain a reference to any of these non-portable APIs under -Wall -Werror on
# emcc. The full emcc try-compile runs in CI (.github/workflows/web.yml);
# this local grep gives development-time feedback without requiring a local
# emsdk install. The ERE alternation matches headers + symbols that are
# currently absent from all three files.
# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(
        NAME test_runtime_files_portability_grep
        COMMAND /bin/sh -c "! grep -E 'sysconf|pthread_attr|sigaction|sys/wait\\.h|sys/resource\\.h' \"${CMAKE_SOURCE_DIR}/src/runtime/iron_rc.c\" \"${CMAKE_SOURCE_DIR}/src/runtime/iron_builtins.c\" \"${CMAKE_SOURCE_DIR}/src/runtime/iron_collections.c\""
    )
    set_tests_properties(test_runtime_files_portability_grep PROPERTIES
        LABELS "unit;web-portability"
    )
endif()

# ── Phase 4 plan-02: WEB-RUNTIME-06 iron_time_web.c symbol gate ─────────────
# Fails the local build if src/stdlib/iron_time_web.c loses any of the 9
# public symbols declared in src/stdlib/iron_time.h. Catches accidental
# rename drift without requiring a local emsdk install. The full emcc
# try-compile runs in CI (.github/workflows/web.yml probe step), which
# covers type + syntax drift; this grep covers symbol-presence drift.
# Labels `unit;web-portability` so `ctest -L web-portability` runs this
# gate alongside the Phase 3 runtime-files portability grep.
# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(
        NAME test_iron_time_web_symbols
        COMMAND /bin/sh -c "\
    set -e; \
    F=\"${CMAKE_SOURCE_DIR}/src/stdlib/iron_time_web.c\"; \
    test -f \"$F\" || { echo 'FAIL: iron_time_web.c missing'; exit 1; }; \
    for sym in Iron_time_now Iron_time_now_ms Iron_time_now_ns Iron_time_sleep Iron_time_sleep_ns Iron_time_since Iron_time_Timer Iron_timer_done Iron_timer_update Iron_timer_reset; do \
      grep -q \"$sym\" \"$F\" || { echo \"FAIL: $sym missing from iron_time_web.c\"; exit 1; }; \
    done; \
    echo 'OK: all 10 iron_time.h symbols present in iron_time_web.c'"
    )
    set_tests_properties(test_iron_time_web_symbols PROPERTIES
        LABELS "unit;web-portability"
    )
endif()

# ── Phase 4 plan-02: pin discipline on iron_time_web.c ──────────────────────
# Extends the Phase 2 pin-discipline invariant to the new web time shim:
# the emsdk version string 4.0.23 must live in .emsdk-version only, never
# in a source file. Same inverted-grep pattern as test_emsdk_pin_discipline.
# Runs through /bin/sh; Linux and macOS CI cover it.
if(NOT WIN32)
    add_test(
        NAME test_emsdk_pin_discipline_iron_time_web
        COMMAND /bin/sh -c "! grep -Fq '4.0.23' \"${CMAKE_SOURCE_DIR}/src/stdlib/iron_time_web.c\""
    )
    set_tests_properties(test_emsdk_pin_discipline_iron_time_web PROPERTIES
        LABELS "phase4-invariant"
    )
endif()

# ── Phase 7 plan-04: integration test + fixture + pin discipline ─────────────
#
# test_cli_parse_web validates the Phase 2 CLI parse path (--target=web,
# --target=native, unknown target, default target). Named in Phase 7 success
# criterion 7. Linux/macOS only — the #ifdef _WIN32 #error guard in
# test_cli_parse.c enforces this at compile time.

if(NOT WIN32)
    add_executable(test_cli_parse_web
        tests/integration/web/test_cli_parse.c
    )
    add_test(
        NAME test_cli_parse_web
        COMMAND test_cli_parse_web
    )
    set_tests_properties(test_cli_parse_web PROPERTIES
        LABELS "integration;phase7"
        ENVIRONMENT "IRONC_BINARY=$<TARGET_FILE:ironc>"
    )
    # Ensure ironc is built before test_cli_parse_web runs
    add_dependencies(test_cli_parse_web ironc)

    # Phase 7 pin discipline: new fixture + test files must not hardcode 4.0.23
    add_test(
        NAME test_emsdk_pin_discipline_phase7
        COMMAND /bin/sh -c "! grep -Fq '4.0.23' \"${CMAKE_SOURCE_DIR}/tests/integration/web/hello.iron\" \"${CMAKE_SOURCE_DIR}/tests/integration/web/test_cli_parse.c\""
    )
    set_tests_properties(test_emsdk_pin_discipline_phase7 PROPERTIES
        LABELS "phase7-invariant"
    )
endif()

# iron CLI tests
add_test(
    NAME test_iron_help
    COMMAND iron
)
set_tests_properties(test_iron_help PROPERTIES
    PASS_REGULAR_EXPRESSION "Subcommands:"
)

add_test(
    NAME test_iron_version
    COMMAND iron --version
)
set_tests_properties(test_iron_version PROPERTIES
    PASS_REGULAR_EXPRESSION "^iron [0-9]"
)

add_test(
    NAME test_iron_no_color
    COMMAND ${CMAKE_COMMAND} -E env NO_COLOR=1 $<TARGET_FILE:iron>
)
set_tests_properties(test_iron_no_color PROPERTIES
    PASS_REGULAR_EXPRESSION "Subcommands:"
)

# iron init tests
if(NOT WIN32)
    add_test(
        NAME test_iron_init
        COMMAND ${CMAKE_COMMAND} -E env PATH=$<TARGET_FILE_DIR:iron>:$ENV{PATH}
            sh -c "rm -rf /tmp/iron_test_init && mkdir -p /tmp/iron_test_init && cd /tmp/iron_test_init && $<TARGET_FILE:iron> init && test -f iron.toml && test -f src/main.iron && test -f .gitignore && grep -q '\\[package\\]' iron.toml && grep -q 'println' src/main.iron"
    )

    add_test(
        NAME test_iron_init_lib
        COMMAND ${CMAKE_COMMAND} -E env PATH=$<TARGET_FILE_DIR:iron>:$ENV{PATH}
            sh -c "rm -rf /tmp/iron_test_init_lib && mkdir -p /tmp/iron_test_init_lib && cd /tmp/iron_test_init_lib && $<TARGET_FILE:iron> init --lib && test -f iron.toml && test -f src/lib.iron && grep -q 'type = \"lib\"' iron.toml"
    )
endif()

# iron package-mode tests
if(NOT WIN32)
    # iron build in package mode
    add_test(
        NAME test_iron_build_package
        COMMAND /bin/sh -c "rm -rf /tmp/iron_test_build && mkdir -p /tmp/iron_test_build && cd /tmp/iron_test_build && $<TARGET_FILE:iron> init && $<TARGET_FILE:iron> build && test -f target/iron_test_build"
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_iron_build_package PROPERTIES
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:iron>:$<TARGET_FILE_DIR:ironc>:$ENV{PATH}"
    )

    # iron run in package mode
    add_test(
        NAME test_iron_run_package
        COMMAND /bin/sh -c "rm -rf /tmp/iron_test_run && mkdir -p /tmp/iron_test_run && cd /tmp/iron_test_run && $<TARGET_FILE:iron> init && $<TARGET_FILE:iron> run"
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_iron_run_package PROPERTIES
        PASS_REGULAR_EXPRESSION "Hello, Iron!"
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:iron>:$<TARGET_FILE_DIR:ironc>:$ENV{PATH}"
    )

    # iron check in package mode
    add_test(
        NAME test_iron_check_package
        COMMAND /bin/sh -c "rm -rf /tmp/iron_test_check && mkdir -p /tmp/iron_test_check && cd /tmp/iron_test_check && $<TARGET_FILE:iron> init && $<TARGET_FILE:iron> check"
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_iron_check_package PROPERTIES
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:iron>:$<TARGET_FILE_DIR:ironc>:$ENV{PATH}"
    )

    # Regression: iron build works for a freshly scaffolded project
    add_test(
        NAME test_iron_build_no_deps_still_works
        COMMAND /bin/sh -c "set -e && rm -rf /tmp/iron_test_nodeps && mkdir -p /tmp/iron_test_nodeps && cd /tmp/iron_test_nodeps && $<TARGET_FILE:iron> init && $<TARGET_FILE:iron> build && test -f target/iron_test_nodeps && ./target/iron_test_nodeps | grep -q Hello"
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(test_iron_build_no_deps_still_works PROPERTIES
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:iron>:$<TARGET_FILE_DIR:ironc>:$ENV{PATH}"
    )

    # Iron has no package manager: vendored sources under vendor/ build and
    # run, and legacy [dependencies] tables warn or fail with a vendoring hint.
    add_test(
        NAME test_iron_vendor_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/vendor_smoke.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_iron_vendor_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "vendor_smoke OK"
        ENVIRONMENT "PATH=$<TARGET_FILE_DIR:iron>:$<TARGET_FILE_DIR:ironc>:$ENV{PATH}"
    )
    # Packages: nested src/ modules, read_file and globals across files,
    # concurrent builds (tests/fuzz/mod_fuzz.py found these).
    add_test(
        NAME test_iron_package_modules_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/package_modules_smoke.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_iron_package_modules_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "package_modules_smoke OK"
        TIMEOUT 600
    )
    foreach(_phase IN ITEMS file-flags compiler package manifest)
        add_test(NAME test_cli_strict_args_smoke_${_phase}
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/cli_strict_args_smoke.sh
                    $<TARGET_FILE:iron> ${_phase})
        set_tests_properties(test_cli_strict_args_smoke_${_phase} PROPERTIES
            PASS_REGULAR_EXPRESSION "cli_strict_args_smoke OK"
            TIMEOUT 300)
    endforeach()
    add_test(
        NAME test_borrow_switches_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_switches_smoke.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_switches_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_switches_smoke OK"
        TIMEOUT 300
    )
    # `ironc check` leaves nothing allocated when it exits (#1466).
    # LeakSanitizer is unsupported on macOS and the suite runs with
    # detect_leaks=0, so the script turns it on for itself.
    if(IRON_ENABLE_SANITIZERS AND IRON_SANITIZER STREQUAL "address" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(
            NAME test_check_leaks_smoke
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/check_leaks.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_check_leaks_smoke PROPERTIES
            PASS_REGULAR_EXPRESSION "check_leaks OK"
            TIMEOUT 300
        )
    endif()
    # Doc Test directives: a misspelt one fails instead of being ignored.
    add_test(
        NAME test_doc_examples_directives_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/doc_examples_directives_smoke.sh
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_doc_examples_directives_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "doc_examples_directives_smoke OK"
        TIMEOUT 120
    )
    # The borrow audit (#1124): a run-time check names its function and
    # stamp, and says when it fired in code verified all the way down.
    add_test(
        NAME test_borrow_audit
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_audit.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_audit PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_audit OK"
        LABELS "borrow"
        TIMEOUT 300
    )
    # Verified fixes of borrow-check errors (#1126): every fix offered for
    # the traps passes once applied; the JSON shape is pinned.
    # In parts of at most 200 traps (#3060): in one piece the test reached
    # its limit on the sanitized macOS job. The number of parts follows the
    # number of traps, so it needs no edit when traps are added; a build
    # directory configured before that has larger parts, not fewer traps.
    file(GLOB _borrow_traps ${CMAKE_SOURCE_DIR}/tests/compile_fail/borrow/*.iron)
    list(LENGTH _borrow_traps _borrow_trap_count)
    math(EXPR _borrow_fix_parts "(${_borrow_trap_count} + 199) / 200")
    math(EXPR _borrow_fix_last "${_borrow_fix_parts} - 1")
    foreach(_part RANGE ${_borrow_fix_last})
        add_test(
            NAME test_borrow_fixes_${_part}
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_fixes.py
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
                    --part ${_part}/${_borrow_fix_parts}
        )
        set_tests_properties(test_borrow_fixes_${_part} PROPERTIES
            PASS_REGULAR_EXPRESSION "borrow_fixes OK"
            TIMEOUT 900
        )
    endforeach()
    # `--format=json` against the text output over the diagnostic fixtures,
    # the format of each command, and its fixes against the editor's (#3249).
    foreach(_part RANGE 3)
        add_test(
            NAME test_diagnostics_json_corpus_${_part}
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics_json.py
                    corpus $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests --part ${_part}/4
        )
        set_tests_properties(test_diagnostics_json_corpus_${_part} PROPERTIES
            PASS_REGULAR_EXPRESSION "diagnostics_json OK"
            TIMEOUT 900
        )
    endforeach()
    add_test(
        NAME test_diagnostics_json
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics_json.py
                commands $<TARGET_FILE:ironc> $<TARGET_FILE:iron>
    )
    set_tests_properties(test_diagnostics_json PROPERTIES
        PASS_REGULAR_EXPRESSION "diagnostics_json OK"
        TIMEOUT 600
    )
    if(TARGET ironls)
        add_test(
            NAME test_diagnostics_json_editor
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics_json.py
                    editor $<TARGET_FILE:ironc> $<TARGET_FILE:ironls> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_diagnostics_json_editor PROPERTIES
            PASS_REGULAR_EXPRESSION "diagnostics_json OK"
            TIMEOUT 600
        )
    endif()
    # The labels of fixes that move a value which runs `copy` or `drop`
    # blocks (#1622).
    add_test(
        NAME test_borrow_fix_labels
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_fix_labels.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
    )
    set_tests_properties(test_borrow_fix_labels PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_fix_labels OK"
        LABELS "borrow;ordering"
        TIMEOUT 300
    )
    # The behaviour label of each fix (#1163): every fix that keeps the
    # program's behaviour is run before and after, with the check off, and
    # prints the same.
    if(NOT WIN32)
        add_test(
            NAME test_borrow_fix_behaviour
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_fix_behaviour.py
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_fix_behaviour PROPERTIES
            PASS_REGULAR_EXPRESSION "borrow_fix_behaviour OK"
            LABELS "borrow;ordering"
            TIMEOUT 900
            PROCESSORS 4
        )
    endif()
    # `iron check --why` and `--why-summary` (#1129): the answers for the
    # fixtures of tests/integration/borrow_why are pinned.
    add_test(
        NAME test_borrow_why
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_why.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
    )
    set_tests_properties(test_borrow_why PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_why OK"
        TIMEOUT 300
    )
    # Dropping run-time checks (#1133): elide_checks, the flags, the reports.
    add_test(
        NAME test_elide_checks_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/elide_checks_smoke.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_elide_checks_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "elide_checks_smoke OK"
        TIMEOUT 300
    )
    # A dropped Result warns (W0620) and warnings stop a build under
    # --warnings-as-errors / warnings_as_errors (#2078).
    add_test(
        NAME test_warnings_as_errors_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/warnings_as_errors_smoke.sh
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_warnings_as_errors_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "warnings_as_errors_smoke OK"
        TIMEOUT 300
    )
    # W0601 only where the value is not known to fit the narrower type
    # (#2120): constants through bindings, checked ranges, clamped variables.
    add_test(
        NAME test_narrowing_ranges
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/narrowing_ranges.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_narrowing_ranges PROPERTIES
        PASS_REGULAR_EXPRESSION "narrowing_ranges OK"
        TIMEOUT 300
    )
    # Failing runs for borrow-check rejections (#1125): the traps with a
    # confirmed witness, the stored runnable witnesses, and storing them.
    if(NOT WIN32)
        add_test(
            NAME test_borrow_witness
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_witness.py
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_witness PROPERTIES
            PASS_REGULAR_EXPRESSION "borrow_witness OK"
            TIMEOUT 1200
            PROCESSORS 4
        )
    endif()
    # Checked capabilities (#1131): the standard library's declarations,
    # --report-caps, the `caps` key of iron.toml and library stubs.
    add_test(
        NAME test_caps_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/caps_smoke.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_caps_smoke PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "caps_smoke OK"
        TIMEOUT 600
    )
    # What a function may allocate and what may stop it: --report-allocs and
    # --report-panics (#3341).
    add_test(
        NAME test_may_report
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/may_report_test.py
                $<TARGET_FILE:ironc>)
    set_tests_properties(test_may_report PROPERTIES
        LABELS "integration" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "may_report OK")
    # The record of what a program was built from (src/cli/build_manifest.h):
    # it repeats, one change changes one entry, and it can be checked later.
    add_test(
        NAME test_build_manifest
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/build_manifest.sh
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_build_manifest PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "build_manifest OK"
        TIMEOUT 3600
    )
    # [vendor.NAME] caps in iron.toml: the program's limit on a vendored
    # library, and the ways a library might get past it (#3275).
    add_test(
        NAME test_vendor_caps
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/vendor_caps.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_vendor_caps PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "vendor_caps OK"
        TIMEOUT 900
    )
    # Capability bounds that hold build and run.
    add_test(
        NAME test_caps_accept
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/run_iron_fixtures.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests/integration/caps
    )
    set_tests_properties(test_caps_accept PROPERTIES LABELS "integration")
    # The C object cache (src/cli/cc_cache.h): reuse, keys, invalidation,
    # opting out, an unusable cache directory and parallel cold builds.
    add_test(
        NAME test_c_cache_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/c_cache_smoke.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_c_cache_smoke PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "c_cache_smoke OK"
        TIMEOUT 600
    )
    # The generated C cut into units (src/cli/c_units.h, #3513): a program of
    # each directory of the corpus prints the same with the cut forced, and
    # an edit of a large program compiles one unit.
    add_test(
        NAME test_c_units_same_output
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/c_units/same_output.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_c_units_same_output PROPERTIES
        LABELS "integration"
        TIMEOUT 3600
    )
    add_test(
        NAME test_c_units_edit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/c_units/edit_one_unit.py
                $<TARGET_FILE:iron> $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_c_units_edit PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "edit_one_unit OK"
        TIMEOUT 3600
    )
    # The kept results of whole commands (src/cli/result_cache.h, #3515):
    # against fresh ones while a package is edited at random; that every
    # source of the compiler that does I/O is recorded; and what a build
    # opened, as strace saw it, against what the entry says it read.
    add_test(
        NAME test_command_cache_edits
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/command_cache/edits.py
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}/tests/integration
    )
    set_tests_properties(test_command_cache_edits PROPERTIES
        LABELS "integration"
        TIMEOUT 3600
    )
    add_test(
        NAME test_command_cache_sources
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/command_cache/sources.py ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_command_cache_sources PROPERTIES LABELS "unit")
    add_test(
        NAME test_command_cache_inputs
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/command_cache/inputs.py $<TARGET_FILE:iron>
    )
    set_tests_properties(test_command_cache_inputs PROPERTIES
        LABELS "integration"
        TIMEOUT 1200
    )
    # --dev and `dev` in [build] of iron.toml (#3514).
    add_test(
        NAME test_dev_build
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/dev_build.py
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}/tests/integration
    )
    set_tests_properties(test_dev_build PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "dev_build OK"
        PROCESSORS 2
        TIMEOUT 1800
    )
    # The level the C compiler is given: --release no lower than a default
    # build.
    add_test(
        NAME test_optimization_level
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/optimization_level.sh $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_optimization_level PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "optimization_level OK"
        TIMEOUT 600
    )
    # Skipping a test whose inputs are unchanged since it last passed
    # (#1560, docs/dev/test-result-cache.md): the build key and the fixture
    # runner's use of it. Each of the generated C, the runtime, the
    # expected output, the flags and the toolchain runs the test again.
    add_test(
        NAME test_result_cache_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/result_cache_smoke.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_result_cache_smoke PROPERTIES
        LABELS "integration"
        PASS_REGULAR_EXPRESSION "result_cache_smoke OK"
        PROCESSORS 2
        TIMEOUT 900
    )
    add_test(
        NAME test_temporary_drops
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/run_iron_fixtures.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests/integration/temporary_drops
    )
    set_tests_properties(test_temporary_drops PROPERTIES LABELS "integration")
    add_test(
        NAME test_borrow_corpus
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_corpus.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
    )
    # The runner reports failures by exit status and prints the program's
    # output for diagnosis. Give the suite room for the per-program deadlines.
    set_tests_properties(test_borrow_corpus PROPERTIES TIMEOUT 1200)
    # The corpus of conventional programs (#1782): ordinary application code
    # is accepted in the default mode, with --borrow-check=on and with strict,
    # builds, runs and prints what it should; ordinary mistakes are rejected.
    # The run prints the rate of wrongly rejected programs; known.txt holds
    # the failures that are filed. The memcheck run adds valgrind (errors and
    # leaks) and is skipped where valgrind is not installed.
    add_test(
        NAME test_conventional_corpus
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/conventional/run_corpus.py
                $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}/tests/conventional --jobs 4
    )
    set_tests_properties(test_conventional_corpus PROPERTIES
        LABELS "integration;borrow;conventional" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "conventional corpus OK")
    add_test(
        NAME test_conventional_generated
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/conventional/generate.py --check
                ${CMAKE_SOURCE_DIR}/tests/conventional
    )
    set_tests_properties(test_conventional_generated PROPERTIES LABELS "integration;conventional")
    if(NOT WIN32)
        add_test(
            NAME test_conventional_corpus_memcheck
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/conventional/run_corpus.py
                    $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}/tests/conventional --jobs 4 --valgrind
        )
        set_tests_properties(test_conventional_corpus_memcheck PROPERTIES
            LABELS "integration;conventional;memcheck" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "conventional corpus (OK|SKIPPED)")
    endif()
    # An operand changed by a later operand of the same operation (#1522):
    # the rejected programs read freed memory when the checker is off, the
    # accepted ones run clean, both under valgrind where it is installed.
    if(NOT WIN32)
        # One test for each group of fixtures (the script's third argument).
        foreach(_group rejected kept stopped changed)
            set(_name test_borrow_operands_${_group}_memcheck)
            add_test(
                NAME ${_name}
                COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_operands_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests ${_group}
            )
            set_tests_properties(${_name} PROPERTIES
                LABELS "integration;borrow" TIMEOUT 900
                PASS_REGULAR_EXPRESSION "borrow_operands_memcheck (OK|SKIPPED)")
        endforeach()
    endif()
    # An element or a slice of an array of fixed size or a bounded vector
    # whose index or bound replaces an element of the array (#2899): the
    # array is read after the index, and each program runs clean under
    # valgrind in the default, the release and the unoptimized build.
    if(NOT WIN32)
        add_test(
            NAME test_fixed_array_index_after_call_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/fixed_array_index_after_call_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_fixed_array_index_after_call_memcheck PROPERTIES
            LABELS "integration;codegen" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "fixed_array_index_after_call_memcheck (OK|SKIPPED)")
    endif()
    # The list a slice, a subscript, `get`, `get_unchecked` or an element
    # store works in, whose bounds or index free it (#2892): a default
    # build makes no memory error, a store lands in the list the index
    # left, and the checker rejects the program where it runs. One program
    # in eleven here; the whole matrix (matrix.py without --stride) when
    # one of these arms of the lowering changes.
    if(NOT WIN32)
        add_test(NAME test_index_operand_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/index_operand/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/index_operand_matrix -j 4 --stride 11)
        set_tests_properties(test_index_operand_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "index_operand_matrix (OK|SKIPPED)")
    endif()
    # A handle read with `get` or `get_unchecked` of a list of handles
    # (#2549): every use of it, on every way to the list, leaves the count
    # of the list as it was. One program in five here; the whole matrix
    # (matrix.py without --stride) when the lowering of `get` changes.
    if(NOT WIN32)
        add_test(NAME test_list_get_handle_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/list_get_handle/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/list_get_handle_matrix -j 4 --stride 5)
        set_tests_properties(test_list_get_handle_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "list_get_handle_matrix OK")
    endif()
    # `self` captured by a closure or a task, by kind of method and by what
    # becomes of the closure (#2594): over with the call it runs clean, past
    # the call it is E0271 on every build.
    if(NOT WIN32)
        add_test(NAME test_self_capture_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/self_capture/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/self_capture_matrix -j 4)
        set_tests_properties(test_self_capture_matrix PROPERTIES
            LABELS "integration;memcheck" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "self_capture_matrix OK")
    endif()
    # An arena held by an object is destroyed once, with the object (#1872).
    if(NOT WIN32)
        add_test(
            NAME test_arena_field_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/arena_field_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_arena_field_memcheck PROPERTIES
            LABELS "integration;codegen;memcheck" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "arena_field_memcheck (OK|SKIPPED)")
    endif()
    # An optional place left null under a call that was given the address
    # of its value (#2336): the program stops, under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_optional_pin_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/optional_pin_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_optional_pin_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "optional_pin_memcheck (OK|SKIPPED)")
    endif()
    # The same, generated (#2336): where the place is, how the call is
    # given the value, what the callee does to the place, what the value
    # owns. A stop exactly where the place is null under the call, the
    # computed output everywhere else.
    if(NOT WIN32)
        add_test(
            NAME test_optional_pin_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/optional_pin_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_optional_pin_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "optional_pin_matrix (OK|SKIPPED)")
    endif()
    # A `nocopy` object that is no optional, given where the parameter is the
    # optional of its type (#3180): each program does what it does with a
    # parameter of the object's own type, under valgrind.
    if(NOT WIN32)
        foreach(shard 1 2 3)
            add_test(
                NAME test_plain_in_optional_matrix_${shard}
                COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/plain_in_optional_matrix.py
                        $<TARGET_FILE:ironc> --jobs 4 --shard ${shard}/3
            )
            set_tests_properties(test_plain_in_optional_matrix_${shard} PROPERTIES
                LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
                PASS_REGULAR_EXPRESSION "plain_in_optional_matrix OK")
        endforeach()
    endif()
    # `"{a}"` for a `T?` is the call of T.to_string() (#3686): where the
    # value lies by what to_string() does beside it, the same answer for a
    # `T?` as for a `T` in the three modes; what is accepted runs the same.
    if(NOT WIN32)
        add_test(
            NAME test_optional_text_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/optional_text_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_optional_text_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "optional_text_matrix OK")
    endif()
    # A `nocopy` value in an optional, given by value and read at the
    # caller's place after the place was left null or given another value
    # (#3068): what the parameter is, how it is read, what happens to the
    # place. The new value or a stop, no memory error under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_lent_optional_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/lent_optional_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_lent_optional_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_optional_matrix OK")
    endif()
    # A view of a `val` copy of an array of fixed size, a bounded vector or a
    # value that holds one reads the copy, whatever is written to the place it
    # was copied from (#3223).
    if(NOT WIN32)
        add_test(
            NAME test_copied_array_view_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/copied_array_view_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_copied_array_view_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "copied_array_view_matrix OK")
    endif()
    # A value moved out of a variable with take() is read from storage of its
    # own, not from the variable, whatever is assigned to that next (#3830).
    if(NOT WIN32)
        add_test(
            NAME test_taken_value_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/taken_value_matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/taken_value_matrix -j 4
        )
        set_tests_properties(test_taken_value_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "taken_value_matrix OK")
    endif()
    # A closure that captures a lock, a channel or an arena holds its own
    # reference to it (#2610): what the handle is, how it is bound, how the
    # closure outlives the block of the binding. The computed output, no
    # memory error and no leak under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_closure_handle_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/closure_handle_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_closure_handle_matrix PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "closure_handle_matrix (OK|SKIPPED)")
    endif()
    # A captured variable beside a parameter or local of the same name in a
    # function that is inlined into the lambda, task or parallel for (#3149):
    # bodies, kinds of captured value and callees, in the default mode, with
    # --no-optimize and with --debug.
    if(NOT WIN32)
        add_test(
            NAME test_capture_name_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/capture_name_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_capture_name_matrix PROPERTIES
            LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "capture_name_matrix OK")
    endif()
    # A `shared` handle given to a function value whose lambda starts a task
    # (#2557): ways the value is made, kept and called, by ways the handle
    # gets to it. A race is E0379 in a marked function, with `on` and `strict`.
    if(NOT WIN32)
        add_test(
            NAME test_function_value_task_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/function_value_task_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_function_value_task_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "function_value_task_matrix OK")
    endif()
    # A heap or arena binding captured by a lambda, a task or a parallel for,
    # and again by a body inside that one (#2660, #2794): the binding, the
    # bodies, a read or a write. The computed output, no memory error and no
    # leak under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_heap_capture_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/heap_capture_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_heap_capture_matrix PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "heap_capture_matrix (OK|SKIPPED)")
    endif()
    # An object behind a heap or arena binding given by value to a call whose
    # later operand changes it (#2973): kinds of object by bindings, each
    # given to a function, a method, an init, a function value, a method of an
    # interface, a `T?` parameter and as a receiver, compared with the same
    # object in a local, under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_heap_argument_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/heap_argument_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_heap_argument_matrix PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "heap_argument_matrix (OK|SKIPPED)")
    endif()
    # A copy of a value that holds or keeps a nocopy part (#2612): kinds of
    # value by ways a second owner is asked for (get() of a lock guard,
    # copy(), a binding, an insertion, a shared allocation). Every cell is
    # an error in the three modes or names the open issue that holds it;
    # the same copies of values that can be copied run under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_nocopy_copy_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/nocopy_copy_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_nocopy_copy_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "nocopy_copy_matrix OK")
    endif()
    # An element that leaves its bounded vector under a call that was given
    # its address (#2483): the program stops, under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_bounded_pin_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/bounded_pin_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_bounded_pin_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "bounded_pin_memcheck (OK|SKIPPED)")
    endif()
    # The same, generated (#2483): where the vector is, how the call is
    # given the element, what is done to the vector, what the element
    # owns. A stop exactly where the element is no longer in the vector
    # under the call, the computed output everywhere else.
    if(NOT WIN32)
        add_test(
            NAME test_bounded_pin_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/bounded_pin_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_bounded_pin_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 3000
            PASS_REGULAR_EXPRESSION "bounded_pin_matrix (OK|SKIPPED)")
    endif()
    # An interface value replaced under a call that was given an address
    # in the implementor an `is` test found (#2849): the program stops,
    # under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_narrowed_pin_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/narrowed_pin_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_narrowed_pin_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "narrowed_pin_memcheck (OK|SKIPPED)")
    endif()
    # The same, generated (#2849): where the interface value is, how the
    # call is given a part of the implementor, what is done to the place,
    # and whether the implementor is kept in the value or behind a
    # pointer. A stop exactly where the value is replaced or released
    # under the call, the computed output everywhere else.
    if(NOT WIN32)
        add_test(
            NAME test_narrowed_iface_pin_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/narrowed_iface_pin_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_narrowed_iface_pin_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 3000
            PASS_REGULAR_EXPRESSION "narrowed_iface_pin_matrix (OK|SKIPPED)")
    endif()
    # A pointer to an element of a bounded vector that is kept and read
    # after the element left (#2848), generated: where the vector is, how
    # the pointer is made, what is done to the vector, what the element
    # owns. A stop at the read exactly where the slot was left without an
    # element in between, the computed output everywhere else.
    if(NOT WIN32)
        add_test(
            NAME test_bounded_ptr_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/bounded_ptr_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_bounded_ptr_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 3000
            PASS_REGULAR_EXPRESSION "bounded_ptr_matrix (OK|SKIPPED)")
    endif()
    # A pointer into the value of a null-checked or `is`-tested place that
    # is kept and read after the place was left null or was given another
    # value (#2995), under valgrind where it is installed.
    if(NOT WIN32)
        add_test(
            NAME test_narrowed_ptr_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/narrowed_ptr_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_narrowed_ptr_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "narrowed_ptr_matrix (OK|SKIPPED)")
    endif()
    # `set` and `set_unchecked` replace an element as `xs[i] = v` does on
    # an array of fixed size, a bounded vector and a list (#2373): every
    # kind of element, the replaced one released once and at the same
    # point, under valgrind where it is installed.
    if(NOT WIN32)
        add_test(
            NAME test_element_set_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/element_set_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_element_set_matrix PROPERTIES
            LABELS "integration;codegen;memcheck" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "element_set_matrix OK")
        # The same with the pins: an element replaced or left null under a
        # call that uses it stops the program as `xs[i] = v` does, and the
        # programs of the issue, under valgrind.
        add_test(
            NAME test_element_set_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/element_set_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_element_set_memcheck PROPERTIES
            LABELS "integration;codegen;memcheck" TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "element_set_memcheck (OK|SKIPPED)")
    endif()
    # Elements of a bounded vector shifted or handed out under a reader
    # that holds one by its address (#2045): every sequence of one or two
    # operations against each kind of reader, the output a model predicts
    # or the stop, under valgrind where it is installed.
    if(NOT WIN32)
        add_test(
            NAME test_bounded_moved_sweep
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/bounded_moved_sweep.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/bounded_moved_sweep
        )
        set_tests_properties(test_bounded_moved_sweep PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "bounded_moved_sweep (OK|SKIPPED)")
    endif()
    # The first set lane of a mask of 16 bytes, without its bits (#3519).
    if(NOT WIN32)
        add_test(NAME test_first_lane
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/first_lane.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_first_lane PROPERTIES
            LABELS "integration;codegen" TIMEOUT 300 PASS_REGULAR_EXPRESSION "first_lane OK")
    endif()
    # The String of an assertion's text is made where it fails (#3520).
    if(NOT WIN32)
        add_test(NAME test_assert_text
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/assert_text.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_assert_text PROPERTIES
            LABELS "integration;codegen" TIMEOUT 300 PASS_REGULAR_EXPRESSION "assert_text OK")
    endif()
    # min, max, clamp and abs of Ints are no calls (#3521).
    if(NOT WIN32)
        add_test(NAME test_int_builtins_inline
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/int_builtins_inline.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_int_builtins_inline PROPERTIES
            LABELS "integration;codegen" TIMEOUT 300 PASS_REGULAR_EXPRESSION "int_builtins_inline OK")
    endif()
    # A task that is still running when main returns uses the globals and
    # the runtime's worker pools until the process ends (#1929, #2049):
    # the programs of the issues run several times under valgrind, where
    # it is installed, and none reads or writes freed memory.
    if(NOT WIN32)
        add_test(
            NAME test_tasks_at_exit_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/tasks_at_exit_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_tasks_at_exit_memcheck PROPERTIES
            LABELS "integration" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "tasks_at_exit_memcheck (OK|SKIPPED)")
    endif()
    # Loops whose index leaves the list or view stop in every build: the
    # bounds check elimination keeps the check (#3531).
    if(NOT WIN32)
        add_test(
            NAME test_bounds_kept
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/bounds_kept.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_bounds_kept PROPERTIES
            LABELS "integration" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "bounds_kept OK")
    endif()
    # The end of a task handle waits for the task (#3296): the shapes that
    # wait for ever, a panic and OS.exit under a live handle, and the
    # fixtures under valgrind and the thread sanitizer.
    if(NOT WIN32)
        add_test(
            NAME test_task_handle_end
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/task_handle_end.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_task_handle_end PROPERTIES
            LABELS "integration;tsan" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "task_handle_end OK"
            SKIP_REGULAR_EXPRESSION "task_handle_end SKIP")
    endif()
    # TaskGroup (#3348): requests to stop that race with the end of a task,
    # as they are, under schedules and under the thread sanitizer; answers
    # nobody reads under valgrind; panics, misuse and a wait that goes on.
    if(NOT WIN32)
        add_test(
            NAME test_task_group
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/task_group.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_task_group PROPERTIES
            LABELS "integration;tsan" TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "task_group OK")
    endif()
    # ch.close() and ch.next() (#3611): a close that races with those that
    # send, receive and wait, as task_group above.
    if(NOT WIN32)
        add_test(
            NAME test_channel_close
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/channel_close.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_channel_close PROPERTIES
            LABELS "integration;tsan" TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "channel_close OK")
    endif()
    # A match arm that reads a payload in place after its subject was
    # replaced (#1571): rejected on every build, and the same programs read
    # freed memory, or stop at a run-time pin, when built with
    # --no-borrow-check; the near misses run clean. Where other code can
    # reach the subject the generated code holds it for the arm (#1994):
    # those programs, and the shapes a default build accepts
    # (tests/integration/match_held), run clean and leak nothing.
    if(NOT WIN32)
        add_test(
            NAME test_borrow_match_view_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_match_view_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_match_view_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "borrow_match_view_memcheck (OK|SKIPPED)")
    endif()
    # An element changed under the `for` loop that reads it (#1538): each
    # program of tests/compile_fail/borrow/for_element_* is rejected in the
    # three modes, and fails at run time (a read of freed memory under
    # valgrind, or a stop at a bounds check) when built without the rule;
    # the near misses run clean and leak nothing.
    if(NOT WIN32)
        add_test(
            NAME test_borrow_for_element_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_for_element_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_for_element_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "borrow_for_element_memcheck (OK|SKIPPED)")
    endif()
    # A view does not outlive the block of what it is a view of (#2710):
    # the matrix of tests/integration/view_outlives_block, kinds of block by
    # kinds of source. Each marked line is its error in the three modes,
    # and the correct programs run clean under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_view_outlives_block
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_outlives_block.py
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests/integration/view_outlives_block
        )
        set_tests_properties(test_view_outlives_block PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "view_outlives_block OK")
    endif()
    # A view held across a call that runs a function value is pinned
    # while it runs (#2963): what the view is of by what the function
    # changes by how the holder comes to run it, each under valgrind.
    # --all for the whole matrix, --release for a release build.
    if(NOT WIN32)
        add_test(NAME test_view_value_pins_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_value_pins/matrix.py
                $<TARGET_FILE:ironc> --jobs 4)
        set_tests_properties(test_view_value_pins_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "0 failed|SKIPPED")
        # A lambda that reads the view beside a function that changes it, by
        # the order the callee runs them in, and a change made while a later
        # argument is worked out (#3139).
        add_test(NAME test_view_value_pins_order
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_value_pins/order.py
                $<TARGET_FILE:ironc> --jobs 4)
        set_tests_properties(test_view_value_pins_order PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
        # And across a library: it pins what its own functions read (13
        # programs against its archive and stub).
        add_test(NAME test_view_value_pins_library
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_value_pins/library.py
                ${CMAKE_BINARY_DIR} -j 4)
        set_tests_properties(test_view_value_pins_library PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "view_value_pins_library (OK|SKIPPED)")
        # The operations of vectors run nothing, those given an array of
        # numbers included: no view is pinned across them (#3637).
        add_test(NAME test_view_simd_arrays
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_simd_arrays.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_view_simd_arrays PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 300 PASS_REGULAR_EXPRESSION "view_simd_arrays OK")
        # The built-in functions on numbers run nothing: no view is pinned
        # across them (#3409).
        add_test(NAME test_view_numeric_builtins
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_numeric_builtins.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_view_numeric_builtins PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 300 PASS_REGULAR_EXPRESSION "view_numeric_builtins OK")
        # A view of a place that a running task changes is pinned while it is
        # read (#3004): what the view is of by where the handle of the task
        # goes by what the task does, ordered by channels, under valgrind.
        foreach(_part 1 2 3 4)
            add_test(NAME test_view_task_pins_matrix_${_part}
                COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_task_pins/matrix.py
                    $<TARGET_FILE:ironc> --jobs 4 --part ${_part}/4)
            set_tests_properties(test_view_task_pins_matrix_${_part} PROPERTIES
                LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1200
                PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
        endforeach()
        add_test(NAME test_view_task_pins_library
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_task_pins/library.py
                ${CMAKE_BINARY_DIR})
        set_tests_properties(test_view_task_pins_library PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 300)
    endif()
    # A callee that assigns a place of interface type changes what lies in
    # the value it held (#2609): the matrix of what is under the narrowed
    # field (lists, arrays of fixed size, bounded vectors, a String) by how
    # it is held (a loop, a view) by how the field is replaced. Each
    # program has its verdict in the three modes and what it does without
    # the rule in iface_field_assign_matrix.expected; nothing that is
    # accepted reads freed memory or prints a wrong result.
    if(NOT WIN32)
        add_test(
            NAME test_iface_field_assign_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_field_assign_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_iface_field_assign_matrix PROPERTIES
            LABELS "integration;borrow;memcheck" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "iface_field_assign_matrix OK")
    endif()
    # The order of the C types (#1668): what holds a field (an object, an
    # enum, an instance of a generic one, an implementor) by how the field
    # reaches its element (inline, a list, a table, a lock, a Box) by what the
    # element is, the holder itself included. Every program that `check`
    # accepts builds and runs.
    if(NOT WIN32)
        add_test(
            NAME test_type_order_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/type_order_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_type_order_matrix PROPERTIES
            LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "type_order_matrix OK")
    endif()
    # A view of an array stored in an optional value, and code the function
    # calls that ends that value (#3021): ways of reaching the array by ways
    # of changing the optional, each with its verdict in the three modes and
    # what it does without the rule in optional_view_matrix.expected.
    if(NOT WIN32)
        add_test(
            NAME test_optional_view_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/optional_view_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_optional_view_matrix PROPERTIES
            LABELS "integration;borrow;memcheck" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "optional_view_matrix OK")
    endif()
    # A value that ends with its block, an arm, a round or a statement, and
    # whose `drop` block changes the list a view is of (#3130). Each is
    # E0377 in the three modes and reads freed memory without the rule; the
    # near misses are accepted and run clean.
    if(NOT WIN32)
        add_test(
            NAME test_scope_end_drop_view_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/scope_end_drop_view_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_scope_end_drop_view_matrix PROPERTIES
            LABELS "integration;borrow;memcheck" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "scope_end_drop_view_matrix OK")
    endif()
    # An assignment whose old value runs a `drop` block that changes the
    # list a view is of (#2614): kinds of value by places by views. Each is
    # E0377 in the three modes and reads freed memory without the rule; the
    # near misses are accepted and run clean.
    if(NOT WIN32)
        add_test(
            NAME test_assign_drop_view_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/assign_drop_view_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_assign_drop_view_matrix PROPERTIES
            LABELS "integration;borrow;memcheck" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "assign_drop_view_matrix OK")
    endif()
    # A field assigned inside an `init` ends the value it held, but for the
    # first store of a field of `self` (#1758): kinds of value by shapes of
    # the stores, run under valgrind in the default mode and checked.
    if(NOT WIN32)
        add_test(
            NAME test_init_store_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/init_store_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_init_store_matrix PROPERTIES
            LABELS "integration;memcheck" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "init_store_matrix OK")
    endif()
    # A view read after a function changed what it is a view of (#2228):
    # each program of tests/compile_fail/borrow/view_read_by_* is rejected
    # in the three modes, and reads or writes freed memory under valgrind
    # when built without the rule; the near misses run clean and leak
    # nothing; what the rule does not follow is pinned as accepted and wrong.
    if(NOT WIN32)
        add_test(
            NAME test_borrow_view_read_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_view_read_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_view_read_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "borrow_view_read_memcheck (OK|SKIPPED)")
    endif()
    # The `shared` handle a view operand was read through is kept until the
    # operation on the view is done (#2982): where the handle lies, what the
    # view is of, the operation. Built with the checker off, the computed
    # output and nothing from valgrind; and no handle retained where nothing
    # can change a place.
    if(NOT WIN32)
        foreach(_shard 0 1 2)
            add_test(
                NAME test_view_handle_keep_matrix_${_shard}
                COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_handle_keep_matrix.py
                        $<TARGET_FILE:ironc> --jobs 2 --shard ${_shard}/3
            )
            set_tests_properties(test_view_handle_keep_matrix_${_shard} PROPERTIES
                LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
                PASS_REGULAR_EXPRESSION "view_handle_keep_matrix (OK|SKIPPED)")
        endforeach()
    endif()
    # The memory of an arena a view operand lies in is kept until the
    # operation on the view is done (#3157): how the value is reached, what
    # the view is of, what the arena does, the operation.
    if(NOT WIN32)
        add_test(
            NAME test_arena_view_keep_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/arena_view_keep_matrix.py
                    $<TARGET_FILE:ironc> --jobs 2
        )
        set_tests_properties(test_arena_view_keep_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "arena_view_keep_matrix (OK|SKIPPED)")
    endif()
    # The initializer of a global is held to the view rules (#2639): the
    # marked error on each marked line of tests/integration/view_global and
    # nothing else; shapes*.iron in every mode (E0369, E0370), held*.iron
    # with the checker on and strict (E0377) and accepted with it off.
    if(NOT WIN32)
        add_test(
            NAME test_view_global_positions
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_global_positions.sh $<TARGET_FILE:ironc>
        )
        set_tests_properties(test_view_global_positions PROPERTIES
            LABELS "integration;borrow")
    endif()
    # The turns of a parallel `for` reach another turn's element by a second
    # name of the list (#2429): an error in the three modes, its correct
    # neighbours accepted without the checker. (`--run` runs them all.)
    if(NOT WIN32)
        add_test(
            NAME test_turn_second_name_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/turn_second_name_matrix.py
                    $<TARGET_FILE:ironc> --jobs 2
        )
        set_tests_properties(test_turn_second_name_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "turn_second_name_matrix OK")
    endif()
    # A value a task was lent under one name and its owner uses under
    # another (#3494): each way to lend it is E0379 in the three modes and
    # its correct neighbours are accepted. (`--tsan` runs them all.)
    if(NOT WIN32)
        add_test(
            NAME test_lent_names_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/lent_names_matrix.py
                    $<TARGET_FILE:ironc> --jobs 2
        )
        set_tests_properties(test_lent_names_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "lent_names_matrix OK")
    endif()
    # An object of an earlier turn of a loop, kept outside the turn while its
    # task may still read it (#2556): 31 ways to keep it by kinds of loop and
    # ways to start the task, other shapes, handles to other types. Each is
    # E0379 with `on` and `strict`; the same awaited in its turn is accepted.
    if(NOT WIN32)
        add_test(
            NAME test_handle_turn_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/handle_turn_matrix.py
                    $<TARGET_FILE:ironc> --jobs 2
        )
        set_tests_properties(test_handle_turn_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "handle_turn_matrix OK")
    endif()
    # The programs of #2608 (98: a call written in the initializer of a
    # global): each is accepted or rejected as its twin with the call moved
    # into main is, and rejected with the checker on unless listed.
    if(NOT WIN32)
        add_test(
            NAME test_view_global_calls
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_global_calls.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_global_calls
        )
        set_tests_properties(test_view_global_calls PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 900)
    endif()
    # Lambdas called inside lambdas under a live view (#2639): the memory of
    # the check does not grow with the depth, in the initializer of a
    # global and in a function. Compares the peak at two depths.
    if(NOT WIN32)
        add_test(
            NAME test_view_lambda_depth_memory
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_lambda_depth_memory.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_lambda_depth_memory
        )
        set_tests_properties(test_view_lambda_depth_memory PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600)
    endif()
    # An arm of a type match whose subject, a local binding other code can
    # reach, is replaced while the arm runs (#2019): the arm reads the value
    # it matched through a view of its own. A default build accepts the
    # programs of tests/integration/type_match_view; each prints its
    # expected output and runs clean and leaks nothing, in three builds.
    if(NOT WIN32)
        add_test(
            NAME test_type_match_view_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/type_match_view_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_type_match_view_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_view_memcheck (OK|SKIPPED)")
    endif()
    # An arm of a type match on the variable of a `for` loop whose element
    # code the arm runs replaces (#2192): the arm reads the value it
    # matched through a view held at the element. A default build accepts
    # the programs of tests/integration/type_match_view_for; each prints its
    # expected output and runs clean and leaks nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_type_match_view_for_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/type_match_view_for_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_type_match_view_for_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_view_for_memcheck (OK|SKIPPED)")
    endif()
    # `heap v` of a value read from a place owns a copy, and `free` drops
    # what the cell holds (#2934, #2394): the programs of
    # tests/integration/heap_of_place, one for each kind of owner, print
    # their expected output and run clean and leak nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_heap_of_place_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/heap_of_place_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_heap_of_place_memcheck PROPERTIES
            LABELS "integration" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "heap_of_place_memcheck (OK|SKIPPED)")
    endif()
    # A heap or arena cell is checked before it is used or given back
    # (#2978, #2979, #2980): kinds of value by uses of the handle, live,
    # freed, freed twice, and in an arena that was reset. Each cell runs to
    # its end or to the stop the table names, in three builds, and the
    # default one runs clean under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_heap_cell_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/heap_cell_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_heap_cell_matrix PROPERTIES
            LABELS "integration" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "heap_cell_matrix (OK|SKIPPED)")
    endif()
    # A list kept in columns, or an element of one, given to a library or
    # made by one (#3117, #3164).
    if(NOT WIN32)
        add_test(
            NAME test_library_columns
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/library_columns.py $<TARGET_FILE:iron>
        )
        set_tests_properties(test_library_columns PROPERTIES
            LABELS "integration" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "library_columns OK")
        # A list kept in columns given to C, which reads rows (#3601).
        add_test(
            NAME test_native_rows
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/native_rows.py
                    $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_native_rows PROPERTIES
            LABELS "integration" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "native_rows OK"
        )
    endif()
    # An element of a list of interface values read on one side of a
    # library boundary (the variable of a `for` loop, the binding of an arm
    # of a type match, a value lent to a call) while the other side changes
    # or replaces it (#2546): tests/integration/library_iface_elements,
    # each program in four builds under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_library_iface_elements_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/library_iface_elements_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_library_iface_elements_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "library_iface_elements_memcheck (OK|SKIPPED)")
        # The same boundary with generated programs compared with a model:
        # the library changes and replaces elements and the program
        # reverses the list under its loop, against the library and as
        # one program.
        add_test(
            NAME test_library_iface_elements_model
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/library_iface_elements_model.py $<TARGET_FILE:ironc> 1 120
        )
        set_tests_properties(test_library_iface_elements_model PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PROCESSORS 4
            PASS_REGULAR_EXPRESSION "library_iface_elements_model (OK|SKIPPED)")
        # A reverse and a push of a list of interface values while one of
        # its elements is in use (#2884): stopped while an element is lent
        # by its position, by this build or by a library, and by nothing
        # else.
        add_test(
            NAME test_iface_list_reverse
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/iface_list_reverse/matrix.py $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_iface_list_reverse PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800 PROCESSORS 4)
        # The same for a reverse and a sort of every other list and of an
        # array of fixed size (#3153).
        add_test(
            NAME test_list_reorder_lent
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/list_reorder_lent/matrix.py $<TARGET_FILE:ironc> --jobs 4
        )
        set_tests_properties(test_list_reorder_lent PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800 PROCESSORS 4)
    endif()
    # A list of a library's objects that a library function returns
    # (#2967): each program of tests/integration/library_object_lists
    # releases its elements as the one-source build does, in four builds
    # under valgrind.
    if(NOT WIN32)
        add_test(
            NAME test_library_object_lists_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/library_object_lists_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_library_object_lists_memcheck PROPERTIES
            LABELS "integration;memcheck" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "library_object_lists_memcheck (OK|SKIPPED)")
    endif()
    # A `pub var` field given a new value is set in place (#2880): the
    # programs of tests/integration/pub_var_store, with and without `pub`,
    # and linked to a library whose methods replace the field, print their
    # expected output and run clean under valgrind in two builds.
    if(NOT WIN32)
        add_test(
            NAME test_pub_var_store_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/pub_var_store_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_pub_var_store_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "pub_var_store_memcheck (OK|SKIPPED)")
    endif()
    # A type match on a field, an element or a global whose value cannot be
    # copied (#2397): the match is lent the value where the place keeps it,
    # so each object is dropped once and an arm that replaces the subject
    # goes on reading what it matched. Every mode accepts the programs of
    # tests/integration/type_match_lent; each prints its expected output
    # and runs clean and leaks nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_type_match_lent_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/type_match_lent_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_type_match_lent_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_lent_memcheck (OK|SKIPPED)")
    endif()
    # A type match on `xs.get(i)` of a list of interface values that can be
    # copied (#2409): the subject is copied for the match as `match xs[i]`
    # is, so an arm that replaces the element or empties the list goes on
    # reading the value it matched. Every mode accepts the programs of
    # tests/integration/type_match_get; each prints its expected output and
    # runs clean and leaks nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_type_match_get_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/type_match_get_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_type_match_get_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_get_memcheck (OK|SKIPPED)")
    endif()
    # The start value of a reduce is the accumulator's own (#2616): a
    # temporary is moved in and a place copied, as `var acc = init` does,
    # in both lowerings of the stage. The programs of
    # tests/integration/reduce_start count the drop blocks of each stage
    # and of the loop it stands for; each prints its expected output and
    # runs clean and leaks nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_reduce_start_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/reduce_start_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_reduce_start_memcheck PROPERTIES
            LABELS "integration;leak" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "reduce_start_memcheck (OK|SKIPPED)")
    endif()
    # A generic object that keeps a `Box[T]`, a `T?`, a `[T]` or a field of
    # type T (#2869), instantiated with a list, a String, an object with a
    # `drop` block, another instance of a generic object and an interface
    # value: every mode accepts the programs of tests/integration/generic_owner;
    # each prints its expected output and runs clean and leaks nothing, in
    # the default and the release build.
    if(NOT WIN32)
        add_test(
            NAME test_generic_owner_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/generic_owner_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_generic_owner_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "generic_owner_memcheck (OK|SKIPPED)")
    endif()
    # A `for` loop over a list of interface values whose round runs code
    # that assigns an element of the list (#2218): the variable is a copy of
    # the element, so the round reads a large implementor out of a slot of
    # its own and holds the element. A default build accepts the programs of
    # tests/integration/for_round_iface; each prints the values of the
    # element each round started with and runs clean, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_memcheck (OK|SKIPPED)")
    endif()
    # The variable of such a loop handed down to code that changes the
    # element of the round where it is and reads the variable before the
    # method that changes it has ended (#2328): the call that hands it down
    # keeps what the round's copy names, so the programs of
    # tests/integration/for_round_iface_handed read the value as it was at
    # the call or stop at the change, and none reads freed memory, in four
    # builds.
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_handed_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_handed_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_handed_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_handed_memcheck (OK|SKIPPED)")
    endif()
    # The same loop when the implementor lies in the interface value
    # (#2327): the variable is the bytes of the element, and a method that
    # changes the element where it is released what they name. The hold of
    # the round is told where the variable is and the end of the method
    # gives the round the element again, so the programs of
    # tests/integration/for_round_iface_inline read what the method left
    # and run clean in four builds; for_round_iface_inline_gaps pins what
    # is not reached (nothing since #2473).
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_inline_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_inline_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_inline_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_inline_memcheck (OK|SKIPPED)")
    endif()
    # The same loop started inside a method of its own element (#2473):
    # the method goes on changing the element through `self` under the
    # round. An implementor that lies in the interface value was copied
    # into the variable, which read what the method released; the round
    # now reads its element where it lies, as it did for an implementor
    # kept in its column. The programs of
    # tests/integration/for_round_iface_under_method run clean in four
    # builds and are E0377 with the checker on; those of
    # for_round_iface_under_method_stops stop at the receiver pin.
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_under_method_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_under_method_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_under_method_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_under_method_memcheck (OK|SKIPPED)")
    endif()
    # A view of a part of the variable of a `for` loop over interface
    # values keeps what it points into until the round ends (#2505): the
    # variable reads its element where the element lies once a method has
    # changed it, so a view of a String or of a list in it pointed into
    # what the next change in place released, and a default build read
    # freed memory. The programs of tests/integration/for_round_iface_view
    # run clean in four builds (the view reads the text it was made of, a
    # list changed after the last read of its view is no stop, a round
    # that changes nothing keeps nothing); those of
    # for_round_iface_view_stops stop at the pin of the keep. The bytes of
    # a StringBuilder in the variable are kept the same way (#2883): the
    # buffer of the builder is pinned, and the builder_* programs stop
    # where it would move or be given away under the view.
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_view_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_view_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_view_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_view_memcheck (OK|SKIPPED)")
        # The matrix of the same: the layout of the implementor by the part
        # that is viewed, who changes the element, how the variable is
        # narrowed, the change, and whether the view is read after it (432
        # programs: 144 read freed memory before the keep of #2505, and 32
        # of the 144 with a builder did until #2883).
        add_test(NAME test_for_round_iface_view_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_view/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_iface_view_matrix -j 4)
        set_tests_properties(test_for_round_iface_view_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_view_matrix (OK|SKIPPED)")
        # The narrowed variable of a loop over a list of interface values,
        # or a part of it, lent to a call (#3027): where it has a part that
        # is never copied (a StringBuilder, a nocopy object) the call keeps
        # what it owns, so a builder or a list that grows under a view the
        # callee holds stops the program. 468 programs, 162 of which end in
        # that stop, in one test for each kind of part, and the fixtures.
        foreach(_lent_group sb both tok kid fixtures)
            add_test(NAME test_for_round_iface_lent_${_lent_group}
                COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_lent/matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_iface_lent_${_lent_group}
                    -j 2 --group ${_lent_group})
            set_tests_properties(test_for_round_iface_lent_${_lent_group} PROPERTIES
                LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
                PASS_REGULAR_EXPRESSION "for_round_iface_lent_matrix (OK|SKIPPED)")
        endforeach()
        # A StringBuilder below a list, a Box or a handle of what an arm, a
        # round or a function reads (#3091): one that grows under a view of
        # its bytes stops the program, and one that grows when no view is
        # left does not. 507 programs under valgrind.
        foreach(_below_route arm large elem round rows handle)
            add_test(NAME test_builder_below_keep_${_below_route}
                COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/builder_below_keep/matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/builder_below_keep_${_below_route}
                    -j 2 --only ${_below_route}_)
            set_tests_properties(test_builder_below_keep_${_below_route} PROPERTIES
                LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
                PASS_REGULAR_EXPRESSION "builder_below_keep_matrix (OK|SKIPPED)")
        endforeach()
    endif()
    # An inner loop over an array of fixed size or a bounded vector in the
    # variable of a `for` loop over interface values reads a copy of the
    # array that owns what it copied (#2857): the variable reads its
    # element where the element lies once a method has changed it, and the
    # inner loop read the bytes the array had when it started, which named
    # what the change released. The programs of
    # tests/integration/for_round_iface_inner_array run clean in four
    # builds (the loop reads what the array held when it started, a round
    # that changes nothing takes no copy); those of
    # for_round_iface_inner_array_stops stop at the pin of the loop.
    if(NOT WIN32)
        add_test(
            NAME test_for_round_iface_inner_array_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_inner_array_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_round_iface_inner_array_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_inner_array_memcheck (OK|SKIPPED)")
        # The matrix of the same: what the outer loop runs over, the layout
        # of the implementor, array or bounded vector, the kind of element,
        # who changes the element, how the variable is narrowed and the
        # change (4320 programs; the suite runs every 19th).
        add_test(NAME test_for_round_iface_inner_array_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/for_round_iface_inner_array/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_iface_inner_array_matrix -j 4 --stride 19)
        set_tests_properties(test_for_round_iface_inner_array_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_iface_inner_array_matrix (OK|SKIPPED)")
    endif()
    # A `for` loop over a view of a list made in the loop header is the
    # loop over the list (#2357): the same generated C with the view taken
    # out of the header, the accepted programs run clean, and a list that
    # grows, loses elements or is replaced under such a loop stops at the
    # pin of the loop.
    if(NOT WIN32)
        add_test(
            NAME test_for_view_of_list
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/for_view_of_list.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_for_view_of_list PROPERTIES
            LABELS "integration;borrow" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "for_view_of_list OK")
    endif()
    # `pub` on a field changes no verdict of the thread rule and of a loop
    # over a slice (#2968): each fixture is checked again with it.
    if(NOT WIN32)
        add_test(NAME test_pub_field_verdicts
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/pub_field_verdicts.py
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_pub_field_verdicts PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 2
            PASS_REGULAR_EXPRESSION "pub_field_verdicts OK")
    endif()
    # A slice whose width the C compiler knows has a check of its own: it
    # takes and refuses the ranges the general one does (#3410).
    if(NOT WIN32)
        add_test(NAME test_view_slice_width
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_slice_width.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_view_slice_width PROPERTIES
            LABELS "integration" TIMEOUT 900 PASS_REGULAR_EXPRESSION "view_slice_width OK")
    endif()
    # A pointer a method makes into the payload of an interface value ends
    # when the place it was made into takes another value or its storage
    # ends (#2105): the programs of tests/integration/iface_payload_pointer
    # stop at the read (before, they read the new value as the old type) or
    # run clean, in four builds, and a write that replaces the receiver of
    # a running method stops the program.
    if(NOT WIN32)
        add_test(
            NAME test_iface_payload_pointer_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/iface_payload_pointer_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_iface_payload_pointer_memcheck PROPERTIES
            LABELS "integration;borrow" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "iface_payload_pointer_memcheck (OK|SKIPPED)")
    endif()
    # A field of an element assigned through a writable view is stored in
    # the element (#2296): the programs of
    # tests/integration/v4/regressions/view_mut_element_field_* print their
    # expected output, run clean and leak nothing, in four builds.
    if(NOT WIN32)
        add_test(
            NAME test_view_mut_element_field_memcheck
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/view_mut_element_field_memcheck.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_view_mut_element_field_memcheck PROPERTIES
            LABELS "integration" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "view_mut_element_field_memcheck (OK|SKIPPED)")
    endif()
    # `x is T` does not narrow a binding other code can replace (#2022): a
    # global `var`, a `var` a closure captures, a `var` parameter of
    # interface type. The programs of
    # tests/integration/type_test_narrowing/reject are E0348 in every
    # mode, and those of accept print their expected output and run clean.
    # The field path fixtures of #2080 (v4-fail/regressions/field_*) are
    # rejected in every mode too, and accept/field_path_kept runs clean.
    # So are the `var` parameter fixtures of #2219
    # (v4-fail/regressions/binding_null_check_var_param_*), and
    # accept/var_param_null_check_kept runs clean.
    if(NOT WIN32)
        add_test(
            NAME test_type_test_narrowing
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/type_test_narrowing.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_type_test_narrowing PROPERTIES
            LABELS "integration" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_test_narrowing OK")
    endif()
    # An operand used in place as what a test found, and a later operand
    # of the same operation that ends the test (#2806): narrowed places
    # (a field of a `var` local, of self, of a `val` local, a `var`
    # parameter, a `var` of the function; an object and a number) by ways
    # of giving the place (a pointer parameter of a function, an init, a
    # method and a function value, an optional pointer, a `var` parameter,
    # a receiver, a part by pointer and to a `var` parameter, a field
    # assignment, by value). Every cell with a later operand that ends the
    # test is E0377 in the three modes, bar the ones the script names; the
    # same cells with a later operand that ends nothing are accepted and
    # print what is expected.
    if(NOT WIN32)
        add_test(
            NAME test_narrowed_operand_matrix
            COMMAND python3
                ${CMAKE_SOURCE_DIR}/tests/integration/narrowed_operand_matrix.py
                $<TARGET_FILE:ironc>
        )
        set_tests_properties(test_narrowed_operand_matrix PROPERTIES
            LABELS "integration" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "narrowed_operand_matrix OK")
    endif()
    # No spin lock written by hand in the runtime or the library (#2713).
    add_test(
        NAME test_runtime_spin_locks
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/runtime_spin_locks.py
            ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_runtime_spin_locks PROPERTIES
        LABELS "integration" TIMEOUT 60
        PASS_REGULAR_EXPRESSION "runtime_spin_locks OK")
    # IRON_SCHEDULE=<seed>: tasks run in an order chosen by a seed (#3259).
    if(NOT WIN32)
        add_test(
            NAME test_schedule_seed
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/schedule_seed.py
                $<TARGET_FILE:ironc>
        )
        set_tests_properties(test_schedule_seed PROPERTIES
            LABELS "integration" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "schedule_seed OK")
        # IRON_TASKS=virtual: tasks that share a few OS threads (#3655).
        add_test(
            NAME test_virtual_tasks
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/virtual_tasks.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_virtual_tasks PROPERTIES
            LABELS "integration" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "virtual_tasks OK")
        # The jobs of a pool that several threads submit, in 100 interleavings
        # (#3580).
        add_test(
            NAME test_pool_lanes_schedules
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/pool_lanes_schedules.sh
                $<TARGET_FILE:test_runtime_pool_lanes> 1 100
        )
        set_tests_properties(test_pool_lanes_schedules PROPERTIES
            LABELS "integration;ordering" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "pool_lanes_schedules OK")
    endif()
    # What the thread rule accepts runs clean under the thread sanitizer
    # (#967). Skipped where the C compiler has no usable libtsan.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(
            NAME test_borrow_tsan
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_tsan.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_borrow_tsan PROPERTIES
            LABELS "integration;borrow;tsan;ordering"
            PASS_REGULAR_EXPRESSION "borrow_tsan OK"
            SKIP_REGULAR_EXPRESSION "borrow_tsan SKIP"
            TIMEOUT 600
        )
        # What a `threadsafe func` does (#2175): the reject fixtures in the
        # three modes, and each one a second thread runs races under the
        # thread sanitizer when the rule is off.
        add_test(
            NAME test_thread_promise
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/thread_promise.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
        )
        set_tests_properties(test_thread_promise PROPERTIES
            LABELS "integration;borrow;tsan;ordering"
            PASS_REGULAR_EXPRESSION "thread_promise OK"
            TIMEOUT 900
        )
        # Functions handed to foreign code (#1452): the reject fixtures in
        # three modes, and a handler called on foreign threads, re-entered
        # and racing teardown, run plain and under the thread sanitizer.
        add_test(
            NAME test_foreign_callbacks
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/foreign_callbacks.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_foreign_callbacks PROPERTIES
            LABELS "integration;borrow;tsan"
            PASS_REGULAR_EXPRESSION "foreign_callbacks OK"
            TIMEOUT 600
        )
        # Bytes that change while a program reads them through a view (#3610).
        add_test(
            NAME test_changing_bytes
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/changing_bytes.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_changing_bytes PROPERTIES
            LABELS "integration;codegen"
            PASS_REGULAR_EXPRESSION "changing_bytes OK"
            TIMEOUT 900
        )
        # The happens-before litmus tests of manual 7.5.2 under the thread
        # sanitizer (#1162).
        add_test(
            NAME test_ordering_tsan
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/ordering/run_ordering.sh --tsan
                    $<TARGET_FILE:ironc>
        )
        set_tests_properties(test_ordering_tsan PROPERTIES
            LABELS "integration;tsan;ordering"
            PASS_REGULAR_EXPRESSION "ordering OK"
            SKIP_REGULAR_EXPRESSION "ordering SKIP"
            TIMEOUT 3600
        )
    endif()
    # The ordering rules of manual 7.5 (#1162): output order at every
    # optimization level and with run-time checks dropped, the
    # happens-before litmus tests, and the order of the observable calls in
    # the generated C.
    if(NOT WIN32)
        add_test(
            NAME test_ordering
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/ordering/run_ordering.sh
                    $<TARGET_FILE:ironc> $<TARGET_FILE:ironc_elide_measure>
        )
        set_tests_properties(test_ordering PROPERTIES
            LABELS "integration;ordering"
            PASS_REGULAR_EXPRESSION "ordering OK"
            # The litmus programs hand over between two threads thousands
            # of times, so they slow with the scheduler's wake-up delay and
            # not with the processor share: 13 s alone, over 900 s with ten
            # busy loops on the same four processors (#1825).
            TIMEOUT 7200
            PROCESSORS 2
        )
    endif()
    # The ml module (#1100): `iron check` needs no backend package, and a
    # build without one names it. The programs run against an installed
    # backend package (skipped without one): on the CPU, under ASan, and on
    # a CUDA device with a CUDA package (skipped without both).
    add_test(NAME test_ml_check_without_backend
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_without_backend.sh
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_check_without_backend PROPERTIES
        LABELS "integration;ml" PASS_REGULAR_EXPRESSION "ml_check OK" TIMEOUT 300)
    # `import ml` checks and builds the generated operators the program
    # names (#1250): the diagnostics, the C and, with a backend package,
    # the programs' output are those of the whole operator file
    # (IRON_ML_NO_PRUNE=1), and the check stays within an instruction
    # budget (3,170 million instructions before; about 410 million after,
    # 127 million once the file is scanned rather than lexed and the
    # standard library bodies the program cannot reach are left out, #1288;
    # Debug). The budget is not measured on a sanitizer build.
    # The time limits of the ml tests end a hang and are ten times what the
    # slowest of them took on the slowest machine measured (#1825): the
    # parity tests compile a C++ reference against LibTorch's headers, 19 to
    # 22 minutes of one processor on a busy Linux machine, and
    # test_ml_prune_parity took 820 to 1137 s of its former 1200 on the
    # hosted Mac (#1591).
    add_test(NAME test_ml_prune_parity
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/prune_parity.sh
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_prune_parity PROPERTIES
        LABELS "integration;ml" PASS_REGULAR_EXPRESSION "ml_prune_parity OK"
        TIMEOUT 14400 PROCESSORS 2)
    # Not in a coverage build either (#1726): valgrind 3.22 stops on a binary
    # built with -fprofile-instr-generate (Assertion 'in_rx' failed in
    # m_debuginfo/readelf.c), and an instruction budget means nothing for an
    # instrumented compiler. A performance check run by hand, not a gate
    # (#2138): scripts/perf_manual.sh -- -R '^test_ml_check_budget$'.
    if(NOT IRON_ENABLE_SANITIZERS AND NOT IRON_ENABLE_COVERAGE)
        iron_perf_manual_test(test_ml_check_budget
            LABELS integration ml
            PASS "check_budget OK" SKIP_RETURN_CODE 77
            COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_budget.sh
                    $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} 300)
    endif()
    # Installing the backend on first use (#1168), from a local mirror of
    # fake archives: no network, no LibTorch, no CMake build.
    add_test(NAME test_ml_install
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/install.sh
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_install PROPERTIES
        LABELS "integration;ml" PASS_REGULAR_EXPRESSION "ml_install OK" SKIP_RETURN_CODE 77 TIMEOUT 300)
    # test_ml_backend compares bits that depend on the processor (#1556):
    # the configure log names it, so a CI run can be read against its machine.
    cmake_host_system_information(RESULT IRON_HOST_PROCESSOR QUERY PROCESSOR_DESCRIPTION)
    message(STATUS "Host processor: ${IRON_HOST_PROCESSOR}")
    add_test(NAME test_ml_backend
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    add_test(NAME test_ml_backend_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --asan)
    add_test(NAME test_ml_backend_tsan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --tsan)
    add_test(NAME test_ml_gpu
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu)
    # The GPU programs under AddressSanitizer and ThreadSanitizer (#2451).
    add_test(NAME test_ml_gpu_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --asan)
    add_test(NAME test_ml_gpu_tsan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --tsan)
    set_tests_properties(test_ml_backend test_ml_backend_asan test_ml_backend_tsan test_ml_gpu
                         test_ml_gpu_asan test_ml_gpu_tsan PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 TIMEOUT 3600 PROCESSORS 2)
    # The same on a CUDA device with "the GPU is faster than the CPU"
    # required: a time, so by hand (#1825).
    iron_perf_manual_test(perf_ml_gpu
        LABELS ml gpu
        COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/run_ml_tests.sh
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu)
    if(IRON_PERF_TESTS)
        set_tests_properties(perf_ml_gpu PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    # The generated operators (src/ml/gen): regenerating gives no diff, and
    # the inventory lists exactly the pinned LibTorch's overloads; the
    # parity cases compare generated operators with native C++ on the CPU,
    # under ASan, on a CUDA device, and on a CUDA device under ASan.
    add_test(NAME test_ml_ops_generated
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_inventory.sh ${CMAKE_SOURCE_DIR})
    add_test(NAME test_ml_inventory_pin
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_inventory.sh ${CMAKE_SOURCE_DIR} --pin)
    set_tests_properties(test_ml_ops_generated test_ml_inventory_pin PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "ml_ops check OK" TIMEOUT 300)
    # Every bridge call of the shim that reports a status asks the ABI gate
    # first (#1925); needs no backend package.
    add_test(NAME test_ml_abi_gate
             COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_abi_gate.py ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ml_abi_gate PROPERTIES
        LABELS "integration;ml" PASS_REGULAR_EXPRESSION "bridge calls go through the ABI gate" TIMEOUT 60)
    # The C++ frontend inventory (src/ml/frontend_inventory.tsv): its names
    # are declared, its verified rows name tests that use them, and with a
    # backend package its module and optimizer lists match the headers.
    add_test(NAME test_ml_frontend_inventory
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_frontend_inventory.sh ${CMAKE_SOURCE_DIR})
    add_test(NAME test_ml_frontend_inventory_pin
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/check_frontend_inventory.sh ${CMAKE_SOURCE_DIR} --pin)
    set_tests_properties(test_ml_frontend_inventory test_ml_frontend_inventory_pin PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "frontend_inventory OK" TIMEOUT 120)
    add_test(NAME test_ml_parity
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/parity/run_parity.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    add_test(NAME test_ml_parity_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/parity/run_parity.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --asan)
    add_test(NAME test_ml_parity_gpu
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/parity/run_parity.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu)
    add_test(NAME test_ml_parity_gpu_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/parity/run_parity.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --asan)
    add_test(NAME test_ml_parity_gpu_tsan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/parity/run_parity.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --tsan)
    set_tests_properties(test_ml_parity test_ml_parity_asan test_ml_parity_gpu test_ml_parity_gpu_asan
                         test_ml_parity_gpu_tsan PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "parity OK" TIMEOUT 14400 PROCESSORS 4)
    # The C++ frontend adapters (milestone 3): each program in
    # tests/integration/ml/frontend against its native C++ twin, and
    # archives written by either side read by both.
    add_test(NAME test_ml_frontend
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/frontend/run_frontend.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
    add_test(NAME test_ml_frontend_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/frontend/run_frontend.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --asan)
    # The same programs and twins on cuda:0 against the CUDA package
    # (#2812), then with the Iron side under AddressSanitizer and under
    # ThreadSanitizer. Skipped without a CUDA package or a device.
    add_test(NAME test_ml_frontend_gpu
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/frontend/run_frontend.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu)
    add_test(NAME test_ml_frontend_gpu_asan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/frontend/run_frontend.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --asan)
    add_test(NAME test_ml_frontend_gpu_tsan
             COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/ml/frontend/run_frontend.sh
                     $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR} --gpu --tsan)
    set_tests_properties(test_ml_frontend test_ml_frontend_asan test_ml_frontend_gpu
                         test_ml_frontend_gpu_asan test_ml_frontend_gpu_tsan PROPERTIES
        LABELS "integration;ml" SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "frontend OK" TIMEOUT 3600 PROCESSORS 2)
    # Declared summaries of the standard library's runtime stubs (#969).
    add_test(
        NAME test_borrow_stdlib_summaries
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_stdlib_summaries.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
    )
    set_tests_properties(test_borrow_stdlib_summaries PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_stdlib_summaries OK"
    )
    add_test(
        NAME test_borrow_stub_smoke
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_stub.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_stub_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_stub OK"
        TIMEOUT 300
    )
    # Calls into a library through its stub use the library's signatures (#1616).
    add_test(
        NAME test_stub_abi
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_abi.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_abi PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_abi OK"
        TIMEOUT 300
    )
    # A consumer of a stub runs the library's init, drop and copy (#1611).
    add_test(
        NAME test_stub_blocks
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_blocks.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_blocks PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_blocks OK"
        TIMEOUT 300
    )
    # A consumer of a stub reads and writes the library's pub globals, and
    # the library's globals are initialized in it (#1612).
    add_test(
        NAME test_stub_globals
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_globals.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_globals PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_globals OK"
        TIMEOUT 300
    )
    # What the stub says of the functions a library's globals hold (#3420).
    add_test(
        NAME test_stub_held_functions
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_held_functions.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_held_functions PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_held_functions OK"
        TIMEOUT 600
    )
    # The initializers of a library's globals run in each consumer of its
    # stub: private globals only, no global, two names that differ in `-`
    # and `_`, a library over a library (#1733).
    add_test(
        NAME test_stub_global_init
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_global_init.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_global_init PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_global_init OK"
        TIMEOUT 300
    )
    # What a library function changes, stated in its stub for the operand
    # rule of a consumer (#1635).
    add_test(
        NAME test_stub_changes
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_changes.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_changes PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_changes OK"
        FAIL_REGULAR_EXPRESSION "FAIL:"
        TIMEOUT 300
    )
    # A task that reaches a global of a library through its stub (#1721).
    add_test(
        NAME test_stub_thread_globals
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_thread_globals.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_thread_globals PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_thread_globals OK"
        TIMEOUT 300
    )
    # A library function that leaves a task running with an object of the
    # caller's, read from its stub (#2555).
    add_test(
        NAME test_stub_task_objects
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_task_objects.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_task_objects PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_task_objects OK"
        TIMEOUT 300
    )
    # A library function that runs the function it is given, read from its
    # stub by the rule on loops (#1723).
    add_test(
        NAME test_stub_runs
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_runs.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_runs PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_runs OK"
        LABELS "borrow" TIMEOUT 300
    )
    # An interface value and a list of them have one layout in a library
    # and in its consumer (#1684).
    add_test(
        NAME test_stub_iface_list
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_iface_list.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_iface_list PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_iface_list OK"
        TIMEOUT 300
    )
    # The copies of an interface's default methods, and the methods a patch
    # gives an implementor, are in the stub of their library (#2886).
    add_test(
        NAME test_stub_iface_defaults
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_iface_defaults.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_iface_defaults PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_iface_defaults OK"
        TIMEOUT 600
    )
    # An interface default of a library names a private implementor of its
    # consumer only through Self (#1594).
    add_test(
        NAME test_stub_iface_default_self
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_iface_default_self.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_iface_default_self PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_iface_default_self OK"
        TIMEOUT 300
    )
    add_test(
        NAME test_stub_private_types
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_private_types.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_private_types PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_private_types OK"
        TIMEOUT 300
    )
    # What a generic body of a stub calls is declared in the stub (#1614).
    add_test(
        NAME test_stub_private_funcs
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_private_funcs.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_private_funcs PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_private_funcs OK"
        TIMEOUT 300
    )
    # The private fields of a library's objects are private through its stub (#1615).
    add_test(
        NAME test_stub_private_members
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/stub_private_members.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_stub_private_members PROPERTIES
        PASS_REGULAR_EXPRESSION "stub_private_members OK"
        TIMEOUT 300
    )
    add_test(
        NAME test_try_position
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/try_position.sh $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_try_position PROPERTIES LABELS "integration" TIMEOUT 300)
    add_test(
        NAME test_borrow_contracts
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_contracts.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_contracts PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_contracts OK"
        TIMEOUT 300
    )
    add_test(
        NAME test_borrow_ratchet
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_ratchet.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_ratchet PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_ratchet OK"
        TIMEOUT 300
    )
    add_test(
        NAME test_borrow_cache_package
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_cache.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_cache_package PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_cache OK"
        TIMEOUT 300
    )
    # A sanitizer build of the compiler runs several times slower (more on a
    # small hosted runner), so the borrow tests that time themselves get
    # proportionally longer limits there. What they check is the same.
    set(_borrow_time_scale 1)
    if(IRON_ENABLE_SANITIZERS)
        set(_borrow_time_scale 4)
    endif()
    math(EXPR _borrow_cache_corpus_timeout "7200 * ${_borrow_time_scale}")
    math(EXPR _borrow_scale_timeout "300 * ${_borrow_time_scale}")
    math(EXPR _borrow_whole_corpus_timeout "900 * ${_borrow_time_scale}")
    add_test(
        NAME test_borrow_cache_corpus
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_cache_corpus.sh ${IRON_ORACLE_IRONC} ${CMAKE_SOURCE_DIR}/tests
    )
    set_tests_properties(test_borrow_cache_corpus PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_cache_corpus OK"
        TIMEOUT ${_borrow_cache_corpus_timeout}
    )
    # Edits outside a function that change what its check reads.
    add_test(
        NAME test_borrow_cache_stale
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_cache_stale.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_cache_stale PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_cache_stale OK"
        TIMEOUT 120
    )
    # Programs shaped to cost more than their size: long call chains,
    # recursive rings, deep types.
    add_test(
        NAME test_borrow_scale
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_scale.sh $<TARGET_FILE:iron>
    )
    set_tests_properties(test_borrow_scale PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_scale OK"
        ENVIRONMENT "IRON_TEST_TIME_SCALE=${_borrow_time_scale}"
        TIMEOUT ${_borrow_scale_timeout}
    )
    # The same with its limit of three seconds on each shaped check.
    iron_perf_manual_test(perf_borrow_scale
        PASS "borrow_scale OK"
        ENVIRONMENT "IRON_TEST_TIME_SCALE=${_borrow_time_scale}"
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_scale.sh $<TARGET_FILE:iron>)
    # Strict mode and the fully verified fact (#966).
    # `--why` on a package with warm results (#1154): it names the
    # function, the language server agrees with the command line, and the
    # answer follows an edit. How long it takes is not part of this test
    # (#1825): test_borrow_why_time holds the times, by hand.
    if(TARGET ironls)
        add_test(
            NAME test_borrow_why_lsp
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_why_time.py
                    $<TARGET_FILE:iron> $<TARGET_FILE:ironls> ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(test_borrow_why_lsp PROPERTIES
            PASS_REGULAR_EXPRESSION "borrow_why_time OK"
            TIMEOUT 900
        )
        iron_perf_manual_test(test_borrow_why_time
            PASS "borrow_why_time OK"
            ENVIRONMENT "IRON_TEST_TIME_SCALE=${_borrow_time_scale}"
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/borrow_why_time.py
                    $<TARGET_FILE:iron> $<TARGET_FILE:ironls> ${CMAKE_SOURCE_DIR})
    endif()
    add_test(
        NAME test_borrow_strict
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/borrow_strict.sh $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests
    )
    set_tests_properties(test_borrow_strict PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_strict OK"
        TIMEOUT 300
    )
endif()

if(NOT WIN32)
    add_test(
        NAME test_run_tests_worker_failure_summary
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/run_tests_worker_failure_smoke.sh
    )
    set_tests_properties(test_run_tests_worker_failure_summary PROPERTIES
        PASS_REGULAR_EXPRESSION "run_tests worker failure summary OK"
        LABELS "unit;hijack-canary"
        TIMEOUT 30
    )
    add_test(
        NAME test_run_tests_expect_panic_directives
        COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/run_tests_expect_panic_smoke.sh
    )
    set_tests_properties(test_run_tests_expect_panic_directives PROPERTIES
        PASS_REGULAR_EXPRESSION "run_tests expect-panic directives OK"
        LABELS "unit"
        TIMEOUT 30
    )
endif()

# ── Benchmark rows (2026-07 realism split) ─────────────────────────────────
# The old benchmark_smoke ran the FULL 139-problem corpus (~22 min serial,
# measured 21m45s; serially re-confirmed on a quiet container 2026-07-18)
# under TIMEOUT 300 — a structurally guaranteed Timeout that told nobody
# anything. Split:
#
#   benchmark_smoke — 8 representative problems via the script's
#     IRON_BENCH_PROBLEMS subset mode (raw array loop, tree recursion, 2D DP,
#     string scan, array-mutation sort, closure dispatch, one parallel_
#     spawn benchmark, and word_break). word_break is included DELIBERATELY:
#     it is the flagship emit-level bounds-check threshold miss (5.4x vs
#     1.6x), so this row stays honestly RED until the check-elision work
#     lands, then flips green. Thresholds are untouched (owner decision).
#     Measured about 35s on the Linux validation server after the portable
#     launcher replaced the watchdog. TIMEOUT 240 leaves headroom for native
#     compilation and slower macOS/hosted runners without relaxing thresholds.
#
#   benchmark_full — the whole corpus with a realistic TIMEOUT (2700s ~= 2x
#     the 22-min measure). ctest treats every non-disabled row as default
#     work, so this row is DISABLED unless configured with
#     -DIRON_BENCH_FULL_ROW=ON. To run it:
#         cmake -DIRON_BENCH_FULL_ROW=ON <src> && ctest -R benchmark_full
#     or invoke the script directly (no ctest involved):
#         IRONC_BINARY=<build>/ironc tests/benchmarks/run_benchmarks.sh
option(IRON_BENCH_FULL_ROW "Enable the full-corpus benchmark_full ctest row" OFF)
# The Python rows are Unix-only; a Windows build host may not have Python.
if(WIN32)
    find_package(Python3 COMPONENTS Interpreter QUIET)
else()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
endif()
if(Python3_FOUND)
    find_program(IRON_TEST_GIT git)
    if(IRON_TEST_GIT)
        add_test(NAME test_git_version COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_SOURCE_DIR}/tests/ci/test_git_version.py)
    endif()
    # The benchmark receipts in bench/blood/results are whole and their
    # numbers follow from their samples (#3371). It measures nothing.
    if(NOT WIN32)
        add_test(NAME test_blood_receipts COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_SOURCE_DIR}/tests/ci/test_blood_receipts.py)
        set_tests_properties(test_blood_receipts PROPERTIES LABELS "unit" TIMEOUT 300)
    endif()
    # What an entry point reaches that is taken on trust (#3338).
    add_test(NAME test_borrow_entry
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/borrow_entry_test.py
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_borrow_entry PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "borrow_entry_test OK")
    # Generated input of `test` blocks, --fuzz and --replay (#3262).
    add_test(NAME test_blocks_generated
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/test_blocks/generated_test.py
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_blocks_generated PROPERTIES
        LABELS "integration;test-blocks" TIMEOUT 3600
        PASS_REGULAR_EXPRESSION "generated_test OK")
    add_test(NAME test_blocks_allocations
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/test_blocks/allocations_test.py
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_blocks_allocations PROPERTIES
        LABELS "integration;test-blocks" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "allocations_test OK")
    # Testing.check_hashable: the laws of a key type on samples (#3340).
    add_test(NAME test_blocks_hashable_laws
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/test_blocks/hashable_laws_test.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(test_blocks_hashable_laws PROPERTIES
        LABELS "integration;test-blocks" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "hashable_laws_test OK")
    # The C of a program is .iron-build/<name>.c, also where the program
    # is <name>.exe (#2025).
    add_test(NAME test_emit_c_name
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/emit_c_name.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(test_emit_c_name PROPERTIES
        PASS_REGULAR_EXPRESSION "emit_c_name OK" LABELS "integration" TIMEOUT 300)
    # A String that holds a zero byte stops the program at the call of
    # an extern func instead of reaching C cut short (#2448, #2489).
    add_test(NAME test_extern_string_zero
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/extern_string_zero.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(test_extern_string_zero PROPERTIES
        PASS_REGULAR_EXPRESSION "extern_string_zero OK" LABELS "integration" TIMEOUT 1800)
    # `check --extern-header` holds a program and the C behind its extern
    # funcs together: prototypes and layout assertions (#2448).
    add_test(NAME test_extern_header
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/extern_header.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(test_extern_header PROPERTIES
        PASS_REGULAR_EXPRESSION "extern_header OK" LABELS "integration" TIMEOUT 1800)
    add_test(NAME test_stdlib_scope
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/stdlib_scope.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(test_stdlib_scope PROPERTIES
        LABELS "integration" TIMEOUT 600)
    add_test(NAME test_stdlib_imports
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/stdlib_imports.py
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_stdlib_imports PROPERTIES
        LABELS "integration" TIMEOUT 600)
    add_test(NAME test_stdlib_private
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/stdlib_private.py
                     $<TARGET_FILE:ironc> $<TARGET_FILE:iron>)
    set_tests_properties(test_stdlib_private PROPERTIES
        LABELS "integration" TIMEOUT 600)
    # The TlsError a program gets for a real TLS failure (#1880), read
    # through a copy of the library (links: not on Windows).
    if(OpenSSL_FOUND AND NOT WIN32)
        add_test(NAME test_tls_error_causes
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_SOURCE_DIR}/tests/integration/tls_error_causes.py
                         $<TARGET_FILE:ironc>)
        set_tests_properties(test_tls_error_causes PROPERTIES
            LABELS "integration;networking;tls" TIMEOUT 300)
    endif()
    # The body of a reflection loop is the code of the file it is written
    # in, whatever file declares the reflected type (#1539).
    add_test(NAME test_reflection_visibility
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/reflection_visibility.py
                     $<TARGET_FILE:iron>)
    set_tests_properties(test_reflection_visibility PROPERTIES
        LABELS "integration" TIMEOUT 600)

    # An enum without `pub` and its variants are private to their file, in
    # constructions and in every form of match arm (#1593, #1705).
    add_test(NAME test_enum_visibility
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/enum_visibility.py
                     $<TARGET_FILE:iron>)
    set_tests_properties(test_enum_visibility PROPERTIES
        LABELS "integration" TIMEOUT 600)

    # The standard library bodies a program cannot reach are left out of
    # `ironc check` and the language server (#1288, stdlib_reach.h): over
    # every program under tests/, examples/ and apps/, the diagnostics, the
    # borrow stamps and summaries of what the program reaches are those of
    # the whole analysis; the library checked whole is clean; a forced
    # fall-back gives the whole analysis.
    add_test(NAME test_stdlib_elide_parity
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/stdlib_elide_parity.py
                     $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} -j 4)
    set_tests_properties(test_stdlib_elide_parity PROPERTIES
        LABELS "integration" PASS_REGULAR_EXPRESSION "stdlib_elide_parity OK"
        FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 4 TIMEOUT 3600)
    # A check without the passes only code generation and the reports read
    # prints what one with all of them does (#3515).
    add_test(NAME test_check_passes_parity
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/check_passes_parity.py
                     $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} -j 4)
    set_tests_properties(test_check_passes_parity PROPERTIES
        LABELS "integration" PASS_REGULAR_EXPRESSION "check_passes_parity OK"
        FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 4 TIMEOUT 3600)
    # (Both tables are not kept on Windows: check_reuse.c, check_ifaces.c.)
    if(NOT WIN32)
        # A check that leaves out the functions it knows to have nothing to report
        # prints what a full one does, after random edits (#3515).
        add_test(NAME test_check_reuse_edits
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_SOURCE_DIR}/tests/integration/check_reuse_edits.py
                         $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} -j 4
                         --iron $<TARGET_FILE:iron>)
        set_tests_properties(test_check_reuse_edits PROPERTIES
            LABELS "integration" PASS_REGULAR_EXPRESSION "check_reuse_edits OK"
            FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 4 TIMEOUT 3600)
        # So does one that looks only at the files that changed and the interfaces
        # of the others.
        add_test(NAME test_check_ifaces_edits
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_SOURCE_DIR}/tests/integration/check_ifaces_edits.py
                         $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} -j 4)
        set_tests_properties(test_check_ifaces_edits PROPERTIES
            LABELS "integration" PASS_REGULAR_EXPRESSION "check_ifaces_edits OK"
            FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 4 TIMEOUT 3600)
        # Each part of the key of such a function, taken away, is noticed.
        add_test(NAME test_check_reuse_parts
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_SOURCE_DIR}/tests/integration/check_reuse_parts.py
                         $<TARGET_FILE:ironc_reuse_mutant> ${CMAKE_SOURCE_DIR} -j 2)
        set_tests_properties(test_check_reuse_parts PROPERTIES
            LABELS "integration" PASS_REGULAR_EXPRESSION "check_reuse_parts OK"
            FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 2 TIMEOUT 3600)
        # And each thing a check of the changed files alone stands on.
        add_test(NAME test_check_ifaces_parts
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_SOURCE_DIR}/tests/integration/check_ifaces_parts.py
                         $<TARGET_FILE:ironc_reuse_mutant> ${CMAKE_SOURCE_DIR} -j 2)
        set_tests_properties(test_check_ifaces_parts PROPERTIES
            LABELS "integration" PASS_REGULAR_EXPRESSION "check_ifaces_parts OK"
            FAIL_REGULAR_EXPRESSION "FAIL" PROCESSORS 2 TIMEOUT 3600)
    endif()
endif()
# The kernel32 functions the Windows bundle ships for C adapters (#1796):
# the probe imports exactly the listed names and runs under Wine.
if(Python3_FOUND)
    add_test(
        NAME test_windows_adapter_imports
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/adapter_imports.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_windows_adapter_imports PROPERTIES
        PASS_REGULAR_EXPRESSION "adapter_imports OK"
        SKIP_RETURN_CODE 77
        LABELS "integration"
        TIMEOUT 300
    )
endif()
# The DLL the Windows runtime imports each function from (#1813): the
# choice itself, and every import of the runtime bundle against the DLLs
# of the installed Wine. RUN_SERIAL: it shares the runtime bundle that
# test_windows_broker_standin builds.
if(Python3_FOUND)
    add_test(
        NAME test_windows_import_homes
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/import_homes.py
                $<TARGET_FILE:ironc> --cache ${CMAKE_BINARY_DIR}/windows-runtime
    )
    set_tests_properties(test_windows_import_homes PROPERTIES
        PASS_REGULAR_EXPRESSION "import_homes OK"
        SKIP_RETURN_CODE 77
        LABELS "integration"
        RUN_SERIAL TRUE
        TIMEOUT 3600
    )
endif()
# Where a witness run starts (#1156): `main`, a test, a harness; a
# package and a single file, Windows included.
if(Python3_FOUND)
    add_test(
        NAME test_borrow_witness_runs
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/borrow_witness_runs.py
                $<TARGET_FILE:iron> $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_borrow_witness_runs PROPERTIES
        PASS_REGULAR_EXPRESSION "borrow_witness_runs OK"
        LABELS "borrow"
        TIMEOUT 900
    )
endif()
# Calendar dates, times of day, instants and time zones: the whole
# calendar, ISO 8601 text, range ends, every change of the clocks of the
# embedded zones against Python's zoneinfo, and the arithmetic that stops
# the program (#1818). A Python script, so that Windows runs it too: the
# library is Iron on Int and must print the same on every platform.
if(Python3_FOUND)
    add_test(NAME test_time_dates_and_zones
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/time_dates_and_zones.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_time_dates_and_zones PROPERTIES
        LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "time_dates_and_zones OK")
endif()
# A C library named with -L and -l, linked into a program that is built
# without the runtime bundle (#1460). That build exists on a Windows host
# only: the runtime is compiled with clang-cl against the SDK.
if(WIN32 AND Python3_FOUND)
    add_test(
        NAME test_windows_no_bundle_link
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/no_bundle_link.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_windows_no_bundle_link PROPERTIES
        LABELS "integration"
        SKIP_RETURN_CODE 77
        TIMEOUT 900
    )
endif()
# Building the Windows runtime on Linux (#1797): the SDK helper, the pins
# and the choice of runtime for the Wine tests; with IRON_WINSDK set, also
# that the installed SDK is the pinned one.
if(Python3_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(
        NAME test_windows_runtime_on_linux
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/winrt_test.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_windows_runtime_on_linux PROPERTIES
        PASS_REGULAR_EXPRESSION "winrt_test OK"
        LABELS "integration"
        TIMEOUT 300
    )
endif()
# Callbacks from a foreign DLL's own threads into Iron, under Wine (#1797).
# The adapter includes <windows.h>: skipped (77) without the pinned Windows
# SDK in IRON_WINSDK, Wine or the MinGW-w64 compiler. It shares the runtime
# bundle that test_windows_broker_standin builds and must not build it at
# the same time.
if(Python3_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(
        NAME test_windows_callbacks
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/callbacks/run.py
                $<TARGET_FILE:ironc> --runtime-cache ${CMAKE_BINARY_DIR}/windows-runtime
    )
    set_tests_properties(test_windows_callbacks PROPERTIES
        LABELS "integration"
        SKIP_RETURN_CODE 77
        RUN_SERIAL TRUE
        TIMEOUT 3600
    )
endif()
# A stand-in market-data and order-routing DLL driven by an Iron program
# (#1783): under Wine on Linux, natively on Windows, where the job's
# IRON_RT_DIR names the runtime built from the checkout (#2449). On Linux,
# without IRON_RT_DIR the runtime bundle is built from
# this checkout when IRON_WINSDK names the pinned Windows SDK (#1797), and
# is otherwise the development release's when the runtime sources match
# it. Skipped (77) without Wine, the MinGW-w64 compiler or such a runtime;
# with IRON_WINDOWS_TESTS_REQUIRED=1, as on the CI runners that have all
# three, that is a failure. RUN_SERIAL: it reports
# callback rates and delays. It requires a rate (50,000 callbacks a second)
# only as perf_windows_broker_rate, by hand (#1825).
if(Python3_FOUND AND (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    add_test(
        NAME test_windows_broker_standin
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/broker/run.py
                $<TARGET_FILE:ironc> --runtime-cache ${CMAKE_BINARY_DIR}/windows-runtime
    )
    set_tests_properties(test_windows_broker_standin PROPERTIES
        LABELS "integration"
        SKIP_RETURN_CODE 77
        RUN_SERIAL TRUE
        TIMEOUT 3600
    )
    iron_perf_manual_test(perf_windows_broker_rate
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/broker/run.py
                $<TARGET_FILE:ironc> --runtime-cache ${CMAKE_BINARY_DIR}/windows-runtime)
    if(IRON_PERF_TESTS)
        set_tests_properties(perf_windows_broker_rate PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()
# The same cases on a Windows host with the library as a vendor builds it
# and with the program built the other way a Windows host has (#1783):
#   _msvc       the DLL by MSVC (cl /MD), the program against the bundle;
#   _no_bundle  the DLL by clang-cl, the program without the bundle: the
#               runtime compiled from source, linked by MSVC's linker
#               against MSVC's runtime library.
# Both need an x64 Developer prompt and are skipped (77) without one, or
# without the compiler on PATH.
if(Python3_FOUND AND WIN32)
    add_test(
        NAME test_windows_broker_standin_msvc
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/broker/run.py
                $<TARGET_FILE:ironc> --dll-compiler msvc
    )
    add_test(
        NAME test_windows_broker_standin_no_bundle
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/broker/run.py
                $<TARGET_FILE:ironc> --dll-compiler clang-cl --no-bundle
    )
    set_tests_properties(test_windows_broker_standin_msvc test_windows_broker_standin_no_bundle PROPERTIES
        LABELS "integration"
        SKIP_RETURN_CODE 77
        RUN_SERIAL TRUE
        TIMEOUT 3600
    )
endif()
# Time.sleep(1) takes about a millisecond on every system (#2618): a check
# of a time, by hand.
if(Python3_FOUND)
    iron_perf_manual_test(perf_sleep_precision
        PASS "sleep precision ok"
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/perf/run_program.py $<TARGET_FILE:ironc>
                ${CMAKE_SOURCE_DIR}/tests/perf/sleep_precision.iron)
endif()
# Console control events end the sleep of the main thread, and a program
# drains when its console closes (#2224). A real Windows console (a
# pseudoconsole) is needed: Windows only.
if(Python3_FOUND AND WIN32)
    add_test(
        NAME test_windows_sleep_signal
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/windows/sleep_signal/run.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_windows_sleep_signal PROPERTIES
        LABELS "integration;stdlib"
        PASS_REGULAR_EXPRESSION "sleep_signal OK"
        TIMEOUT 600
    )
endif()
# Exercise the real mixer thread without an audio device or a window system.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(raylib_headless STATIC src/stdlib/iron_raylib.c
        src/vendor/raylib/rcore.c src/vendor/raylib/raudio.c
        src/vendor/raylib/rtextures.c src/vendor/raylib/rmodels.c
        src/vendor/raylib/rtext.c src/vendor/raylib/rshapes.c)
    target_include_directories(raylib_headless PRIVATE src/vendor/raylib)
    target_compile_definitions(raylib_headless PRIVATE PLATFORM_MEMORY GRAPHICS_API_OPENGL_SOFTWARE
        MA_ENABLE_ONLY_SPECIFIC_BACKENDS MA_ENABLE_NULL)
    # The vendored sources and shim normally compile with the Iron driver flags.
    target_compile_options(raylib_headless PRIVATE -w -ffunction-sections -fdata-sections)
    target_link_options(raylib_headless INTERFACE -Wl,--gc-sections)
    target_link_libraries(raylib_headless PUBLIC iron_stdlib iron_runtime m ${CMAKE_DL_LIBS})
    add_executable(test_raylib_audio_threads tests/unit/test_raylib_audio_threads.c)
    target_link_libraries(test_raylib_audio_threads PRIVATE raylib_headless)
    add_test(NAME test_stdlib_raylib_audio_threads COMMAND test_raylib_audio_threads
        ${CMAKE_SOURCE_DIR}/tests/assets/loop.ogg)
    # The WAV music path allocates its decoder context separately (leak check under ASan).
    add_test(NAME test_stdlib_raylib_audio_threads_wav COMMAND test_raylib_audio_threads
        ${CMAKE_SOURCE_DIR}/tests/assets/bounce.wav)
    add_executable(test_raylib_scratch tests/unit/test_raylib_scratch.c)
    target_link_libraries(test_raylib_scratch PRIVATE raylib_headless)
    add_test(NAME test_stdlib_raylib_scratch COMMAND test_raylib_scratch)
    # What a program can hand a shim: formats, indexes, a material without maps (#1923).
    add_executable(test_raylib_shims tests/unit/test_raylib_shims.c)
    target_link_libraries(test_raylib_shims PRIVATE raylib_headless)
    # A drop needs a window: the test stands in for raylib's own list (#1945).
    target_link_options(test_raylib_shims PRIVATE
        -Wl,--wrap=LoadDroppedFiles -Wl,--wrap=UnloadDroppedFiles)
    add_test(NAME test_stdlib_raylib_shims COMMAND test_raylib_shims
        ${CMAKE_SOURCE_DIR}/tests/assets/bounce.wav ${CMAKE_BINARY_DIR})
    # Short, damaged and misleading fonts, pictures, sounds and 3D models (#1972, #3495).
    add_executable(test_raylib_assets tests/unit/test_raylib_assets.c)
    target_link_libraries(test_raylib_assets PRIVATE raylib_headless)
    target_link_options(test_raylib_assets PRIVATE -Wl,--wrap=iron_raylib_malloc
        -Wl,--wrap=iron_raylib_calloc -Wl,--wrap=iron_raylib_realloc)
    add_test(NAME test_stdlib_raylib_assets COMMAND test_raylib_assets ${CMAKE_SOURCE_DIR}/tests/raylib/assets)
    foreach(_way short damaged)
        add_test(NAME test_stdlib_raylib_assets_${_way}
            COMMAND test_raylib_assets ${CMAKE_SOURCE_DIR}/tests/raylib/assets ${_way})
        set_tests_properties(test_stdlib_raylib_assets_${_way} PROPERTIES TIMEOUT 1800)
    endforeach()
    set_tests_properties(test_stdlib_raylib_audio_threads test_stdlib_raylib_audio_threads_wav PROPERTIES TIMEOUT 30)
    # The same decoders under libFuzzer. Seeds: tests/raylib/assets.
    if(IRON_ENABLE_FUZZING)
        target_compile_options(raylib_headless PRIVATE
            -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -g)
        iron_add_fuzz_target(fuzz_raylib_assets ${CMAKE_SOURCE_DIR}/tests/fuzz/fuzz_raylib_assets.c)
        target_link_libraries(fuzz_raylib_assets PRIVATE raylib_headless)
    endif()
endif()

# The raylib binding, run and not only compiled (#1786, tests/raylib/run.sh).
# Each method of the binding against its C shim: the compiler writes its own
# prototype for a shim, so nothing else compares the two.
add_test(NAME test_raylib_shim_abi
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/raylib/check_shim_abi.py
            ${CMAKE_SOURCE_DIR})
set_tests_properties(test_raylib_shim_abi PROPERTIES LABELS "unit;raylib" TIMEOUT 60)
# The same comparison with the compiler's own output: the prototypes ironc
# emits for a program that names all of the binding's methods (#1923).
add_test(NAME test_raylib_stub_prototypes
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/raylib/check_stub_prototypes.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
set_tests_properties(test_raylib_stub_prototypes PROPERTIES
    PASS_REGULAR_EXPRESSION "raylib_stub_prototypes OK" LABELS "integration;raylib" TIMEOUT 300)
# docs/dev/raylib-coverage.md lists what of raylib.h is bound and what is not.
add_test(NAME test_raylib_coverage_doc
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/raylib_coverage.py --check)
set_tests_properties(test_raylib_coverage_doc PROPERTIES LABELS "unit;raylib" TIMEOUT 60
    PASS_REGULAR_EXPRESSION "raylib_coverage OK")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Every shim that reaches raylib's window state (OpenGL, the window
    # handle, the default font) stops the program when no window is open;
    # which shims those are comes from the call graph of the vendored raylib.
    add_test(NAME test_raylib_window_guards
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/raylib/check_window_guards.py
                ${CMAKE_SOURCE_DIR} ${CMAKE_C_COMPILER})
    set_tests_properties(test_raylib_window_guards PROPERTIES LABELS "unit;raylib" TIMEOUT 300
        PASS_REGULAR_EXPRESSION "check_window_guards OK")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT IRON_ENABLE_SANITIZERS)
    # Programs that need no window, then programs and every example under a
    # headless X display with software OpenGL; the last two skip without Xvfb.
    add_test(NAME test_raylib_nowindow
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/raylib/run.sh $<TARGET_FILE:ironc> nowindow)
    add_test(NAME test_raylib_window
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/raylib/run.sh $<TARGET_FILE:ironc> window)
    add_test(NAME test_raylib_examples
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/raylib/run.sh $<TARGET_FILE:ironc> examples)
    set_tests_properties(test_raylib_nowindow test_raylib_window test_raylib_examples PROPERTIES
        LABELS "integration;raylib" SKIP_RETURN_CODE 77 TIMEOUT 900 PROCESSORS 2)
    # What --target=web makes of a frame loop, run on this machine (#3161).
    add_test(NAME test_raylib_web
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/raylib/run_web.sh $<TARGET_FILE:ironc> $<TARGET_FILE_DIR:raylib_headless>)
    set_tests_properties(test_raylib_web PROPERTIES LABELS "integration;raylib" TIMEOUT 900 PROCESSORS 2)
endif()

if(UNIX)
    # The standard library under the borrow checker: nothing unverified, the
    # vouched functions pinned, every module covered (#968).
    add_test(NAME test_borrow_stdlib_gate
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/borrow_stdlib_gate.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests ${CMAKE_SOURCE_DIR}/src/stdlib)
    set_tests_properties(test_borrow_stdlib_gate PROPERTIES
        LABELS "integration;borrow" TIMEOUT 120
        PASS_REGULAR_EXPRESSION "borrow_stdlib_gate OK")

    # The borrow pass on the standard library and examples/ (#959): every
    # file is checked with the pass off, without the cache, cold and warm,
    # each check succeeds and the pass reports its time. The time itself is
    # not part of this test (#1825).
    add_test(NAME test_borrow_cost
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/bench_borrow_check.py
            $<TARGET_FILE:ironc> --runs 1)
    set_tests_properties(test_borrow_cost PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "total: check off"
        FAIL_REGULAR_EXPRESSION "FAIL:")
    # The cost of that pass, by hand. The limits are wide: they catch a
    # rule that stops scaling. The measured numbers are in
    # docs/dev/BORROW-CHECK.md.
    # The absolute time limit holds for an uninstrumented compiler only: a
    # sanitizer build is several times slower, so it keeps the ratio checks.
    # It grows with the functions analyzed, so it does not tighten as the
    # standard library grows (all_modules.iron imports every module, ml
    # included).
    set(_borrow_cost_abs --max-pass-ms 250 --pass-ms-per-function 0.1)
    if(IRON_ENABLE_SANITIZERS)
        set(_borrow_cost_abs "")
    endif()
    iron_perf_manual_test(perf_borrow_cost
        LABELS borrow
        PASS "total: check off" FAIL "FAIL:"
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/bench_borrow_check.py
            $<TARGET_FILE:ironc> --runs 3 --max-share 0.5 ${_borrow_cost_abs}
            --max-warm-ratio 1.25 --max-cold-ratio 1.75)

    # Not in a coverage build (#1726): valgrind 3.22 stops on a binary
    # built with -fprofile-instr-generate (Assertion 'in_rx' failed in
    # m_debuginfo/readelf.c), and an instruction budget means nothing for an
    # instrumented compiler. A performance check run by hand, not a gate
    # (#2619): scripts/perf_manual.sh -- -R '^test_diagnostic_budget$'.
    if(NOT IRON_ENABLE_SANITIZERS AND NOT IRON_ENABLE_COVERAGE AND UNIX)
        iron_perf_manual_test(test_diagnostic_budget
            LABELS integration
            SKIP_RETURN_CODE 77
            COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/diagnostic_budget.sh
                    $<TARGET_FILE:ironc>)
    endif()

    # The cost of `ironc check` grows about linearly with the field accesses
    # of a program (#1592): a ratio of instruction counts, not a time.
    # Not in a coverage build: valgrind cannot load the instrumented ironc
    # (see test_diagnostic_budget above, #1726).
    if(NOT IRON_ENABLE_SANITIZERS AND NOT IRON_ENABLE_COVERAGE AND UNIX)
        add_test(NAME test_check_field_scaling
            COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/check_field_scaling.sh
                       $<TARGET_FILE:ironc>)
        set_tests_properties(test_check_field_scaling PROPERTIES
            LABELS "integration" SKIP_RETURN_CODE 77 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "check_field_scaling OK")
        # The same for `ironc build` up to the C, by the functions of the
        # program: they are found by name, not by a walk over all (#3489).
        add_test(NAME test_build_scaling
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/build_scaling.py
                    $<TARGET_FILE:ironc>)
        set_tests_properties(test_build_scaling PROPERTIES
            LABELS "integration" SKIP_RETURN_CODE 77 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "build_scaling OK")
    endif()

    # The loops a method runs while it calls a function it is given are
    # found once each, however many paths from its receiver they are under
    # (#2372): a ratio of instruction counts, not a time.
    if(NOT IRON_ENABLE_SANITIZERS AND UNIX)
        add_test(NAME test_borrow_loop_paths_scaling
            COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/borrow_loop_paths_scaling.sh
                       $<TARGET_FILE:ironc>)
        set_tests_properties(test_borrow_loop_paths_scaling PROPERTIES
            LABELS "integration;borrow" SKIP_RETURN_CODE 77 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "borrow_loop_paths_scaling OK")
        # A chain of lambdas that hand their view parameter on (#3060).
        add_test(NAME test_lambda_chain_scaling
            COMMAND sh ${CMAKE_SOURCE_DIR}/tests/integration/lambda_chain_scaling.sh
                       $<TARGET_FILE:ironc>)
        set_tests_properties(test_lambda_chain_scaling PROPERTIES
            LABELS "integration;borrow" SKIP_RETURN_CODE 77 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "lambda_chain_scaling OK")
    endif()

    # `ironc check` on programs that import every module and only `ml`,
    # and on 2000 objects with three methods each (#1165, #1182): each
    # check succeeds and the functions are counted. The time is not part of
    # this test (#1825).
    add_test(NAME test_check_cost
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/bench_check_cost.py
            $<TARGET_FILE:ironc> --runs 1 --many-methods 2000)
    set_tests_properties(test_check_cost PROPERTIES
        LABELS "integration" TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "check_cost OK"
        FAIL_REGULAR_EXPRESSION "FAIL:")
    # The cost of those checks, by hand: a lookup that scans every
    # declaration once per call made it quadratic in what a program
    # imports. The limit grows with the functions the program declares, and
    # with the sanitizer scale.
    iron_perf_manual_test(perf_check_cost
        PASS "check_cost OK" FAIL "FAIL:"
        ENVIRONMENT "IRON_TEST_TIME_SCALE=${_borrow_time_scale}"
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/bench_check_cost.py
            $<TARGET_FILE:ironc> --runs 3 --max-ms 250 --ms-per-function 0.12
            --many-methods 2000)

    # The smallest project of the compile-scale benchmark (#3376), three
    # packages in a chain, through its nine rows: after every edit the
    # program prints the published checksum, a changed signature is an
    # error in the package that uses it, and the tests pass. The times it
    # prints are not part of this test.
    if(UNIX)
        add_test(NAME test_compile_scale_project
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/bench/blood/compile-scale/measure.py
                --iron $<TARGET_FILE:iron> --scale small --cold 1 --warm 1
                --work ${CMAKE_BINARY_DIR}/compile_scale_project)
        set_tests_properties(test_compile_scale_project PROPERTIES
            LABELS "integration" PROCESSORS 4 TIMEOUT 900)
    endif()

    # Every place where code runs that the code around it cannot see into
    # (src/analyzer/unseen_code.h, #2219) ends the narrowing of a `var`
    # parameter and of a field path: one program for each kind of node the
    # list gives a class that runs code, rejected in the three modes and
    # accepted without the place. A kind that gains such a class without a
    # program fails here.
    add_test(
        NAME test_unseen_code_places
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/unseen_code_places.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_unseen_code_places PROPERTIES
        LABELS "integration" PROCESSORS 4 TIMEOUT 600
        PASS_REGULAR_EXPRESSION "unseen_code_places OK")

    # A method named through its type, `T.m(x, a)`, gets the verdict of
    # `x.m(a)` in the three modes (#3635, #3639).
    if(NOT WIN32)
        add_test(
            NAME test_named_call_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/named_call_matrix.py
                    $<TARGET_FILE:ironc> --jobs 2)
        set_tests_properties(test_named_call_matrix PROPERTIES
            LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "named_call_matrix OK")
    endif()

    # The checker against existing code: the fixtures written to show a
    # memory error must be rejected as traps.txt says, and every program
    # that passes `ironc check` must be accepted, bar rejections.txt (#970).
    add_test(NAME test_borrow_corpora
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/borrow_corpora.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_borrow_corpora PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 8
        PASS_REGULAR_EXPRESSION "borrow_corpora OK")

    # The matrix of #2696: how a view is made (a list, a String, a map
    # value, a list behind a shared handle, the result of a call) by how
    # the change of its source reaches it (a named function, a lambda
    # called in place, a stored function value, a returned lambda, a
    # lambda in the initializer of a global, a list stage, reduce, a var
    # view parameter). Every cell is rejected and wrong at run time
    # without the rule, or accepted and clean, or names an open issue.
    add_test(NAME test_borrow_view_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/borrow_view_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests)
    set_tests_properties(test_borrow_view_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1500 PROCESSORS 6
        PASS_REGULAR_EXPRESSION "borrow_view_matrix (OK|SKIPPED)")

    # The matrix of #2547: a view of something an element owns (the text of
    # a String, a list or a StringBuilder in the element) by where the list
    # lies (a list, an array of fixed size, a bounded vector, a field,
    # self, a var parameter), how the view is reached (returned by a
    # function, a lambda, a method, a function value; taken by a callee or
    # a lambda of its view parameter; returned to a lambda that gave its
    # own view parameter, #2898; looped over; given on) and how the
    # element is changed. A break is E0377 and reads freed memory without
    # the rule; a near miss is accepted and runs clean.
    add_test(NAME test_view_part_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_part_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests)
    set_tests_properties(test_view_part_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1500 PROCESSORS 6
        PASS_REGULAR_EXPRESSION "view_part_matrix (OK|SKIPPED)")

    # The matrix of #2906: a write through a writable view that a function
    # returned (`kids_mut(g)[0].label = ...`) under a view, or a loop, over
    # what an element of it owns, by where the list lies, how the view is
    # reached and who writes. A break is E0377 (E0370 where one function takes
    # both views) and reads freed memory without the rule; a near miss is
    # accepted and runs clean.
    add_test(NAME test_view_part_write_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_part_write_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_view_part_write_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1500 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "view_part_write_matrix (OK|SKIPPED)")

    # Elements that change places under a view of bytes in one of them
    # (`reverse()`, `sort()`, `insert()` of a bounded vector, #3081): what the
    # view is of by what is done to it, against E0377 and under valgrind.
    add_test(NAME test_view_reorder_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_reorder/matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_view_reorder_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
    # A bounded vector that gets shorter under a view of it, whatever its
    # elements are (#3167): where it is kept by what is done to it, by name,
    # in a loop, by a function value and by a task, under valgrind.
    foreach(part RANGE 0 1)
        add_test(NAME test_bounded_shorter_matrix_${part}
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/bounded_shorter/matrix.py
                $<TARGET_FILE:ironc> --jobs 4 --part ${part}/2)
        set_tests_properties(test_bounded_shorter_matrix_${part} PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
            PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
    endforeach()
    # An element given to a call through a view, while the call reverses the
    # list: refused, or the call has the element it was given.
    add_test(NAME test_view_reorder_lent_element
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_reorder/lent_element.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_view_reorder_lent_element PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4)
    if(NOT WIN32)
        add_test(NAME test_view_reorder_library
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_reorder/library.py
                ${CMAKE_BINARY_DIR} -j 4)
        set_tests_properties(test_view_reorder_library PROPERTIES
            LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
            PASS_REGULAR_EXPRESSION "view_reorder_library (OK|SKIPPED)")
    endif()

    # The matrix of #3198: a write through a `var` view parameter that the
    # function also gives another view, by how and when it does and by who
    # writes. A break is E0377 in the three modes and reads freed memory
    # without the rule; a near miss is accepted and runs clean.
    add_test(NAME test_view_param_assigned_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_param_assigned_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_view_param_assigned_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1500 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "view_param_assigned_matrix OK")

    # The matrix of #2653: a part of a `for` variable behind a list of the
    # element (`x.items[0]`), matched on or given to a function while a
    # shared handle replaces it, in a loop over a view, a slice, an array and
    # a bounded vector. Each program ends as the loop over the list does,
    # with no read of freed memory.
    add_test(NAME test_match_loop_part_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/match_loop_part_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_match_loop_part_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 1500 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "match_loop_part_matrix (OK|SKIPPED)")

    # The matrix of #2611: what a tuple holds by how the tuple is reached,
    # taken apart or copied with copy(). A nocopy object the value holds or
    # keeps in a list, a map or a set has no copy: E0286. The cells that
    # are accepted run under valgrind and drop each object once.
    add_test(NAME test_tuple_apart_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/tuple_apart_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_tuple_apart_matrix PROPERTIES
        LABELS "integration" TIMEOUT 1500 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "tuple_apart_matrix (OK|SKIPPED)")

    # An init that panics drops the fields of self it has stored, each once,
    # and nothing of its caller, of another object or of another thread
    # (#2470).
    add_test(NAME test_init_cleanup_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/init_cleanup_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_init_cleanup_matrix PROPERTIES
        LABELS "integration" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "init_cleanup_matrix OK")

    # A value is owned however deep its type is nested (#3034, #2267): what
    # the innermost of 30 objects holds, by what each object holds the next
    # one in, by use. Each program does what it does with 3 objects, and
    # valgrind finds no block lost and no invalid read. One cell in seven
    # here; the whole matrix (without --stride) when a walk over a type
    # changes.
    add_test(NAME test_deep_value_types_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/deep_value_types_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/deep_value_types_matrix -j 4 --stride 7)
    set_tests_properties(test_deep_value_types_matrix PROPERTIES
        LABELS "integration;codegen" TIMEOUT 1500 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "deep_value_types_matrix (OK|SKIPPED)")

    # A view of the payload of a match by the route it is read (#3019):
    # how it is made or carried, where it is read, what is matched. Every
    # break is rejected and every near miss accepted; a part of them run
    # under valgrind.
    add_test(NAME test_match_payload_route_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/match_payload_route_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_match_payload_route_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "match_payload_route_matrix OK")

    # An optional handle given to a task by the ways it was given its object
    # (#3785): one verdict with the plain handle, in every mode.
    add_test(NAME test_optional_handle_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/optional_handle_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_optional_handle_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "optional_handle_matrix OK")

    # The matrix of #2745: every method that changes a list by how the list
    # is reached, under a view that is read afterwards. The methods are read
    # out of borrow_builtins.c, so one that is added there needs a cell.
    add_test(NAME test_view_change_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_change_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_view_change_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "view_change_matrix (OK|SKIPPED)")

    # The matrix of #2453: does a call change what it is called on, by the
    # method (every built-in of a list, a map, a set and a StringBuilder,
    # one behind an interface, one that hands its object to native code)
    # and by how the value is named. Each method is run, and the thread
    # rule refuses it in two threads exactly when its receiver changed.
    add_test(NAME test_receiver_writes_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/receiver_writes_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_receiver_writes_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "receiver_writes_matrix OK")

    # The matrix of #3788: the turns of a parallel `for` run a function that
    # writes a global's object under another name. Every way to the object by
    # fields alone is E0380 in every mode, and so are two turns that come to
    # one object with the numbers they have (#3818); an object or an element of the
    # turn's own, and a loop a lock could order, are accepted without the
    # checker; the races such a build still accepts are listed.
    add_test(NAME test_turn_shared_object_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/turn_shared_object_matrix.py
            $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_turn_shared_object_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_shared_object_matrix OK")

    # The matrix of #3811: a function the turns run writes a global beside a
    # lock or code not in view. Where no turn can hold a lock it is E0380 in
    # every mode, and so it is where two turns hold two locks (#3829); where
    # one orders the turns the program is accepted
    # without the checker, and run.
    add_test(NAME test_turn_lock_place_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/turn_lock_place_matrix.py
            $<TARGET_FILE:ironc> --jobs 2)
    set_tests_properties(test_turn_lock_place_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_lock_place_matrix OK")

    # Random functions whose turns write elements of a list, their own, one
    # they look for or all of them (#3794): the program run one turn after
    # the other says which, and none that keep apart may be refused.
    add_test(NAME turn_element_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_element_fuzz.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_element_fuzz 1 24 -j2)
    set_tests_properties(turn_element_fuzz PROPERTIES
        LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_element_fuzz OK")

    # The same where a call stands between the turn and the element: an index
    # it is given, a part of what it made, a number it changed (#3806).
    add_test(NAME turn_element_fuzz_given
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_element_fuzz.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_element_fuzz_given 1 24 -j2 --given)
    set_tests_properties(turn_element_fuzz_given PROPERTIES
        LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_element_fuzz OK")

    # Random bodies whose turns take locks, ask what one holds and change it
    # (#3829): a model that steps three turns through every order says which
    # globals two of them write at once, and no other may be refused by the
    # rule that follows two turns.
    add_test(NAME turn_lock_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_lock_fuzz.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_lock_fuzz 1 60 -j2)
    set_tests_properties(turn_lock_fuzz PROPERTIES
        LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_lock_fuzz OK")

    # What number each turn comes to (#3818): random calculations with
    # numbers, copies, lists and handles say which element a turn writes.
    add_test(NAME turn_value_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/turn_value_fuzz.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/turn_value_fuzz 1 16 -j2)
    set_tests_properties(turn_value_fuzz PROPERTIES
        LABELS "fuzz;borrow" TIMEOUT 300 PROCESSORS 2
        PASS_REGULAR_EXPRESSION "turn_value_fuzz OK")

    # A place is compared the same however deep it lies (#1738): each hold by
    # each route of a change at depths up to 24, with the verdict of the
    # same program with a short path as the oracle. Only `check` runs.
    add_test(NAME test_borrow_deep_places_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/borrow_deep_places_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_borrow_deep_places_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "borrow_deep_places_matrix OK")

    # The matrix of #2436: a writable view given to a function is a write
    # of an element whatever the function does. How the view is held by
    # what it is given to (a function, a generic one, a lambda, a function
    # value, a method, an interface, an init, ...), under a view of a part
    # of an element that is read afterwards: E0370 in every mode. The near
    # misses (the view read before, the read-only twin of the callee, a
    # view of the whole list) are accepted and run clean under valgrind.
    add_test(NAME test_view_given_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_given_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_view_given_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "view_given_matrix (OK|SKIPPED)")

    # The matrix of #2843: a task that changes what a view is a view of, by
    # what the view is of (a local or a global list, a part of an element,
    # the bytes of a String) and by how the task makes the change (a
    # statement of its block, a `var` parameter, a writable view, a task of
    # the task, a function that changes a global, a function that starts
    # the task). E0370 or E0377 in every mode; the near misses (the view
    # read before the spawn, taken again after the await) are accepted by
    # a default build and run clean under valgrind.
    add_test(NAME test_view_task_matrix
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/view_task_matrix.py
            $<TARGET_FILE:ironc>)
    set_tests_properties(test_view_task_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "view_task_matrix (OK|SKIPPED)")

    # A `shared` handle that reaches a task by another route than its name
    # (#2553): 22 routes by ways the task is started, by callees and `self`,
    # by turns of a loop. Each racing program is E0379 in a marked function,
    # with `on` and `strict`; the same with nothing to race on is accepted.
    add_test(NAME test_handle_route_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/handle_route_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_handle_route_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "handle_route_matrix OK")

    # Three routes no name follows (#3673): a function value held by a global
    # or given as a parameter, a `drop` or `copy` block (#3684), and a handle
    # to an interface value (#3685), each with code that starts a task, that
    # reads and that writes. The race is E0379 or E0380 in a marked function,
    # with `on` and `strict`; the neighbours are accepted, but for the correct
    # programs the script lists with the rule that refuses them.
    add_test(NAME test_unnamed_route_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/unnamed_route_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_unnamed_route_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "unnamed_route_matrix OK")

    # An object under a lock that is also named outside it (#3700): the lock
    # behind a `shared` handle, the guard a parameter. The race is E0379 or
    # E0380 with `on` and `strict`; one lock on both sides is accepted. The
    # turns of a parallel `for` are checked with no marker as well. So is a
    # lock inside an interface value or a `threadsafe func` (#3702).
    add_test(NAME test_inner_lock_matrix
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/inner_lock_matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_inner_lock_matrix PROPERTIES
        LABELS "integration;borrow" TIMEOUT 600 PROCESSORS 4
        PASS_REGULAR_EXPRESSION "inner_lock_matrix OK")

    # The same change made by a `drop` block that runs as the task ends
    # (#3182): the task came out of a call, so no expression names it, and the
    # view is pinned while it is read (#3004). What the task holds, what the
    # view is of, how the block reaches it, how the handle gets to the `await`,
    # and a task that a library starts, under valgrind.
    foreach(_part 1 2)
        add_test(NAME test_view_task_drops_${_part}
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_task_pins/drops.py
                ${CMAKE_BINARY_DIR} --jobs 4 --part ${_part}/2)
        set_tests_properties(test_view_task_drops_${_part} PROPERTIES
            LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION " 0 failed|SKIPPED")
    endforeach()

    # The result cache against the same files (#959): a check without the
    # cache, a cold one and a warm one show the same thing.
    add_test(NAME test_borrow_cache_whole_corpus
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/integration/borrow_corpora.py
            ${IRON_ORACLE_IRONC} ${CMAKE_SOURCE_DIR} --cache-parity)
    set_tests_properties(test_borrow_cache_whole_corpus PROPERTIES
        LABELS "integration;borrow" TIMEOUT ${_borrow_whole_corpus_timeout} PROCESSORS 8
        PASS_REGULAR_EXPRESSION "borrow_cache_parity OK")

    add_test(NAME test_local_ci_contract
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_local_ci_contract.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_local_ci_contract PROPERTIES
        LABELS "unit;ci" TIMEOUT 30)

    add_test(NAME test_v4_sharding
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_v4_sharding.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_v4_sharding PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)

    add_test(NAME test_ctest_with_retry
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_ctest_with_retry.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ctest_with_retry PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)

    # What the Windows job would find an hour later, on main (#1904): a C
    # file of the Windows build that no longer compiles for Windows, a run
    # fixture that writes under "/tmp", and a dynamic import() of a path in
    # the Node code, which Node refuses on Windows (#2170). The first needs
    # the MinGW-w64 cross compiler and is skipped (77) without it; it
    # configures the tree for Windows in its own directory and builds
    # nothing.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME test_windows_syntax
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/scripts/ci/windows_syntax.py
                ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/windows-syntax
                --unity ${unity_SOURCE_DIR} --jobs 4)
        set_tests_properties(test_windows_syntax PROPERTIES
            LABELS "unit;ci" SKIP_RETURN_CODE 77 PROCESSORS 4 TIMEOUT 900)
    endif()
    add_test(NAME test_fixture_tmp_paths
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_fixture_tmp_paths.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_fixture_tmp_paths PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)
    # The source lists of the runtime bundles name files that exist (#3710).
    add_test(NAME test_rt_bundle_sources
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_rt_bundle_sources.py)
    set_tests_properties(test_rt_bundle_sources PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)
    add_test(NAME test_node_import_paths
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_node_import_paths.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_node_import_paths PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)

    # The handoff of the development release (#1904): which build of main
    # may replace the published one, which failed build is started again,
    # and what an interrupted handoff leaves public.
    add_test(NAME test_publish_development
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/ci/test_publish_development.py
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/scripts/ci)
    set_tests_properties(test_publish_development PROPERTIES
        LABELS "unit;ci" TIMEOUT 60)

    # The download of the Linux bundle's libc: a dead address is passed
    # over, other bytes than the recorded SHA-256 are refused.
    if(NOT WIN32)
        add_test(NAME test_fetch_verified
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tests/ci/test_fetch_verified.py
                ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_fetch_verified PROPERTIES
            LABELS "unit;ci" TIMEOUT 120)
    endif()

    # The coverage run gives the verdict of the tree (#1726): no valgrind
    # budget on the instrumented ironc, one corrupt profile does not fail
    # the merge.
    add_test(NAME test_ci_coverage_run
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_coverage_run.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_ci_coverage_run PROPERTIES
        LABELS "unit;ci" TIMEOUT 120 PASS_REGULAR_EXPRESSION "coverage_run OK")

    add_test(NAME test_timeout_policy
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_timeout_policy.py
            ${CMAKE_BINARY_DIR}
            ${IRON_TEST_TIMEOUT_SCALE}
            ${IRON_TEST_TIMEOUT_FLOOR}
            ${IRON_PERF_TESTS})
    set_tests_properties(test_timeout_policy PROPERTIES
        LABELS "unit;ci" PASS_REGULAR_EXPRESSION "timeout_policy OK")

    add_test(NAME test_clock_readers
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_clock_readers.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_clock_readers PROPERTIES
        LABELS "unit;ci" PASS_REGULAR_EXPRESSION "clock_readers OK")

    # What only the macOS job would find, hours after the merge (#2243): a
    # shell script with a spelling the BSD tools refuse (`paste` with no
    # file, `sed -i` with no suffix, `grep -P`).
    add_test(NAME test_shell_portability
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_shell_portability.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_shell_portability PROPERTIES
        LABELS "unit;ci" PASS_REGULAR_EXPRESSION "shell_portability OK")

    add_test(NAME test_aggregate_scheduling
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_aggregate_scheduling.py
            ${CMAKE_BINARY_DIR}
            ${CMAKE_SOURCE_DIR}/.github/workflows/v4-acceptance.yml)
    set_tests_properties(test_aggregate_scheduling PROPERTIES
        LABELS "unit;oracle" TIMEOUT 30)

    add_test(NAME test_opt_parity_scheduling
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/ci/test_opt_parity_scheduling.py
            ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_opt_parity_scheduling PROPERTIES
        LABELS "unit;oracle" TIMEOUT 30)

    # The benchmark harness kills a process within seconds of its limit:
    # a test of times, so by hand with the benchmarks it serves (#1825).
    iron_perf_manual_test(benchmark_process_regressions
        LABELS benchmark harness
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/benchmarks/test_benchmark_process.py)
endif()
# How much of the manual the suite exercises (scripts/spec_coverage.py):
# fails when a syntax form, diagnostic code, library call or example the
# baseline covers is no longer covered. Raise the baseline with
# `scripts/spec_coverage.py --update tests/spec_coverage_baseline.json`.
if(Python3_EXECUTABLE)
    add_test(NAME diagnostic_docs
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/check_diagnostic_docs.py)
    set_tests_properties(diagnostic_docs PROPERTIES LABELS "spec" TIMEOUT 30)

    # The guide cards (docs/guide/, #3248): the size limit, the shape, the
    # index, and no example kept in two documents. Their examples are compiled
    # by the Doc Test workflow.
    add_test(NAME guide_cards
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/check_guide_cards.py)
    set_tests_properties(guide_cards PROPERTIES LABELS "spec;docs" TIMEOUT 30)

    # The manual can be cut into one file per section: unique numbers, no
    # section without the one above it, every link with its target (#3248).
    add_test(NAME manual_sections
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/split_manual.py --check)
    set_tests_properties(manual_sections PROPERTIES LABELS "spec;docs" TIMEOUT 30)

    # The site describes the latest release (#1935, docs/dev/site-and-releases.md):
    # the markers, the keywords and diagnostic codes the site publishes against
    # the release tag (skipped without the tag), the tests of those checks, and
    # the lock of the published text, which a change to it must update.
    add_test(NAME site_release_static
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/check_site_release.py
            --static --skip-without-tag)
    set_tests_properties(site_release_static PROPERTIES
        LABELS "spec;docs" SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME site_release_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/site_release_tests.py)
    set_tests_properties(site_release_tests PROPERTIES LABELS "spec;docs;unit" TIMEOUT 120)
    add_test(NAME site_released_text
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/released_docs.py lock)
    set_tests_properties(site_released_text PROPERTIES LABELS "spec;docs" TIMEOUT 60)

    add_test(NAME spec_coverage
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/spec_coverage.py
            --check ${CMAKE_SOURCE_DIR}/tests/spec_coverage_baseline.json)
    set_tests_properties(spec_coverage PROPERTIES LABELS "spec" TIMEOUT 300)
    add_test(NAME spec_coverage_comment_regressions
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/scripts/test_spec_coverage.py)
    set_tests_properties(spec_coverage_comment_regressions PROPERTIES
        LABELS "spec;unit" TIMEOUT 30)
    # Random Int / Bool expressions over run-time values of every integer
    # width, compiled and compared with a Python model of Iron's semantics
    # (precedence, wrapping, truncating division). Fixed seeds.
    add_test(NAME expr_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/expr_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/expr_fuzz)
    set_tests_properties(expr_fuzz PROPERTIES LABELS "codegen" TIMEOUT 900)
    # Scalar bit and overflow intrinsics, borrowed views and StringBuilder
    # against deterministic Python integer and sequence models.
    add_test(NAME scalar_views_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/scalar_views_fuzz.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/scalar_views_fuzz)
    set_tests_properties(scalar_views_fuzz PROPERTIES LABELS "codegen" TIMEOUT 900)
    # Random whole programs (control flow, collections, objects and
    # ownership, closures) compared with a Python model of the manual
    # (tests/fuzz/prog_fuzz.py). Fixed seeds.
    add_test(NAME prog_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz
            stmt coll obj closure)
    set_tests_properties(prog_fuzz PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # The first program of every area gets the verdict its generator computed,
    # and a program that must not build passes for no other reason (#3209).
    # ci.yml leaves out ^prog_fuzz, so the name does not start with it.
    add_test(NAME test_prog_fuzz_verdict
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz_verdict.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_verdict)
    set_tests_properties(test_prog_fuzz_verdict PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 600)
    # Data shapes combined with operations (#1194, tests/fuzz/shape_fuzz.py):
    # fixed seeds, each built with every pipeline and run under valgrind
    # where it is installed (output, drop counts, leaks, parity,
    # ill-typed variants rejected); and every stored regression.
    if(NOT WIN32)
        add_test(NAME shape_fuzz
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/shape_fuzz.py
                --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/shape_fuzz)
        set_tests_properties(shape_fuzz PROPERTIES
            LABELS "fuzz;codegen" PROCESSORS 4 TIMEOUT 1800)
        add_test(NAME shape_fuzz_regressions
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/shape_fuzz.py
                --regressions $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/shape_fuzz_regressions)
        set_tests_properties(shape_fuzz_regressions PROPERTIES
            LABELS "fuzz;codegen" TIMEOUT 900)
    endif()
    # The thread rule against its reference model (#1211,
    # tests/fuzz/thread_fuzz.py): the stored races, each still rejected, and
    # fixed seeds. A program the checker accepts must have no data race
    # under the happens-before relation of manual 7.5.2.
    # It runs in parts (#2452): thread_fuzz_0 is the stored cases and each
    # later part at most PART_SEEDS seeds of the table SUITE, so that a part
    # stays within its limit on the sanitized macOS job as groups are added.
    # thread_fuzz_parts fails when the table needs more parts than are
    # registered here; raise the count with it.
    set(IRON_THREAD_FUZZ_PARTS 13)
    foreach(k RANGE 0 ${IRON_THREAD_FUZZ_PARTS})
        add_test(NAME thread_fuzz_${k}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/thread_fuzz.py
                suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/thread_fuzz_${k}
                --part ${k}/${IRON_THREAD_FUZZ_PARTS} -j4)
        set_tests_properties(thread_fuzz_${k} PROPERTIES
            LABELS "fuzz;borrow;ordering" PROCESSORS 4 TIMEOUT 900)
    endforeach()
    add_test(NAME thread_fuzz_parts
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/thread_fuzz.py
            parts ${IRON_THREAD_FUZZ_PARTS})
    set_tests_properties(thread_fuzz_parts PROPERTIES
        LABELS "unit;ci" PASS_REGULAR_EXPRESSION "thread_fuzz parts OK" TIMEOUT 60)
    # The same for numeric types, generics, pointers and Box, and comptime
    # (expected compile errors and panics included).
    # layout: soa lists: the v4/soa fixtures print the same with the layout
    # annotations removed, and the generated C stores what was asked (#679).
    if(NOT WIN32)
        # Loop fusion and //iron:fusible: every v4/fusible fixture prints the
        # same optimized, with its hints removed and with --no-optimize, and
        # the generated C fuses exactly the lines the fixture marks.
        add_test(NAME test_fusible_parity
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/fusible_parity.py
                $<TARGET_FILE:ironc> -j 2 --rt ${CMAKE_BINARY_DIR}/fusible_parity_runtime)
        set_tests_properties(test_fusible_parity PROPERTIES
            LABELS "codegen" PROCESSORS 2 TIMEOUT 1800)
        add_test(NAME test_soa_parity
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/soa_parity.sh $<TARGET_FILE:iron>)
        set_tests_properties(test_soa_parity PROPERTIES LABELS "codegen" TIMEOUT 1800)
        add_test(NAME test_soa_storage
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/soa_storage.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_soa_storage PROPERTIES LABELS "codegen" TIMEOUT 120)
        # A list of interface values has its order index exactly when the
        # program uses it (#1673).
        add_test(NAME test_unordered_order_index
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/unordered_order_index.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_unordered_order_index PROPERTIES LABELS "codegen" TIMEOUT 600)
        # Whole-file reads and writes at the edges: one copy in memory, a
        # file a String cannot hold, a /proc file, a full disk (#1784).
        add_test(NAME test_io_whole_file_read
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/io_whole_file_read.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_io_whole_file_read PROPERTIES
            LABELS "stdlib" TIMEOUT 300 PASS_REGULAR_EXPRESSION "io_whole_file_read OK")
        # IO.read_range: every piece of a small file, the failures, lines
        # carried across pieces, a pipe, and a 6 GiB file walked in flat
        # memory (#1851).
        add_test(NAME test_io_read_range
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/io_read_range.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_io_read_range PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "io_read_range OK")
        # The compress module against the reference tools: fixtures they
        # wrote, both directions on generated data, readers on a pipe,
        # every failure as a value, random changes of archives, use after
        # close, two tasks on one reader (#2694). The second test is the
        # same program built with AddressSanitizer and UBSan.
        add_test(NAME test_compress_ops
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/compress/compress_ops.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_compress_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "compress_ops OK")
        if(NOT WIN32)
            add_test(NAME test_compress_ops_sanitized
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/compress/compress_ops.py
                    $<TARGET_FILE:ironc> --sanitize --quick)
            set_tests_properties(test_compress_ops_sanitized PROPERTIES
                LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "compress_ops OK")
        endif()
        # The same program built for windows-x86_64 runs under Wine with
        # `compress_ops.py IRONC --windows --quick --runtime-cache=DIR`, by
        # hand: it starts Wine once per case, about a thousand times, and
        # on a machine whose init does not reap orphans every start leaves
        # a process table entry behind. It is not a test of the suite.
        # Streaming decode beside the zstd, gzip and lz4 tools, by
        # processor time (tests/integration/compress/compress_perf.py).
        iron_perf_manual_test(perf_compress_decode LABELS stdlib PASS "compress_perf OK"
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/compress/compress_perf.py
                $<TARGET_FILE:ironc>)
        if(IRON_PERF_TESTS)
            set_tests_properties(perf_compress_decode PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        # The regex module: its own cases, those of Rust's regex, and
        # generated patterns against Python's re (#3291). The second test
        # is the same program built with AddressSanitizer and UBSan.
        add_test(NAME test_regex_ops
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/regex/regex_ops.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_regex_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "regex_ops OK")
        if(NOT WIN32)
            add_test(NAME test_regex_ops_sanitized
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/regex/regex_ops.py
                    $<TARGET_FILE:ironc> --sanitize --count=3000)
            set_tests_properties(test_regex_ops_sanitized PROPERTIES
                LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "regex_ops OK")
        endif()
        # The image module: PngSuite, generated pictures of every kind and
        # changed files, against a reader in Python (#3374).
        add_test(NAME test_image_ops
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/image_ops.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_image_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "image_ops OK")
        if(NOT WIN32)
            add_test(NAME test_image_ops_sanitized
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/image_ops.py
                    $<TARGET_FILE:ironc> --sanitize --count=1500)
            set_tests_properties(test_image_ops_sanitized PROPERTIES
                LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "image_ops OK")
        endif()
        add_test(NAME test_jpeg_ops
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/jpeg_ops.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_jpeg_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "jpeg_ops OK")
        if(NOT WIN32)
            add_test(NAME test_jpeg_ops_sanitized
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/jpeg_ops.py
                    $<TARGET_FILE:ironc> --sanitize --count=1500)
            set_tests_properties(test_jpeg_ops_sanitized PROPERTIES
                LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "jpeg_ops OK")
        endif()
        add_test(NAME test_webp_ops
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/webp_ops.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_webp_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "webp_ops OK")
        if(NOT WIN32)
            add_test(NAME test_webp_ops_sanitized
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/image/webp_ops.py
                    $<TARGET_FILE:ironc> --sanitize --count=1500)
            set_tests_properties(test_webp_ops_sanitized PROPERTIES
                LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "webp_ops OK")
        endif()
        # The automaton of the regex engine beside its simulation, on
        # patterns made at random (#3396).
        add_test(NAME test_regex_engines
            COMMAND ${CMAKE_COMMAND} -E env bash ${CMAKE_SOURCE_DIR}/tests/integration/regex/regex_engines.sh
                $<TARGET_FILE:ironc> 20000 1)
        set_tests_properties(test_regex_engines PROPERTIES
            LABELS "stdlib" TIMEOUT 3600 PASS_REGULAR_EXPRESSION "regex engines OK")
        # A FileHandle moves with take() into every kind of holder, an
        # object holds one in a plain field, and each file is closed once
        # (#2209, #2299).
        add_test(NAME test_filehandle_moves
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/filehandle_moves.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_filehandle_moves PROPERTIES
            LABELS "stdlib" TIMEOUT 300 PASS_REGULAR_EXPRESSION "filehandle_moves OK")
        # An open FileHandle: the four OpenModes, every operation and its
        # failures, the panics, LineReader against IO.read_lines, a handle
        # moved into a Result and into an object, a pipe, a full device,
        # and a 6 GiB file walked through one handle (#2209).
        add_test(NAME test_filehandle_ops
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/filehandle_ops.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_filehandle_ops PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "filehandle_ops OK")
        # Reads at an offset into a buffer, and locks between handles and
        # between programs (#3713).
        add_test(NAME test_filehandle_locks
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/filehandle_locks/run.py
                $<TARGET_FILE:ironc>)
        set_tests_properties(test_filehandle_locks PROPERTIES
            LABELS "stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "filehandle locks OK")
        # Databases SQLite wrote, read by the sqlite module and compared row
        # for row; damaged files, and files other programs write (#3381).
        # docs/dev/fuzzing.md has the longer runs.
        add_test(NAME test_sqlite_read
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/sqlite/sqlite_read.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/sqlite_read)
        set_tests_properties(test_sqlite_read PROPERTIES
            LABELS "stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "sqlite read OK")
        # SELECT statements, the same rows as SQLite gives for them: a list of
        # them, some made at random and some with words changed (#3381).
        add_test(NAME test_sqlite_select
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/sqlite/sqlite_select.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/sqlite_select)
        set_tests_properties(test_sqlite_select PROPERTIES
            LABELS "stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "sqlite select OK")
        # Rows read into objects by the names of their fields (#3381).
        add_test(NAME test_sqlite_rows
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/sqlite/sqlite_rows.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/sqlite_rows)
        set_tests_properties(test_sqlite_rows PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "sqlite rows OK")
        # MappedFile (#3610): every mode of the checker, sanitizers, valgrind,
        # a file that is cut while it is mapped, the handler of SIGBUS beside
        # those of C code, and the views that would outlive the mapping.
        add_test(NAME test_mapped_file
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/mapped_file.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_mapped_file PROPERTIES
            LABELS "stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "mapped_file OK")
        # IO.replace_file: the order of its calls, what is left when each
        # step fails or the process is killed there (a preloaded library
        # injects the fault, on Linux), and several writers at once (#3269).
        add_test(NAME test_replace_file
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/replace_file.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR} ${CMAKE_C_COMPILER})
        set_tests_properties(test_replace_file PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "replace_file OK")
        # The backtester example: the committed results byte for byte, from
        # text and binary bars, in debug and release, and every failure as a
        # message (#1784).
        add_test(NAME test_backtester_example
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/backtester_example.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_backtester_example PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "backtester_example OK")
        # Result in the prelude and the operations that return one: its
        # methods, who owns its value and its error, number parsing, every
        # IOError, and what is rejected (#1868).
        add_test(NAME test_result_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/result_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_result_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "result_convention OK")
        # The checked conversions between integer types, to_int32() and
        # to_int32_or(default): every pair of types at the ends of both,
        # the receivers a program writes, and what is rejected (#2160).
        add_test(NAME test_int_conversion
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/int_conversion.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_int_conversion PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "int_conversion OK")
        # Integer overflow stops the program in a checked build: every type
        # and operator at its ends, the flags, the manifest key (#3613).
        add_test(NAME test_check_overflow
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/check_overflow.sh
                $<TARGET_FILE:iron> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_check_overflow PROPERTIES
            LABELS "integration" TIMEOUT 900 PASS_REGULAR_EXPRESSION "check_overflow OK")
        # A match that gives a value: subjects, arm forms, positions,
        # program order, ownership, and what is rejected (#2036).
        add_test(NAME test_match_value
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/match_value.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_match_value PROPERTIES
            LABELS "integration" TIMEOUT 600 PASS_REGULAR_EXPRESSION "match_value OK")
        # An element of an array of fixed size or of a bounded vector handed
        # by address (a `var` parameter, a receiver that is changed) has its
        # index checked in every build (#2322).
        add_test(NAME test_element_place_bounds
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/element_place_bounds.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}
                ${CMAKE_BINARY_DIR}/element_place_bounds)
        set_tests_properties(test_element_place_bounds PROPERTIES
            LABELS "integration;codegen" TIMEOUT 600
            PASS_REGULAR_EXPRESSION "element_place_bounds OK")
        # String and the views under the failure convention: positions and
        # ranges at their ends, the Int? of index_of, byte_at_or, and a
        # panic with the Iron line for every position, range, count and
        # byte value that is refused (#1874).
        add_test(NAME test_string_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/string_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_string_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "string_failure_convention OK")
        # Math under the failure convention: the ranges random_int and
        # random_float accept at their ends, and a panic with the Iron line
        # and both bounds for a reversed range or a bound that is not a
        # finite number (#1875).
        add_test(NAME test_math_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/math_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_math_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "math_failure_convention OK")
        # Math.select_kth against a full sort, for every index of sorted,
        # reversed, tied and random inputs, and its panic (#3268).
        add_test(NAME test_select_kth
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/select_kth.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_select_kth PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "select_kth OK")
        # The reductions, the solve and the random streams of math against an
        # implementation in Python, to the bit, with 1, 2 and 4 threads; and
        # MRG32k3a as a compatibility fixture (#3271).
        add_test(NAME test_reproducible
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/reproducible.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_reproducible PROPERTIES
            LABELS "stdlib" TIMEOUT 1800 PASS_REGULAR_EXPRESSION "reproducible OK")
        # Float as text: negative zero keeps its sign, the text of every
        # Float reads back as the same value, to_fixed prints a fixed number
        # of decimals and panics with the Iron line for a negative one (#1820).
        add_test(NAME test_float_text_round_trip
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/float_text.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_float_text_round_trip PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "float_text OK")
        # A Float from its text: the bits of 200000 numbers against
        # correctly rounded ones, the middle of two Floats among them, the
        # form of a number, and the reason and position when there is none
        # (#3395).
        add_test(NAME test_float_read
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/float_read.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_float_read PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "float_read OK")
        # OS: an exit status outside 0..255 is a panic with the Iron line,
        # and shutdown_signal() is null before a signal, 15 after SIGTERM
        # and 2 after SIGINT (#1876).
        add_test(NAME test_os_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/os_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_os_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "os_failure_convention OK")
        # Concurrency under the failure convention: the capacities a channel
        # accepts, a panic with the Iron line and the capacity given for one
        # below 1 or above the C int range, and the name a bound spawn hands
        # to the runtime for the message of a refused thread (#1878).
        add_test(NAME test_concurrency_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/concurrency_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_concurrency_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "concurrency_failure_convention OK")
        # The order of ranked locks: a debug build stops at a lock taken out
        # of order with both lines, a release build carries no check (#3344).
        add_test(NAME test_lock_rank
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/lock_rank.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_lock_rank PROPERTIES
            LABELS "stdlib;tsan" TIMEOUT 900 PASS_REGULAR_EXPRESSION "lock_rank OK")
        # The Decimal type: every operation and rounding mode against cases
        # computed by Python's decimal, the limits, its panics, and that
        # its fields are private (#1900).
        add_test(NAME test_decimal
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/decimal.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_decimal PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "decimal OK")
        # The binary module: every reader at every offset of a record and
        # every writer against Python's struct, and a synthetic bar and
        # trade cut short at every byte (#3267).
        add_test(NAME test_binary
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/binary.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_binary PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "binary OK")
        # The csv module: every operation and every error, from a String, a
        # file and a mapped file, and the mistakes the compiler refuses
        # (#3377).
        add_test(NAME test_csv
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/csv.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_csv PROPERTIES
            LABELS "stdlib" TIMEOUT 900 PASS_REGULAR_EXPRESSION "csv OK")
        # A program prints the same for every --target-cpu (#1991), the end
        # of a view read with load_or and short comparisons included (#3477).
        add_test(NAME test_simd_target_cpu
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/simd_target_cpu.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_simd_target_cpu PROPERTIES
            LABELS "integration" TIMEOUT 900 PASS_REGULAR_EXPRESSION "simd_target_cpu OK")
        # Map and a missing key: find(key) gives a V? for every value a map
        # copies out and is refused where it has no answer, and get(key)
        # stops the program with the Iron line (#1874).
        add_test(NAME test_map_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/map_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_map_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 600 PASS_REGULAR_EXPRESSION "map_failure_convention OK")
        # Time: the clocks answer, a sleep of zero or less returns at
        # once, and a trapped SIGTERM ends the sleep of the main thread
        # early (#1877).
        add_test(NAME test_time_failure_convention
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/time_failure_convention.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_time_failure_convention PROPERTIES
            LABELS "stdlib" TIMEOUT 300 PASS_REGULAR_EXPRESSION "time_failure_convention OK")
        # The configuration loader example: a missing file, an empty file,
        # a malformed number and an overflow are four different errors
        # (#1868).
        add_test(NAME test_config_loader_example
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/config_loader_example.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
        set_tests_properties(test_config_loader_example PROPERTIES
            LABELS "stdlib" TIMEOUT 300 PASS_REGULAR_EXPRESSION "config_loader_example OK")
        # Which fields a list of interface values stores: every part of
        # the generated C agrees, an unread field is left out (#1692).
        add_test(NAME test_iface_list_stored_fields
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/iface_list_stored_fields.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_iface_list_stored_fields PROPERTIES LABELS "codegen" TIMEOUT 120)
    endif()
    add_test(NAME prog_fuzz_soa
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            soa $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_soa 1 8 -j2
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_soa_runtime)
    # (about a minute on an idle machine: 8 programs, each built twice)
    set_tests_properties(prog_fuzz_soa PROPERTIES
        LABELS "codegen" PROCESSORS 2 TIMEOUT 1800)
    # (12 programs, each built three times and its C read three times)
    add_test(NAME prog_fuzz_fusible
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            fusible $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_fusible 1 12 -j2
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_fusible_runtime)
    set_tests_properties(prog_fuzz_fusible PROPERTIES
        LABELS "codegen" PROCESSORS 2 TIMEOUT 1800)
    add_test(NAME prog_fuzz_types
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_types
            num generic ptr comptime)
    set_tests_properties(prog_fuzz_types PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_reflection
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_reflection
            reflect)
    set_tests_properties(prog_fuzz_reflection PROPERTIES LABELS "codegen;reflection" TIMEOUT 900)
    # The borrow checker's stamps against the run-time pointer checks
    # (docs/dev/BORROW-CHECK.md, "The randomized differential test"): fixed
    # seeds; PF_BORROW_COUNT and PF_BORROW_SEED select the long mode.
    add_test(NAME prog_fuzz_borrow
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow 1 200 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_runtime)
    set_tests_properties(prog_fuzz_borrow PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600)
    # The programs of `life`, `iter` and `consume` with the methods of their
    # `Hub` named through the type (#3635): the reference model and the run
    # must agree with the checker as they do for the first form.
    add_test(NAME prog_fuzz_borrow_named
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_named 1 200 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_named_runtime)
    set_tests_properties(prog_fuzz_borrow_named PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_NAMED=1")
    # Mutations whose required outcome is known (#3342, pf_mutpair.py): a
    # `free` before the last use, an inverted guard, `<=` for `<`. Every
    # mutant must be refused, stop with its message or fail its test, in the
    # default mode and with the borrow checker off and on. A short window
    # here; the long runs are by hand and on the fuzz station
    # (docs/dev/fuzzing.md).
    add_test(NAME prog_fuzz_mutpair
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            mutpair $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_mutpair 1 40 -j4)
    set_tests_properties(prog_fuzz_mutpair PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 3600)
    # The same oracle over operands read in place and changed by a later
    # operand of the same operation (#1522): seeds of their own, so the
    # programs above stay what they were. A break the checker accepts and a
    # near miss it rejects both fail.
    add_test(NAME prog_fuzz_borrow_operands
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands_runtime)
    set_tests_properties(prog_fuzz_borrow_operands PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=operand")
    # A place a callee lends to a call of its own while it runs a function
    # it was given, changed by that function (#1534): seeds of their own.
    add_test(NAME prog_fuzz_borrow_operands_lent
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands_lent 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands_lent_runtime)
    set_tests_properties(prog_fuzz_borrow_operands_lent PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=operandlent")
    # A function value read out of a place that the function replaces while
    # it runs (#3365): seeds of their own.
    add_test(NAME prog_fuzz_borrow_operands_function
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands_function 1 100 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_operands_function_runtime)
    set_tests_properties(prog_fuzz_borrow_operands_function PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=operandfn")
    # A pointer stored, its storage ended and the holder read, each under a
    # test of the same condition or of its negation (#3339): seeds of their
    # own, compared with the reference model, which runs each path by itself.
    add_test(NAME prog_fuzz_borrow_paths
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_paths 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_paths_runtime)
    set_tests_properties(prog_fuzz_borrow_paths PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=paths")
    # The same for an object that is released, used and released again
    # (#3386).
    add_test(NAME prog_fuzz_borrow_freepaths
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_freepaths 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_freepaths_runtime)
    set_tests_properties(prog_fuzz_borrow_freepaths PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=freepaths")
    # Both, with a condition and its opposite written in other ways (#3387).
    add_test(NAME prog_fuzz_borrow_condforms
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_condforms 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_condforms_runtime)
    set_tests_properties(prog_fuzz_borrow_condforms PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=condforms")
    # Both, with the conditions in a `var` that may change (#3387).
    add_test(NAME prog_fuzz_borrow_condvars
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_condvars 1 200 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_condvars_runtime)
    set_tests_properties(prog_fuzz_borrow_condvars PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=condvars")
    # A channel declared in a task, a closure or a parallel loop body that
    # carries a pointer to a local of a block ending before the receive
    # (#1639): seeds of their own as well.
    add_test(NAME prog_fuzz_borrow_chanlocal
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_chanlocal 1 60 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_chanlocal_runtime)
    set_tests_properties(prog_fuzz_borrow_chanlocal PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=chanlocal")
    # A function that changes 40 to 119 lists, by itself or through helpers,
    # and a loop over one of them, or a `shared` handle it lets go of after
    # them (#1724, #1737): seeds of their own. A break that is accepted and
    # a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_wide
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_wide 1 120 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_wide_runtime)
    set_tests_properties(prog_fuzz_borrow_wide PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=wide")
    # A list changed under a loop over it by a `drop` block, a `copy` block,
    # an `init`, a lambda a callee runs, or a function given to a callee that
    # iterates a global (#1725): seeds of their own. A break that is accepted
    # and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_blocks
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_blocks 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_blocks_runtime)
    set_tests_properties(prog_fuzz_borrow_blocks PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=blocks")
    # A function that holds a list under one name and changes it under
    # another, called with one place for both (#1765): seeds of their own. A
    # break that is accepted and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_clash
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_clash 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_clash_runtime)
    set_tests_properties(prog_fuzz_borrow_clash PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=clash")
    # A pointer a method returns into the value of an interface place, read
    # after the place came by another value (#2124): by an assignment, a
    # callee, a function value, a method of an inline array, a later operand
    # of the same call. Seeds of their own. A stop that is accepted and a
    # near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_ifacepay
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifacepay 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifacepay_runtime)
    set_tests_properties(prog_fuzz_borrow_ifacepay PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=ifacepay")
    # A list changed under a loop over it through a function value the code
    # that runs it can see (#1763): a `val` bound to a function, a lambda or
    # a parameter, in the loop's function or in the callee that iterates a
    # global. Seeds of their own. A break that is accepted and a near miss
    # that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_values
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_values 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_values_runtime)
    set_tests_properties(prog_fuzz_borrow_values PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=values")
    # A list inside an element of another list, changed under a loop over it
    # (#1764): the outer list replaced or shrunk, the element assigned, the
    # inner list replaced or cleared, through an index, `get`, a loop
    # variable, a callee's or a method's loop. Seeds of their own. A break
    # that is accepted and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_elempath
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elempath 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elempath_runtime)
    set_tests_properties(prog_fuzz_borrow_elempath PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=elempath")
    # Two inner lists of one list with constant indices, one read by a loop
    # and the other changed in its body (#3283). Seeds of their own. A break
    # that is accepted and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_elemconst
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemconst 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemconst_runtime)
    set_tests_properties(prog_fuzz_borrow_elemconst PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=elemconst")
    # A local `val` that copies a global `var` handle is a second name of
    # the global's object until the global is assigned (#1769): a loop over
    # the list behind one name, changed through the other. Seeds of their
    # own. A break that is accepted and a near miss that is rejected both
    # fail, also when the global is assigned later, a lambda names the copy
    # or the loop runs a given function (#1826); the listed gap is counted.
    add_test(NAME prog_fuzz_borrow_hcopy
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_hcopy 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_hcopy_runtime)
    set_tests_properties(prog_fuzz_borrow_hcopy PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=hcopy")
    # A match arm that reads a payload in place and the subject of the match
    # replaced (#1571): the payload a list, an object, a nocopy object, a
    # recursive enum; the subject a local, a field, a global, a `var`
    # parameter, an element of a list; the change in the arm, in a callee,
    # in a closure; the payload read directly, through a pointer or a
    # `View`, by a callee it is lent to, by a task. Seeds of their own. A
    # break that is accepted and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_matchview
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchview 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchview_runtime)
    set_tests_properties(prog_fuzz_borrow_matchview PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=matchview")
    # A match arm that reads a payload in place while code it cannot see
    # into replaces the subject (#1994): through a second handle, a `var`
    # parameter given the same variable, a function value, an element
    # assignment. A default build accepts each program, and the generated
    # code holds the subject for the arm. Every program checks the numbers
    # it reads and runs under valgrind: a read of freed memory, a leak and
    # a wrong value fail. Seeds of their own.
    find_program(IRON_MATCHHELD_VALGRIND valgrind)
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_matchheld
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchheld 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchheld_runtime)
        set_tests_properties(prog_fuzz_borrow_matchheld PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=matchheld;PF_BORROW_MEMCHECK=1")
        # The same with the matched element moved inside its list under the
        # arm, or released from another address than its own (#2020):
        # `reverse()` in a list, an array of fixed size, a bounded vector and
        # a list kept in columns, the assignment of an element kept in
        # columns, a subject read with `get` at a computed index, the
        # variable of a `for` loop. Seeds of their own.
        add_test(NAME prog_fuzz_borrow_matchmoved
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchmoved 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchmoved_runtime)
        set_tests_properties(prog_fuzz_borrow_matchmoved PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=matchmoved;PF_BORROW_MEMCHECK=1")
        # The same where every subject is the variable of a `for` loop over
        # a slice of a view of the global made in the loop header (#2357):
        # over a list that is the loop over the list from the one bound to
        # the other, whose round holds the subject. Seeds of their own.
        add_test(NAME prog_fuzz_borrow_matchslice
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchslice 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_matchslice_runtime)
        set_tests_properties(prog_fuzz_borrow_matchslice PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=matchslice;PF_BORROW_MEMCHECK=1")
    endif()
    # An arm of a type match whose subject, a local binding other code can
    # reach, is replaced while the arm runs (#2019): a `var` parameter
    # given twice, a variable a closure writes, a match in a closure that
    # captured it; an interface value or an optional of one, with and
    # without memory of its own. Checked and run like the area above.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_typeview
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeview 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeview_runtime)
        set_tests_properties(prog_fuzz_borrow_typeview PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=typeview;PF_BORROW_MEMCHECK=1")
    endif()
    # An arm of a type match on the variable of a `for` loop whose element
    # code the arm runs assigns (#2192): a list, an array of fixed size or
    # a bounded vector of interface values or of optionals of one; a
    # global, a local given to a `var` parameter, a field behind a handle
    # or of the receiver, the variable of an outer loop. Checked and run
    # like the area above. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_typefor
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typefor 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typefor_runtime)
        set_tests_properties(prog_fuzz_borrow_typefor PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=typefor;PF_BORROW_MEMCHECK=1")
    endif()
    # The same arm over a list of interface values whose round replaces its
    # own element once before the match starts (#2493): the arm, which
    # replaces it again, reads the value the round started with, for an
    # implementor that lies in the interface value and for one kept in the
    # column of its type. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_typeearly
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeearly 1 120 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeearly_runtime)
        set_tests_properties(prog_fuzz_borrow_typeearly PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=typeearly;PF_BORROW_MEMCHECK=1")
    endif()
    # A checked pointer made from the binding of such an arm (#2024): made
    # before or after the subject is replaced, read in the arm, by a
    # function it is handed to, in a loop, after the arm; the subject
    # replaced by a function value or by a function the compiler knows. A
    # read through a pointer that ended stops at its check, every other
    # read gives the number the arm matched, and no run reads invalid
    # memory. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_typeptr
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeptr 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_typeptr_runtime)
        set_tests_properties(prog_fuzz_borrow_typeptr PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=typeptr;PF_BORROW_MEMCHECK=1")
    endif()
    # A null check of a `var` parameter, or of a field path through a
    # shared handle, and every place where code runs that the function
    # cannot see into between the check and the read (#2219, the list of
    # src/analyzer/unseen_code.h): the caller's variable reached through a
    # global, a closure of the caller, a second `var` parameter or a
    # handle. A read after such a place that is accepted fails, whether the
    # hidden code assigns null or not, and so does a near miss that is
    # rejected in one of the three modes, prints another output than the
    # one computed or, where valgrind is installed, reads freed memory or
    # leaks. Seeds of their own.
    add_test(NAME prog_fuzz_borrow_paramcheck
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_paramcheck 1 700 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_paramcheck_runtime)
    if(IRON_MATCHHELD_VALGRIND)
        set_tests_properties(prog_fuzz_borrow_paramcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
            ENVIRONMENT "PF_BORROW_AREAS=paramcheck;PF_BORROW_MEMCHECK=1")
    else()
        set_tests_properties(prog_fuzz_borrow_paramcheck PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
            ENVIRONMENT "PF_BORROW_AREAS=paramcheck")
    endif()
    # An element changed under the `for` loop that reads it (#1538): the
    # elements strings, optionals, objects, enums, handles; the list a
    # local, a global, a field, an array of fixed size; the change in the
    # body of the loop (an error of every build) or made by a function, a
    # method, a `var` parameter or a closure (an error with the checker,
    # and a read of freed memory under valgrind when it is run). A break
    # that is accepted, a break that valgrind does not see and a near miss
    # that is rejected or does not run clean all fail. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_elemwrite
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemwrite 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemwrite_runtime)
        set_tests_properties(prog_fuzz_borrow_elemwrite PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=elemwrite;PF_BORROW_MEMCHECK=1")
    endif()
    # The same by the routes that rule did not follow (#2135): a `shared`
    # list kept in a field, changed in the body of its loop (an error of
    # every build) or by a method of its owner, and a global list changed
    # by a method called through an interface or by a function value read
    # out of a field or a list (an error with the checker, a read of freed
    # memory under valgrind). The method called through an interface is
    # called by the loop, by a function the loop calls or by a method called
    # through a second interface, and may add to the list on a path that is
    # not taken. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_elemroute
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemroute 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemroute_runtime)
        set_tests_properties(prog_fuzz_borrow_elemroute PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=elemroute;PF_BORROW_MEMCHECK=1")
    endif()
    # A loop that no pin protects (#2288): over an array of fixed size or a
    # bounded vector, emptied or replaced, itself or a place around it, by
    # a method called through an interface, a function that makes that call
    # or a function value read out of a field. Adding to the vector or to
    # the list on the way is a near miss. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_elemunpinned
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemunpinned 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemunpinned_runtime)
        set_tests_properties(prog_fuzz_borrow_elemunpinned PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=elemunpinned;PF_BORROW_MEMCHECK=1")
    endif()
    # The result of a call that an element of a growable list was lent to,
    # used where it is written (#2754): the pointer handed back by itself,
    # in an object, a list or a generic box, through a chain of calls, by
    # callees that are inlined or not. E0376 with the checker and a stop at
    # the stale pointer in a default build, under valgrind; the near misses
    # are exact. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_lentresult
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_lentresult 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_lentresult_runtime)
        set_tests_properties(prog_fuzz_borrow_lentresult PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=lentresult;PF_BORROW_MEMCHECK=1")
    endif()
    # Every way the result comes back by every place of the list, every use
    # of the result and both sizes of callee (#2754), in the three modes
    # and run under valgrind. One program in seven here, and the near
    # misses; the whole matrix (matrix.py without --stride) when the loan
    # rules for a lent element or the inliner change.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_lent_result_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_result/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_result_matrix -j 4 --stride 7)
        set_tests_properties(test_lent_result_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_result_matrix (OK|SKIPPED)")
    endif()
    # A readonly method that returns an array of fixed size or a bounded
    # vector is called like any other (#2790, #2799): what is lent by every
    # kind of callee, each program beside the same one returning an object,
    # in the three modes and run under valgrind, and one program against
    # a library built on its own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_fixed_result_call_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/fixed_result_call/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/fixed_result_call_matrix -j 4)
        set_tests_properties(test_fixed_result_call_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "fixed_result_call_matrix OK")
    endif()
    # The same with a view (#2204): the loop is over a view of the list (as
    # it is, bound to a `val`, sliced, the read-only form of a writable
    # one), or it is over the list and the element is written through a
    # writable view. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_elemview
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemview 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_elemview_runtime)
        set_tests_properties(prog_fuzz_borrow_elemview PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=elemview;PF_BORROW_MEMCHECK=1")
    endif()
    # A view read after a function that was called changed what it is a
    # view of (#2228): a list, the bytes of a String, an array of fixed size
    # or a String in an element of a list, a list in an element, a bounded
    # vector; the view bound to a `val`, a `var` assigned on a branch, a
    # slice, a parameter, looped over; the change made by a function, a
    # chain of two, a method, a closure, a function given by name, an
    # `init`. A break that the checker accepts, a break that valgrind does
    # not see and a near miss that is rejected or does not run clean all
    # fail. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewread
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewread 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewread_runtime)
        set_tests_properties(prog_fuzz_borrow_viewread PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewread;PF_BORROW_MEMCHECK=1")
    endif()
    # A view of a part of an element of a `var` view that is assigned (the
    # view it had, one of two under an `if`, a slice of itself, in a loop,
    # a slice of a view parameter), read after a function changed the part
    # or replaced the element (#2721): the element is named by an index,
    # through a slice, through a view of a list inside it, or is the
    # variable of a loop. Seeds 1-300, valgrind on the breaks.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewelem
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewelem 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewelem_runtime)
        set_tests_properties(prog_fuzz_borrow_viewelem PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewelem;PF_BORROW_MEMCHECK=1")
    endif()
    # An element reached through a view that a call borrows until it
    # returns, while the callee changes what the view is a view of (#2747):
    # a list, a list in an object, a list in an element; the element given
    # to a pointer parameter, a field of it, a receiver, a `var`
    # parameter; the view bound to a `val`, sliced, a `var` assigned on a
    # branch, a parameter, the parameter of a lambda; the change made by
    # the callee, a function it calls, one it is given, a closure, through
    # an interface. A break that the checker accepts, a break that
    # valgrind does not see and a near miss that is rejected or does not
    # run clean all fail. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewcall
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewcall 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewcall_runtime)
        set_tests_properties(prog_fuzz_borrow_viewcall PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewcall;PF_BORROW_MEMCHECK=1")
    endif()
    # A value lent out of an element of a view parameter while the
    # function that lends it makes a change (#2734): an interface value, a
    # list, the element, a String beside a later operand; the view a
    # parameter, handed on, a `var` copy, of a method, of a function bound
    # or given, of a lambda; the change made by the callee, a function it
    # calls, through an interface, by a function it is given, through a
    # second view parameter. A break that the checker accepts, an
    # interface value that is lent and not held for the call (#2999: a read
    # of freed memory, a stop, another value printed), and a near miss that
    # is rejected or does not run clean all fail.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewlent
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlent 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlent_runtime)
        set_tests_properties(prog_fuzz_borrow_viewlent PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewlent;PF_BORROW_MEMCHECK=1")
    endif()
    # A view that has no one list to name it by (#2427): a `var` view that
    # is assigned, the value of a `match`, a copy of a view parameter, a
    # `var` view parameter the function assigns, in three uses (a view of
    # a part read after a change, a loop over it, a write through it under
    # a loop), with near misses. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewnames
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewnames 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewnames_runtime)
        set_tests_properties(prog_fuzz_borrow_viewnames PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewnames;PF_BORROW_MEMCHECK=1")
    endif()
    # An array of fixed size or a bounded vector inside an element,
    # written through a writable view of it by a function, under the loop
    # over the list the element is in (#2749): the outer list a local or
    # a global array, vector or list, an array of arrays, two levels
    # down; the view an argument, a slice, a `val`, handed on, made by a
    # method of the element or from a `var` parameter. Seeds 1-300,
    # valgrind on the near misses and on the breaks a round keeps.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_fixedview
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_fixedview 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_fixedview_runtime)
        set_tests_properties(prog_fuzz_borrow_fixedview PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=fixedview;PF_BORROW_MEMCHECK=1")
    endif()
    # A view held behind a handle by a closure that outlives the function
    # that wrote it and captured the handle as a parameter, read after a
    # change under a global or a second parameter that the caller makes the
    # same object (#2667): the closure is returned, kept in a field, added
    # to a list, nested, or its maker's caller hands the handle on. Seeds
    # of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewlater
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlater 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlater_runtime)
        set_tests_properties(prog_fuzz_borrow_viewlater PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewlater;PF_BORROW_MEMCHECK=1")
    endif()
    # The same view held by a closure that its function gives to a function
    # value which runs it during the call (#2698): a function parameter,
    # written at the call or bound, given twice, an interface, a stored
    # function value, a later entry of the function. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewgiven
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewgiven 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewgiven_runtime)
        set_tests_properties(prog_fuzz_borrow_viewgiven PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewgiven;PF_BORROW_MEMCHECK=1")
    endif()
    # A StringBuilder changed under a copy of its bytes or a view of its
    # buffer (#2344): in an element of a list, an array of fixed size or a
    # bounded vector under the loop that reads the element (added to,
    # finished, emptied, given another value, by the body of the loop, a
    # function, a method, a `var` parameter, a closure, an interface method
    # or a function value), or under a view of its bytes or its spare
    # room. A break that the checker accepts, a break that valgrind does
    # not see and a near miss that is rejected or does not run clean all
    # fail. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_builder
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_builder 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_builder_runtime)
        set_tests_properties(prog_fuzz_borrow_builder PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=builder;PF_BORROW_MEMCHECK=1")
    endif()

    # The same by the routes that have no one body to read where the call
    # is written (#2376): a method called through an interface (where the
    # view is held, in a callee, in an implementation of a second
    # interface), a function value read out of a field, a list or a `var`
    # (run where the view is held, by a callee, by a function given by
    # name, or given the view), and a function given beside the view to a
    # function the reader was given. With a function value read out of
    # storage the twin and a change in place are rejected too and run
    # clean. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewroute
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewroute 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewroute_runtime)
        set_tests_properties(prog_fuzz_borrow_viewroute PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewroute;PF_BORROW_MEMCHECK=1")
    endif()
    # A view of a list in an object behind a `shared` handle, read after the
    # list was changed behind a handle that has no name: one read out of a
    # field, an element or the result of a call, a `var`, a `val` bound to
    # one (#2646). The change is made by a lambda, by a function given by
    # name or handed on, by a function the holder calls by name, by a
    # function that takes the handle, or through the holder's own handle
    # parameter. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewhandle
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewhandle 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewhandle_runtime)
        set_tests_properties(prog_fuzz_borrow_viewhandle PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewhandle;PF_BORROW_MEMCHECK=1")
    endif()
    # A view reached or changed through a lambda called in place, the
    # result of a function value, an optional parameter beside the view
    # parameter, a view of a part of an argument, reduce, or a var view
    # parameter (#2696): each break is accepted by a default build, reads
    # freed memory under valgrind and is E0377 with the checker; the near
    # misses (the twin changed, the view read before the change) are
    # accepted in every mode and run clean. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewfn
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewfn 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewfn_runtime)
        set_tests_properties(prog_fuzz_borrow_viewfn PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewfn;PF_BORROW_MEMCHECK=1")
    endif()
    # `viewread` with the view held by a function that runs a function it is
    # given, reached through a function value (#2570): a parameter of the
    # function that makes the call or of one further up (exact: every near
    # miss is accepted), one read out of a field, a list, a `var` or the
    # result of a call (rejected whenever what is given changes a global),
    # the function that gives behind a function value itself, and `forEach`
    # over a list of functions. What is given: a function by name, a lambda,
    # a function parameter, a function value read out of a field. Seeds of
    # their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewgivenfn
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewgivenfn 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewgivenfn_runtime)
        set_tests_properties(prog_fuzz_borrow_viewgivenfn PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewgivenfn;PF_BORROW_MEMCHECK=1")
    endif()

    # A function value that is given a `shared` handle beside a function,
    # with a view of what lies behind the handle (a list, the bytes of a
    # String, a list in an object in a field) held by the function behind
    # the value while it runs that function (#2645). The function value is
    # a parameter of the function that makes the call or of one further up
    # (exact: every near miss is accepted), is read out of a field, a list,
    # a `var` or the result of a call (everything behind the handle is
    # taken to be held), or the holder is what is given, to a function
    # that gives it the handle and a lambda. The handle is a local, a
    # second name of one, a global, a parameter, or made by the function
    # that makes the call. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewbeside
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewbeside 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewbeside_runtime)
        set_tests_properties(prog_fuzz_borrow_viewbeside PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewbeside;PF_BORROW_MEMCHECK=1")
    endif()

    # A function with a name that is given to a function parameter and
    # called there with handles, or a view and a handle, and no function
    # (#2666): it holds a view of what lies behind one (a list, the bytes
    # of a String, a list in an object in a field) while it changes what
    # lies behind another, or a global, and the call through the parameter
    # gives it one object for both. The parameter is called with two
    # handles or one twice, handed on, bound to a `val`, called in a
    # lambda, a parameter of a method; the function is named further down
    # or the handles come from further up. Exact: every break is rejected
    # and reads freed memory when built without the checker, every near
    # miss (two objects, a function that reads, changes a number, or reads
    # the view first) is accepted and runs clean. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewplaces
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewplaces 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewplaces_runtime)
        set_tests_properties(prog_fuzz_borrow_viewplaces PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewplaces;PF_BORROW_MEMCHECK=1")
    endif()

    # A lambda that is run with places (called by the name of its `val`,
    # given to a function that calls it with places, handed on, called by
    # another lambda, written in a function that runs it with its own
    # parameters), with a view held behind one place while what is behind
    # another is changed (#2677): wrong exactly when the two are one object
    # (the same name, a `val` copy, a global, a handle the lambda captured).
    # Every near miss is accepted. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewlambdarun
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlambdarun 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlambdarun_runtime)
        set_tests_properties(prog_fuzz_borrow_viewlambdarun PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewlambdarun;PF_BORROW_MEMCHECK=1")
    endif()

    # A closure that is given to a function parameter and calls another
    # function parameter with a handle (#2697): the caller names a function
    # that holds a view of a list behind a global handle while it runs what
    # it is given, and a function that changes what its handle leads to.
    # The closure calls the parameter itself, through a lambda it bound,
    # through a function that calls one argument with the other, through a
    # `val` copy; the handle is the global, a handle parameter or a second
    # name; the functions and the handle are named at the call or handed on
    # by a function in between; the function that changes is named or a lambda
    # written where it is given, and the closure may call a lambda the
    # function bound. Every break is rejected and reads freed memory when
    # built without the checker; every near miss (another object, a
    # function that reads or changes a number, a holder that reads first
    # or holds nothing) is accepted and runs clean, but for those with
    # another object that the rule of #2646 rejects. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewclosure
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewclosure 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewclosure_runtime)
        set_tests_properties(prog_fuzz_borrow_viewclosure PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewclosure;PF_BORROW_MEMCHECK=1")
    endif()

    # The routes by which a change reaches a view that a function holds
    # while it runs a function it is given, without a place the caller can
    # name (#2909, #2910, #2911): a handle read out of a field or returned
    # by a call, a lambda given to a helper, a holder kept and called out
    # of storage, a local a closure captured. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewunnamed
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewunnamed 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewunnamed_runtime)
        set_tests_properties(prog_fuzz_borrow_viewunnamed PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewunnamed;PF_BORROW_MEMCHECK=1")
    endif()

    # The same view read after a change made behind a second handle to the
    # object whose origin is not a `val` copy of the first: the result of a
    # call, a `var` that was assigned, a name bound by a tuple pattern, the
    # parameter of a lambda that is called by name (#2665). The handle is
    # the holder's or the one the change is made through; the holder is a
    # function given the handle, one that hands it on, or the method.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_vieworigin
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_vieworigin 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_vieworigin_runtime)
        set_tests_properties(prog_fuzz_borrow_vieworigin PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=vieworigin;PF_BORROW_MEMCHECK=1")
    endif()
    # A view written as an operand, of a list or a String in an object
    # behind a `shared` handle, read after the place the handle was read
    # out of was changed (#2674): the handle in a global, a field, an
    # element or behind other handles; the place assigned, the value
    # around it replaced, the list emptied; by a function given by name, a
    # lambda, the callee itself, a later operand. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewrepoint
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewrepoint 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewrepoint_runtime)
        set_tests_properties(prog_fuzz_borrow_viewrepoint PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewrepoint;PF_BORROW_MEMCHECK=1")
    endif()
    # A write through a view (#2403, #2404, #2405): a view of a part of an
    # element read after the part or the element was assigned through a
    # writable view of the list is E0370 on every build, a write through a
    # read-only view is E0235, and the near misses (the view read before,
    # another part written, the view taken again, the twin list, a view of
    # the whole list, the writable twin of the read-only write) are
    # accepted in every mode and run clean under valgrind. Seeds of their
    # own. The write is a statement or is made by what is given the
    # writable view (#2436: a function, a lambda, a method, a function
    # value), whose near miss is the view lent to a `View` parameter.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewwrite
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewwrite 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewwrite_runtime)
        set_tests_properties(prog_fuzz_borrow_viewwrite PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewwrite;PF_BORROW_MEMCHECK=1")
    endif()
    # A task that changes what a view is a view of (#2843): the block of a
    # `spawn` changes a list or a String the function holds a view of
    # (E0370 on every build, at the `spawn` and again at the `await` of its
    # handle for a view taken in between), or calls a function that changes
    # a global, or a function that is called starts such a task (E0377 on
    # every build), and the near misses (the view read before the spawn,
    # taken again after the await, the twin changed) are accepted in every
    # mode and run clean under valgrind. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewtask
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewtask 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewtask_runtime)
        set_tests_properties(prog_fuzz_borrow_viewtask PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewtask;PF_BORROW_MEMCHECK=1")
    endif()
    # A view read after the block of what it is a view of has ended (#2710):
    # a `var` view assigned in an `if`, a loop body, a `match` arm or a
    # deferred statement, of a list, a String, a field, a slice, a
    # function's result, of the variable of a loop or the binding of an arm
    # over a temporary or a value of an inner block, is E0369 on every
    # build (E0370 where the list or the subject is changed by name
    # afterwards), and the near misses (assigned another view before the
    # block ends, read inside it only, not read again, the source declared
    # around) are accepted in every mode and run clean under valgrind.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewblock
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewblock 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewblock_runtime)
        set_tests_properties(prog_fuzz_borrow_viewblock PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewblock;PF_BORROW_MEMCHECK=1")
    endif()
    # A view kept as the payload of an enum (#2615): the declaration of an
    # enum with a view payload and a value of a generic enum whose type
    # argument is a view are E0369 on every build, whatever holds the
    # value and whatever changes the list, and the near misses (the enum
    # holds positions, a copy, a function that takes a view, a list of
    # its own) are accepted in every mode and run clean under valgrind.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewenum
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewenum 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewenum_runtime)
        set_tests_properties(prog_fuzz_borrow_viewenum PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewenum;PF_BORROW_MEMCHECK=1")
    endif()
    # A lambda is held to the view rules of a signature (#2640): a view in
    # its parameter or result type, a returned view with two sources, of a
    # local, or borrowed from the function around it (alone or joined
    # with the parameter) are E0369 on every build, wherever the lambda is
    # written, and the near misses (a slice of the one parameter, two
    # views read, the bytes of a literal, a borrowed view only read, a
    # `var` that holds the parameter where it is returned) are accepted in
    # every mode and run clean under valgrind. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewlambda
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlambda 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewlambda_runtime)
        set_tests_properties(prog_fuzz_borrow_viewlambda PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewlambda;PF_BORROW_MEMCHECK=1")
    endif()
    # A view of a String, fixed array or bounded vector parameter is a view
    # of the place the caller read the argument from (#2781): a change of
    # that place while the call runs (by the callee, a later operand, a
    # function the call is given, a `var` argument) is E0377 on every
    # build, as is a place a function value can reach given to one that
    # returns a view; the near misses (no change, a change of another
    # place, a copy given while the original changes) are accepted in
    # every mode, run clean under valgrind and assert what the view holds
    # after calls that write over the stack the callee used. Seeds of
    # their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewparam
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewparam 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewparam_runtime)
        set_tests_properties(prog_fuzz_borrow_viewparam PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewparam;PF_BORROW_MEMCHECK=1")
    endif()
    # The initializer of a global is held to the view rules as a function
    # body is (#2639): a lambda written in it and a call written in it,
    # and a function that holds a view or loops while it calls a global
    # `val` bound to a lambda. A view kept in a container (E0369) and a
    # view read after a change by name (E0370) are errors of every build;
    # a change made by a callee is E0377 with the checker, and the run
    # reads freed memory under valgrind or stops; the near misses are
    # accepted in every mode and run clean. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_viewglobal
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewglobal 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_viewglobal_runtime)
        set_tests_properties(prog_fuzz_borrow_viewglobal PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=viewglobal;PF_BORROW_MEMCHECK=1")
    endif()
    # An interface value lent by value to an operation that runs code which
    # replaces the place it was read from (#2023): an argument, a receiver,
    # an optional, from a local a closure shares, a global, a field behind
    # a handle, an element of a fixed array, a field of an element of a
    # list. A default build accepts each
    # program, and the generated code holds the place for the operation.
    # Every program checks the numbers it reads and runs under valgrind.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_ifaceheld
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceheld 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceheld_runtime)
        set_tests_properties(prog_fuzz_borrow_ifaceheld PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=ifaceheld;PF_BORROW_MEMCHECK=1")
        # An interface value lent by value and changed where it is by a
        # method of the interface (#2032): the hold of the place keeps what
        # the value owns. A counted part (a String, a handle, a function
        # value, also inside an object, a tuple, an enum or an interface
        # value it holds) is retained and the program reads what it was
        # lent; a buffer (a list, a map, a set, a box, also inside those)
        # is pinned and the program stops at the pin. Under valgrind.
        # Seeds of their own.
        add_test(NAME prog_fuzz_borrow_ifaceowned
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceowned 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceowned_runtime)
        set_tests_properties(prog_fuzz_borrow_ifaceowned PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=ifaceowned;PF_BORROW_MEMCHECK=1")
        # An element of a list of interface values lent by value while it
        # is replaced (#2033): a small and a large implementor, a global
        # list, one behind a handle and one in an element of a list, named
        # by `xs[i]`, `xs.get(i)`, `xs.get_unchecked(i)` or the variable of a
        # loop. The element is
        # held by its entry in the order of the list: a replacement, a
        # `reverse()`, a push, an insert and the remove of another element
        # run and the callee reads what it was lent, also when the list
        # grew past its capacity (#2310); `clear`, the `remove` of the
        # element and a new list stop, and so does every change that moves
        # an entry under the variable of a loop. Under valgrind. Seeds of
        # their own.
        add_test(NAME prog_fuzz_borrow_ifaceelem
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceelem 1 300 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_ifaceelem_runtime)
        set_tests_properties(prog_fuzz_borrow_ifaceelem PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=ifaceelem;PF_BORROW_MEMCHECK=1")
    endif()
    # An operand that may not be copied implicitly (an object that owns a
    # list, a map or a set or holds an interface value, a set, an optional
    # list or map), given by value while a later operand or a function
    # value beside it changes it (#2165): what it owns is kept, a counted
    # part by a retain and a buffer by a pin. Under valgrind. Seeds of
    # their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_partsheld
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_partsheld 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_partsheld_runtime)
        set_tests_properties(prog_fuzz_borrow_partsheld PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=partsheld;PF_BORROW_MEMCHECK=1")
    endif()
    # The same programs with an object that also owns a Box, which a
    # parameter borrows through a pointer (#2319): the callee reads the
    # object as it was when the operand was evaluated, a number written
    # where it is included, and replacing the Box stops at the pin of its
    # cell. Under valgrind. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_boxheld
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_boxheld 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_boxheld_runtime)
        set_tests_properties(prog_fuzz_borrow_boxheld PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=boxheld;PF_BORROW_MEMCHECK=1")
    endif()
    # The receiver of those programs behind a `shared` handle or a pointer,
    # or in a `heap` binding (#2419): the object is read where the receiver
    # is evaluated and kept like a place of the caller. Under valgrind.
    # Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_boxbehind
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_boxbehind 1 200 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_boxbehind_runtime)
        set_tests_properties(prog_fuzz_borrow_boxbehind PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=boxbehind;PF_BORROW_MEMCHECK=1")
    endif()
    # A value the callee does not hold itself (an interface value, a
    # recursive enum, an object holding one, a fixed array of strings) lent
    # by value while the function value that replaces its place reaches the
    # callee in an object, a list, a handle, a global, the receiver or an
    # interface value, or the callee assigns the place itself (#2050): no
    # operand has a function type. A default build accepts each program and
    # keeps the operand because of what the callee does. Every program
    # checks the numbers it reads and runs under valgrind. Seeds of their
    # own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_carried
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_carried 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_carried_runtime)
        set_tests_properties(prog_fuzz_borrow_carried PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=carried;PF_BORROW_MEMCHECK=1")
    endif()
    # What a value that is not copied for a call owns is kept for the call
    # (#2027): every kind of such a value by every place it is read from,
    # every route by which the place is changed and every change, built in
    # the default mode and run under valgrind. One program in seven here;
    # the whole matrix (matrix.py without --stride) when the keep changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_lent_parts_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_parts/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_parts_matrix -j 4 --stride 7)
        set_tests_properties(test_lent_parts_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_parts_matrix (OK|SKIPPED)")
    endif()
    # The ways of changing, replacing or releasing an object declared
    # `nocopy` in a value that a call reads a copy of (#2420), by the place
    # the value is lent from: each stops the program, and a change beside
    # the object runs with the value read as it was.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_nocopy_change_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_parts/nocopy_change_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/nocopy_change_matrix -j 4)
        set_tests_properties(test_nocopy_change_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "nocopy_change_matrix (OK|SKIPPED)")
    endif()
    # An object of a concrete type given to a parameter of interface type is
    # converted at the call, which copies its bytes (#2572): kinds of object
    # by places, ways of converting, routes of the change and changes. One
    # program in six here and every cell held by an open issue; the whole
    # matrix (matrix.py without --stride) when the keeps of operands change.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_converted_lent_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/converted_lent/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/converted_lent_matrix -j 4 --stride 6)
        set_tests_properties(test_converted_lent_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "converted_lent_matrix (OK|SKIPPED)")
    endif()
    # A part of a temporary that a match, an `is`, a null test, a loop, a
    # method or a call reads lives until the reader is done (#2913): every
    # kind of part by every way of reaching it from a temporary and every
    # reader, built in the default mode and with --release and run under
    # valgrind. One program in nine here; the whole matrix (matrix.py
    # without --stride) when the lifetime of a temporary changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_temporary_subject_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/temporary_subject/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/temporary_subject_matrix -j 4 --stride 9)
        set_tests_properties(test_temporary_subject_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "temporary_subject_matrix (OK|SKIPPED)")
    endif()
    # A built-in operation that runs the glue of the elements of a list, a
    # map or a set while a `drop` or `copy` block of an element reaches the
    # same collection (#2009): every kind of collection by every operation
    # and every thing the block does, built in the default mode and run
    # under valgrind. One program in four here; the whole matrix (matrix.py
    # without --stride) when the walks change.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_glue_walk_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/glue_walk/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/glue_walk_matrix -j 4 --stride 4)
        set_tests_properties(test_glue_walk_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "glue_walk_matrix (OK|SKIPPED)")
    endif()
    # An arena lives as long as a handle to it (#3168): every place an
    # arena lies in by what gives the place another one, each with every way
    # of reading the arena before the change and using it after, under
    # valgrind.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_arena_handles_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/arena_handles/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/arena_handles_matrix)
        set_tests_properties(test_arena_handles_matrix PROPERTIES
            LABELS "codegen;borrow;memcheck" TIMEOUT 900
            PASS_REGULAR_EXPRESSION "arena_handles OK")
    endif()
    # A `drop` block that names the place of the value that is ending
    # (#2805): every kind of value by the place it is in, an assignment or
    # the end of the program, and what the block does there, under valgrind.
    # The four parts together are the whole matrix.
    if(IRON_MATCHHELD_VALGRIND)
        foreach(_part 0 1 2 3)
            add_test(NAME test_ending_place_matrix_${_part}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/ending_place/matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/ending_place_matrix_${_part}
                    -j 1 --shard ${_part}/4)
            set_tests_properties(test_ending_place_matrix_${_part} PROPERTIES
                LABELS "codegen;borrow" TIMEOUT 1800
                PASS_REGULAR_EXPRESSION "ending_place_matrix (OK|SKIPPED)")
        endforeach()
    endif()
    # A lock, a channel or an arena held directly by a value (#1871,
    # #2990): every kind of holder (an optional, an array of fixed size, a
    # bounded vector, a tuple, an enum payload, a map value) by what is
    # done with it, under valgrind: each one is destroyed once, with what
    # holds it. The four parts together are the whole matrix.
    if(IRON_MATCHHELD_VALGRIND)
        foreach(_part 0 1 2 3)
            add_test(NAME test_lock_holders_matrix_${_part}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lock_holders/matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lock_holders_matrix_${_part}
                    -j 1 --shard ${_part}/4)
            set_tests_properties(test_lock_holders_matrix_${_part} PROPERTIES
                LABELS "codegen;borrow" TIMEOUT 1800
                PASS_REGULAR_EXPRESSION "lock_holders (OK|SKIPPED)")
        endforeach()
    endif()
    # A `drop` block that runs at the end of the program uses a `shared`
    # handle that ended before it (#2831): each run is compared with a
    # model of what it prints, under valgrind.
    if(IRON_MATCHHELD_VALGRIND)
        foreach(_part 0 1 2 3)
            add_test(NAME test_ended_handle_matrix_${_part}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/ended_handle/matrix.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/ended_handle_matrix_${_part}
                    -j 1 --shard ${_part}/4)
            set_tests_properties(test_ended_handle_matrix_${_part} PROPERTIES
                LABELS "codegen;borrow" TIMEOUT 1800
                PASS_REGULAR_EXPRESSION "ended_handle_matrix (OK|SKIPPED)")
        endforeach()
    endif()
    # A type match on a part of a value that is kept is lent the value
    # (#2433): every way of reaching such a subject (a part of a parameter
    # of a named function or of a lambda, of the binding of an arm of an
    # enum match on a parameter, a temporary, a loop variable, a computed
    # index, a field of a local read as an implementor) by every kind of
    # implementor and what the arm does first, built in the default mode
    # and run under valgrind: no drop block runs twice. One program in
    # four here; the whole matrix (matrix.py without --stride) when the
    # lending changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_type_match_lent_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/type_match_lent/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/type_match_lent_matrix -j 4 --stride 4)
        set_tests_properties(test_type_match_lent_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_lent_matrix (OK|SKIPPED)")
    endif()
    # A type match on an interface value in an element of a view is lent it
    # (#3172): the place in the element, the view (named, unnamed, a slice,
    # writable, a parameter, at a computed index; the place by the name of
    # its list for comparison), the implementor and what the arm changes
    # first, built in the default mode and with --release and run under
    # valgrind: no drop block runs twice. One program in fifteen here; the
    # whole matrix (matrix.py without --stride) when the lending changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_type_match_view_element_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/type_match_view_element/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/type_match_view_element_matrix -j 4 --stride 15)
        set_tests_properties(test_type_match_view_element_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "type_match_view_element_matrix (OK|SKIPPED)")
    endif()
    # The element a list stage (`forEach`, `map`, `filter`, `reduce`) hands
    # to its function is kept for the call (#2266): every kind of element
    # by every stage, form of the function, place of the list and change
    # the function makes, built in the default mode and run under
    # valgrind. One program in seventeen here; the whole matrix (matrix.py
    # without --stride) when the lowering of a stage changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_stage_keep_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stage_keep/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/stage_keep_matrix -j 4 --stride 17)
        set_tests_properties(test_stage_keep_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "stage_keep_matrix (OK|SKIPPED)")
    endif()
    # A `var` parameter of interface type that is given a descriptor of its
    # place (an element of a list of interface values, an object of the
    # implementor's type, a row of a list of it kept in columns, #2924) and
    # lent on by value, read or assigned in a lambda, changed and read
    # (#2585): every kind of implementor by place, way and change, built in
    # the default mode and run under valgrind, and the written programs of
    # var_iface_ref/written in both layouts of their list. One generated
    # program in seven here; the whole matrix (matrix.py without --stride)
    # when the hold of an interface value, the descriptors or the glue of
    # a row lent out of a list in columns change.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_var_iface_ref_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/var_iface_ref/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/var_iface_ref_matrix -j 4 --stride 7)
        set_tests_properties(test_var_iface_ref_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "var_iface_ref_matrix (OK|SKIPPED)")
    endif()
    # An implementor written into a place of interface type is converted,
    # whatever the place is (a binding, a global, a result, a field reached
    # through a captured variable or a column, ...) and wherever the object
    # comes from (a parameter, `self`, a heap object, ...) (#2046). One
    # program in two here; the whole matrix (without --stride) when the
    # conversion or a store changes.
    if(NOT WIN32)
        add_test(
            NAME test_iface_slot_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_slot_matrix.py
                    $<TARGET_FILE:ironc> --jobs 4 --stride 2
        )
        set_tests_properties(test_iface_slot_matrix PROPERTIES
            LABELS "integration;codegen" PROCESSORS 4 TIMEOUT 3600
            PASS_REGULAR_EXPRESSION "iface_slot_matrix OK")
    endif()
    # A list in use by a `for` loop or a stage (`forEach`, `map`, `filter`,
    # `reduce`, a chain of them) cannot lose its buffer (#1842): every
    # stage by kind of element, place of the list and change (push past
    # the capacity, clear, remove, pop, insert, take, a new list), built
    # in the default mode. A change under the loop or the stage stops the
    # program, one after the stage is done goes on. One program in
    # nineteen here; the whole matrix (matrix.py without --stride) when
    # the pin of a list or the lowering of a stage changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_list_in_use_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/list_in_use/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/list_in_use_matrix -j 4 --stride 19)
        set_tests_properties(test_list_in_use_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "list_in_use_matrix (OK|SKIPPED)")
    endif()
    # A function that loops over a view it is given and changes what the
    # view is of through an interface (#2726): the kind of list, how the
    # function loops over the view and who it is, the route, the change,
    # the use of the loop variable, the kind of element and how the caller
    # names the view. E0377 where the element is changed with the variable
    # read after the call or lent to it; accepted where it is read before
    # the call only or another list is changed; no memory error in what is
    # accepted, but for the cells named with their issue. One program in
    # thirty-one here; the whole matrix (matrix.py without --stride) when
    # the clash of a loop over a view parameter or the rule of the loop
    # variable changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_view_param_route_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_view_param_route/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_param_route_matrix -j 4 --stride 31)
        set_tests_properties(test_for_view_param_route_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_view_param_route_matrix (OK|SKIPPED)")
    endif()
    # A function that loops under an element of its view parameter while
    # it runs a function it is given (#2607): the kind of the part the loop
    # is over and of its elements, how the function loops, who it is and
    # how the function given reaches it, what the view is of, the change
    # and its route. E0377 where what the loop reads is changed; accepted
    # where another list is changed or nothing is; no memory error in what
    # is accepted. One program in seventeen here; the whole matrix
    # (matrix.py without --stride) when loops_during, callee_loop_holds or
    # the place of a loop under a parameter changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_view_element_route_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_view_element_route/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_element_route_matrix -j 4 --stride 17)
        set_tests_properties(test_for_view_element_route_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_view_element_route_matrix (OK|SKIPPED)")
    endif()
    # An interface value lent by value that owns a list, a map, a set or a
    # Box is not written inside while the call reads its copy (#2384): the
    # size of the implementor, what it owns, where the value is kept, the
    # route of the change and the change. A method that writes inside the
    # list stops the program; every other program runs and the callee
    # reads the value as it was at the call. One program in thirteen here;
    # the whole matrix (matrix.py without --stride) when the hold of an
    # interface value, the record of the lent bytes or
    # emit_fn_change_sites changes.
    add_test(NAME test_lent_list_changed_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_list_changed/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_changed_matrix -j 4 --stride 13)
    set_tests_properties(test_lent_list_changed_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_changed_matrix OK")
    # The same for a write that no method of the value makes (#2876): an
    # object of a concrete type whose fields are assigned by name, a list
    # handed to a `var` parameter, a view, a method of an element. One
    # program in three of the group here; the whole group
    # (matrix.py --only object_) when the record of the lent elements,
    # emit_lent_write_checks or the keep of a by-value operand changes.
    add_test(NAME test_lent_list_written_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_list_changed/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_list_written_matrix -j 4 --only object_ --stride 3)
    set_tests_properties(test_lent_list_written_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_changed_matrix OK")
    # The same for what a value of a map names (#3029): one program in
    # four of the group here; the whole group (matrix.py --only table_)
    # when emit_lent_deep_table or what a map lends changes.
    add_test(NAME test_lent_table_written_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_list_changed/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_table_written_matrix -j 4 --only table_ --stride 4)
    set_tests_properties(test_lent_table_written_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_list_changed_matrix OK")
    # copy() of a list of interface values through a second value of the
    # list (a parameter, the variable of a `for` loop, a list in one),
    # after an element was given another implementor (#2970): the copy
    # holds what the order index names, against a model, and a `copy`
    # block that changes the list being copied stops at the pin.
    add_test(NAME test_iface_list_copy_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_list_copy/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_list_copy_matrix -j 4)
    set_tests_properties(test_iface_list_copy_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "iface_list_copy_matrix OK")
    # A loop over an `[I, unordered]` list whose elements are changed by
    # position under an `[I]` name (#2286): each program ends as its twin
    # over an `[I]` list does, with no read of freed memory. A sample here;
    # the whole matrix (matrix.py without --stride) when the lowering of a
    # `for` loop over interface values or the order index changes.
    add_test(NAME test_unordered_loop_by_position_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/unordered_loop_by_position/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/unordered_loop_by_position_matrix -j 4 --stride 13)
    set_tests_properties(test_unordered_loop_by_position_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "unordered_loop_by_position OK")
    # A set or a map lent by value, or owned by a value that is lent, is
    # not changed while the callee reads it (#2862): the table, how the
    # lent value holds it, where the value is kept, the route of the
    # change and the change. Every add, put, remove, clear and take under
    # the call stops at the pin, for a set as for a map; a read runs and
    # the callee reads the table as it was at the call. One program in
    # nine here; the whole matrix (matrix.py without --stride) when the
    # tables of iron_runtime.h (IRON_HSET_FUNCS, IRON_HMAP_FUNCS) or the
    # pin of a lent table (emit_lent_value) change.
    add_test(NAME test_lent_table_changed_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_table_changed/matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_table_changed_matrix -j 4 --stride 9)
    set_tests_properties(test_lent_table_changed_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "lent_table_changed_matrix OK")
    # The variable of a `for` loop is kept for the round where the round
    # may run code that replaces its element (#2287): every kind of
    # element by where the list is, the route of the change (a function
    # value read out of a field, a method through an interface, a callee),
    # the change and the way out of the round, built in the default mode
    # and run under valgrind against what the variable must read. One
    # program in nine here; the whole matrix (matrix.py without --stride)
    # when the keep changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_round_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_matrix -j 4 --stride 9)
        set_tests_properties(test_for_round_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_matrix (OK|SKIPPED)")
    endif()
    # The table of a map or a set the element is or owns is not changed
    # while the round may read it (#3007): a put, an add, a remove, a
    # clear or a take there stops, and never leaves the variable a length
    # that no longer says what the table holds; a change after the last
    # read, or of another element, goes on. One program in nine here; the
    # whole matrix (table_matrix.py without --stride) when the pin of a
    # lent table (emit_lent_value) or the end of a keep changes.
    add_test(NAME test_for_round_table_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/table_matrix.py
            $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_table_matrix -j 4 --stride 9)
    set_tests_properties(test_for_round_table_matrix PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "for_round_table_matrix OK")
    # What a `for` variable reads of an interface value in its element
    # does not depend on how the interface is laid out (#2359): every way
    # the value lies in the element by what is looped over (a list, a
    # view, an array of fixed size, a bounded vector, in a lambda, a part
    # of the variable of an outer loop), in the three layouts (a small
    # implementor, a large one that is the only one constructed, a large
    # one behind a pointer), under valgrind against one model: also an
    # implementor with a `drop` block or a lock, and one with a `nocopy`
    # object, which stops where it is changed under the round (#2891).
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_round_cell_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/cell_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_cell_matrix -j 4)
        set_tests_properties(test_for_round_cell_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_cell_matrix (OK|SKIPPED)")
    endif()
    # A readonly implementor of a method the interface declares as changing
    # its receiver (#2986): what the implementor owns by what is changed
    # while the method runs by where the interface value lies. Under
    # valgrind each program prints the receiver as it was or stops. And the
    # same with the interface and its implementors in a library.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_iface_readonly_implementor_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/iface_readonly_implementor/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_readonly_implementor_matrix -j 4)
        set_tests_properties(test_iface_readonly_implementor_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "iface_readonly_implementor OK")
    endif()
    if(NOT WIN32)
        add_test(NAME test_iface_readonly_implementor_library
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/iface_readonly_implementor/library.sh $<TARGET_FILE:iron>)
        set_tests_properties(test_iface_readonly_implementor_library PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 300
            PASS_REGULAR_EXPRESSION "iface_readonly_implementor_library OK")
    endif()
    # A round under a method of its own element, a loop over an array or a
    # bounded vector and a by-value parameter read a number the method
    # writes the same way whatever the layout of the implementor (#2490),
    # under valgrind; and so does an arm of a type match, and whether a
    # change under it stops (#2972).
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_iface_layout_round_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_layout/round_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_layout_round_matrix -j 4)
        set_tests_properties(test_iface_layout_round_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "iface_layout_round_matrix OK")
        add_test(NAME test_iface_layout_match_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_layout/match_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_layout_match_matrix -j 4 --vg
                --kinds droppart,lock,nocopy,nocopyplain)
        set_tests_properties(test_iface_layout_match_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "iface_layout_match_matrix OK")
        # (also behind two interface values, one inside the other)
        add_test(NAME test_iface_layout_nested_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_layout/nested_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_layout_nested_matrix -j 4)
        set_tests_properties(test_iface_layout_nested_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "iface_layout_nested_matrix OK")
        # (a value that holds the interface value: an object, an array, an
        # element of either)
        add_test(NAME test_iface_layout_holder_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/iface_layout/holder_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/iface_layout_holder_matrix -j 4 --vg)
        set_tests_properties(test_iface_layout_holder_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "iface_layout_holder_matrix OK")
    endif()
    # A `for` variable never shows an object declared `nocopy` behind an
    # interface value as it was before a change in place (#2925): the way
    # the value lies in the element by what is looped over (a list, an
    # array of fixed size, a bounded vector) and where, in four layouts,
    # by who changes the object, how the round reads its variable and
    # which element is changed. Every read prints the variable beside the
    # element where it lies; the two never differ, and the program stops
    # or runs as the model of the script says. Every 47th program and the
    # three of the issue, under valgrind.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_round_nocopy_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/nocopy_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_nocopy_matrix -j 4 --stride 47 --valgrind)
        set_tests_properties(test_for_round_nocopy_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_nocopy_matrix (OK|SKIPPED)")
        # A call lent such a variable by value, or lent the element by a
        # stage, over an array of fixed size or a bounded vector: the
        # object is recorded where the element lies by then (#3042), with
        # those that lend the object itself out of the variable (#3106) and
        # the same through a view (#3105) and out of a lambda or a task that
        # captured the variable (#3107), or the object, out of a view of an
        # array in the variable (#3688). Every 293rd of the 117722 programs.
        add_test(NAME test_for_round_lent_nocopy_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/lent_nocopy_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_lent_nocopy_matrix -j 4 --stride 293 --valgrind)
        set_tests_properties(test_for_round_lent_nocopy_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_lent_nocopy_matrix (OK|SKIPPED)")
        # The same where the element left its array by value and was stored
        # again before the call (#3104): every 31st of the 333 programs,
        # each run 18 times (what was done between and what is changed).
        add_test(NAME test_for_round_lent_stored_again_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/lent_stored_again_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_lent_stored_again_matrix -j 4 --stride 31 --valgrind)
        set_tests_properties(test_for_round_lent_stored_again_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_lent_stored_again_matrix (OK|SKIPPED)")
        # The same where what is replaced under the call only owns the object
        # (#3234): an interface value, a list, a map, a `Box`, a handle, a
        # lock, a channel, a function value and what these are nested in.
        # Every 7th of the 166 programs, each run three times.
        add_test(NAME test_for_round_lent_replaced_owner_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/lent_replaced_owner_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_round_lent_replaced_owner_matrix -j 4 --stride 7 --valgrind)
        set_tests_properties(test_for_round_lent_replaced_owner_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_round_lent_replaced_owner_matrix (OK|SKIPPED)")
    endif()
    # A part of a `for` variable that is never copied and is lent to a
    # callee is a part of the variable, whatever else the round does with
    # the variable and with or without the optimization passes (#2388):
    # the part by its kind and the way it is reached, what it is lent to,
    # the other statement of the round, where the list is and what is
    # replaced. One program in nine here; the whole matrix (lent_matrix.py
    # without --stride) when the lowering of a loop variable changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_lent_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/lent_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_lent_matrix -j 4 --stride 9)
        set_tests_properties(test_for_lent_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_lent_matrix (OK|SKIPPED)")
    endif()
    # A loop over a view is held as the loop over what it is a view of,
    # whoever makes the change (#2414): the kind of list, where it is, how
    # the loop names the view, the route of the change (a method through
    # an interface, a function value read out of a field, a callee), the
    # change, before or after the read of the variable and the kind of
    # element. E0377 where the element is changed before the read by a
    # route the rule follows; no memory error in what is accepted, but
    # for the cells named with their issue. One program in twenty-three
    # here; the whole matrix (matrix.py without --stride) when the rule of
    # the loop variable or the keep of a round over a view changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_view_route_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_view_route/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_route_matrix -j 4 --stride 23)
        set_tests_properties(test_for_view_route_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_view_route_matrix (OK|SKIPPED)")
    endif()
    # A writable view of what a `for` loop is over, given to a method
    # called through an interface or to a function value (#2725): what the
    # loop is over, how the view is made, who is given it, what that does
    # and what the elements own. Rejected with E0377 in the three modes
    # where an element that owns memory may be assigned; the accepted cells
    # print what the script computes, under valgrind where it is installed.
    add_test(NAME test_view_mut_given_matrix
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_mut_given/matrix.py
            $<TARGET_FILE:ironc> --jobs 4)
    set_tests_properties(test_view_mut_given_matrix PROPERTIES
        LABELS "integration;borrow" PROCESSORS 4 TIMEOUT 1800
        PASS_REGULAR_EXPRESSION "view_mut_given OK")
    # An element reached through a view is held by the call that borrows
    # it (#2747): every way a call borrows an element by every way the view
    # is reached and every change the callee makes, against the verdict of
    # the same program with the list named, and built and run under
    # valgrind when it is accepted. One program in five here (and every
    # reference row); the whole matrix (matrix.py without --stride) when
    # the hold of a call or of a view changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_view_element_call_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_element_call/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_element_call_matrix -j 4 --stride 5)
        set_tests_properties(test_view_element_call_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_element_call_matrix (OK|SKIPPED)")
    endif()
    # A value lent out of an element of a view parameter is held for the
    # call (#2734): what is lent (an element, a list or an interface value
    # of it, a String read beside a later operand) by every way the
    # function that lends comes by its view (a parameter, one handed on, a
    # `var` copy, a method, an interface, a function bound or given, the
    # view parameter of a lambda) and every change made meanwhile, against
    # the verdict of the same program with the list named; near misses
    # are accepted in the three modes and run clean under valgrind. One
    # program in four here (and every reference row); the whole matrix
    # (matrix.py without --stride) when what a function says of its holds
    # changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_view_param_lent_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_param_lent/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_param_lent_matrix -j 4 --stride 4)
        set_tests_properties(test_view_param_lent_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_param_lent_matrix (OK|SKIPPED)")
    endif()
    # A function that gives views, itself given as a value (#2991): what the
    # function that is given the views holds while it makes the change, by
    # what the giver gives, by every way a second function brings the two
    # together (a parameter, a lambda, a method, a field, a call result, a
    # generic, a stage of a list), against the verdict of the call that
    # names both; near misses are accepted in the three modes and run clean
    # under valgrind. One program in five here; the whole matrix (matrix.py
    # without --stride) when what a function says of the functions it runs
    # changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_view_giver_value_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_giver_value/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_giver_value_matrix -j 4 --stride 5)
        set_tests_properties(test_view_giver_value_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_giver_value_matrix (OK|SKIPPED)")
    endif()
    # A view that has no one name (#2427): every use of a view (a write
    # through it, a loop over it, a pointer into a list inside its element,
    # an operand lent out of it, a later operand that writes through it) by
    # every way the view comes to be without one list to name it by (a
    # `var` view that is given another, a `match`, a slice or a copy of
    # such a view, a `var` parameter, a copy of a view parameter, the
    # parameter of a lambda), against the verdict of the same program with
    # the list named, and built and run under valgrind when it is accepted.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_view_no_one_name_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_no_one_name/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_no_one_name_matrix -j 4)
        set_tests_properties(test_view_no_one_name_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_no_one_name_matrix (OK|SKIPPED)")
    endif()
    # A value lent to a call beside a writable view of the list it lies in
    # (#2426): the kinds of value by the place of the list by the ways the
    # view reaches the code that writes (given beside the value, captured
    # by a lambda, written through by a later operand) by the change. Each
    # program is checked in the three modes, built in the default mode and
    # run under valgrind: none reads freed memory, one that runs prints the
    # value the operand held, and the checker rejects the ones whose write
    # comes before the read. One program in nine here; the whole matrix is
    # run by hand when the keep of an operand is changed.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_operand_beside_view_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/operand_beside_view/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/operand_beside_view_matrix -j 4 --stride 9)
        set_tests_properties(test_operand_beside_view_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "operand_beside_view_matrix (OK|SKIPPED)")
    endif()
    # The programs of test_for_view_route_matrix without the marker, built
    # and run under valgrind
    # (#2759): a default build of a loop over a view whose bytes stay where
    # they are makes no memory error, whatever the element holds (an
    # interface value, an optional one, an enum that is not copied by a
    # count) and whichever route replaces it. It runs to its end or stops
    # at a pin. One program in fifty-three here; the whole matrix
    # (matrix.py --default-build without --stride) when the keep of a
    # round over a view changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_view_default_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_view_route/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_default_matrix -j 4 --stride 53 --default-build)
        set_tests_properties(test_for_view_default_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_view_default_matrix (OK|SKIPPED)")
    endif()
    # The round of a loop over a view whose element has left its list or
    # its bounded vector (pop, remove, clear, the vector assigned a shorter
    # one, under the loop) keeps nothing of it (#2772): the slot is left
    # with bytes that own nothing (IRON_SLOT_LEFT). Built with
    # --no-borrow-check and run under valgrind: no memory error, whatever
    # the element holds. One program in ninety-seven and the programs of
    # the issue here; the whole matrix (matrix.py without --stride) when a
    # list or a bounded vector gets another way to give up a slot, or the
    # keep of a round over a view changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_view_left_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_view_left/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_view_left_matrix -j 4 --stride 97)
        set_tests_properties(test_for_view_left_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_view_left_matrix (OK|SKIPPED)")
    endif()
    # An element of a list lent to a `?*T` parameter is lent as to a `*T`
    # one (#2766): what is lent by who takes the pointer and what the callee
    # does with it, each program once with `?*T` and once with `*T`, built
    # in the default mode and run under valgrind; the two end alike, with
    # no invalid read. One cell in eleven here; the whole matrix (matrix.py
    # without --stride, and with --build-flag --release, --no-optimize,
    # --debug) when the lend of a call changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_optional_ptr_lent_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/optional_ptr_lent/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/optional_ptr_lent_matrix -j 4 --stride 11)
        set_tests_properties(test_optional_ptr_lent_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "optional_ptr_lent_matrix (OK|SKIPPED)")
    endif()
    # An element lent to a pointer parameter is held while the later
    # arguments run (#2791): what is lent by who takes the pointer and what
    # the argument after it does, with `*T` and with `?*T`, built in the
    # default mode and run under valgrind. An argument that changes the
    # list stops the program at the pin; a near miss runs to its end. One
    # program pair in eleven here; the whole matrix (matrix.py without
    # --stride) when the hold of an operand changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_pointer_operand_held_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/pointer_operand_held/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/pointer_operand_held_matrix -j 4 --stride 11)
        set_tests_properties(test_pointer_operand_held_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "pointer_operand_held_matrix (OK|SKIPPED)")
        # A change under a pointer to an element reached through a view is
        # E0377 on every build (#2821): what the view is a view of by how
        # the element is reached, how it is given and what runs under the
        # pointer. A change is rejected in the three modes; a near miss is
        # accepted and runs clean under valgrind. One program in seven
        # here; the whole matrix with --prove (each rejected program built
        # with --no-borrow-check reads freed memory or prints a wrong
        # value) when the rule of the views changes.
        add_test(NAME test_view_element_held_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_element_held/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_element_held_matrix -j 4 --stride 7 --prove)
        set_tests_properties(test_view_element_held_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_element_held_matrix (OK|SKIPPED)")
        # What an element reached through a view is given by who uses it
        # (#2998, #2999): a pointer that outlives its call stops the
        # program, and an operand under a later one is kept, rejected or
        # stopped, never read after it was freed. The view (a local, a
        # slice, writable, with no name, and the list by its name) by what
        # is reached by the use by the change. Built in the default mode
        # and run under valgrind, one program in thirteen here; the whole
        # matrix without --stride when what a call lends or keeps changes.
        add_test(NAME test_view_element_unheld_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_element_unheld/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_element_unheld_matrix -j 4 --stride 13)
        set_tests_properties(test_view_element_unheld_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_element_unheld_matrix (OK|SKIPPED)")
        # A function that only computes with numbers does not count the
        # String it reads (#3532).
        add_test(NAME test_text_read_by_numbers
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/text_read_by_numbers.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_text_read_by_numbers PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 300 PASS_REGULAR_EXPRESSION "text_read_by_numbers OK")
        # The pin of a view in a function with two parameters that are one
        # place only when the program runs (#3001): what the view is of and what
        # changes it, by how the two become one place, by whether they are.
        # One program in five here; the whole matrix, and --release, when
        # the pin of a view changes.
        add_test(NAME test_view_param_pins_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_param_pins/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_param_pins_matrix -j 4 --stride 5)
        set_tests_properties(test_view_param_pins_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1200
            PASS_REGULAR_EXPRESSION "view_param_pins_matrix (OK|SKIPPED)")
        # An element of a list of texts is given to a function where it lies
        # (#3537).
        add_test(NAME test_text_in_place
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/text_in_place.sh $<TARGET_FILE:ironc>)
        set_tests_properties(test_text_in_place PROPERTIES
            LABELS "codegen;borrow" TIMEOUT 600 PASS_REGULAR_EXPRESSION "text_in_place OK")
        # One place given for two names of a function is E0377 on every
        # build (#3001): what the function views and changes, by how the
        # call writes the one place twice, and near misses that a plain
        # check accepts and that run clean. One program in three here (the
        # whole matrix takes about a minute).
        add_test(NAME test_place_given_twice_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/place_given_twice/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/place_given_twice_matrix -j 4 --stride 3)
        set_tests_properties(test_place_given_twice_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "place_given_twice_matrix (OK|SKIPPED)")
        # A view of something in a list of a value lent by value is E0377
        # on every build when the element is replaced under another name
        # (#2966): every shape of a view by every change, and the ways the
        # value, the view and the change reach each other. The verdicts of
        # all 431 programs, and one in four built and run under valgrind (a
        # rejected one reads freed memory, an accepted one does not). The
        # whole matrix without --stride when what a call lends changes.
        add_test(NAME test_view_in_lent_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_in_lent/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_in_lent_matrix -j 4 --stride 4)
        set_tests_properties(test_view_in_lent_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "view_in_lent_matrix (OK|SKIPPED)")
        # A function that loops while it holds a view of the global it was
        # reached through, changed under its other name (#2996): the call is
        # an error of every build for the view, whatever the loop is told as.
        # The verdicts of all 356 programs, one in five run under valgrind.
        add_test(NAME test_view_loop_of_callee_matrix
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/integration/view_loop_of_callee/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_loop_of_callee_matrix -j 4 --stride 5)
        set_tests_properties(test_view_loop_of_callee_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "view_loop_of_callee_matrix (OK|SKIPPED)")
        # A view of the payload of a match that is kept past the arm is E0377
        # on every build when what is called after the arm changes the
        # subject (#3089): the subject by where the change and the read are,
        # by how the view is made and read, each beside the same call with a
        # function that changes nothing. The verdicts of all 386 programs,
        # and one in four built and run under valgrind.
        add_test(NAME test_match_payload_past_arm_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/match_payload_past_arm/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/match_payload_past_arm_matrix -j 4 --stride 4)
        set_tests_properties(test_match_payload_past_arm_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "match_payload_past_arm (OK|SKIPPED)")
        # A function given beside a view, which holds a view of its own and
        # writes through its view parameter (#3185): what it holds and how it
        # writes, by the way the view and the function reach the call that
        # runs it, each beside the same call with another list. The verdicts
        # of all the programs, and one in eight built and run under valgrind.
        add_test(NAME test_given_view_change_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/given_view_change/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/given_view_change_matrix -j 4 --stride 8)
        set_tests_properties(test_given_view_change_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "given_view_change (OK|SKIPPED)")
        # A view taken through another view after a write that ended only the
        # views of what was written (#2889): who writes and how the view is
        # taken, each beside the same view taken before the write. The
        # verdicts of all the programs, and one in 19 in every mode, built
        # and run under valgrind.
        add_test(NAME test_view_taken_after_write_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_taken_after_write/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/view_taken_after_write_matrix -j 4 --stride 19)
        set_tests_properties(test_view_taken_after_write_matrix PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 900
            PASS_REGULAR_EXPRESSION "view_taken_after_write (OK|SKIPPED)")
        # A view read after a function of a library changed what it is of: the
        # verdict against the library's stub is that with its source (#2966).
        add_test(NAME test_view_in_lent_stub
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/view_in_lent/stub.py
                ${CMAKE_BINARY_DIR} -j 4)
        set_tests_properties(test_view_in_lent_stub PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 600)
        # What a library function holds while it changes something under
        # another name or runs a function it is given, read through its stub
        # (#1770, #1760): the verdict with the library's source, and what a
        # rejected program does when it runs.
        add_test(NAME test_stub_clashes
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stub_clashes/cases.py
                ${CMAKE_BINARY_DIR} -j 4)
        set_tests_properties(test_stub_clashes PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "stub_clashes_cases OK")
        # The fixtures of the same rule, each split into a library and a
        # program: one in eight, and every known difference. The whole set
        # without --stride when the stub format or the rule changes.
        add_test(NAME test_stub_clashes_split
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/stub_clashes/split.py
                ${CMAKE_BINARY_DIR} -j 4 --stride 8)
        set_tests_properties(test_stub_clashes_split PROPERTIES
            LABELS "borrow" PROCESSORS 4 TIMEOUT 600
            PASS_REGULAR_EXPRESSION "stub_clashes_split OK")
        # A value lent beside the place it lies in, given by address (#2542).
        add_test(NAME test_operand_beside_address_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/operand_beside_address/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/operand_beside_address_matrix -j 4 --stride 9)
        set_tests_properties(test_operand_beside_address_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "operand_beside_address_matrix (OK|SKIPPED)")
        # The receiver of a method that is given it by value, behind a
        # handle, a pointer or a heap binding (#2864): each program ends as
        # its twin with the object in a variable does.
        add_test(NAME test_receiver_behind_handle_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/receiver_behind_handle/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/receiver_behind_handle_matrix -j 4 --stride 13)
        set_tests_properties(test_receiver_behind_handle_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "receiver_behind_handle_matrix (OK|SKIPPED)")
        # The same guard where another thread asks for it (#3558), in every
        # kind of build, under valgrind and the sanitizers.
        add_test(NAME test_lent_guard_threads
            COMMAND ${CMAKE_SOURCE_DIR}/tests/integration/lent_guard_threads.sh
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests)
        set_tests_properties(test_lent_guard_threads PROPERTIES
            LABELS "codegen;borrow;tsan" TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_guard_threads OK")
        # The places a value lent by value is guarded in (#2390, #2580): a
        # part with a drop block, a nocopy object or a lock, by the place
        # the value lies in and the way the operand reaches it, by the
        # operation, by what a function value changes under it. One
        # program in thirteen here; the whole matrix (matrix.py without
        # --stride) when the guard of an operand changes.
        add_test(NAME test_lent_guard_places_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/lent_guard_places/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_guard_places_matrix -j 4 --stride 13)
        set_tests_properties(test_lent_guard_places_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "lent_guard_places_matrix (OK|SKIPPED)")
        # A part of the object behind a `shared` handle that belongs to no
        # binding (`get().one`, #2579), by how the handle is made, by what
        # is done with the part and by what a function value changes under
        # it: each program ends as its twin that binds the handle does.
        # One program in seven here; the whole matrix (matrix.py without
        # --stride) when the lowering of a place changes.
        add_test(NAME test_call_handle_part_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/call_handle_part/matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/call_handle_part_matrix -j 4 --stride 7)
        set_tests_properties(test_call_handle_part_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "call_handle_part_matrix (OK|SKIPPED)")
    endif()
    # The copy a loop over an array of fixed size or a bounded vector reads
    # owns what it copied (#2136): every kind of element such a copy is
    # made for, by container, where the array is, the route of the change,
    # the change and the way out of the round, against what the loop
    # copied when it started. One program in fifteen here; the whole
    # matrix (array_matrix.py without --stride) when the copy changes.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_array_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/array_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_array_matrix -j 4 --stride 15)
        set_tests_properties(test_for_array_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_array_matrix (OK|SKIPPED)")
    endif()
    # The same loops over elements the copy cannot own a copy of (a list,
    # a map, a set, a `Box`, a `nocopy` object, a lock, a channel): the
    # loop keeps what every element owns and lets it go round by round
    # (#2136). The model says which programs read the copy and which are
    # stopped by a pin, and that a change of an element the loop has
    # finished with never stops. One program in eleven here.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME test_for_array_pins_matrix
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/for_round/array_pins_matrix.py
                $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/for_array_pins_matrix -j 4 --stride 11)
        set_tests_properties(test_for_array_pins_matrix PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            PASS_REGULAR_EXPRESSION "for_array_pins_matrix (OK|SKIPPED)")
    endif()
    # The variable of a `for` loop, or a part of it, lent by value or
    # matched while the element it copied is replaced (#2136): the keep of
    # the operand and the hold of the subject are taken on the element. A
    # default build accepts each program; every program checks the numbers
    # it reads and runs under valgrind. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_forkept
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_forkept 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_forkept_runtime)
        set_tests_properties(prog_fuzz_borrow_forkept PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=forkept;PF_BORROW_MEMCHECK=1")
    endif()
    # A `for` loop over a list of interface values started inside a method
    # that is running on an element of that list (#2473): the round of the
    # receiver reads it where it lies, for an implementor in the interface
    # value and for one in its column, and the call is E0377 with the
    # checker on. Every program compares each read of the variable with the
    # element read by its position and runs under valgrind. A break every
    # function of which is verified, a near miss that is rejected, a wrong
    # number, a memory error and a leak all fail. Seeds of their own.
    if(IRON_MATCHHELD_VALGRIND)
        add_test(NAME prog_fuzz_borrow_undermethod
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_undermethod 1 150 -j4
                --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_undermethod_runtime)
        set_tests_properties(prog_fuzz_borrow_undermethod PROPERTIES
            LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 1800
            ENVIRONMENT "PF_BORROW_AREAS=undermethod;PF_BORROW_MEMCHECK=1")
    endif()
    # The same pointer with more drawn (#1639): where the channel reaches
    # (another task, a closure, a callee), a `shared` handle, an object that
    # carries the pointer, bodies inside one another. A program the rule
    # rejects that is accepted and one it accepts that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_chanreach
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_chanreach 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_chanreach_runtime)
    set_tests_properties(prog_fuzz_borrow_chanreach PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=chanreach")
    # A method called through a `shared` handle that lies in an element, while
    # the list changes under it (#3285). Seeds of their own. A break that is
    # accepted and a near miss that is rejected both fail.
    add_test(NAME prog_fuzz_borrow_handlerecv
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            borrow $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_handlerecv 1 150 -j4
            --cached-runtime ${CMAKE_BINARY_DIR}/prog_fuzz_borrow_handlerecv_runtime)
    set_tests_properties(prog_fuzz_borrow_handlerecv PROPERTIES
        LABELS "codegen;borrow" PROCESSORS 4 TIMEOUT 600
        ENVIRONMENT "PF_BORROW_AREAS=handlerecv")
    # take() on an optional place is the write `place = null` (#1473): each
    # case gets the same verdict, and does the same when run, written with
    # the take, with the assignment and with a call that assigns.
    # The script is written for POSIX (the `resource` module, a diagnostic
    # path without a drive letter, the name of the program it builds), so
    # it has never run on Windows: not registered there until it is ported
    # (#2348).
    if(NOT WIN32)
    add_test(NAME test_take_place_gate
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/take_place/gate.py
            $<TARGET_FILE:iron>)
    set_tests_properties(test_take_place_gate PROPERTIES
        LABELS "integration;borrow" TIMEOUT 900
        PASS_REGULAR_EXPRESSION " 0 failure")
    endif()

    # What a library function changes, read from its stub and from its
    # source (#1635): generated libraries and consumers, and every consumer
    # function gets the same verdict from both.
    # A library is built for it, which Windows cannot do yet (`iron build`
    # of a `type = "lib"` package has no archive step there).
    if(NOT WIN32)
    add_test(NAME stub_changes_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_changes_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_changes_fuzz 1 400)
    set_tests_properties(stub_changes_fuzz PROPERTIES
        LABELS "borrow" TIMEOUT 900
        PASS_REGULAR_EXPRESSION "stub_changes_fuzz OK")
    # The same with what runs in the consumer or out of its sight: generic
    # implementors, default methods, blocks of types the stub hides.
    add_test(NAME stub_changes_fuzz_far
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_changes_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_changes_fuzz_far 1 400 --far)
    set_tests_properties(stub_changes_fuzz_far PROPERTIES
        LABELS "borrow" TIMEOUT 900
        PASS_REGULAR_EXPRESSION "stub_changes_fuzz OK")
    # Generated programs that use a view beside a task that has its list,
    # against a model that knows the elements each view shows (#2440).
    add_test(NAME lent_views_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_views_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_views_fuzz 1 600 -j2)
    set_tests_properties(lent_views_fuzz PROPERTIES
        LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_views_fuzz OK")
    # Tasks that reach a library's globals, checked against the stub and
    # against the source (#1721): every task gets the verdict of the
    # generator's model from both, and with `--same-name` the consumer
    # declares globals with the names of the library's.
    # Generated programs that lend a value under one name and use it under
    # another, against a model that knows the storage (#3494).
    add_test(NAME lent_names_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_names_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_names_fuzz 1 600 -j2)
    set_tests_properties(lent_names_fuzz PROPERTIES
        LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_names_fuzz OK")
    # Functions that write the object of a global through handles read from
    # it, under any name (#3664).
    add_test(NAME lent_names_fuzz_renamed
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lent_names_fuzz.py
            run $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/lent_names_fuzz_renamed 1 3000 -j2 --renamed)
    set_tests_properties(lent_names_fuzz_renamed PROPERTIES
        LABELS "integration;borrow" PROCESSORS 2 TIMEOUT 900
        PASS_REGULAR_EXPRESSION "lent_names_fuzz OK")
    add_test(NAME stub_thread_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_thread_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_thread_fuzz 1 400)
    set_tests_properties(stub_thread_fuzz PROPERTIES
        LABELS "borrow" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "stub_thread_fuzz OK")
    add_test(NAME stub_thread_fuzz_same_name
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_thread_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_thread_fuzz_same_name 1 400 --same-name)
    set_tests_properties(stub_thread_fuzz_same_name PROPERTIES
        LABELS "borrow" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "stub_thread_fuzz OK")
    # The same with pub globals of the library that the consumer names (#1612).
    add_test(NAME stub_changes_fuzz_globals
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_changes_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_changes_fuzz_globals 1 400 --globals)
    set_tests_properties(stub_changes_fuzz_globals PROPERTIES
        LABELS "borrow" TIMEOUT 900
        PASS_REGULAR_EXPRESSION "stub_changes_fuzz OK")
    # Library functions that call, hand on, keep or ignore the function
    # they are given, called in a loop over a list that function changes
    # (#1723): the stub, the source and the generator agree on each.
    add_test(NAME stub_changes_fuzz_loops
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stub_changes_fuzz.py
            $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/stub_changes_fuzz_loops 1 300 --loops)
    set_tests_properties(stub_changes_fuzz_loops PROPERTIES
        LABELS "borrow" TIMEOUT 900
        PASS_REGULAR_EXPRESSION "stub_changes_fuzz OK")
    endif()
    # The same for concurrency (spawn / await, Mutex, channels, parallel
    # for; outputs deterministic by construction) and for arenas.
    add_test(NAME prog_fuzz_conc
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_conc conc)
    set_tests_properties(prog_fuzz_conc PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_arena
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_arena arena)
    set_tests_properties(prog_fuzz_arena PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # Locks, channels and tasks with owning elements, panics in tasks, and
    # arenas with interfaces, generics, closures and threads.
    add_test(NAME prog_fuzz_sync
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_sync sync arenax)
    set_tests_properties(prog_fuzz_sync PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # Closures and spawns borrowing nocopy values, each dropped exactly once,
    # and the captures rejected with E0286 (#512).
    add_test(NAME prog_fuzz_nocopy
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_nocopy nocopy)
    set_tests_properties(prog_fuzz_nocopy PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # The same over values that hold a Mutex, an RWLock or a Channel in a
    # field, an optional or an enum payload (#1828). Nothing prints when a
    # lock is destroyed, so the second entry runs the programs under
    # valgrind, which sees a lock destroyed once per copy of its holder.
    add_test(NAME prog_fuzz_lockfield
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_lockfield lockfield)
    set_tests_properties(prog_fuzz_lockfield PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    find_program(IRON_VALGRIND_PROGRAM valgrind)
    if(IRON_VALGRIND_PROGRAM)
        add_test(NAME prog_fuzz_lockfield_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                lockfield $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_lockfield_memcheck
                1 48 -j4 --valgrind)
        set_tests_properties(prog_fuzz_lockfield_memcheck PROPERTIES
            LABELS "codegen;memcheck" PROCESSORS 4 TIMEOUT 3600)
    endif()
    # A local the function returns and a deferred statement that names it
    # (#2743): the caller gets the value at the return, each value is
    # released once. The second entry runs the programs under valgrind,
    # which sees a buffer the deferred statement freed under the caller.
    add_test(NAME prog_fuzz_deferret
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_deferret deferret)
    set_tests_properties(prog_fuzz_deferret PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    if(IRON_VALGRIND_PROGRAM)
        add_test(NAME prog_fuzz_deferret_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                deferret $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_deferret_memcheck
                1 96 -j4 --valgrind)
        set_tests_properties(prog_fuzz_deferret_memcheck PROPERTIES
            LABELS "codegen;memcheck" PROCESSORS 4 TIMEOUT 3600)
    endif()
    # The same over values that keep a lock or a nocopy object in a list or
    # a map they own (#2400): an awaited spawn and a lambda that is only
    # called borrow them, and the second entry runs the programs under
    # valgrind, which sees a lock destroyed by the copy a closure or a task
    # once made.
    add_test(NAME prog_fuzz_keeper
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_keeper keeper)
    set_tests_properties(prog_fuzz_keeper PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    if(IRON_VALGRIND_PROGRAM)
        add_test(NAME prog_fuzz_keeper_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                keeper $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_keeper_memcheck
                1 96 -j4 --valgrind)
        set_tests_properties(prog_fuzz_keeper_memcheck PROPERTIES
            LABELS "codegen;memcheck" PROCESSORS 4 TIMEOUT 3600)
    endif()
    # `x is T` and what it narrows (#2022): a field of T on a global `var`,
    # a `var` a closure captures or a `var` parameter must not build
    # (E0348); every other program prints what the model computes, with the
    # variable replaced by a closure, a named function, a second parameter
    # or a write through a handle. The second entry runs them under
    # valgrind: a block that read the new value as the old type reads
    # outside the object.
    add_test(NAME prog_fuzz_typetest
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_typetest typetest)
    set_tests_properties(prog_fuzz_typetest PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    if(IRON_VALGRIND_PROGRAM)
        add_test(NAME prog_fuzz_typetest_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                typetest $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_typetest_memcheck
                1 48 -j4 --valgrind)
        set_tests_properties(prog_fuzz_typetest_memcheck PROPERTIES
            LABELS "codegen;memcheck" PROCESSORS 4 TIMEOUT 3600)
    endif()
    # Programs using the json, crypto, encoding and http modules (a server
    # and its clients in one program on 127.0.0.1).
    add_test(NAME prog_fuzz_stdlib
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_stdlib jsonp crypto http)
    set_tests_properties(prog_fuzz_stdlib PROPERTIES
        LABELS "stdlib" PROCESSORS 4 TIMEOUT 1800)
    # The edge case areas (NaN and conversions, strings and collections,
    # generics, pointers and frames, comptime, destruction order).
    add_test(NAME prog_fuzz_edges_num
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_edges_num numedge strcoll)
    set_tests_properties(prog_fuzz_edges_num PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_edges_types
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_edges_types genedge ptredge)
    set_tests_properties(prog_fuzz_edges_types PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_edges_mem
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_edges_mem ctedge dropord)
    set_tests_properties(prog_fuzz_edges_mem PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800 ENVIRONMENT "PF_TIMEOUT=300")
    # Pointer lifetimes (pf_ptrlife): the model decides which dereference
    # panics; the --opts run builds each program with the default pipeline,
    # --no-optimize and --debug and requires the same outcome from all.
    add_test(NAME prog_fuzz_ptrlife
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_ptrlife ptrlife)
    set_tests_properties(prog_fuzz_ptrlife PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_ptrlife_opts
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_ptrlife_opts --opts ptrlife_opts)
    set_tests_properties(prog_fuzz_ptrlife_opts PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # Pointers into the payload of an interface value (pf_ifaceptr, #2105):
    # the model decides which read stops; the --opts run requires the same
    # outcome from the default pipeline, --no-optimize and --debug.
    add_test(NAME prog_fuzz_ifaceptr
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_ifaceptr ifaceptr)
    set_tests_properties(prog_fuzz_ifaceptr PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_ifaceptr_opts
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_ifaceptr_opts --opts ifaceptr_opts)
    set_tests_properties(prog_fuzz_ifaceptr_opts PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    # Values moved out of a Result nothing else owns (pf_resmove, #2245):
    # `call().expect(message)` and a match that gives a value. The model
    # says where each destructor runs, once, and which programs must not
    # build; `ironc check` with the borrow checker on and strict must give
    # the build's verdict. The second entry requires the same outcome from
    # the default pipeline, --no-optimize and --debug; the third runs the
    # programs under valgrind, which sees a list freed twice or not at all.
    add_test(NAME prog_fuzz_resmove
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_resmove resmove)
    set_tests_properties(prog_fuzz_resmove PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    add_test(NAME prog_fuzz_resmove_opts
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_resmove_opts --opts resmove_opts)
    set_tests_properties(prog_fuzz_resmove_opts PROPERTIES
        LABELS "codegen" PROCESSORS 4 TIMEOUT 1800)
    if(IRON_VALGRIND_PROGRAM)
        add_test(NAME prog_fuzz_resmove_memcheck
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                resmove $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_resmove_memcheck
                1 80 -j4 --valgrind)
        set_tests_properties(prog_fuzz_resmove_memcheck PROPERTIES
            LABELS "codegen;memcheck" PROCESSORS 4 TIMEOUT 3600)
    endif()
    # The json module against Python's json on random and corrupted
    # documents (tests/fuzz/json_fuzz.py). Fixed seeds.
    add_test(NAME json_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/json_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/json_fuzz)
    set_tests_properties(json_fuzz PROPERTIES
        LABELS "stdlib" PROCESSORS 2 TIMEOUT 900)
    # The csv module against a reference reader and Python's csv on random
    # and irregular files (tests/fuzz/csv_fuzz.py). Fixed seeds.
    add_test(NAME csv_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/csv_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/csv_fuzz)
    set_tests_properties(csv_fuzz PROPERTIES
        LABELS "stdlib" PROCESSORS 2 TIMEOUT 900)
    # Comments never change a program: random comments in every spelling
    # over runnable fixtures, then fmt --migrate-comments and fmt
    # (tests/fuzz/comment_fuzz.py). Fixed seeds.
    add_test(NAME comment_fuzz
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/comment_fuzz.py
            --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/comment_fuzz)
    set_tests_properties(comment_fuzz PROPERTIES LABELS "unit" TIMEOUT 1800)
    # The tools: editing sessions against ironls (tests/fuzz/lsp_fuzz.py)
    # and the formatter against itself, ironc check and the language
    # server's formatting (tests/fuzz/fmt_fuzz.py). Fixed seeds, about a
    # minute each; longer campaigns are described in docs/dev/fuzzing.md.
    if(IRON_BUILD_LSP AND NOT WIN32)
        add_test(NAME lsp_fuzz_short
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/lsp_fuzz.py
                --ironls $<TARGET_FILE:ironls> --ironc $<TARGET_FILE:ironc>
                --seed 1 --sessions 12 --steps 250 -j 3 --deadline 60 --quiet
                --out ${CMAKE_BINARY_DIR}/lsp_fuzz --tmp ${CMAKE_BINARY_DIR}/lsp_fuzz/tmp)
        set_tests_properties(lsp_fuzz_short PROPERTIES
            LABELS "lsp;fuzz" PROCESSORS 3 TIMEOUT 1800)
        add_test(NAME fmt_fuzz_short
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/fmt_fuzz.py
                --ironc $<TARGET_FILE:ironc> --ironls $<TARGET_FILE:ironls>
                --seed 1 --count 150 -j 3 --quiet
                --out ${CMAKE_BINARY_DIR}/fmt_fuzz --tmp ${CMAKE_BINARY_DIR}/fmt_fuzz/tmp)
        set_tests_properties(fmt_fuzz_short PROPERTIES
            LABELS "fmt;fuzz" PROCESSORS 3 TIMEOUT 1800)
    endif()
    # The io / os / FileHandle / url, math / time / String, and net /
    # websocket modules against Python models (the websocket peer is a
    # scripted Python server), and log (tests/fuzz/stdlib_fuzz_suite.py,
    # log_fuzz.py). Fixed seeds. (POSIX: the io programs work under /tmp.)
    if(NOT WIN32)
        foreach(_sf_group io num net)
            add_test(NAME stdlib_fuzz_${_sf_group}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/stdlib_fuzz_suite.py
                    $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/stdlib_fuzz_${_sf_group} ${_sf_group})
            set_tests_properties(stdlib_fuzz_${_sf_group} PROPERTIES LABELS "stdlib" PROCESSORS 4 TIMEOUT 900)
        endforeach()
        # A poller over many sockets (#3609): both backends, every checker
        # mode, valgrind, the thread sanitizer, the limit on open files.
        add_test(NAME test_net_poller
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/net_poller.py
                $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR}/tests ${CMAKE_BINARY_DIR}/net_poller)
        set_tests_properties(test_net_poller PROPERTIES
            LABELS "integration;networking" PROCESSORS 4 TIMEOUT 1800)
        add_test(NAME log_fuzz
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/log_fuzz.py
                --suite $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/log_fuzz)
        set_tests_properties(log_fuzz PROPERTIES LABELS "stdlib" PROCESSORS 4 TIMEOUT 900)

    # Packages, the module system and the iron project tool
    # (tests/fuzz/mod_fuzz.py), and the iron / ironc command lines
    # (tests/fuzz/cli_fuzz.py). Fixed seeds.
        add_test(NAME mod_fuzz_pkg
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/mod_fuzz.py
                --suite $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/mod_fuzz_pkg pkg)
        set_tests_properties(mod_fuzz_pkg PROPERTIES
            LABELS "tooling" PROCESSORS 4 TIMEOUT 900)
        add_test(NAME mod_fuzz_incr
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/mod_fuzz.py
                --suite $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/mod_fuzz_incr incr)
        set_tests_properties(mod_fuzz_incr PROPERTIES
            LABELS "tooling" PROCESSORS 4 TIMEOUT 900)
        add_test(NAME mod_fuzz_tests
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/mod_fuzz.py
                --suite $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/mod_fuzz_tests tests)
        set_tests_properties(mod_fuzz_tests PROPERTIES
            LABELS "tooling" PROCESSORS 4 TIMEOUT 900)
        add_test(NAME cli_fuzz
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/cli_fuzz.py
                --suite $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/cli_fuzz)
        set_tests_properties(cli_fuzz PROPERTIES
            LABELS "tooling" PROCESSORS 4 TIMEOUT 1800 ENVIRONMENT "CF_TIMEOUT=300")
    endif()
endif()
# `ironc fmt --migrate-comments` golden files: rewrite, idempotence, same
# program output, refusals (tests/fmt/migrate/run.sh).
if(UNIX)
    add_test(NAME test_fmt_migrate_comments
        COMMAND ${CMAKE_SOURCE_DIR}/tests/fmt/migrate/run.sh $<TARGET_FILE:ironc>)
    set_tests_properties(test_fmt_migrate_comments PROPERTIES LABELS "unit" TIMEOUT 600)
endif()
include(${CMAKE_SOURCE_DIR}/tests/fuzz/cg_tests.cmake)
# The standard library prelude, parsed by every compile, stays within the
# section 13 grammar of the manual (#324).
if(Python3_EXECUTABLE)
    file(GLOB _stdlib_iron ${CMAKE_SOURCE_DIR}/src/stdlib/*.iron)
    add_test(NAME grammar_stdlib
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/grammar_check.py
            --manual ${CMAKE_SOURCE_DIR}/docs/language_definition.md ${_stdlib_iron})
    set_tests_properties(grammar_stdlib PROPERTIES LABELS "spec" TIMEOUT 300)
endif()
# run_benchmarks.sh is a POSIX shell script; Windows has no benchmark rows.
# The benchmarks compare the time of an Iron program with that of its C
# twin against a limit per problem: performance checks, by hand (#1825).
# benchmark_smoke takes about 105 s on an idle machine.
if(UNIX)
    iron_perf_manual_test(benchmark_smoke
        LABELS benchmark
        ENVIRONMENT "IRONC_BINARY=$<TARGET_FILE:ironc>"
                    "IRON_BENCH_PROBLEMS=int32_array_sum,binary_tree_inorder,longest_common_subseq,kmp_pattern_match,heap_sort,closure_call_overhead,concurrency_parallel_sum,word_break"
        COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/benchmarks/run_benchmarks.sh)
    if(IRON_BENCH_FULL_ROW)
        iron_perf_manual_test(benchmark_full
            LABELS benchmark benchmark-full
            TIMEOUT 14400
            ENVIRONMENT "IRONC_BINARY=$<TARGET_FILE:ironc>"
            COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/benchmarks/run_benchmarks.sh)
    endif()
endif()

# Phase 5 Plan 05-02 (D-10) -- test_fmt_single_call_site grep-invariant.
#
# Asserts exactly ONE call to iron_format_source( exists under src/lsp/.
# Mirrors the CORE-22 single-call-site discipline that governs
# iron_analyze_buffer: the compiler primitive has exactly one entry point
# from LSP code (in src/lsp/facade/fmt/format.c's facade_format static
# helper). Any new sibling TU that calls iron_format_source directly
# will trip this invariant; planner-approved reuse must route through
# the existing static helper.
if(IRON_BUILD_LSP)
    # Use `-eq` (numeric comparison) and trim whitespace via `tr` so the
    # test works under both GNU `wc -l` (no leading whitespace) and BSD
    # `wc -l` on macOS (leading whitespace).
    # Runs through /bin/sh; Linux and macOS CI cover it.
    if(NOT WIN32)
        add_test(
            NAME test_fmt_single_call_site
            COMMAND /bin/sh -c "count=$(grep -rn 'iron_format_source(' ${CMAKE_SOURCE_DIR}/src/lsp/ 2>/dev/null | wc -l | tr -d ' '); if [ \"$count\" -ne 1 ]; then echo \"CORE-22 ANALOG VIOLATED: expected 1 iron_format_source( call site under src/lsp/, found $count\"; grep -rn 'iron_format_source(' ${CMAKE_SOURCE_DIR}/src/lsp/; exit 1; fi; exit 0"
        )
        set_tests_properties(test_fmt_single_call_site PROPERTIES
            LABELS "invariant;phase-m4-invariant")
    endif()
endif()

# Phase 5 Plan 05-05 (D-09) -- test_fmt_idempotent corpus invariant.
#
# For every parseable tests/integration/*.iron, asserts
# fmt(fmt(x)) == fmt(x) byte-for-byte. Catches printer oscillation
# bugs (gofmt/rustfmt/prettier precedent). Runs the full ~381-fixture
# corpus in ~1-2 seconds.
add_executable(test_fmt_idempotent
    tests/unit/test_fmt_idempotency_corpus.c)
target_include_directories(test_fmt_idempotent PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/vendor)
target_compile_definitions(test_fmt_idempotent PRIVATE
    _GNU_SOURCE
    # Every fixture under tests/integration, recursively.
    "TESTS_INTEGRATION_DIR=\"${CMAKE_SOURCE_DIR}/tests/integration\"")
target_link_libraries(test_fmt_idempotent
    iron_compiler iron_runtime iron_stdlib unity m pthread)
add_test(NAME test_fmt_idempotent
         COMMAND test_fmt_idempotent
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(test_fmt_idempotent PROPERTIES
    LABELS "integration;phase-m4-invariant"
    TIMEOUT 300)

# ── Phase 21 invariant label declaration ─────────────────────────────────────
# `ctest -L phase21-invariant` aggregates all Plan 21-01 + 21-02 + 21-03
# invariant tests (3 unit tests from tests/unit/CMakeLists.txt with LABELS
# "unit;phase21-invariant").  The LABEL is declared on each test entry in
# tests/unit/CMakeLists.txt; this comment serves as the root-level anchor for
# the phase21-invariant label, mirroring the phase20-invariant pattern.
# Plans 21-01 through 21-03 each add tests to this label group.

# ── Phase 22 invariant label declaration ─────────────────────────────────────
# `ctest -L phase22-invariant` aggregates all Plan 22-01 + 22-02 + 22-03
# invariant tests (unit tests from tests/unit/CMakeLists.txt with LABELS
# "unit;phase22-invariant").  The LABEL is declared on each test entry in
# tests/unit/CMakeLists.txt; this comment serves as the root-level anchor for
# the phase22-invariant label, mirroring the phase21-invariant pattern.
# Plans 22-01 through 22-03 each add tests to this label group.

# Phase 23 VEC: bounded vector [T; <=N] type-level surface (Plan 23-01)
# `ctest -L phase23-invariant` aggregates unit tests (from tests/unit/CMakeLists.txt)
# and per-fixture negative corpus tests below.  Unit-test LABELS are declared in
# tests/unit/CMakeLists.txt; corpus tests are registered here with LABELS
# "integration;phase23-invariant".  The negative-corpus tests run `ironc check` directly
# and assert that a known error code appears in stderr.
if(NOT WIN32)
    add_test(
        NAME v4_fail_4.5_strict_mismatch
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.5-bounded-vector/strict_mismatch.iron 2>&1 | grep -qF E0282"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.5_strict_mismatch PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.5_bounded_to_fixed
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.5-bounded-vector/bounded_to_fixed.iron 2>&1 | grep -qF E0283"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.5_bounded_to_fixed PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    # Phase 23 Plan 23-02: positive corpus — bounded vector happy paths.
    # Build-only checks (compile succeeds = codegen is correct); full output
    # comparison is covered by the run_tests.sh v4 runner (test_v4_acceptance).
    # LABELS "integration;phase23-invariant" so `ctest -L phase23-invariant`
    # counts them toward the >=10 cumulative target.
    add_test(
        NAME v4_4.5_bvec_happy
        COMMAND ${CMAKE_BINARY_DIR}/ironc build
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.5-bounded-vector/happy.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.5_bvec_happy PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    add_test(
        NAME v4_4.5_bvec_strict_happy
        COMMAND ${CMAKE_BINARY_DIR}/ironc build
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.5-bounded-vector/strict_happy.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.5_bvec_strict_happy PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    # Phase 23 Plan 23-02: XFAIL-flip positive corpus — readonly + bounded vec.
    # These fixtures were XFAIL in Phase 22 substrate; Plan 23-02 codegen flips GREEN.
    add_test(
        NAME v4_4.4_readonly_rvo_bounded_vector
        COMMAND ${CMAKE_BINARY_DIR}/ironc build
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.4-readonly/readonly_rvo_bounded_vector.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.4_readonly_rvo_bounded_vector PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    add_test(
        NAME v4_6_boundary_returns_bounded_vec
        COMMAND ${CMAKE_BINARY_DIR}/ironc build
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/6-readonly/boundary_returns_bounded_vec.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_6_boundary_returns_bounded_vec PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    # Phase 23 Plan 23-03: OQ-10 corpus — bvec-as-return-value + multi-type bvec.
    # Check-only tests (ironc check) verifying emit_ensure_bvec fires for bvec
    # types used as function parameters and return values (OQ-10 emit path).
    # list_of_bvec: bvec created + passed through multiple functions (exercises
    #   emit_ensure_bvec for [Int;<=4] during codegen).
    # nested_bvec: two distinct bvec types [Int;<=4] + [Int;<=8] in same
    #   compilation unit (exercises emit_ensure_bvec dedup for multiple (T,N) pairs).
    # NOTE: List[[T;<=N]] direct type annotation requires parser support for
    # nested bracket types (not in Phase 23 parser); that path is tested by
    # the emit_mono_list_decls extension in emit_structs.c for when it lands.
    add_test(
        NAME v4_4.5_list_bvec
        COMMAND ${CMAKE_BINARY_DIR}/ironc check
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.5-bounded-vector/list_of_bvec.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.5_list_bvec PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)

    add_test(
        NAME v4_4.5_nested_bvec
        COMMAND ${CMAKE_BINARY_DIR}/ironc check
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.5-bounded-vector/nested_bvec.iron
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.5_nested_bvec PROPERTIES LABELS "integration;phase23-invariant" TIMEOUT 180)
endif()

# `ctest -L phase24-invariant` aggregates the Wave 0 RED corpus for Phase 24
# Resource Types (drop/copy/nocopy).  These tests search for diagnostic
# substrings that are ONLY emitted after Plan 24-02 typecheck emission lands.
# Pre-Plan-24-02 state: ironc check exits 0 (no diagnostic), grep fails →
# CTest records FAIL (RED).  Plan 24-02 atomic commit flips them GREEN.
if(NOT WIN32)
    add_test(
        NAME v4_fail_4.6_drop_duplicate
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.6-drop-copy-nocopy/drop_duplicate.iron 2>&1 | grep -qF E0284"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.6_drop_duplicate PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.6_copy_duplicate
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.6-drop-copy-nocopy/copy_duplicate.iron 2>&1 | grep -qF E0285"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.6_copy_duplicate PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.6_drop_readonly
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.6-drop-copy-nocopy/drop_readonly.iron 2>&1 | grep -qF E0287"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.6_drop_readonly PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.6_drop_early_return
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.6-drop-copy-nocopy/drop_early_return.iron 2>&1 | grep -qF E0288"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.6_drop_early_return PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 180)

    # Phase 24 Plan 24-02: Wave 1 positive integration corpus (XFAIL → GREEN).
    # These fixtures test runtime drop/copy/nocopy behaviour; they need build + run + output compare.
    # NOTE: shell vars use \$ escaping so CMake does not expand them at configure time.
    add_test(
        NAME v4_7_drop_happy
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/happy\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/happy.iron && actual=\$(\"\$d/happy\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/happy.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_drop_happy PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    add_test(
        NAME v4_7_boundary_drop_chain
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/boundary_drop_chain\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_drop_chain.iron && actual=\$(\"\$d/boundary_drop_chain\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_drop_chain.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_boundary_drop_chain PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    add_test(
        NAME v4_7_boundary_copy_hook
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/boundary_copy_hook\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_copy_hook.iron && actual=\$(\"\$d/boundary_copy_hook\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_copy_hook.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_boundary_copy_hook PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    add_test(
        NAME v4_7_boundary_nocopy
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/boundary_nocopy\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_nocopy.iron && actual=\$(\"\$d/boundary_nocopy\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_nocopy.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_boundary_nocopy PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    add_test(
        NAME v4_3.2_boundary_destructor_runs
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/boundary_destructor_runs\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.2-heap/boundary_destructor_runs.iron && actual=\$(\"\$d/boundary_destructor_runs\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.2-heap/boundary_destructor_runs.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_3.2_boundary_destructor_runs PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    # Phase 24 Plan 24-02: v4-fail/7-drop-copy/copy_nocopy.iron (E0286 nocopy assignment) — flips GREEN here.
    add_test(
        NAME v4_fail_7_copy_nocopy
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7-drop-copy/copy_nocopy.iron 2>&1 | grep -qF E0286"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7_copy_nocopy PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 180)

    # Phase 24 DROP-03 unit test: static-dispatch destructor — no vtable.
    add_executable(test_drop_static_dispatch tests/unit/test_drop_static_dispatch.c)
    target_link_libraries(test_drop_static_dispatch PRIVATE iron_compiler iron_runtime unity m pthread)
    target_include_directories(test_drop_static_dispatch PRIVATE src src/vendor)
    add_test(NAME test_drop_static_dispatch COMMAND test_drop_static_dispatch)
    set_tests_properties(test_drop_static_dispatch PROPERTIES LABELS "unit;phase24-invariant")

    # Phase 24 Plan 24-03: DROP-04 panic-in-destructor aborts (iron_panic_destructor_aborted).
    # Binary panics inside drop block → iron_in_destructor guard fires → stderr "destructor panicked".
    add_test(
        NAME v4_7_panic_destructor_panic
        COMMAND /bin/sh -c "d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/panic_destructor_panic\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/panic_destructor_panic.iron && \"\$d/panic_destructor_panic\" 2>&1; rc=\$? ; rm -rf \"\$d\" ; [ \$rc -ne 0 ]"
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_panic_destructor_panic PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)

    # Phase 24 Plan 24-03: DROP-05 structural prerequisite — objects with droppable fields
    # drop in declaration order at scope exit. Full panic-mid-init path deferred.
    add_test(
        NAME v4_7_boundary_partial_init_cleanup
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/boundary_partial_init_cleanup\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_partial_init_cleanup.iron && actual=\$(\"\$d/boundary_partial_init_cleanup\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7-drop-copy/boundary_partial_init_cleanup.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7_boundary_partial_init_cleanup PROPERTIES LABELS "integration;phase24-invariant" TIMEOUT 120)
endif()

# `ctest -L phase25-invariant` aggregates the Wave 0 RED→GREEN corpus for Phase 25
# *unchecked T + Box[T] (PTR-02/03/05, UNCK-04/05). Three negative fixtures flip
# RED→GREEN within the Plan 25-01 atomic commit (typecheck E0289 + E0294 land here).
# One negative fixture (ptr_arith_checked) stays XFAIL until Plan 25-02 (Ptr.offset
# builtin). One unit test validates iron_type_equals is_unchecked distinctness.
if(NOT WIN32)
    add_test(
        NAME v4_fail_4.3-unchecked-ptr_cross_regime_assign
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.3-unchecked-ptr/cross_regime_assign.iron 2>&1 | grep -qF E0289"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.3-unchecked-ptr_cross_regime_assign PROPERTIES LABELS "integration;phase25-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.3-unchecked-ptr_amp_produces_unchecked
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.3-unchecked-ptr/amp_produces_unchecked.iron 2>&1 | grep -qF E0294"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.3-unchecked-ptr_amp_produces_unchecked PROPERTIES LABELS "integration;phase25-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.3-unchecked-ptr_unchecked_param_auto_addr
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.3-unchecked-ptr/unchecked_param_auto_addr.iron 2>&1 | grep -qF '*unchecked Point'"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.3-unchecked-ptr_unchecked_param_auto_addr PROPERTIES LABELS "integration;phase25-invariant" TIMEOUT 180)

    # ptr_arith_checked: XFAIL until Plan 25-02 (Ptr.offset builtin emission)
    # The test is registered but expected to fail until Plan 25-02 atomic commit.
    add_test(
        NAME v4_fail_4.3-unchecked-ptr_ptr_arith_checked
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.3-unchecked-ptr/ptr_arith_checked.iron 2>&1 | grep -qF E0295"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.3-unchecked-ptr_ptr_arith_checked PROPERTIES LABELS "integration;phase25-invariant" TIMEOUT 180)

    # Phase 25 Plan 25-02: 6 positive XFAIL fixtures (v4/4.3-unchecked-ptr/)
    # @expected-pass-after: phase-25.  Registered here under phase25-invariant.
    # 5 of 6 fixtures depend on Box.new/unwrap/null/is_null which require
    # box.iron stdlib (Plan 25-03); they are XFAIL (WILL_FAIL YES) until 25-03.

    add_test(
        NAME v4_4.3-unchecked-ptr_happy
        COMMAND ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/happy.iron
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/happy.iron")
    set_tests_properties(v4_4.3-unchecked-ptr_happy PROPERTIES
        LABELS "integration;phase25-invariant"
        TIMEOUT 120
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS}  # needs clang to build the fixture; skipped on the check-only container
    )

    add_test(
        NAME v4_4.3-unchecked-ptr_boundary_box_unwrap
        COMMAND ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_unwrap.iron
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_unwrap.iron")
    set_tests_properties(v4_4.3-unchecked-ptr_boundary_box_unwrap PROPERTIES
        LABELS "integration;phase25-invariant"
        TIMEOUT 120
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS}  # needs clang to build the fixture; skipped on the check-only container
    )

    add_test(
        NAME v4_4.3-unchecked-ptr_boundary_box_takes_ownership
        COMMAND ${CMAKE_BINARY_DIR}/ironc build
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_takes_ownership.iron
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_takes_ownership.iron")
    set_tests_properties(v4_4.3-unchecked-ptr_boundary_box_takes_ownership PROPERTIES
        LABELS "integration;phase25-invariant"
        TIMEOUT 120
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS}  # needs clang to build the fixture; skipped on the check-only container
    )

    add_test(
        NAME v4_4.3-unchecked-ptr_boundary_box_isnull
        COMMAND ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_isnull.iron
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/boundary_box_isnull.iron")
    set_tests_properties(v4_4.3-unchecked-ptr_boundary_box_isnull PROPERTIES
        LABELS "integration;phase25-invariant"
        TIMEOUT 120
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS}  # needs clang to build the fixture; skipped on the check-only container
    )

    add_test(
        NAME v4_4.3-unchecked-ptr_panic_box_unwrap_null
        COMMAND ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off
                ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/panic_box_unwrap_null.iron
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.3-unchecked-ptr/panic_box_unwrap_null.iron")
    set_tests_properties(v4_4.3-unchecked-ptr_panic_box_unwrap_null PROPERTIES
        LABELS "integration;phase25-invariant"
        TIMEOUT 120
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS}  # needs clang to build the fixture; skipped on the check-only container
    )

    if(Python3_EXECUTABLE)
        add_test(
            NAME test_sanitizer_timeout_contract
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/integration/v4/test_timeout_contract.py
                    ${CMAKE_CTEST_COMMAND}
                    ${CMAKE_BINARY_DIR}
        )
        set_tests_properties(test_sanitizer_timeout_contract PROPERTIES
            LABELS "phase25-invariant;unit")
    endif()

    add_executable(test_ptr_types tests/unit/test_ptr_types.c)
    target_link_libraries(test_ptr_types PRIVATE iron_compiler iron_runtime unity m pthread)
    target_include_directories(test_ptr_types PRIVATE src src/vendor)
    add_test(NAME test_ptr_types COMMAND test_ptr_types)
    set_tests_properties(test_ptr_types PROPERTIES LABELS "unit;phase25-invariant")
endif()

# `ctest -L phase26-invariant` aggregates the Wave 1 RED→GREEN corpus for
# Phase 26 rc Policy (POL-06/07/10/11 + OQ-03). Plan 26-01 wired the runtime
# substrate + unit tests (test_rc_layout + test_rc_atomic_ordering +
# test_runtime_rc_concurrent under tests/unit/CMakeLists.txt). Plan 26-02
# adds 8 negative integration fixtures under v4-fail/4.8-rc-policy/.
# Plan 26-03 lands the positive corpus.
if(NOT WIN32)
    add_test(
        NAME v4_fail_4.8-rc-policy_rc_in_type_annotation
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/rc_in_type_annotation.iron 2>&1 | grep -qF E0297"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_rc_in_type_annotation PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_rc_in_binding
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/rc_in_binding.iron 2>&1 | grep -qF E0297"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_rc_in_binding PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_rc_in_parameter
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/rc_in_parameter.iron 2>&1 | grep -qF E0297"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_rc_in_parameter PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_nullable_rc
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/nullable_rc.iron 2>&1 | grep -qF 'use `weak T`'"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_nullable_rc PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_pool_keyword
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/pool_keyword.iron 2>&1 | grep -qF '{stack, heap, shared, weak}'"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_pool_keyword PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_arena_keyword
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/arena_keyword.iron 2>&1 | grep -qF E0298"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_arena_keyword PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.8-rc-policy_address_of_rc
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/address_of_rc.iron 2>&1 | grep -qF E0296"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_address_of_rc PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    # Phase 26 Plan 26-02 Task 3 lands the E0279 extension at the
    # IRON_NODE_RC arm of typecheck.c (parallel to the Phase 22 READ-05
    # IRON_NODE_HEAP arm). The fixture now expects E0279 on stderr.
    add_test(
        NAME v4_fail_4.8-rc-policy_readonly_rc_escape
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.8-rc-policy/readonly_rc_escape.iron 2>&1 | grep -qF E0279"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.8-rc-policy_readonly_rc_escape PROPERTIES
        LABELS "integration;phase26-invariant" TIMEOUT 180)

    # Phase 26 Plan 26-03 Task 2: positive integration corpus for rc Policy.
    # 7 fixtures: happy + 4 boundary + nested_policy_isolation + closure_captures_rc.
    # Each fixture: compile via ironc build → run binary → diff stdout against
    # the .expected file (mirrors Phase 24 v4/7-drop-copy fixture pattern).
    #
    # Status: WILL_FAIL YES on each due to the pre-existing box.iron stdlib
    # prepend syntax errors (E0264/E0101 noise blocking compilation). Same
    # known limitation flagged by Phase 25 Plan 25-03 SUMMARY ("WILL_FAIL YES
    # on 5 positive fixtures blocked by ironc-build container /lib path
    # limitation"). The Phase 26 codegen substrate is verified by
    # test_rc_drop_chain_order (Task 1) + test_oq03_closure_rc_retain_release
    # (Task 2) at the codegen layer; end-to-end execution unblocks when the
    # box.iron parser path lands (out-of-scope of Phase 26).
    set(_PHASE_26_POS_FIXTURES
        happy
        boundary_copy_bumps_refcount
        boundary_last_drop_destroys
        boundary_field_holds_rc
        boundary_atomic_refcount
        nested_policy_isolation
        closure_captures_rc
    )
    foreach(_fix IN LISTS _PHASE_26_POS_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.8-rc-policy/${_fix}.iron")
        add_test(
            NAME v4_4.8-rc-policy_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.8-rc-policy/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.8-rc-policy/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.8-rc-policy/${_fix}.iron")
        set_tests_properties(v4_4.8-rc-policy_${_fix} PROPERTIES
            LABELS "integration;phase26-invariant"
            TIMEOUT 180
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()
endif()

# `ctest -L phase27-invariant` aggregates the Wave 1 RED corpus for
# Phase 27 weak rc Policy (POL-08/09). Plan 27-01 wired the runtime
# substrate + 4 unit tests (test_weak_rc_layout/atomic_ordering/concurrent/
# upgrade_race under tests/unit/CMakeLists.txt). Plan 27-02 adds 6 negative
# integration fixtures under v4-fail/4.9-weak-rc-policy/ covering:
#   - E0299 (deref weak rc T)  x2 — direct field + method-call deref
#   - E0300 (.downgrade() on non-rc) x2 — heap T receiver + primitive receiver
#   - E0296 extended message (no new code) — `&` on weak rc value
#   - E0217 reuse (no new code) — passing weak rc T where rc T expected
# Plan 27-03 lands the positive corpus + LSP smoke regression-anchor.
if(NOT WIN32)
    add_test(
        NAME v4_fail_4.9-weak-rc-policy_deref_weak_rc
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/deref_weak_rc.iron 2>&1 | grep -qF E0299"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_deref_weak_rc PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.9-weak-rc-policy_deref_weak_rc_method
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/deref_weak_rc_method.iron 2>&1 | grep -qF E0299"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_deref_weak_rc_method PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.9-weak-rc-policy_downgrade_not_rc
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/downgrade_not_rc.iron 2>&1 | grep -qF E0300"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_downgrade_not_rc PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    add_test(
        NAME v4_fail_4.9-weak-rc-policy_downgrade_not_rc_primitive
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/downgrade_not_rc_primitive.iron 2>&1 | grep -qF E0300"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_downgrade_not_rc_primitive PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    # Both shared and weak handles reject an implicit address.
    add_test(
        NAME v4_fail_4.9-weak-rc-policy_amp_on_weak_rc
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/amp_on_weak_rc.iron 2>&1 | grep -qF 'shared handle or weak handle'"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_amp_on_weak_rc PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    # E0217 type-mismatch reuse: passing weak rc T where rc T expected
    # must NOT allocate a new diagnostic code (CONTEXT.md GA4 lock).
    add_test(
        NAME v4_fail_4.9-weak-rc-policy_type_mismatch_weak_to_strong
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/4.9-weak-rc-policy/type_mismatch_weak_to_strong.iron 2>&1 | grep -qF E0217"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_4.9-weak-rc-policy_type_mismatch_weak_to_strong PROPERTIES
        LABELS "integration;phase27-invariant" TIMEOUT 180)

    # Phase 27 Plan 27-03 Task 2: positive integration corpus for weak rc Policy.
    # 7 fixtures: happy + upgrade_after_drop + upgrade_returns_nullable +
    # readonly_can_upgrade + closure_captures_weak_rc (OQ-04 witness) +
    # boundary_weak_keeps_header_alive (State 2) +
    # boundary_block_freed_when_weak_zero (State 3).
    # Each fixture: compile via ironc build → run binary → diff stdout against
    # the .expected file (mirrors Phase 26 4.8-rc-policy fixture pattern at
    # CMakeLists.txt:1492-1502).
    #
    # Status: WILL_FAIL TRUE on each due to the pre-existing box.iron stdlib
    # prepend syntax errors (E0264/E0101 noise blocking compilation). Same
    # known limitation inherited from Phase 25 Plan 25-03 SUMMARY ("WILL_FAIL
    # YES on 5 positive fixtures blocked by ironc-build container /lib path
    # limitation") and Phase 26 Plan 26-03 SUMMARY Deviation #2 (box.iron
    # WILL_FAIL TRUE inheritance). The Phase 27 codegen substrate is verified
    # by test_oq04_closure_weak_rc_retain_release at the codegen layer; end-
    # to-end execution unblocks when the box.iron parser path lands (out-of-
    # scope of Phase 27).
    set(_PHASE_27_POS_FIXTURES
        happy
        upgrade_after_drop
        upgrade_returns_nullable
        readonly_can_upgrade
        closure_captures_weak_rc
        boundary_weak_keeps_header_alive
        boundary_block_freed_when_weak_zero
    )
    foreach(_fix IN LISTS _PHASE_27_POS_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.9-weak-rc-policy/${_fix}.iron")
        add_test(
            NAME v4_4.9-weak-rc-policy_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.9-weak-rc-policy/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.9-weak-rc-policy/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.9-weak-rc-policy/${_fix}.iron")
        set_tests_properties(v4_4.9-weak-rc-policy_${_fix} PROPERTIES
            LABELS "integration;phase27-invariant;v4-acceptance"
            TIMEOUT 180
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 31 Debug Allocator + Leak Detection — `phase31-invariant` lint corpus
# ─────────────────────────────────────────────────────────────────────────
# Wave 0 RED anchor for the §12 step 17 compile-time lints (DBG-05/06). These
# are `ironc check` (analyzer-only) rows — no clang-as-subprocess, so NO
# WILL_FAIL needed; they run directly in the silvaserver check-only container.
# They are RED until Plan 31-02 lands the W0606 forgotten-free + W0607
# unreachable-free analyzer dataflow, then flip GREEN.
#
#   forgotten_free       → W0606 must appear (positive grep)
#   leak_suppresses      → W0606 must be ABSENT ('leak' suppresses; inverted)
#   defer_free_satisfies → W0606 must be ABSENT ('defer free' satisfies; inverted)
#   unreachable_free     → W0607 must appear (positive grep)
if(NOT WIN32)
    add_test(
        NAME v4_4.12-debug-leak_forgotten_free
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.12-debug-leak/forgotten_free.iron 2>&1 | grep -qF W0606"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.12-debug-leak_forgotten_free PROPERTIES
        LABELS "integration;phase31-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.12-debug-leak_leak_suppresses
        COMMAND /bin/sh -c "! ${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.12-debug-leak/leak_suppresses.iron 2>&1 | grep -qF W0606"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.12-debug-leak_leak_suppresses PROPERTIES
        LABELS "integration;phase31-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.12-debug-leak_defer_free_satisfies
        COMMAND /bin/sh -c "! ${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.12-debug-leak/defer_free_satisfies.iron 2>&1 | grep -qF W0606"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.12-debug-leak_defer_free_satisfies PROPERTIES
        LABELS "integration;phase31-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.12-debug-leak_unreachable_free
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check --borrow-check=off ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.12-debug-leak/unreachable_free.iron 2>&1 | grep -qF W0607"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.12-debug-leak_unreachable_free PROPERTIES
        LABELS "integration;phase31-invariant;v4-acceptance" TIMEOUT 180)
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 32 `defer` Statement — `phase32-invariant` Wave 0 RED corpus (§12 step 18)
# ─────────────────────────────────────────────────────────────────────────
# Wave 0 RED anchor for generalized `defer <statement>` (DEFER-01/03/04). The
# Phase-21 machinery accepts only `defer free <binding>` and emits E0276
# (IRON_ERR_DEFER_FORM_UNSUPPORTED) on every other form. These rows are
# RED until Plan 32-02 removes that gate + widens the parser.
#
# TWO row classes (mirrors the Phase 31 check-only / Phase 28 WILL_FAIL split):
#
#   CHECK-ONLY POSITIVE (run directly in the silvaserver check-only container):
#     defer_general, defer_block — assert E0276 is ABSENT.
#     CRITICAL oracle form: whole-pipeline NEGATION `! ( ... | grep -qF E0276 )`,
#     NOT per-line inversion `grep -qvF`. Iron diagnostics are multi-line (the
#     `error: E0276 ...` line PLUS a `--> file:line` context window), so
#     `grep -qvF E0276` exits 0 (false GREEN) the moment the `-->` line matches
#     even while E0276 is emitted. The whole-pipeline negation FAILS whenever
#     E0276 appears ANYWHERE in the combined output — the only sound oracle.
#     RED now (gate still fires); flips GREEN in Plan 32-02.
#
#   WILL_FAIL BUILD+RUN (the container is check-only — no clang to run output):
#     defer_then_drop, defer_early_return, defer_break_continue,
#     defer_read_at_exit — `ironc build`+run rows registered WILL_FAIL YES;
#     they flip GREEN on a clang-equipped host once 32-02 lands.
#
# No fixture asserts a defer running DURING a panic — Iron panic is abort()-based
# (no unwinding); defers run only on NORMAL control-flow exit edges. See
# docs/dev/DEFER-SEMANTICS.md.
if(NOT WIN32)
    # ── CHECK-ONLY POSITIVE accept rows (RED now; GREEN after 32-02) ──
    add_test(
        NAME v4_4.13-defer_general_accept
        COMMAND /bin/sh -c "! ( ${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_general.iron 2>&1 | grep -qF E0276 )"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.13-defer_general_accept PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.13-defer_block_accept
        COMMAND /bin/sh -c "! ( ${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_block.iron 2>&1 | grep -qF E0276 )"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_4.13-defer_block_accept PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)

    # Build+run rows. These previously carried WILL_FAIL YES ("check-only
    # container has no clang"), which INVERTS on every clang host (CI
    # included) once the fixture builds+runs+matches — reporting the working
    # fixtures as failures. defer is implemented, so these compile fast (no
    # aggregate-timeout concern) and run correctly; drop WILL_FAIL.
    # defer_break_continue used `break`/`continue`, which are not Iron
    # keywords, so it is replaced by defer_loop_iteration.
    add_test(
        NAME v4_4.13-defer_then_drop
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_then_drop.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_then_drop.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.13-defer_then_drop PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.13-defer_early_return
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_early_return.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_early_return.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.13-defer_early_return PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.13-defer_loop_iteration
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_loop_iteration.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_loop_iteration.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.13-defer_loop_iteration PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)

    add_test(
        NAME v4_4.13-defer_read_at_exit
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_read_at_exit.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.13-defer/defer_read_at_exit.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_4.13-defer_read_at_exit PROPERTIES
        LABELS "integration;phase32-invariant;v4-acceptance" TIMEOUT 180)
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 28 Arena Allocation — `phase28-invariant` RED corpus + baseline wiring
# ─────────────────────────────────────────────────────────────────────────
# `ctest -L phase28-invariant` aggregates the Wave 0 TDD RED anchor for Phase
# 28 (§12 step 14): the new Wave 0 fixtures (Plan 28-01 Task 2) PLUS the six
# pre-existing-but-unregistered baseline 3.7-arena fixtures and the three
# 8.6-composition-arena fixtures. Nothing under src/ exists yet — these rows
# are intentionally RED until Plans 28-02/03/04 land the runtime + E0301 +
# W0605 + codegen.
#
# Container caveat (mirrors Phase 25/27): the silvaserver podman container is
# CHECK-ONLY (no clang available to run `ironc build` output binaries). Rows
# that require `ironc build` + run (positive run fixtures + panic fixtures) are
# registered WILL_FAIL YES with the explanatory comment; they flip when run on
# a clang host. `ironc check`-based negative rows are RED (no impl yet) and
# flip GREEN as soon as E0301/W0605 land.
#
# The LSP smoke anchor is NOT registered here — it lives in
# tests/lsp/smoke/CMakeLists.txt as a dual (real + exit-77 SKIP shim) pair.
if(NOT WIN32)
    # ── Negative check-based rows (RED until Plan 28-03 lands E0301/W0605) ──
    # ARENA-08 rc-in-arena (baseline fixture, pre-existing) → E0301.
    add_test(
        NAME v4_fail_3.7-arena_rc_in_arena
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/rc_in_arena.iron 2>&1 | grep -qF E0301"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_3.7-arena_rc_in_arena PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180)

    # GA3 weak-rc-in-arena extension (Wave 0 fixture) → SAME E0301 code.
    add_test(
        NAME v4_fail_3.7-arena_weak_rc_in_arena
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/weak_rc_in_arena.iron 2>&1 | grep -qF E0301"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_3.7-arena_weak_rc_in_arena PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180)

    # ARENA-09 non-trivial-destructor warning (Wave 0 fixture) → W06xx (W0605).
    add_test(
        NAME v4_fail_3.7-arena_arena_nontrivial_dtor
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/arena_nontrivial_dtor.iron 2>&1 | grep -qE 'W06[0-9][0-9]'"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_3.7-arena_arena_nontrivial_dtor PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180)

    # ── Positive check-only row (compile-clean, no run; no W06xx warning) ──
    # ARENA-09 allow_drop_skip suppression: exits 0 AND emits no W06xx warning.
    add_test(
        NAME v4_3.7-arena_arena_allow_drop_skip
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/arena_allow_drop_skip.iron 2>&1 | (! grep -qE 'W06[0-9][0-9]')"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_3.7-arena_arena_allow_drop_skip PROPERTIES
        LABELS "integration;phase28-invariant" TIMEOUT 180)

    # ── Positive `ironc build` + run rows (need clang to run the binary) ──
    # The silvaserver container is check-only, so each is WILL_FAIL YES; they
    # flip when run on a clang host. Pattern mirrors Phase 26/27 build+run rows.
    # Explicit per-fixture rows (not a foreach) so each carries the literal
    # phase28-invariant label for ctest -L enumeration + drift auditing.
    add_test(
        NAME v4_3.7-arena_happy
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/happy\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/happy.iron && actual=\$(\"\$d/happy\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/happy.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/happy.iron")
    set_tests_properties(v4_3.7-arena_happy PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_3.7-arena_boundary_with_capacity
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_with_capacity.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_with_capacity.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_with_capacity.iron")
    set_tests_properties(v4_3.7-arena_boundary_with_capacity PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_3.7-arena_boundary_in_arena_block
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_in_arena_block.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_in_arena_block.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_in_arena_block.iron")
    set_tests_properties(v4_3.7-arena_boundary_in_arena_block PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_3.7-arena_boundary_save_restore
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_save_restore.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_save_restore.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_save_restore.iron")
    set_tests_properties(v4_3.7-arena_boundary_save_restore PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_3.7-arena_boundary_alloc_reset
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_alloc_reset.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_alloc_reset.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/boundary_alloc_reset.iron")
    set_tests_properties(v4_3.7-arena_boundary_alloc_reset PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    # ARENA-11 innermost-wins (Wave 0 fixture) — build + run.
    add_test(
        NAME v4_3.7-arena_nested_in_arena
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/nested_in_arena.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/nested_in_arena.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/nested_in_arena.iron")
    set_tests_properties(v4_3.7-arena_nested_in_arena PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_8.6-composition-arena_happy
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/happy.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/happy.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/happy.iron")
    set_tests_properties(v4_8.6-composition-arena_happy PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_8.6-composition-arena_extends_save_restore
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_save_restore.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_save_restore.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_save_restore.iron")
    set_tests_properties(v4_8.6-composition-arena_extends_save_restore PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    add_test(
        NAME v4_8.6-composition-arena_extends_rc_in_arena_xref
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_rc_in_arena_xref.iron && actual=\$(\"\$d/b\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_rc_in_arena_xref.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/8.6-composition-arena/extends_rc_in_arena_xref.iron")
    set_tests_properties(v4_8.6-composition-arena_extends_rc_in_arena_xref PROPERTIES
        LABELS "integration;phase28-invariant;v4-acceptance" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    # ── Panic / run rows (ARENA-06 reset→panic; ARENA-10 OOM) ──
    # Require `ironc build` + run to observe the abort, so WILL_FAIL YES with
    # the same check-only-container rationale; flip on a clang host. The run
    # asserts the expected panic substring appears in the binary's stderr.
    add_test(
        NAME v4_3.7-arena_panic_after_reset
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/panic_after_reset.iron && actual=\$(\"\$d/b\" 2>&1 || true) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/panic_after_reset.expected) && echo \"\$actual\" | grep -qF \"\$expected\" && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/3.7-arena/panic_after_reset.iron")
    set_tests_properties(v4_3.7-arena_panic_after_reset PROPERTIES
        LABELS "integration;phase28-invariant" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container

    # ARENA-10 OOM panic: arena "scratch" out of memory in stderr.
    add_test(
        NAME v4_fail_3.7-arena_arena_oom
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/arena_oom.iron && actual=\$(\"\$d/b\" 2>&1 || true) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/arena_oom.expected) && echo \"\$actual\" | grep -qF \"\$expected\" && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )

    iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/3.7-arena/arena_oom.iron")
    set_tests_properties(v4_fail_3.7-arena_arena_oom PROPERTIES
        LABELS "integration;phase28-invariant" TIMEOUT 180
        WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 29 Atomic Refcount Elision — `phase29-invariant` Wave 0 RED anchor
# ─────────────────────────────────────────────────────────────────────────
# `ctest -L phase29-invariant` aggregates the Wave 0 TDD RED anchor for Phase
# 29 (§12 step 15): the two LIR unit harnesses (registered in
# tests/lir/CMakeLists.txt with the phase29-invariant label) PLUS the six
# soundness-trap behavior fixtures below — one per documented trap
# (spawn/parallel, FFI/extern, weak.upgrade, panic-unwind, allocation,
# comptime). Each .iron is constructed so a NAIVE elision WOULD be unsound (a
# retain/release pair straddles the barrier), yet correct compilation must
# produce the .expected stdout whether or not the pass runs. They pin behavior
# BEFORE the elision pass exists (Plans 02/03), so they are GREEN-by-behavior.
#
# Container caveat (mirrors Phase 25/27/28): the silvaserver podman container
# is CHECK-ONLY (no clang to run `ironc build` output binaries), so each row is
# WILL_FAIL YES with the explanatory comment; they flip on a clang host. They
# additionally inherit the pre-existing box.iron stdlib-prepend syntax blocker
# (STDLIB-05; deferred to Phase 33) that gates the entire positive v4 corpus.
if(NOT WIN32)
    set(_PHASE_29_TRAP_FIXTURES
        spawn_pair
        extern_pair
        weak_upgrade_pair
        panic_pair
        alloc_pair
        comptime_pair
    )
    foreach(_fix IN LISTS _PHASE_29_TRAP_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.10-rc-elision/${_fix}.iron")
        add_test(
            NAME v4_4.10-rc-elision_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.10-rc-elision/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.10-rc-elision/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.10-rc-elision/${_fix}.iron")
        set_tests_properties(v4_4.10-rc-elision_${_fix} PROPERTIES
            LABELS "integration;phase29-invariant;v4-acceptance"
            TIMEOUT 180
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 30 Pointer Check Elision — `phase30-invariant` Wave 0 RED anchor
# ─────────────────────────────────────────────────────────────────────────
# `ctest -L phase30-invariant` aggregates the Wave 0 contract for Phase 30
# (§12 step 16): the LIR unit harness test_gencheck_elision (+ _gate) and the
# unit counter test_gencheck_counter (registered with the phase30-invariant
# label in tests/lir/CMakeLists.txt and tests/unit/CMakeLists.txt) PLUS the five
# soundness-trap behavior fixtures below — one per documented trap
# (concurrent-mutation, stale-after-grow, drop-on-assignment, defer/panic,
# polymorphic-dispatch). Each .iron is constructed so a NAIVE elision WOULD be
# unsound (a generation check straddles a may-free barrier), yet correct
# compilation must preserve the check; the .expected pins the program's correct
# stdout up to the (preserved) check's outcome. They pin behavior BEFORE the
# elision pass exists (Plans 30-02/03), so they are GREEN-by-behavior.
#
# Container caveat (mirrors Phase 25/27/28/29): the silvaserver podman container
# is CHECK-ONLY (no clang to run `ironc build` output binaries), so each row is
# WILL_FAIL YES with this explanatory comment; they flip on a clang host. They
# additionally inherit the pre-existing box.iron stdlib-prepend syntax blocker
# (STDLIB-05; deferred to Phase 33) that gates the entire positive v4 corpus.
if(NOT WIN32)
    set(_PHASE_30_TRAP_FIXTURES
        concurrent_mutation
        drop_on_assignment
        defer_panic
        polymorphic_dispatch
    )
    foreach(_fix IN LISTS _PHASE_30_TRAP_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.iron")
        set(_fixsrc "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.iron")
        # An @expect-panic fixture must exit through the named panic after
        # printing exactly its .expected stdout.
        file(STRINGS "${_fixsrc}" _panic_line REGEX "^(--|//) @expect-panic:")
        if(_panic_line)
            string(REGEX REPLACE "^(--|//) @expect-panic:[ ]*" "" _panic_msg "${_panic_line}")
            add_test(
                NAME v4_4.11-ptr-check-elision_${_fix}
                COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${_fixsrc} && if \"\$d/${_fix}\" >\"\$d/out\" 2>\"\$d/err\"; then exit 1; fi && [ \"\$(cat \"\$d/out\")\" = \"\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.expected)\" ] && grep -qF \"${_panic_msg}\" \"\$d/err\" && rm -rf \"\$d\""
                WORKING_DIRECTORY /tmp
            )
        else()
            add_test(
                NAME v4_4.11-ptr-check-elision_${_fix}
                COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${_fixsrc} && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
                WORKING_DIRECTORY /tmp
            )
        endif()
        # Every fixture in this list still rests on an unimplemented surface and
        # carries an @expected-pass-after marker in its header. The aggregate
        # test_v4_acceptance runner reads that marker; these per-fixture rows
        # cannot, so WILL_FAIL carries the same fact to ctest. It is a real
        # assertion in both directions: the row turns red the day the surface
        # lands, which is the prompt to drop the marker and this entry.
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.iron")
        set_tests_properties(v4_4.11-ptr-check-elision_${_fix} PROPERTIES
            LABELS "integration;phase30-invariant;v4-acceptance"
            TIMEOUT 180
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()

    # OPT-08 microbench corpus: idiomatic positive fixtures (getter chain off one
    # root, tight loop with a loop-invariant deref). These exercise the shapes the
    # deterministic OPT-08 count oracle asserts on in tests/lir/test_gencheck_elision.c
    # (test_microbench_multi_field / test_microbench_tight_loop). They are
    # BEHAVIORAL — correct stdout regardless of elision — so they pin
    # parity-by-construction; the exact per-tier elision COUNTS live in the unit
    # harness, never in these fixtures. Same WILL_FAIL/box.iron blocker discipline
    # as the trap fixtures above (check-only container + STDLIB-05).
    set(_PHASE_30_BENCH_FIXTURES
        getter_chain
        tight_loop
    )
    foreach(_fix IN LISTS _PHASE_30_BENCH_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.iron")
        add_test(
            NAME v4_4.11-ptr-check-elision_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/4.11-ptr-check-elision/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        set_tests_properties(v4_4.11-ptr-check-elision_${_fix} PROPERTIES
            LABELS "integration;phase30-invariant;v4-acceptance"
            TIMEOUT 180
            DISABLED ${IRON_SKIP_CLANG_ROWS})  # needs clang to build the fixture; skipped on the check-only container
    endforeach()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Phase 33 Stdlib Container Rewrite — `phase33-invariant` Wave 0 RED corpus
# ─────────────────────────────────────────────────────────────────────────
# `ctest -L phase33-invariant` aggregates the Wave 0 TDD RED anchor for Phase
# 33 (resolves OQ-01, OQ-06; STDLIB-01..04/07/08/09/10). The features land in
# Waves 2-6; these rows are intentionally RED now and turn GREEN wave-by-wave.
#
# TWO row classes (mirrors the Phase 28/32 split):
#
#   CHECK-PATH rows (run directly in the silvaserver check-only container):
#     - POSITIVE accept: whole-pipeline NEGATION `! ( ironc check ... | grep -qF <CODE> )`.
#       NEVER `grep -qvF` — Iron diagnostics are multi-line (the `error: E0206`
#       line PLUS a `--> file:line` context window), so a per-line inversion
#       exits 0 (false GREEN) the moment the `-->` line matches. The whole-
#       pipeline negation FAILS whenever the code appears ANYWHERE in output.
#     - NEGATIVE: grep the EXACT expected code (E0206 / E0286).
#     These flip GREEN when their owning wave lands (no WILL_FAIL).
#
#   BUILD+RUN rows (assert byte-exact stdout): `ironc build` + execute. These
#     need a clang+libtsan host (full-tree build hits the libtsan link failure;
#     build specific targets). Registered WILL_FAIL YES with the documented
#     comment; they flip on a clang host once their wave lands.
#
# box_roundtrip (the load-bearing Box[T] end-to-end acceptance row for the
# Task 2 box.iron unblock) is appended by Plan 33-01 Task 3.
if(NOT WIN32)
    # ── NEGATIVE check-path rows (RED until their wave lands) ──
    # OQ-01: Map[NonHashable, V] → E0206 (constraint unsatisfied). Wave 2.
    add_test(
        NAME v4_fail_7.5-stdlib_map_nonhashable
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/map_nonhashable.iron 2>&1 | grep -qF E0206"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_map_nonhashable PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # STDLIB-07: copy of nocopy Mutex[T] → E0286. Wave 5.
    add_test(
        NAME v4_fail_7.5-stdlib_mutex_copy
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/mutex_copy.iron 2>&1 | grep -qF E0286"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_mutex_copy PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # STDLIB-08: copy of nocopy Channel[T] → E0286. Wave 5.
    add_test(
        NAME v4_fail_7.5-stdlib_channel_copy
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/channel_copy.iron 2>&1 | grep -qF E0286"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_channel_copy PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # STDLIB-09: copy of nocopy FileHandle → E0286. Wave 5.
    add_test(
        NAME v4_fail_7.5-stdlib_filehandle_copy
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/filehandle_copy.iron 2>&1 | grep -qF E0286"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_filehandle_copy PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # ── 2026-07 UNCHK-IDX negative rows (per-site unchecked indexing misuse) ──
    # get_unchecked with wrong arity → E0216 (strict arity on the unsafe
    # intrinsics; the legacy get/set heuristics stay permissive).
    add_test(
        NAME v4_fail_7.5-stdlib_unchecked_index_bad_arity
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/unchecked_index_bad_arity.iron 2>&1 | grep -qF E0216"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_unchecked_index_bad_arity PROPERTIES
        LABELS "integration;v4-acceptance" TIMEOUT 180)

    # set_unchecked with a non-integer index → E0202 (same class + wording as
    # the BOUNDS-03 check on the checked xs[i] surface).
    add_test(
        NAME v4_fail_7.5-stdlib_unchecked_index_non_int
        COMMAND /bin/sh -c "${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4-fail/7.5-stdlib/unchecked_index_non_int.iron 2>&1 | grep -qF E0202"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_fail_7.5-stdlib_unchecked_index_non_int PROPERTIES
        LABELS "integration;v4-acceptance" TIMEOUT 180)

    # ── POSITIVE check-path accept row (whole-pipeline negation oracle) ──
    # OQ-01: Map[String, Int] is well-formed — assert E0206 ABSENT. Wave 2.
    add_test(
        NAME v4_7.5-stdlib_map_hashable_ok
        COMMAND /bin/sh -c "! ( ${CMAKE_BINARY_DIR}/ironc check ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/map_hashable_ok.iron 2>&1 | grep -qF E0206 )"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(v4_7.5-stdlib_map_hashable_ok PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # ── POSITIVE BUILD+RUN row: box_roundtrip (OQ-02 GREEN, Plan 33-07) ──
    # The load-bearing Box[T] end-to-end acceptance row. Box.new / boxed.unwrap /
    # boxed.is_null / synthesized scope-exit drop now dispatch by-name (Plan
    # 33-07 LAYER 2: typecheck.c Box constructor + receiver interception ->
    # object.elem channel; hir_to_lir.c Iron_Box_<T>_{new,unwrap,is_null,free}
    # call lowering; emit_helpers.c Box typedef synthesis; emit_c.c
    # *unchecked-T field-access `->`). Byte-exact stdout vs .expected. This is
    # NOT WILL_FAIL — it runs and must pass on a clang host.
    add_test(
        NAME v4_7.5-stdlib_box_roundtrip
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build --borrow-check=off -o \"\$d/box_roundtrip\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/box_roundtrip.iron && actual=\$(\"\$d/box_roundtrip\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/box_roundtrip.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7.5-stdlib_box_roundtrip PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # ── POSITIVE BUILD+RUN row: list_shape_dispatch (OQ-06 GREEN, Plan 33-03) ──
    # The OQ-06 acceptance row. A List[Shape] holding Circle(2)+Square(3)
    # dispatches Shape.area() per element through the EXISTING tagged-union
    # Iron_<iface>_<method>(self){ switch(self.tag) } mechanism (emit_c.c) with
    # element storage via the EXISTING Iron_SplitList_<Iface> (emit_split.c) —
    # no new vtable struct. The codegen blocker that previously gated this
    # (Arena/Box typedef collision) was resolved in Plan 33-07; element method
    # dispatch is verified-reused. Byte-exact stdout vs .expected. NOT WILL_FAIL —
    # it runs and must pass on a clang host. Per-element interface drop INVOCATION
    # on container drop is owned by Plan 33-04 (Wave 3, depends_on 33-03).
    add_test(
        NAME v4_7.5-stdlib_list_shape_dispatch
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/list_shape_dispatch\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/list_shape_dispatch.iron && actual=\$(\"\$d/list_shape_dispatch\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/list_shape_dispatch.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(v4_7.5-stdlib_list_shape_dispatch PROPERTIES
        LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 180)

    # ── BUILD+RUN rows (byte-exact stdout; WILL_FAIL — need clang host) ──
    # Each flips GREEN on a clang host once its wave lands. The fixtures left
    # here belong to other waves/plans (Wave 4 container element-destructors,
    # Wave 6 *unchecked Void) and still require their own landings.
    set(_PHASE_33_BUILDRUN_FIXTURES
        # list_copy_elements: the per-element Iron_<Elem>_copy _clone loop is
        # emitted (Plan 33-04), BUT list value-assignment (`val dst = src`) does
        # NOT call Iron_List_<T>_clone in this build — lists alias on `=` (shallow
        # struct copy of the items pointer). Wiring copy-on-assignment for lists
        # is a separate codegen feature (broad blast radius / double-free risk);
        # tracked as a follow-up. Stays WILL_FAIL until that lands.
        list_copy_elements     # STDLIB-02 (Wave 4; needs list copy-on-assign)
        # set_basic: requires the Set method surface (Set.new/add/has/len) +
        # by-name dispatch interception (OQ-02 generic-method dispatch, still
        # unresolved) + runtime Set monomorphization wiring. The set.iron surface
        # explicitly defers methods to a later landing (Plan 33-02 note). Stays
        # WILL_FAIL until STDLIB-04 method surface + OQ-02 land.
        set_basic              # STDLIB-04 (needs method surface + OQ-02)
    )
    foreach(_fix IN LISTS _PHASE_33_BUILDRUN_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.iron")
        add_test(
            NAME v4_7.5-stdlib_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        # Both entries above are unimplemented surfaces (list copy-on-assign,
        # Set method surface + OQ-02), as their comments spell out, and each
        # carries an @expected-pass-after marker the aggregate runner honors.
        # WILL_FAIL states that to ctest and turns red once either lands.
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.iron")
        set_tests_properties(v4_7.5-stdlib_${_fix} PROPERTIES
            LABELS "integration;phase33-invariant;v4-acceptance"
            TIMEOUT 180
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()

    # ── POSITIVE BUILD+RUN rows: Wave 5 nocopy resource receiver methods ──
    # STDLIB-07/08/09 (Plan 33-05). The receiver-form methods + per-T codegen
    # synthesis (emit_ensure_mutex/channel/filehandle) landed, so these now
    # genuinely build+run on a clang host. Split out of the WILL_FAIL loop
    # above (mirrors v4_7.5-stdlib_box_roundtrip): they RUN and must PASS.
    set(_PHASE_33_NOCOPY_BUILDRUN_FIXTURES
        mutex_guard            # STDLIB-07 (Mutex[T] scoped guard)
        channel_bounded        # STDLIB-08 (Channel[T] bounded send/recv)
        filehandle_drop        # STDLIB-09 (FileHandle drop-closes-fd)
        # Plan 33-04: element-destructor-aware List _free now runs each
        # element's drop at scope exit. A List[FileHandle] dropped at scope
        # exit closes each contained fd ("closed fd" per element). Genuinely
        # builds+runs on a clang host — split out of the WILL_FAIL loop.
        list_drop_filehandle   # STDLIB-02 + STDLIB-09 (Wave 4 element dtors)
        # Plan 33-04 STDLIB-01 / Open Question 3: Iron_String is a trivially-
        # copied value handle (SSO inline / heap interned + shutdown-freed), so
        # the container fast path is correct and UTF-8 byte length is preserved
        # across value copy AND List[String] store/retrieve. Byte-exact stdout.
        string_utf8_roundtrip  # STDLIB-01 (String drop/copy preserving UTF-8)
        ptr_cast               # Round-trip through *unchecked Void
    )
    foreach(_fix IN LISTS _PHASE_33_NOCOPY_BUILDRUN_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.iron")
        add_test(
            NAME v4_7.5-stdlib_${_fix}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fix}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.iron && actual=\$(\"\$d/${_fix}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/7.5-stdlib/${_fix}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        set_tests_properties(v4_7.5-stdlib_${_fix} PROPERTIES
            LABELS "integration;phase33-invariant;v4-acceptance" TIMEOUT 120)
    endforeach()
endif()

# ─────────────────────────────────────────────────────────────────────────
# 2026-07 remediation wave — per-fixture rows for aggregate-only fixtures
# ─────────────────────────────────────────────────────────────────────────
# A scripted audit (every tests/integration/v4/**.iron path vs the command
# strings in `ctest --show-only=json-v1`) found 67 main-corpus fixtures that
# were visible ONLY through the test_v4_acceptance aggregate: a regression in
# any of them moved one aggregate row and never surfaced in `ctest -N`, had
# no label, and could not be run in isolation. Each now gets the standard
# per-fixture row, same machinery as the phase29/30/33 loops above:
#   - BUILD+RUN rows: compile into a mktemp dir, execute, byte-exact
#     stdout+stderr vs the .expected sibling.
#   - @expect-panic rows: the v4_3.7-arena_panic_after_reset shape — run with
#     `|| true` (non-zero exit is the point) and require the .expected
#     substring in the combined output.
# WILL_FAIL mirrors each fixture's @expected-pass-after marker via
# iron_fixture_xfail (fixture header = single source of truth), so phase-38
# fixtures come out XFAIL at the committed gate 37 and turn red the day their
# surface lands — the prompt to drop the marker.
# migrated-from-v3/** (225 fixtures) stays aggregate-covered BY DESIGN: it has
# its own isolation row (test_v4_migrated_from_v3); see
# tests/integration/v4/migrated-from-v3/CMakeLists.txt.
# Run just these rows: ctest -L aggregate-parity
if(NOT WIN32)
    # ── BUILD+RUN byte-exact rows ──
    set(_V4_AGGPARITY_RUN_FIXTURES
        10-tooling/boundary_defer_lifo
        10-tooling/happy_defer
        3.1-stack/boundary_destructor_chain
        3.1-stack/boundary_nested_scope
        3.1-stack/boundary_struct_field
        3.1-stack/boundary_temporary
        3.1-stack/happy
        3.2-heap/boundary_defer_free
        3.2-heap/boundary_leak
        3.2-heap/boundary_multi_alloc
        3.2-heap/happy
        3.3-rc/boundary_atomic_refcount
        3.3-rc/boundary_copy_bumps_refcount
        3.3-rc/boundary_field_holds_rc
        3.3-rc/boundary_last_drop_destroys
        3.3-rc/happy
        3.4-weak-rc/boundary_cycle_break
        3.4-weak-rc/boundary_upgrade_after_drop
        3.4-weak-rc/boundary_upgrade_alive
        3.4-weak-rc/boundary_weak_demote
        3.4-weak-rc/happy
        3.6-non-transitive/heap_holds_rc
        3.6-non-transitive/rc_holds_heap
        3.6-non-transitive/stack_holds_heap
        4.2-checked-ptr/boundary_auto_address
        4.2-checked-ptr/boundary_element_pointer
        4.2-checked-ptr/boundary_field_pointer
        4.2-checked-ptr/happy
        4.4-readonly/pure_satisfies_readonly_iface
        4.4-readonly/readonly_happy
        4.4-readonly/readonly_rvo_array
        4.4-regime-isolation/checked_independent
        5-mutability/boundary_field_var
        5-mutability/boundary_method_receiver
        5-mutability/boundary_param_readonly
        5-mutability/boundary_param_var
        5-mutability/boundary_var_reassign
        5-mutability/happy
        5-mutability/unused_var_param_warn
        5-mutability/unused_var_warn
        5-mutability/val_field_init_only
        6-readonly/boundary_calls_readonly
        6-readonly/boundary_primitive_struct
        6-readonly/boundary_returns_int
        6-readonly/boundary_var_param_neutralized
        6-readonly/happy
        8.1-composition-default/extends_compute_chain
        8.1-composition-default/happy
        8.2-composition-heap/extends_subsystem_lifecycle
        8.2-composition-heap/happy
        8.3-composition-rc/extends_atomic_refcount
        8.3-composition-rc/extends_drop_ordering
        8.3-composition-rc/happy
        8.4-composition-weak-rc/extends_cycle_break_proof
        8.4-composition-weak-rc/happy
        8.5-composition-box/extends_box_in_loop
        8.5-composition-box/happy
        8.7-composition-mixing/extends_all_policies
        8.7-composition-mixing/happy
        # 2026-07 UNCHK-IDX: per-site unchecked indexing (get_unchecked /
        # set_unchecked intrinsics). Registered here per the aggregate-parity
        # machinery — new fixtures get a per-fixture row from day one.
        7.5-stdlib/list_unchecked_index
        7.5-stdlib/bvec_unchecked_index
        7.5-stdlib/mixed_checked_unchecked
        # 2026-07 task #24: checked indexed writes on bounded vectors —
        # `bv[i] = x` and `bv.set(i, v)` write the inline .data storage
        # (guard against .len via iron_panic_bvec_oob, LOAD->alloca peel).
        4.5-bounded-vector/checked_index_write
    )
    foreach(_fixrel IN LISTS _V4_AGGPARITY_RUN_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron")
        string(REPLACE "/" "_" _fixname "${_fixrel}")
        get_filename_component(_fixbase "${_fixrel}" NAME)
        add_test(
            NAME v4_${_fixname}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/${_fixbase}\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron && actual=\$(\"\$d/${_fixbase}\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron")
        set_tests_properties(v4_${_fixname} PROPERTIES
            LABELS "integration;aggregate-parity;v4-acceptance"
            TIMEOUT 120
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()

    # ── @expect-panic rows (panic_after_reset machinery) ──
    set(_V4_AGGPARITY_PANIC_FIXTURES
        10-tooling/boundary_debug_allocator_uaf
        10-tooling/boundary_leak_detected
        3.2-heap/panic_use_after_free
        4.2-checked-ptr/closure_pointer_capture
        4.2-checked-ptr/closure_var_pointer_capture
        # 2026-07 task #24: OOB checked indexed write on a bounded vector
        # panics against .len with the index/bound pair (.expected pins it).
        4.5-bounded-vector/checked_index_write_oob
    )
    foreach(_fixrel IN LISTS _V4_AGGPARITY_PANIC_FIXTURES)
        iron_fixture_borrow(_borrow "${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron")
        string(REPLACE "/" "_" _fixname "${_fixrel}")
        add_test(
            NAME v4_${_fixname}
            COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build ${_borrow} -o \"\$d/b\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron && actual=\$(\"\$d/b\" 2>&1 || true) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.expected) && echo \"\$actual\" | grep -qF \"\$expected\" && rm -rf \"\$d\""
            WORKING_DIRECTORY /tmp
        )
        iron_fixture_xfail(_xf "${CMAKE_SOURCE_DIR}/tests/integration/v4/${_fixrel}.iron")
        set_tests_properties(v4_${_fixname} PROPERTIES
            LABELS "integration;aggregate-parity;v4-acceptance"
            TIMEOUT 120
            WILL_FAIL ${_xf} DISABLED ${IRON_SKIP_CLANG_ROWS})  # WILL_FAIL mirrors the fixture's @expected-pass-after marker
    endforeach()

    add_test(
        NAME optimization_pipeline_runtime
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build -o \"\$d/optimizer_pipeline\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/optimization/optimizer_pipeline.iron && actual=\$(\"\$d/optimizer_pipeline\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/optimization/optimizer_pipeline.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(optimization_pipeline_runtime PROPERTIES
        LABELS "integration;optimization;v4-acceptance"
        TIMEOUT 120
        DISABLED ${IRON_SKIP_CLANG_ROWS})

    foreach(_integer_mode optimized noopt release)
        foreach(_integer_sanitize plain ubsan)
            set(_integer_flags)
            if(_integer_sanitize STREQUAL "ubsan")
                list(APPEND _integer_flags --sanitize)
            endif()
            add_test(NAME integer_semantics_${_integer_mode}_${_integer_sanitize}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/integration/test_integer_semantics.py
                    --compiler $<TARGET_FILE:ironc> --mode ${_integer_mode}
                    ${_integer_flags})
            set_tests_properties(integer_semantics_${_integer_mode}_${_integer_sanitize}
                PROPERTIES LABELS "integration;optimization;integer-semantics"
                TIMEOUT 120 DISABLED ${IRON_SKIP_CLANG_ROWS})
        endforeach()
    endforeach()

    add_test(
        NAME optimization_pipeline_noopt_runtime
        COMMAND /bin/sh -c "set -e && d=\$(mktemp -d /tmp/iron_test_XXXXXX) && ${CMAKE_BINARY_DIR}/ironc build --no-optimize -o \"\$d/optimizer_pipeline\" ${CMAKE_SOURCE_DIR}/tests/integration/v4/optimization/optimizer_pipeline.iron && actual=\$(\"\$d/optimizer_pipeline\" 2>&1) && expected=\$(cat ${CMAKE_SOURCE_DIR}/tests/integration/v4/optimization/optimizer_pipeline.expected) && [ \"\$actual\" = \"\$expected\" ] && rm -rf \"\$d\""
        WORKING_DIRECTORY /tmp
    )
    set_tests_properties(optimization_pipeline_noopt_runtime PROPERTIES
        LABELS "integration;optimization;v4-acceptance"
        TIMEOUT 120
        DISABLED ${IRON_SKIP_CLANG_ROWS})
endif()

# ---- Install rules ----
# Every Iron rule is in the `iron` component so release packaging can run
# `cmake --install build --component iron` without also installing the
# fetched Unity test framework (whose rules need its library built).
if(IRON_BUILD_LSP)
    install(TARGETS ironc iron ironls DESTINATION bin COMPONENT iron)
else()
    install(TARGETS ironc iron DESTINATION bin COMPONENT iron)
endif()

# Install runtime C source files (needed by ironc at compile time)
install(DIRECTORY src/runtime/ DESTINATION lib/runtime COMPONENT iron FILES_MATCHING PATTERN "*.c" PATTERN "*.h" PATTERN "schedule_ignore.txt")
# Install util files used by the build pipeline
install(FILES
    src/util/stb_ds_impl.c
    src/util/arena.c
    src/util/arena.h
    src/util/os.h
    src/util/strbuf.c
    src/util/strbuf.h
    DESTINATION lib/util
    COMPONENT iron
)
# Install all header files from src/ that ironc passes via -I (runtime, vendor)
install(DIRECTORY src/vendor/ DESTINATION lib/vendor COMPONENT iron)
# Install stdlib C implementations and headers
install(DIRECTORY src/stdlib/ DESTINATION lib/stdlib COMPONENT iron FILES_MATCHING PATTERN "*.c" PATTERN "*.h")
# Install stdlib .iron files
install(DIRECTORY src/stdlib/ DESTINATION lib/stdlib COMPONENT iron FILES_MATCHING PATTERN "*.iron")
# The ml backend's sources, LibTorch pin and build script (issues #1100,
# #1168): ironc reads ml/libtorch.pin, and builds the bridge from here when
# no published one fits it (a development build, or --from-source).
install(FILES src/ml/libtorch.pin DESTINATION lib/ml COMPONENT iron)
install(PROGRAMS src/ml/build_backend.sh DESTINATION lib/ml COMPONENT iron)
file(GLOB _ml_ops_sources ${CMAKE_SOURCE_DIR}/src/ml/bridge/iron_ml_ops_*.cpp)
install(FILES src/ml/bridge/CMakeLists.txt src/ml/bridge/iron_ml_bridge.cpp src/ml/bridge/iron_ml_frontend.cpp
              src/ml/bridge/iron_ml_module.cpp src/ml/bridge/iron_ml_layers.cpp src/ml/bridge/iron_ml_optim.cpp
              src/ml/bridge/iron_ml_data.cpp src/ml/bridge/iron_ml_function.cpp src/ml/bridge/iron_ml_jit.cpp
              src/ml/bridge/iron_ml_bridge_internal.h src/ml/bridge/iron_ml_module_internal.h ${_ml_ops_sources}
        DESTINATION lib/ml/bridge COMPONENT iron)
# #312, #347: `iron dap`, the debug adapter editors run, driven by a DAP
# client: build, breakpoints, stack, locals under Iron names, formatters.
# Exit 77 (skipped) when neither lldb-dap nor gdb 14+ is installed.
find_package(Python3 COMPONENTS Interpreter QUIET)
# Also on Windows, with LLVM's lldb-dap (#388).
if(Python3_Interpreter_FOUND)
  # A source line longer than a diagnostic's snippet is not cut inside a
  # UTF-8 sequence (#721).
  add_test(NAME diag_long_utf8_line
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/check_utf8.py
                   $<TARGET_FILE:ironc>
                   ${CMAKE_SOURCE_DIR}/tests/integration/diagnostics/long_utf8_line.iron W0601)
  if(WIN32)
    add_test(NAME windows_debug_bundle
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/windows_bundle.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(windows_debug_bundle PROPERTIES SKIP_RETURN_CODE 77)
  elseif(UNIX)
    add_test(NAME unix_debug_bundle
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/unix_bundle.py
                     $<TARGET_FILE:ironc>)
    set_tests_properties(unix_debug_bundle PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  add_test(NAME debug_dap_smoke
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/dap_client.py
                   ${CMAKE_SOURCE_DIR}/tests/integration/debug/stepping.iron
                   $<TARGET_FILE:iron> dap)
  set_tests_properties(debug_dap_smoke PROPERTIES
      PROCESSORS 2 TIMEOUT 300 SKIP_RETURN_CODE 77)
  # Iron expressions in evaluate, conditional breakpoints, hit counts,
  # logpoints, and lists kept as C arrays shown as lists.
  add_test(NAME debug_dap_eval_smoke
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/dap_eval_client.py
                   ${CMAKE_SOURCE_DIR}/tests/integration/debug/conditions.iron
                   $<TARGET_FILE:iron> dap)
  set_tests_properties(debug_dap_eval_smoke PROPERTIES
      PROCESSORS 2 TIMEOUT 300 SKIP_RETURN_CODE 77)
  # #388: with the temporaries out of the debug info, iron dap still shows
  # a captured var (through _ref_<name>) and a C-array list (xs + xs_len).
  add_test(NAME debug_dap_temporaries
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/dap_temporaries_client.py
                   ${CMAKE_SOURCE_DIR}/tests/integration/debug/temporaries.iron
                   $<TARGET_FILE:iron> dap)
  set_tests_properties(debug_dap_temporaries PROPERTIES
      PROCESSORS 2 TIMEOUT 300 SKIP_RETURN_CODE 77)
  # Regressions the debugger fuzzer found: values, the evaluator, stepping,
  # spawned tasks, malformed requests.
  add_test(NAME debug_dap_regress
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/dap_regress_client.py
                   ${CMAKE_SOURCE_DIR}/tests/integration/debug/regress.iron
                   $<TARGET_FILE:iron> dap)
  set_tests_properties(debug_dap_regress PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
  # The debugger fuzzer (tests/fuzz/dbg_fuzz.py) on fixed seeds (POSIX
  # hosts: it runs process groups and fork programs).
  if(NOT WIN32)
  foreach(_dbg_area values eval step panic proto)
    add_test(NAME dbg_fuzz_${_dbg_area}
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/fuzz/dbg_fuzz.py
                     --suite $<TARGET_FILE:iron> ${CMAKE_BINARY_DIR}/dbg_fuzz_${_dbg_area} ${_dbg_area})
    set_tests_properties(dbg_fuzz_${_dbg_area} PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77
                         LABELS "debugger")
  endforeach()
  endif()
endif()
if(NOT WIN32 AND Python3_Interpreter_FOUND)
  # What iron dap, iron debug and iron debug --check say when Python,
  # lldb-dap / gdb 14+ or a debugger is missing (PATH of our own).
  add_test(NAME debug_setup_messages
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_setup_messages.sh
                   $<TARGET_FILE:iron> ${Python3_EXECUTABLE})
  set_tests_properties(debug_setup_messages PROPERTIES TIMEOUT 120)
endif()
# The adapter's Iron expression evaluator against a fake debugger (any host).
if(Python3_EXECUTABLE)
  add_test(NAME debug_iron_eval
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/test_iron_eval.py
                   ${CMAKE_SOURCE_DIR}/src/debug/iron_dap.py)
  set_tests_properties(debug_iron_eval PROPERTIES TIMEOUT 180)
  add_test(NAME panic_json_path
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/panic_json_path.py
                   $<TARGET_FILE:ironc>)
  # What the adapter says about its debugger: missing, misnamed, no Python.
  add_test(NAME debug_dap_setup
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/debug/test_dap_setup.py
                   ${CMAKE_SOURCE_DIR}/src/debug/iron_dap.py $<TARGET_FILE:iron>)
  set_tests_properties(debug_dap_setup PROPERTIES TIMEOUT 180)
endif()
# A --debug build names C variables from HIR names; a tuple temporary's
# name pointed at a dead stack buffer (stack use after return in ironc).
if(NOT WIN32)
  add_test(NAME debug_tuple_names
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_tuple_names.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_tuple_names PROPERTIES TIMEOUT 120
    ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:detect_stack_use_after_return=1")
endif()
# A --debug build names enums, optionals, maps and tuples for the debugger
# after their declaration (#2492).
if(NOT WIN32)
  add_test(NAME debug_type_anchors
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_type_anchors.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_type_anchors PROPERTIES TIMEOUT 600)
endif()
# A generic instance's statements keep their own lines in a --debug build
# (#722).
if(NOT WIN32)
  add_test(NAME debug_generic_lines
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_generic_lines.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_generic_lines PROPERTIES TIMEOUT 120)
endif()
# #312: a panic stops the debugger on the Iron line (iron debug, iron dap).
if(NOT WIN32)
  add_test(NAME debug_panic_smoke
           COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/debug/debug_panic_smoke.sh
                   $<TARGET_FILE:ironc> ${CMAKE_SOURCE_DIR})
  set_tests_properties(debug_panic_smoke PROPERTIES PROCESSORS 2 TIMEOUT 600)
  if(IRON_ENABLE_SANITIZERS)
    set_tests_properties(debug_panic_smoke PROPERTIES TIMEOUT 1200
        ENVIRONMENT "IRON_DAP_STEP_TIMEOUT=180;IRON_DEBUG_SESSION_LIMIT=180")
  endif()
  if(Python3_Interpreter_FOUND)
    add_test(NAME test_debug_panic_smoke_timeout
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tests/integration/v4/check_aggregate_timeout.py
                     ${CMAKE_CTEST_COMMAND} ${CMAKE_BINARY_DIR}
                     debug_panic_smoke 600)
    set_tests_properties(test_debug_panic_smoke_timeout PROPERTIES
                         LABELS "integration;unit")
  endif()
endif()
# #312: gdb, LLDB and Visual Studio (natvis) views of Iron values in
# `--debug` programs.
install(FILES src/debug/iron_simd_debug.py src/debug/iron_gdb.py src/debug/iron_lldb.py src/debug/iron_dap.py src/debug/iron.natvis
        DESTINATION lib/debug COMPONENT iron)
# Install diagnostics module: header is referenced by lib/runtime/iron_runtime.h
# at user-build time, so it must be present in the install prefix. Without
# this rule, every fresh install fails to compile any program with
# 'diagnostics/diagnostics.h: file not found' (issue #47).
install(DIRECTORY src/diagnostics/ DESTINATION lib/diagnostics COMPONENT iron FILES_MATCHING PATTERN "*.c" PATTERN "*.h")

# Extra compile options for the compiler itself (iron, ironc, ironls and the
# libraries they are built from), not for the unit-test and fuzz executables.
# The sanitizer CI job passes -O1 here: the level the AddressSanitizer
# documentation asks for, with the same instrumentation and checks as -O0,
# and an instrumented iron build runs about twice as fast under it. Setting
# it for every target instead tripled the job's build time on the hosted Mac.
set(IRON_COMPILER_OPT_FLAGS "" CACHE STRING
    "Extra compile options for iron, ironc, ironls and their libraries (e.g. -O1)")
if(NOT IRON_COMPILER_OPT_FLAGS STREQUAL "")
    separate_arguments(_iron_compiler_opt_flags UNIX_COMMAND "${IRON_COMPILER_OPT_FLAGS}")
    foreach(_iron_target iron_compiler iron_runtime iron_stdlib ironc_cli ironc
                         ironc_elide_measure iron ironls)
        if(TARGET ${_iron_target})
            target_compile_options(${_iron_target} PRIVATE ${_iron_compiler_opt_flags})
        endif()
    endforeach()
endif()

# A new test goes into a file of its own next to its sources,
# tests/.../NAME.test.cmake, and not into this file.
include(cmake/TestFiles.cmake)

# The quick subset (#1730). Keep these two lines last: the label is added
# to tests registered above, and a later set_tests_properties(... LABELS ...)
# would replace it.
add_subdirectory(tests/quick)
include(cmake/QuickTests.cmake)

# The floor under every test's time limit (#1825): after the last test is
# registered.
include(cmake/TestTimeouts.cmake)

# Python in a test reads and writes UTF-8 on Windows whatever the machine's
# code page (#2025): after the last test is registered.
include(cmake/TestEncoding.cmake)
