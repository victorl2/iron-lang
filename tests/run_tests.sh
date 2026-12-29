#!/bin/bash
# run_tests.sh - Shared test runner for Iron compiler .iron test categories.
#
# Two modes of operation per .iron file:
#
#   1. Run-and-compare (default when a <name>.expected sibling exists):
#      Compiles, runs the resulting binary, compares stdout+stderr to the
#      .expected file (trailing newlines trimmed).
#
#   2. Compile-only (file opts in via a `-- @compile-only` marker anywhere
#      in the first 10 lines — typical for fixtures whose runtime needs
#      a GUI/display/raylib window that CI can't provide):
#      Only verifies `iron build` succeeds. No binary execution, no output
#      compare.
#
# A .iron file with neither a .expected sibling nor the @compile-only
# marker is a HARD FAIL, not a silent skip. (Historical rot had stale
# fixtures with neither — caught by CI only after they were migrated; see
# 2026-04-18 commit on feat/v2-raylib-milestone.)
#
# Usage: ./run_tests.sh <category> [path/to/iron]
#   category:  Subdirectory name under the directory containing this script
#              (e.g. integration, algorithms, composite, manual)
#   iron:      Path to iron binary; defaults to ./build/iron relative to
#              the project root (two levels above this script)
#
# Fixtures build and run on a worker pool sized to half the core count
# (IRON_TEST_JOBS=N overrides it; 1 runs them inline). Each worker is this
# script re-invoked for one fixture (IRON_TEST_ONE), writing its console
# lines and verdict under a results directory; the driver replays them in
# corpus order, so the report is the same as a serial run's.

set -euo pipefail

# 2026-07 /tmp-hijack remediation: strip cwd-relative entries ("." or empty)
# from PATH so bare tool names (grep, nm, ar, sed, the clang that ironc shells
# out to, ...) can never resolve into a fixture working directory — this
# script cd's into /tmp build dirs where compiled fixture binaries land.
# (The ctest-level hijack was a different mechanism — ctest resolves a bare
# add_test COMMAND name against the row's WORKING_DIRECTORY before PATH, so a
# stray /tmp/sh silently replaced the shell for every `sh -c` row — fixed by
# absolute /bin/sh in every row + the test_sh_hijack_canary row; see the
# canary's comment block in CMakeLists.txt.)
_clean_path=""
IFS=:
for _p in $PATH; do
    case "$_p" in
        ""|.) ;;
        *) _clean_path="${_clean_path:+${_clean_path}:}${_p}" ;;
    esac
done
unset IFS
PATH="$_clean_path"
export PATH
unset _clean_path _p

detect_test_jobs() {
    if [ -n "${IRON_TEST_JOBS:-}" ]; then
        printf '%s\n' "${IRON_TEST_JOBS}"
        return
    fi

    local cores quota period quota_cores cpu_max_file
    cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

    # nproc reports the host's affinity mask in some containers rather than
    # the CPU quota. Keep the worker pool inside a cgroup v2 CPU allowance.
    cpu_max_file="${IRON_TEST_CPU_MAX_FILE:-/sys/fs/cgroup/cpu.max}"
    if [ -r "${cpu_max_file}" ]; then
        read -r quota period < "${cpu_max_file}" || true
        if [[ "${quota:-}" =~ ^[0-9]+$ ]] && [[ "${period:-}" =~ ^[0-9]+$ ]] && \
                [ "${period}" -gt 0 ]; then
            quota_cores=$(((quota + period - 1) / period))
            [ "${quota_cores}" -lt "${cores}" ] && cores="${quota_cores}"
        fi
    fi

    cores=$((cores / 2))
    [ "${cores}" -lt 2 ] && cores=2
    printf '%s\n' "${cores}"
}

if [ "${IRON_TEST_PRINT_JOBS:-}" = 1 ]; then
    detect_test_jobs
    exit 0
fi

# Returns 0 (true) if the fixture should be treated as XFAIL given the directive
# and the current phase. CMake and the standalone runner share the default.
classify_xfail() {
    local pass_after_phase="$1"   # e.g. "21" (digits only)
    [ -z "${pass_after_phase}" ] && return 1
    [ "${pass_after_phase}" -gt "${IRON_CURRENT_PHASE}" ] && return 0
    return 1
}

# The borrow audit (docs/dev/BORROW-CHECK.md, "Run-time checks as an
# oracle"): every fixture build carries the stamp table, so a run-time check
# that fires in code verified all the way down says so ("borrow audit:" in
# the panic). Outside an @expect-panic fixture that is a checker bug.
export IRON_BORROW_AUDIT="${IRON_BORROW_AUDIT:-1}"

# Fails the fixture when its run reported a run-time check in verified code.
borrow_audit_failed() {
    local output="$1"
    grep -qF "borrow audit:" <<< "${output}" || return 1
    echo "[FAIL] (borrow audit: a run-time check stopped code the borrow checker verified: a checker bug)"
    grep -E "^(iron|panic):|site:|function:|borrow audit:|^  [a-z0-9]" <<< "${output}" | head -12 >&2
    echo FAIL > "${RESULT_FILE}"
    return 0
}

# A fixture the borrow checker refuses on purpose is built without it
# (borrow_flag); every other one is built as a user builds, with it on.
# shellcheck source=tests/support/borrow_mode.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/support/borrow_mode.sh"

CATEGORY="${1:?usage: run_tests.sh <category> [iron-bin]}"
IRON_BIN_ARG="${2:-}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ -z "${IRON_CURRENT_PHASE:-}" ]; then
    read -r IRON_CURRENT_PHASE < "${SCRIPT_DIR}/current_phase.txt"
    export IRON_CURRENT_PHASE
fi
TEST_DIR="${SCRIPT_DIR}/${CATEGORY}"

# v4-acceptance corpus lives under tests/integration/v4* not tests/v4*; reroute.
# Phase 35 MIG-08: v3-archive (opt-in via IRON_RUN_ARCHIVED_V3_CORPUS) lives at
# tests/integration/v3-archive/; reroute the same way.
if [ "${CATEGORY}" = "v4" ]; then
    TEST_DIR="${SCRIPT_DIR}/integration/v4"
elif [ "${CATEGORY}" = "v4-fail" ]; then
    TEST_DIR="${SCRIPT_DIR}/integration/v4-fail"
