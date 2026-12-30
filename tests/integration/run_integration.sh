#!/bin/bash
# run_integration.sh - Integration test runner for the Iron compiler.
#
# For each .iron file with a corresponding .expected file:
#   1. Compiles the .iron file to a native binary using "iron build"
#   2. Runs the resulting binary and captures stdout
#   3. Compares output to the .expected file
#   4. Reports PASS/FAIL
#
# Usage: ./run_integration.sh [path/to/iron]
#   iron binary defaults to ./build/iron (relative to project root)
#
# Exit-code policy (Phase 66 REG-01):
# - Exit 0: all tests passed.
# - Exit 1 via FAIL counter: one or more tests failed but no crashes.
# - Exit 1 via "ironc crashed": a signal-level exit from ironc (>= 128)
#   is reported distinctly and fails the script immediately without
#   incrementing the FAIL counter. This prevents the Phase 65/66 motivating
#   incident where a SIGSEGV in ironc (find_first_last fixture, exit 139)
#   was reported as "benchmark compilation failed" and hid for months.
#   do not swallow SIGSEGV as test-failed noise.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IRON_BIN_ARG="${1:-${SCRIPT_DIR}/../../build/iron}"

# Resolve to absolute path so it works after cd
IRON_BIN="$(cd "$(dirname "${IRON_BIN_ARG}")" && pwd)/$(basename "${IRON_BIN_ARG}")"

if [ ! -x "${IRON_BIN}" ]; then
    echo "error: iron binary not found or not executable: ${IRON_BIN}" >&2
    exit 1
fi

PASS=0
FAIL=0
TOTAL=0

echo "=== Iron Integration Tests ==="
echo "Using: ${IRON_BIN}"
echo ""

# The borrow audit (docs/dev/BORROW-CHECK.md, "Run-time checks as an
# oracle"): a run-time check that fires in verified code is a checker bug.
export IRON_BORROW_AUDIT="${IRON_BORROW_AUDIT:-1}"

# A fixture the borrow checker refuses on purpose is built without it.
# shellcheck source=tests/support/borrow_mode.sh
. "${SCRIPT_DIR}/../support/borrow_mode.sh"

# Create a per-run temp directory for compiled binaries
WORK_DIR=$(mktemp -d /tmp/iron_integration_XXXXXX)
trap 'rm -rf "${WORK_DIR}"' EXIT

for test_file in "${SCRIPT_DIR}"/*.iron; do
    # The flat corpus is the landing pad for fuzz-crash regression fixtures
    # (scripts/fuzz_crash_to_fixture.sh); it is legitimately empty until one
    # lands. Say so explicitly instead of printing a summary that reads like
    # coverage — an unexpanded glob means zero fixtures, not zero failures.
    if [ ! -f "${test_file}" ]; then
        echo "NOTE: no flat fixtures in tests/integration/ (fuzz-crash regression corpus is empty); nothing to run."
        break
    fi
    test_name=$(basename "${test_file}" .iron)
    expected_file="${SCRIPT_DIR}/${test_name}.expected"
    TOTAL=$((TOTAL + 1))

    if [ ! -f "${expected_file}" ]; then
        echo "[SKIP] ${test_name} (no .expected file)"
        continue
    fi

    echo -n "[RUN ] ${test_name} ... "

    # Build the test in a temp directory so the output binary is isolated
    build_dir="${WORK_DIR}/${test_name}"
    mkdir -p "${build_dir}"
    build_stderr="${WORK_DIR}/${test_name}_build.err"

    borrow=$(borrow_flag "${test_file}")

    # iron build derives the output name from the source file (without .iron)
    # and places it in the current directory, so we cd into build_dir first.
    #
    # CRITICAL anti-pattern prevention (Phase 66 REG-01): do not swallow
    # SIGSEGV (exit code 139) or other crash signals as generic "test failed"
    # noise. The Phase 65/66 motivating incident was that the Benchmark
    # workflow reported "find_first_last: Iron compilation failed" for a
    # SIGSEGV in ironc, hiding the crash for months. Exit codes >= 128
    # indicate a signal; treat those as a hard CI failure that cannot be
    # explained away as a per-fixture issue.
    set +e
    (cd "${build_dir}" && "${IRON_BIN}" build ${borrow} "${test_file}") 2>"${build_stderr}"
    ironc_exit=$?
    set -e

    if [ "${ironc_exit}" -ge 128 ]; then
        # Signal-level exit: ironc crashed (SIGSEGV=139, SIGABRT=134, etc.).
        # Do not count this as a per-fixture failure — abort the whole script
        # so CI logs make it unambiguous that ironc crashed. This is the
        # exact failure mode that hid find_first_last for months before
        # Phase 66; the pre-Phase 66 runner would have reported this as
        # "build failed" noise.
        echo ""
        echo "[CRASH] ironc crashed on fixture ${test_name} (exit=${ironc_exit})" >&2
        echo "        Signal-level exit code — ironc hit a SIGSEGV or SIGABRT." >&2
        echo "        This is NOT a test failure; it is a compiler crash that" >&2
        echo "        the pre-Phase 66 CI would have swallowed as 'build failed'." >&2
        echo "        do not swallow SIGSEGV as test-failed noise (find_first_last)." >&2
        echo "        Stderr from ironc follows:" >&2
        cat "${build_stderr}" >&2
        exit 1
    fi

    if [ "${ironc_exit}" -ne 0 ]; then
        # Normal non-zero exit: ironc emitted a compile error and terminated
        # cleanly. Count it as a per-fixture build failure and continue.
        echo "[FAIL] (build failed, exit=${ironc_exit})"
        cat "${build_stderr}" >&2
        FAIL=$((FAIL + 1))
        continue
    fi

    output_bin="${build_dir}/${test_name}"
    if [ ! -x "${output_bin}" ]; then
        echo "[FAIL] (binary not found at ${output_bin})"
        FAIL=$((FAIL + 1))
        continue
    fi

    # Run and capture stdout+stderr
    actual=$("${output_bin}" 2>&1) || true
    if grep -qF "borrow audit:" <<< "${actual}"; then
        echo "[FAIL] (borrow audit: a run-time check stopped verified code: a checker bug)"
        printf '%s\n' "${actual}" | tail -8
        FAIL=$((FAIL + 1))
        continue
    fi

    # Compare output (trim trailing newline for robustness)
    expected=$(cat "${expected_file}")
    # Strip trailing newline from expected for comparison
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

echo ""
echo "Results: ${PASS} passed, ${FAIL} failed, ${TOTAL} total"

if [ "${FAIL}" -gt 0 ]; then
    exit 1
fi
