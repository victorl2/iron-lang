#!/usr/bin/env bash
# Phase 7 Plan 07-01 Task 01 (HARD-14, D-02) -- CTest invariant: a
# deliberate SIGSEGV delivered to a running `ironls` produces a
# 3-section crash dump at $XDG_STATE_HOME/iron-lsp/crashes/.
#
# Usage: test_crash_dump_written.sh <path/to/ironls>
#
# Exit codes:
#   0  - dump file exists with all 3 === sections + IRON_VERSION_FULL
#   1  - dump missing or malformed
#   2  - harness error (ironls failed to start, etc.)

set -euo pipefail

IRONLS="${1:-}"
if [[ -z "$IRONLS" || ! -x "$IRONLS" ]]; then
    echo "FAIL: ironls binary missing or not executable: '$IRONLS'" >&2
    exit 2
fi

TMPDIR="$(mktemp -d)"
IRONLS_PID=
cleanup() {
    if [[ -n "${IRONLS_PID:-}" ]]; then
        kill "$IRONLS_PID" 2>/dev/null || true
        wait "$IRONLS_PID" 2>/dev/null || true
    fi
    rm -rf "$TMPDIR"
}
trap cleanup EXIT
export XDG_STATE_HOME="$TMPDIR"
ulimit -c 0

# Keep stdin open without a second process or a race with EOF.
mkfifo "$TMPDIR/in"
exec 3<>"$TMPDIR/in"
"$IRONLS" --log-level=DEBUG <&3 > "$TMPDIR/out.txt" 2>&1 &
IRONLS_PID=$!

# main installs the signal handlers before logging startup. The directory
# itself can exist before the handlers have been installed.
LOG="$TMPDIR/iron-lsp/server-$IRONLS_PID.log"
until grep -q '"event":"startup"' "$LOG" 2>/dev/null; do
    if ! kill -0 "$IRONLS_PID" 2>/dev/null; then
        echo "FAIL: ironls did not log startup" >&2
        cat "$TMPDIR/out.txt" >&2
        exit 2
    fi
    sleep 0.05
done

kill -SEGV "$IRONLS_PID"
wait "$IRONLS_PID" 2>/dev/null || true
IRONLS_PID=

# Find the .dmp file.
DMP="$(find "$TMPDIR/iron-lsp/crashes" -name '*.dmp' -type f | head -n1)"
if [[ -z "$DMP" ]]; then
    echo "FAIL: no .dmp file produced under $TMPDIR/iron-lsp/crashes/" >&2
    ls -la "$TMPDIR/iron-lsp/crashes" >&2 || true
    exit 1
fi

# Verify the three === sections are present.
MISSING=()
grep -q '=== BACKTRACE ===' "$DMP"           || MISSING+=("BACKTRACE")
grep -q '=== IN-FLIGHT REQUESTS ===' "$DMP"  || MISSING+=("IN-FLIGHT REQUESTS")
grep -q '=== DOCUMENT STATE ===' "$DMP"      || MISSING+=("DOCUMENT STATE")
grep -q 'IRON_VERSION_FULL='    "$DMP"       || MISSING+=("IRON_VERSION_FULL")

if [[ ${#MISSING[@]} -gt 0 ]]; then
    echo "FAIL: dump missing required sections: ${MISSING[*]}" >&2
    echo "--- dump contents ---" >&2
    cat "$DMP" >&2
    echo "--- end dump ---" >&2
    exit 1
fi

echo "PASS: $DMP"
exit 0