elif [ "${CATEGORY}" = "v3-archive" ]; then
    TEST_DIR="${SCRIPT_DIR}/integration/v3-archive"
elif [ "${CATEGORY}" = "v4-migrated" ]; then
    # Phase 35 MIG-09: dedicated category for the hand-migrated v3 corpus.
    # Uses the same recursive walk as the v4 category by aliasing CATEGORY.
    TEST_DIR="${SCRIPT_DIR}/integration/v4/migrated-from-v3"
fi

if [ -z "${IRON_BIN_ARG}" ]; then
    IRON_BIN_ARG="${SCRIPT_DIR}/../build/iron"
fi

# Resolve to absolute path so it works after cd
IRON_BIN="$(cd "$(dirname "${IRON_BIN_ARG}")" && pwd)/$(basename "${IRON_BIN_ARG}")"

if [ ! -x "${IRON_BIN}" ]; then
    echo "error: iron binary not found or not executable: ${IRON_BIN}" >&2
    exit 1
fi

if [ ! -d "${TEST_DIR}" ]; then
    echo "error: test directory not found: ${TEST_DIR}" >&2
    exit 1
fi

# Skips a fixture whose inputs are unchanged since it last passed (#1560).
# shellcheck source=tests/support/result_cache.sh
. "${SCRIPT_DIR}/support/result_cache.sh"
# Decided here once, so the workers inherit the answer and the host's name.
iron_rc_enabled || true
iron_rc_host > /dev/null

PASS=0
FAIL=0
XFAIL=0
UNCHANGED=0
TOTAL=0

if [ -z "${IRON_TEST_ONE:-}" ]; then
    echo "=== Iron ${CATEGORY} Tests ==="
    echo "Using: ${IRON_BIN}"
    echo "Dir:   ${TEST_DIR}"
    echo ""
fi

# Create a per-run temp directory for compiled binaries
WORK_DIR=$(mktemp -d /tmp/iron_test_XXXXXX)
trap 'rm -rf "${WORK_DIR}"' EXIT

shopt -s nullglob

# Phase 93 multi-file integration fixtures: directory-shaped fixtures under
# tests/integration/multi_file/<case>/ with N >= 1 .iron files plus a sibling
# `expected` file (no leading dot — there is no <name>.iron to pair against).
# The runner concatenates the .iron files in lexicographic order (so lib.iron
# precedes main.iron alphabetically) with a synthetic `// @file: <basename>`
# directive between them. The lexer recognizes that directive and re-tags
# subsequent tokens with the named filename so the resolver's cross-module
# check (E0320) sees real per-file source identity. The lexer honors the
# directive in multi-file test mode only (IRON_MULTI_FILE_TEST=1, set on the
# build below); in any other compile it is a plain comment.
#
# A fixture directory without an `expected` sibling is treated as compile-only.
if [ -z "${IRON_TEST_ONE:-}" ] && [ "${CATEGORY}" = "integration" ] && [ -d "${TEST_DIR}/multi_file" ]; then
    for case_dir in "${TEST_DIR}/multi_file"/*/; do
        [ -d "${case_dir}" ] || continue
        case_name="$(basename "${case_dir}")"
        TOTAL=$((TOTAL + 1))

        # Collect .iron files in lexicographic (sorted) order.
        iron_files=()
        for f in "${case_dir}"*.iron; do
            [ -f "${f}" ] || continue
            iron_files+=("${f}")
        done
        if [ "${#iron_files[@]}" -eq 0 ]; then
            echo "[FAIL] multi_file/${case_name} (no .iron files in directory)"
            FAIL=$((FAIL + 1))
            continue
        fi

        # Sort the array (bash arrays don't sort intrinsically; portable sort).
        IFS=$'\n' iron_files=($(printf '%s\n' "${iron_files[@]}" | sort))
        unset IFS

        # Build a combined source file with @file directives.
        build_dir="${WORK_DIR}/multi_file_${case_name}"
        mkdir -p "${build_dir}"
        combined="${build_dir}/${case_name}.iron"
        : > "${combined}"
        for f in "${iron_files[@]}"; do
            printf -- '// @file: %s\n' "$(basename "${f}")" >> "${combined}"
            cat "${f}" >> "${combined}"
            printf '\n' >> "${combined}"
        done

        echo -n "[RUN ] multi_file/${case_name} ... "

        build_stderr="${build_dir}/build.err"
        # IRON_MULTI_FILE_TEST=1 is multi-file test mode: only there does the
        # compiler honor an `@file:` comment in the source it is given.
        if ! (cd "${build_dir}" && IRON_MULTI_FILE_TEST=1 "${IRON_BIN}" build "${combined}") 2>"${build_stderr}"; then
            echo "[FAIL] (build failed)"
            cat "${build_stderr}" >&2
            FAIL=$((FAIL + 1))
            continue
        fi

        output_bin="${build_dir}/${case_name}"
        if [ ! -x "${output_bin}" ]; then
            echo "[FAIL] (binary not found at ${output_bin})"
            FAIL=$((FAIL + 1))
            continue
        fi

        expected_file="${case_dir}expected"
        if [ ! -f "${expected_file}" ]; then
            # No `expected` sibling: compile-only multi-file fixture.
            echo "[PASS] (compile-only)"
            PASS=$((PASS + 1))
            continue
        fi

        actual=$("${output_bin}" 2>&1) || true
        expected=$(cat "${expected_file}")
        expected="${expected%$'\n'}"

        if [ "${actual}" = "${expected}" ]; then
            echo "[PASS]"
            PASS=$((PASS + 1))
        else
            echo "[FAIL]"
            echo "  Expected: $(echo "${expected}" | head -5)"
            echo "  Actual:   $(echo "${actual}" | head -5)"
            FAIL=$((FAIL + 1))
        fi
    done
fi

# vendor_consume fixtures: directory-shaped projects under
# tests/integration/vendor_consume/<case>/. Iron has no package manager;
# each case vendors third-party code as source under its vendor/ directory
# (an unmodified library project and loose .iron files). The runner builds
# the project with `iron build`, runs the produced binary, and compares
# stdout to the case's `expected` file.
if [ -z "${IRON_TEST_ONE:-}" ] && [ "${CATEGORY}" = "integration" ] && [ -d "${TEST_DIR}/vendor_consume" ]; then
    IRON_BIN_DIR="$(dirname "${IRON_BIN}")"
    for case_dir in "${TEST_DIR}/vendor_consume"/*/; do
        [ -f "${case_dir}iron.toml" ] || continue

        case_name="$(basename "${case_dir%/}")"
        TOTAL=$((TOTAL + 1))
        echo -n "[RUN ] vendor_consume/${case_name} ... "

        case_abs="$(cd "${case_dir}" && pwd)"
        rm -rf "${case_abs}/target"

        build_log="${WORK_DIR}/vendor_consume_${case_name}_build.log"
        set +e
        (cd "${case_abs}" && PATH="${IRON_BIN_DIR}:${PATH}" "${IRON_BIN}" build) \
            > "${build_log}" 2>&1
        build_rc=$?
        set -e
        if [ "${build_rc}" -ne 0 ]; then
            echo "[FAIL] (build exit ${build_rc})"
            cat "${build_log}" >&2
            FAIL=$((FAIL + 1))
            continue
        fi

        case_bin_name=$(grep -oE 'name *= *"[^"]+"' "${case_abs}/iron.toml" | head -1 \
                        | sed -E 's/name *= *"([^"]+)"/\1/')
        binary="${case_abs}/target/${case_bin_name}"
        if [ ! -x "${binary}" ]; then
            echo "[FAIL] (binary ${binary} not produced)"
            FAIL=$((FAIL + 1))
            continue
        fi
        actual="$("${binary}" 2>&1 || true)"
        expected_file="${case_dir}expected"
        if [ -f "${expected_file}" ]; then
            expected="$(cat "${expected_file}")"
            expected="${expected%$'\n'}"
            if [ "${actual}" != "${expected}" ]; then
                echo "[FAIL] (stdout mismatch)"
                echo "  Expected: ${expected}"
                echo "  Actual:   ${actual}"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi

        rm -rf "${case_abs}/target"
        echo "[PASS]"
        PASS=$((PASS + 1))
    done
fi

# Regression fixtures (any path containing /regressions/) must also produce
# the expected output when built with --no-optimize: several miscompiles
# showed up in only one of the two pipelines. A fixture opts out with
# `-- @skip-no-optimize: #<issue>` naming the open issue that blocks it.
# Prints the failure line itself and returns 1 on mismatch. Sets NOOPT_RAN=1
# when it ran the program (it does not when the fixture is not a regression
# fixture, or its --no-optimize build is unchanged since it last passed;
# the fourth argument is the fixture's inputs digest, empty for no reuse).
NOOPT_RAN=0
noopt_parity_check() {
    local file="$1" name="$2" want="$3"
    case "${file}" in */regressions/*) ;; *) return 0 ;; esac
    if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@skip-no-optimize:' <<< "$(head -n 20 "${file}")"; then
        return 0
    fi
    local dir="${WORK_DIR}/${name}_noopt"
    mkdir -p "${dir}"
    # The --no-optimize binary is a second program with its own record.
    local inputs="$4" rc_dir="" key_file="${WORK_DIR}/${name}_noopt.key"
    if [ -n "${inputs}" ]; then
        rc_dir=$(iron_rc_dir "$(printf '%s --no-optimize' "${inputs}" | iron_rc_sha256)") || rc_dir=""
    fi
    # shellcheck disable=SC2086
    if ! (cd "${dir}" && IRON_BUILD_KEY_FILE="${key_file}" IRON_BUILD_KEY_DIR="${rc_dir}" \
            "${IRON_BIN}" build --no-optimize ${BORROW_FLAG} ${IRON_TEST_BUILD_FLAGS:-} "${file}") \
            2>"${WORK_DIR}/${name}_noopt.err" >/dev/null; then
        echo "[FAIL] (--no-optimize build failed)"
        cat "${WORK_DIR}/${name}_noopt.err" >&2
        return 1
    fi
    if [ -n "${rc_dir}" ] && iron_rc_unlinked "${key_file}"; then
        iron_rc_touch "${rc_dir}" "${key_file}"
        return 0
    fi
    NOOPT_RAN=1
    local got
    got=$("${dir}/${name}" 2>&1) || true
    if [ "${got}" != "${want}" ]; then
        echo "[FAIL] (--no-optimize output differs)"
        echo "  Expected: $(echo "${want}" | head -5)"
        echo "  Actual:   $(echo "${got}" | head -5)"
        return 1
    fi
    [ -n "${rc_dir}" ] && iron_rc_record "${rc_dir}" "${key_file}"
    return 0
}

# v4 corpus uses §-section subdirs (e.g. v4/3.2-heap/happy.iron); walk recursively.
# v4-migrated likewise (Phase 35 MIG-09: hand-migrated v3 corpus under v4/migrated-from-v3/<category>/).
# Other categories use flat glob.
if [ "${CATEGORY}" = "v4" ] || [ "${CATEGORY}" = "v4-migrated" ]; then
    # Recursive walk; each subdir contains .iron + .expected pairs.
    iron_files_v4=$(find "${TEST_DIR}" -type f -name '*.iron' | sort)
else
    iron_files_v4=""
fi

_main_loop_files=""
if [ "${CATEGORY}" = "v4" ] || [ "${CATEGORY}" = "v4-migrated" ]; then
    _main_loop_files="${iron_files_v4}"
elif [ "${CATEGORY}" = "compile_fail" ]; then
    # Negative corpus with flat layout: must NOT enter the build-and-run walk
    # (v4-fail only escapes it because its fixtures live in subdirs, which the
    # flat glob below misses). Handled by the negative-corpus block instead.
    _main_loop_files=""
else
    # Build a newline-delimited list from the flat glob (nullglob already set).
    for _f in "${TEST_DIR}"/*.iron; do
        _main_loop_files="${_main_loop_files}${_f}
"
    done
fi

# One fixture: build, run, classify. Prints the fixture's console lines
# and writes its verdict (PASS / FAIL / XFAIL) to RESULT_FILE, so it can
# run on its own in a worker process (see the driver below).
run_one_fixture() {
    local test_file="$1"
    local test_name expected_file compile_only expected_pass_after expect_panic_substr
    local xfail_dir build_rc build_dir build_stderr output_bin run_output run_rc actual expected
    echo FAIL > "${RESULT_FILE}"   # a worker that dies mid-way counts as a failure
    test_name=$(basename "${test_file}" .iron)
    BORROW_FLAG="$(borrow_flag "${test_file}")"
    # v4 fixtures live in §-section subdirs; derive expected_file from the sibling path.
    if [ "${CATEGORY}" = "v4" ] || [ "${CATEGORY}" = "v4-migrated" ]; then
        expected_file="$(dirname "${test_file}")/${test_name}.expected"
    else
        expected_file="${TEST_DIR}/${test_name}.expected"
    fi

    # @compile-only marker: grep the first 10 lines of the .iron source.
    # Files that opt in only need to build successfully — no binary run,
    # no output compare. Used for fixtures that require a GUI/display
    # at runtime (raylib window, audio device, …) which CI can't supply.
    compile_only=0
    if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@compile-only\b' <<< "$(head -n 10 "${test_file}")"; then
        compile_only=1
    fi

    # Extract v4 directives from first 10 lines.
    expected_pass_after=""
    expect_panic_substr=""
    if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@expected-pass-after:' <<< "$(head -n 10 "${test_file}")"; then
        expected_pass_after=$(head -n 10 "${test_file}" \
            | grep -oE '@expected-pass-after:[[:space:]]+phase-[0-9]+' \
            | head -1 | sed 's/.*phase-//')
    fi
    if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@expect-panic:' <<< "$(head -n 10 "${test_file}")"; then
        expect_panic_substr=$(head -n 10 "${test_file}" \
            | grep -E '^[[:space:]]*(--|//)[[:space:]]*@expect-panic:' \
            | head -1 | sed -E 's#^[[:space:]]*(--|//)[[:space:]]*@expect-panic:[[:space:]]*##')
    fi

    if [ ! -f "${expected_file}" ] && [ "${compile_only}" -eq 0 ] && [ -z "${expect_panic_substr}" ] && [ -z "${expected_pass_after}" ]; then
        echo "[FAIL] ${test_name} (missing .expected; add an .expected sibling or an '-- @compile-only' marker)"
        echo FAIL > "${RESULT_FILE}"
        return 0
    fi

    echo -n "[RUN ] ${test_name} ... "

    # XFAIL fast-path: fixtures pinned to a future phase are expected to fail at this phase.
    # Try build; if it fails AND directive present, count XFAIL. If it passes unexpectedly,
    # fall through to normal handling so the regular comparison runs (and likely flips PASS).
    if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
        xfail_dir="${WORK_DIR}/${test_name}_xfail_$$"
        mkdir -p "${xfail_dir}"
        set +e
        (cd "${xfail_dir}" && "${IRON_BIN}" build ${BORROW_FLAG} "${test_file}") > "${WORK_DIR}/${test_name}_xfail_$$.log" 2>&1
        build_rc=$?
        set -e
        if [ "${build_rc}" -ne 0 ]; then
            rm -rf "${xfail_dir}"
            echo "[XFAIL] (build failed; expected-pass-after: phase-${expected_pass_after})"
            echo XFAIL > "${RESULT_FILE}"
            return 0
        fi
        # Unexpected success — clean up the XFAIL dir and fall through to normal pipeline classify
        rm -rf "${xfail_dir}"
    fi

    # Build the test in a temp directory so the output binary is isolated
    build_dir="${WORK_DIR}/${test_name}"
    mkdir -p "${build_dir}"
    build_stderr="${WORK_DIR}/${test_name}_build.err"

    # Result reuse (tests/support/result_cache.sh): the build below reports
    # its key, and stops before compiling and linking when this fixture
    # already passed with that key and these inputs. Never for a fixture
    # parked behind @expected-pass-after, and only for a program whose run
    # depends on nothing but its binary.
    local rc_inputs="" rc_dir="" key_file="${WORK_DIR}/${test_name}.key"
    if [ -z "${expected_pass_after}" ] && iron_rc_enabled && iron_rc_deterministic "${test_file}"; then
        rc_inputs=$(iron_rc_inputs "run_tests.sh fixture ${CATEGORY}" \
            "file:${BASH_SOURCE[0]}" "file:${SCRIPT_DIR}/support/result_cache.sh" \
            "file:${test_file}" "file:${expected_file}" \
            "text:phase ${IRON_CURRENT_PHASE}" "text:borrow ${BORROW_FLAG}") || rc_inputs=""
        if [ -n "${rc_inputs}" ]; then
            rc_dir=$(iron_rc_dir "${rc_inputs}") || rc_dir=""
        fi
        [ -n "${rc_dir}" ] || rc_inputs=""
    fi

    # iron build derives the output name from the source file (without .iron)
    # and places it in the current directory, so we cd into build_dir first
    # IRON_TEST_BUILD_FLAGS: extra flags for every fixture build (the cross
    # compilation check passes --target=<host> so the corpus runs through
    # the runtime bundle); IRON_TEST_SKIP_IMPORTS: modules whose importers
    # are skipped (raylib has no cross bundle).
    if [ -n "${IRON_TEST_SKIP_IMPORTS:-}" ]; then
        local skip_mod
        for skip_mod in ${IRON_TEST_SKIP_IMPORTS}; do
            if grep -qE "^[[:space:]]*import[[:space:]]+${skip_mod}\b" "${test_file}"; then
                echo "[SKIP] (imports ${skip_mod})"
                echo SKIP > "${RESULT_FILE}"
                return 0
            fi
        done
    fi
    # shellcheck disable=SC2086
    if ! (cd "${build_dir}" && IRON_BUILD_KEY_FILE="${key_file}" IRON_BUILD_KEY_DIR="${rc_dir}" \
            "${IRON_BIN}" build ${BORROW_FLAG} ${IRON_TEST_BUILD_FLAGS:-} "${test_file}") 2>"${build_stderr}"; then
        echo "[FAIL] (build failed)"
        cat "${build_stderr}" >&2
        echo FAIL > "${RESULT_FILE}"
        return 0
    fi

    # The build stopped at a recorded pass: this binary already gave the
    # expected result. What is left is the --no-optimize build of a
    # regression fixture, which has its own record.
    if [ -n "${rc_dir}" ] && iron_rc_unlinked "${key_file}"; then
        iron_rc_touch "${rc_dir}" "${key_file}"
        NOOPT_RAN=0
        if [ "${compile_only}" -eq 0 ] && [ -z "${expect_panic_substr}" ]; then
            expected=$(cat "${expected_file}")
            expected="${expected%$'\n'}"
            if ! noopt_parity_check "${test_file}" "${test_name}" "${expected}" "${rc_inputs}"; then
                echo FAIL > "${RESULT_FILE}"
                return 0
            fi
        fi
        if [ "${NOOPT_RAN}" -eq 1 ]; then
            echo "[PASS] (unchanged since it last passed; --no-optimize ran)"
            echo PASS > "${RESULT_FILE}"
        else
            echo "[SAME] (unchanged since it last passed; not run)"
            echo SAME > "${RESULT_FILE}"
        fi
        return 0
    fi

    output_bin="${build_dir}/${test_name}"
    if [ ! -x "${output_bin}" ]; then
        echo "[FAIL] (binary not found at ${output_bin})"
        echo FAIL > "${RESULT_FILE}"
        return 0
    fi

    # Compile-only tests end here — we've proved the build succeeds and
    # the binary landed on disk. Running would block on a GUI/display.
    if [ "${compile_only}" -eq 1 ]; then
        echo "[PASS] (compile-only)"
        echo PASS > "${RESULT_FILE}"
        iron_rc_record "${rc_dir}" "${key_file}"
        return 0
    fi

    # @expect-panic: build, run, expect non-zero exit + stderr substring.
    if [ -n "${expect_panic_substr}" ]; then
        set +e
        run_output=$("${output_bin}" 2>&1)
        run_rc=$?
        set -e
        if [ "${run_rc}" -eq 0 ]; then
            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                echo "[XFAIL] (@expect-panic: no panic yet; expected-pass-after: phase-${expected_pass_after})"
                echo XFAIL > "${RESULT_FILE}"
            else
                echo "[FAIL] (@expect-panic: expected non-zero exit)"
                echo FAIL > "${RESULT_FILE}"
            fi
        # A here-string, not a pipe: with pipefail, `grep -q` exiting on the
        # first match can leave `echo` with SIGPIPE and fail the pipeline,
        # which reported a correct panic as missing (#228).
        elif ! grep -qF "${expect_panic_substr}" <<< "${run_output}"; then
            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                echo "[XFAIL] (@expect-panic: panic missing substring; expected-pass-after: phase-${expected_pass_after})"
                echo XFAIL > "${RESULT_FILE}"
            else
                echo "[FAIL] (@expect-panic: stderr missing '${expect_panic_substr}', exit ${run_rc})"
                printf '%s\n' "${run_output}" | head -20 >&2
                echo FAIL > "${RESULT_FILE}"
            fi
        else
            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                # A fixed gap must not stay parked behind its marker.
                echo "[FAIL] (stale XFAIL: panics as expected; remove @expected-pass-after: phase-${expected_pass_after})"
                echo FAIL > "${RESULT_FILE}"
            else
                echo "[PASS] (@expect-panic)"
                echo PASS > "${RESULT_FILE}"
                iron_rc_record "${rc_dir}" "${key_file}"
            fi
        fi
        return 0
    fi

    # Run and capture stdout+stderr
    actual=$("${output_bin}" 2>&1) || true
    if borrow_audit_failed "${actual}"; then
        return 0
    fi

    # Compare output (trim trailing newline for robustness)
    expected=$(cat "${expected_file}")
    expected="${expected%$'\n'}"

    if [ "${actual}" = "${expected}" ]; then
        if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
            # A fixed gap must not stay parked behind its marker.
            echo "[FAIL] (stale XFAIL: build and output are correct; remove @expected-pass-after: phase-${expected_pass_after})"
            echo FAIL > "${RESULT_FILE}"
        elif ! noopt_parity_check "${test_file}" "${test_name}" "${expected}" "${rc_inputs}"; then
            echo FAIL > "${RESULT_FILE}"
        else
            echo "[PASS]"
            echo PASS > "${RESULT_FILE}"
            iron_rc_record "${rc_dir}" "${key_file}"
        fi
    else
        if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
            echo "[XFAIL] (output mismatch; expected-pass-after: phase-${expected_pass_after})"
            echo "  Expected: $(echo "${expected}" | head -5)"
            echo "  Actual:   $(echo "${actual}" | head -5)"
            echo XFAIL > "${RESULT_FILE}"
        else
            echo "[FAIL]"
            echo "  Expected: $(echo "${expected}" | head -5)"
            echo "  Actual:   $(echo "${actual}" | head -5)"
            echo FAIL > "${RESULT_FILE}"
        fi
    fi
}

# Worker mode: a third argument names the single fixture to run. The
# verdict goes to IRON_TEST_RESULTS/<key>.status and the console lines to
# stdout (the driver redirects them to <key>.log and replays them in order).
if [ -n "${IRON_TEST_ONE:-}" ]; then
    RESULT_FILE="${IRON_TEST_RESULTS}/$(echo "${IRON_TEST_ONE}" | tr '/' '_').status"
    run_one_fixture "${IRON_TEST_ONE}"
    exit 0
fi

# Driver: the fixture builds are independent, so they run on a worker
# pool sized to the core count (IRON_TEST_JOBS overrides; 1 runs them
# inline). Output is replayed in corpus order once every worker is done,
# so the report reads exactly as the serial one did.
# Half the available cores: ctest runs several of these runners side by side
# (-j4 in CI) next to the optimizer parity oracle. detect_test_jobs also
# accounts for container CPU quotas that nproc does not report.
JOBS="$(detect_test_jobs)"
RESULTS_DIR="${WORK_DIR}/results"
mkdir -p "${RESULTS_DIR}"
_ordered_files=""
_shard_number=1
_shard_count=1
if [ -n "${IRON_TEST_SHARD:-}" ]; then
    if [[ ! "${IRON_TEST_SHARD}" =~ ^[1-9][0-9]*/[1-9][0-9]*$ ]]; then
        echo "invalid IRON_TEST_SHARD: ${IRON_TEST_SHARD}" >&2
        exit 2
    fi
    _shard_number=${IRON_TEST_SHARD%/*}
    _shard_count=${IRON_TEST_SHARD#*/}
    if [ "${_shard_number}" -gt "${_shard_count}" ]; then
        echo "invalid IRON_TEST_SHARD: ${IRON_TEST_SHARD}" >&2
        exit 2
    fi
    echo "Shard: ${_shard_number}/${_shard_count}"
fi
# A sample of the corpus (IRON_TEST_SAMPLE=N, the quick subset of #1730):
# of the fixtures of each directory, in order, the first and every Nth
# after it, so every directory is in the sample however small it is.
# IRON_TEST_SAMPLE_PINS names a file of fixtures that are in the sample
# whatever their position (paths under the corpus directory, one per line,
# `#` starts a comment); a pinned fixture that does not exist is an error.
# The shards below divide the sample, not the corpus.
if [ -n "${IRON_TEST_SAMPLE:-}" ]; then
    if [[ ! "${IRON_TEST_SAMPLE}" =~ ^[1-9][0-9]*$ ]]; then
        echo "invalid IRON_TEST_SAMPLE: ${IRON_TEST_SAMPLE}" >&2
        exit 2
    fi
    _sample_pins="${IRON_TEST_SAMPLE_PINS:-}"
    if [ -n "${_sample_pins}" ] && [ ! -r "${_sample_pins}" ]; then
        echo "IRON_TEST_SAMPLE_PINS: cannot read ${_sample_pins}" >&2
        exit 2
    fi
    _main_loop_files=$(printf '%s\n' "${_main_loop_files}" \
        | awk -v n="${IRON_TEST_SAMPLE}" -v pins="${_sample_pins}" -v root="${TEST_DIR}/" '
            BEGIN {
                if (pins != "") {
                    while ((getline line < pins) > 0) {
                        sub(/#.*$/, "", line)
                        gsub(/^[ \t]+|[ \t]+$/, "", line)
                        if (line != "") pinned[root line] = 1
                    }
                }
            }
            /./ {
                dir = $0
                sub(/\/[^\/]*$/, "", dir)
                position = count[dir]++
                if ($0 in pinned) { found[$0] = 1; print; next }
                if (position % n == 0) print
            }
            END {
                missing = 0
                for (path in pinned) {
                    if (!(path in found)) {
                        print "IRON_TEST_SAMPLE_PINS: no such fixture: " path > "/dev/stderr"
                        missing = 1
                    }
                }
                exit missing ? 2 : 0
            }') || exit 2
    echo "Sample: 1 in ${IRON_TEST_SAMPLE} of each directory"
fi
_fixture_index=0
for test_file in ${_main_loop_files}; do
    [ -f "${test_file}" ] || continue
    if [ $((_fixture_index % _shard_count + 1)) -eq "${_shard_number}" ]; then
        _ordered_files="${_ordered_files}${test_file}
"
    fi
    _fixture_index=$((_fixture_index + 1))
done
if [ "${IRON_TEST_LIST_ONLY:-0}" = 1 ]; then
    for test_file in ${_ordered_files}; do
        echo "FIXTURE ${test_file}"
    done
    exit 0
fi
if [ -n "${_ordered_files}" ] && [ "${JOBS}" -gt 1 ]; then
    # A worker can still exit before it writes its final verdict (for example,
    # if a shell command outside a guarded build/run path fails). Do not let
    # `set -e` stop at xargs: replay every worker log and status below so the
    # actual fixture and the aggregate summary are visible.
    set +e
    printf '%s' "${_ordered_files}" \
        | IRON_TEST_RESULTS="${RESULTS_DIR}" IRON_TEST_CATEGORY="${CATEGORY}" \
          IRON_TEST_BIN="${IRON_BIN}" \
          xargs -P "${JOBS}" -n 1 sh -c 'IRON_TEST_ONE="$1" bash "$0" "${IRON_TEST_CATEGORY}" "${IRON_TEST_BIN}" > "${IRON_TEST_RESULTS}/$(echo "$1" | tr / _).log" 2>&1' "${BASH_SOURCE[0]}"
    _worker_pool_rc=$?
    set -e
fi
for test_file in ${_ordered_files}; do
    TOTAL=$((TOTAL + 1))
    _key="$(echo "${test_file}" | tr '/' '_')"
    RESULT_FILE="${RESULTS_DIR}/${_key}.status"
    if [ "${JOBS}" -gt 1 ]; then
        [ -f "${RESULTS_DIR}/${_key}.log" ] && cat "${RESULTS_DIR}/${_key}.log"
    else
        run_one_fixture "${test_file}"
    fi
    case "$(cat "${RESULT_FILE}" 2>/dev/null)" in
        PASS)  PASS=$((PASS + 1)) ;;
        SAME)  UNCHANGED=$((UNCHANGED + 1)) ;;   # passed before with the same inputs; not run
        XFAIL) XFAIL=$((XFAIL + 1)) ;;
        SKIP)  XFAIL=$((XFAIL + 1)) ;;   # skipped on request (IRON_TEST_SKIP_IMPORTS)
        *)     [ -f "${RESULT_FILE}" ] || echo "[FAIL] $(basename "${test_file}" .iron) (worker produced no verdict)"
               FAIL=$((FAIL + 1)) ;;
    esac
done

# Negative corpora: build MUST fail + stderr MUST contain .expected substring.
# v4-fail uses §-section subdirs; compile_fail is flat — the recursive find
# below handles both.
if [ "${CATEGORY}" = "v4-fail" ] || [ "${CATEGORY}" = "compile_fail" ]; then
    # A witness/ directory holds the runnable programs that confirm the
    # traps beside it (iron check --emit-witness); borrow_witness.py runs them.
    for test_file in $(find "${TEST_DIR}" -type f -name '*.iron' -not -path '*/witness/*' | sort); do
        TOTAL=$((TOTAL + 1))
        rel_path="${test_file#${TEST_DIR}/}"
        echo -n "[RUN ] ${rel_path} ... "

        expected_file="${test_file%.iron}.expected"
        if [ ! -f "${expected_file}" ]; then
            echo "[FAIL] (no .expected substring file)"
            FAIL=$((FAIL + 1))
            continue
        fi

        # Re-extract @expected-pass-after for XFAIL handling
        expected_pass_after=""
        if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@expected-pass-after:' <<< "$(head -n 10 "${test_file}")"; then
            expected_pass_after=$(head -n 10 "${test_file}" \
                | grep -oE '@expected-pass-after:[[:space:]]+phase-[0-9]+' \
                | head -1 | sed 's/.*phase-//')
        fi

        build_log="${WORK_DIR}/$(basename "${test_file}" .iron)_$$.log"
        set +e
        # A fixture whose header says `@multi-file` holds several files
        # under `@file:` comments: those are markers in multi-file test mode
        # only (IRON_MULTI_FILE_TEST=1), and plain comments otherwise.
        multi_file_mode=0
        if grep -qE '^[[:space:]]*--[[:space:]]*@multi-file' <<< "$(head -n 10 "${test_file}")"; then
            multi_file_mode=1
        fi
        BORROW_FLAG="$(borrow_flag "${test_file}")"
        # shellcheck disable=SC2086
        (cd "${WORK_DIR}" && IRON_MULTI_FILE_TEST="${multi_file_mode}" "${IRON_BIN}" check ${BORROW_FLAG} "${test_file}") > "${build_log}" 2>&1
        build_rc=$?
        set -e

        # Negative test: build/check MUST fail — with two carve-outs where
        # `check` legitimately exits 0:
        #   1. Warning-only negatives (.expected pins a W-code, e.g. W0605):
        #      the contract is the diagnostic text, not a non-zero exit.
        #   2. Runtime-panic negatives (@expect-panic header, e.g. arena_oom):
        #      the program is compile-valid by design; build + run it and
        #      require an abort whose output carries the .expected substring.
        if [ "${build_rc}" -eq 0 ]; then
            expected_substr=$(cat "${expected_file}")
            expected_substr="${expected_substr%$'\n'}"

            # Carve-out 1: warning-only negative.
            case "${expected_substr}" in
                W[0-9][0-9][0-9][0-9]*|warning\[*)
                    if grep -qF "${expected_substr}" "${build_log}"; then
                        echo "[PASS] (warning-only negative)"
                        PASS=$((PASS + 1))
                        continue
                    fi
                    ;;
            esac

            # Carve-out 2: runtime-panic negative.
            expect_panic_neg=""
            if grep -qE '^[[:space:]]*(--|//)[[:space:]]*@expect-panic:' <<< "$(head -n 10 "${test_file}")"; then
                expect_panic_neg=1
            fi
            if [ -n "${expect_panic_neg}" ]; then
                run_dir="${WORK_DIR}/$(basename "${test_file}" .iron)_run_$$"
                mkdir -p "${run_dir}"
                run_log="${run_dir}/run.log"
                set +e
                (cd "${run_dir}" && "${IRON_BIN}" build ${BORROW_FLAG} -o "${run_dir}/b" "${test_file}") > "${run_log}" 2>&1
                build2_rc=$?
                run_rc=1
                if [ "${build2_rc}" -eq 0 ]; then
                    # Command substitution keeps bash from printing the
                    # "Aborted" job message the panic abort would trigger.
                    run_output=$("${run_dir}/b" 2>&1)
                    run_rc=$?
                    printf '%s\n' "${run_output}" >> "${run_log}"
                fi
                set -e
                if [ "${build2_rc}" -eq 0 ] && [ "${run_rc}" -ne 0 ] && grep -qF "${expected_substr}" "${run_log}"; then
                    echo "[PASS] (runtime-panic negative)"
                    PASS=$((PASS + 1))
                    rm -rf "${run_dir}"
                    continue
                fi
                rm -rf "${run_dir}"
                if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                    echo "[XFAIL] (panic missing or substring absent; expected-pass-after: phase-${expected_pass_after})"
                    XFAIL=$((XFAIL + 1))
                else
                    echo "[FAIL] (expected runtime panic with substring: ${expected_substr})"
                    FAIL=$((FAIL + 1))
                fi
                continue
            fi

            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                echo "[XFAIL] (build unexpectedly passed; expected-pass-after: phase-${expected_pass_after})"
                XFAIL=$((XFAIL + 1))
            else
                echo "[FAIL] (expected build to fail; exit 0)"
                FAIL=$((FAIL + 1))
            fi
            continue
        fi

        # Build failed. Check substring.
        expected_substr=$(cat "${expected_file}")
        expected_substr="${expected_substr%$'\n'}"
        # A fixture that does not parse proves nothing about the rule it
        # targets: a syntax error must be the expected diagnostic itself.
        stray_syntax=""
        first_syntax=$(grep -m1 -E '^error\[E0(002|101|102)\]' "${build_log}" || true)
        if [ -n "${first_syntax}" ] && ! grep -qF "${expected_substr}" <<< "${first_syntax}"; then
            stray_syntax="${first_syntax}"
        fi
        if grep -qF "${expected_substr}" "${build_log}" && [ -n "${stray_syntax}" ]; then
            echo "[FAIL] (fixture has an unrelated syntax error: ${stray_syntax})"
            FAIL=$((FAIL + 1))
        elif grep -qF "${expected_substr}" "${build_log}"; then
            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                echo "[FAIL] (stale XFAIL: rejected as expected; remove @expected-pass-after: phase-${expected_pass_after})"
                FAIL=$((FAIL + 1))
            else
                echo "[PASS]"
                PASS=$((PASS + 1))
            fi
        else
            if [ -n "${expected_pass_after}" ] && classify_xfail "${expected_pass_after}"; then
                echo "[XFAIL] (substring mismatch; expected-pass-after: phase-${expected_pass_after})"
                XFAIL=$((XFAIL + 1))
            else
                echo "[FAIL] (stderr missing substring: ${expected_substr})"
                FAIL=$((FAIL + 1))
            fi
        fi
    done

    echo ""
    echo "=== Summary ==="
    echo "PASS=${PASS} FAIL=${FAIL} XFAIL=${XFAIL} TOTAL=${TOTAL}"
    if [ "${FAIL}" -gt 0 ]; then exit 1; fi
    exit 0
fi

# Phase 95 PIN: directory-shaped iron.toml-rooted fixtures under
# tests/integration/pin_*/. Three cases lock the satisfied / mismatch /
# absent paths of the version-pin check (PIN-01..04 + TEST-04).
#
#   pin_satisfied/  iron = ">= 0.1.0" -> build + run + stdout-compare
#   pin_mismatch/   iron = ">= 99.0.0" -> iron build MUST exit non-zero;
#                   stderr MUST contain the substring in
#                   expected_stderr_substring (TEST-04 lock); target/
#                   MUST NOT have been created (fail-fast invariant).
#   pin_too_new/    iron = "< 1.0.0" -> same as pin_mismatch; the message
#                   must not suggest installing the current version.
#   pin_absent/     no iron field -> build + run + stdout-compare
# Any pin_* case with an expected_stderr_substring file is a mismatch case.
if [ "${CATEGORY}" = "integration" ]; then
    for case_dir in "${TEST_DIR}"/pin_*/; do
        [ -d "${case_dir}" ] || continue
        [ -f "${case_dir}iron.toml" ] || continue
        case_name="$(basename "${case_dir%/}")"
        TOTAL=$((TOTAL + 1))
        echo -n "[RUN ] ${case_name} ... "

        build_log="${WORK_DIR}/${case_name}_build.log"
        set +e
        (cd "${case_dir}" && rm -rf target && "${IRON_BIN}" build) > "${build_log}" 2>&1
        build_rc=$?
        set -e

        if [ -f "${case_dir}expected_stderr_substring" ]; then
            if [ "${build_rc}" -eq 0 ]; then
                echo "[FAIL] (expected build to fail; exit 0)"
                cat "${build_log}" >&2
                FAIL=$((FAIL + 1))
                continue
            fi
            expected_substr=$(cat "${case_dir}expected_stderr_substring")
            if ! grep -qF "${expected_substr}" "${build_log}"; then
                echo "[FAIL] (stderr missing locked substring: ${expected_substr})"
                cat "${build_log}" >&2
                FAIL=$((FAIL + 1))
                continue
            fi
            # Fail-fast invariant: target/ MUST NOT have been created.
            if [ -d "${case_dir}target" ]; then
                echo "[FAIL] (fail-fast violated: target/ created on mismatch)"
                FAIL=$((FAIL + 1))
                continue
            fi
            echo "[PASS]"
            PASS=$((PASS + 1))
            continue
        fi

        # pin_satisfied / pin_absent: build + run + stdout-compare.
        if [ "${build_rc}" -ne 0 ]; then
            echo "[FAIL] (build exited ${build_rc})"
            cat "${build_log}" >&2
            FAIL=$((FAIL + 1))
            continue
        fi
        bin="${case_dir}target/${case_name}"
        if [ ! -x "${bin}" ]; then
            echo "[FAIL] (binary not produced at ${bin})"
            FAIL=$((FAIL + 1))
            continue
        fi
        actual=$("${bin}" 2>&1) || true
        expected=$(cat "${case_dir}expected")
        expected="${expected%$'\n'}"
        if [ "${actual}" = "${expected}" ]; then
            # Clean up so the next run exercises a fresh build.
            rm -rf "${case_dir}target"
            echo "[PASS]"
            PASS=$((PASS + 1))
        else
            echo "[FAIL]"
            echo "  Expected: ${expected}"
            echo "  Actual:   ${actual}"
            FAIL=$((FAIL + 1))
        fi
    done
fi

# Phase 94 LIB-03 lib_init_smoke: end-to-end iron init --lib + iron build
# + nm + ar t + iron run rejection check. Mirrors the Phase 92 install-smoke
# pattern (.github/workflows/install-smoke.yml). Wired into the integration
# suite so the full TEST-03 surface (init template + archive emit + run
# rejection) is exercised on every run, not only in CI.
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/lib_init_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] lib_init_smoke ... "
    smoke_log="${WORK_DIR}/lib_init_smoke.log"
    set +e
    "${TEST_DIR}/lib_init_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'lib_init_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

# Phase 96 TEST-06 run_cwd_clean_smoke: assert iron run produces no
# stray binaries in cwd or the package root for both the direct-source
# (RUN-01) and inside-package (RUN-02) paths. Mirrors the Phase 94
# lib_init_smoke handler shape.
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/run_cwd_clean_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] run_cwd_clean_smoke ... "
    smoke_log="${WORK_DIR}/run_cwd_clean_smoke.log"
    set +e
    "${TEST_DIR}/run_cwd_clean_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'run_cwd_clean_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

# project_diag_smoke: multi-file packages report errors at the real file and
# line, and non-pub declarations are private to their file.
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/project_diag_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] project_diag_smoke ... "
    smoke_log="${WORK_DIR}/project_diag_smoke.log"
    set +e
    "${TEST_DIR}/project_diag_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'project_diag_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

# toolchain_smoke: the pinned toolchain lookup (IRON_TOOLCHAIN override,
# per-user bundle, manifest version check, --version report).
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/toolchain_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] toolchain_smoke ... "
    smoke_log="${WORK_DIR}/toolchain_smoke.log"
    set +e
    "${TEST_DIR}/toolchain_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'toolchain_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

# cli_args_smoke: unknown flags error in any position, ironc help omits
# init, run -o keeps the binary, iron init <name> scaffolds <name>/.
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/cli_args_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] cli_args_smoke ... "
    smoke_log="${WORK_DIR}/cli_args_smoke.log"
    set +e
    "${TEST_DIR}/cli_args_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'cli_args_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

# Phase 97 TEST-05 help_no_side_effects_smoke: assert iron/ironc
# <sub> --help invocations exit 0, produce non-empty stdout, and
# leave zero side effects in cwd. Mirrors the Phase 96 run_cwd_clean
# handler shape (set+e wrap, dual-check on exit code + OK marker).
if [ "${CATEGORY}" = "integration" ] && [ -x "${TEST_DIR}/help_no_side_effects_smoke.sh" ]; then
    TOTAL=$((TOTAL + 1))
    echo -n "[RUN ] help_no_side_effects_smoke ... "
    smoke_log="${WORK_DIR}/help_no_side_effects_smoke.log"
    set +e
    "${TEST_DIR}/help_no_side_effects_smoke.sh" "${IRON_BIN}" > "${smoke_log}" 2>&1
    smoke_rc=$?
    set -e
    if [ "${smoke_rc}" -eq 0 ] && grep -q 'help_no_side_effects_smoke OK' "${smoke_log}"; then
        echo "[PASS]"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] (exit ${smoke_rc})"
        cat "${smoke_log}" >&2
        FAIL=$((FAIL + 1))
    fi
fi

echo ""
echo "=== Summary ==="
echo "PASS=${PASS} FAIL=${FAIL} XFAIL=${XFAIL} TOTAL=${TOTAL}"
# Fixtures skipped as unchanged are in TOTAL and in no other count.
if [ "${UNCHANGED}" -gt 0 ]; then
    echo "UNCHANGED=${UNCHANGED} (passed before with the same generated C and inputs; not run. IRON_TEST_NO_RESULT_CACHE=1 runs them)"
fi
if [ "${FAIL}" -gt 0 ]; then
    exit 1
fi
