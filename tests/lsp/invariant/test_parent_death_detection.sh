#!/usr/bin/env bash
# Phase 7 Plan 07-01 Task 02 (HARD-20, D-08) -- CTest invariant: when
# the editor parent dies, `ironls` exits via the prctl PR_SET_PDEATHSIG
# path on Linux (kqueue on macOS).
#
# The test passes when ironls exits after its parent died, however long
# that takes on this machine. The 5 s limit of HARD-20 is a performance
# limit and is applied only with IRON_PERF_ASSERT=1.
#
# Usage: test_parent_death_detection.sh <path/to/ironls>
#
# Exit codes:
#   0  - ironls exited after its parent died
#   1  - hung: ironls still running at the hang deadline, or (only with
#        IRON_PERF_ASSERT=1) it took longer than 5 s to exit
#   2  - harness error

set -euo pipefail

IRONLS="${1:-}"
if [[ -z "$IRONLS" || ! -x "$IRONLS" ]]; then
    echo "FAIL: ironls binary missing or not executable: '$IRONLS'" >&2
    exit 2
fi

# A deadline only catches a hang; nothing passes or fails by it otherwise.
# It bounds the whole test (SECONDS counts from here).
HANG_S=120
SECONDS=0

TMPDIR="$(mktemp -d)"
HOLDER_PID=""
P1_PID=""
IRONLS_PID=""
cleanup() {
    [[ -n "$IRONLS_PID" ]] && kill -KILL "$IRONLS_PID" 2>/dev/null || true
    [[ -n "$P1_PID" ]] && kill -KILL "$P1_PID" 2>/dev/null || true
    [[ -n "$HOLDER_PID" ]] && kill "$HOLDER_PID" 2>/dev/null || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT
mkdir -p "$TMPDIR/iron-lsp"
export XDG_STATE_HOME="$TMPDIR"

# The test design:
#   - This script (S) starts a child script (P1, the "fake editor").
#   - P1 spawns ironls as a direct child, records its pid and blocks
#     until S tells it to exit.
#   - S waits until ironls has installed its parent watch, then lets P1
#     exit. The kernel delivers SIGTERM to ironls (PR_SET_PDEATHSIG).
#   - S waits for ironls to be gone.
#
# ironls reads its stdin from a FIFO whose writer is held by a child of
# S, not by P1, so the stdin stays open when P1 dies. With a stdin that
# reaches end of file ironls would exit on its own and the test would
# pass without any parent watch.
STDIN_FIFO="$TMPDIR/stdin"
GO_FIFO="$TMPDIR/go"
PID_FILE="$TMPDIR/ironls_pid"
mkfifo "$STDIN_FIFO" "$GO_FIFO"
tail -f /dev/null > "$STDIN_FIFO" &
HOLDER_PID=$!

bash -c "
    '$IRONLS' --log-level=DEBUG > /dev/null 2>&1 < '$STDIN_FIFO' &
    echo \$! > '$PID_FILE.tmp'
    mv '$PID_FILE.tmp' '$PID_FILE'
    # Block until S writes the go line, then exit and orphan ironls.
    read -r _ < '$GO_FIFO'
    exit 0
" &
P1_PID=$!

# True while the process exists and is not a zombie. ironls is not a
# child of S, so S cannot wait for it; and where nothing reaps orphans
# a dead ironls stays in the process table as a zombie.
ironls_running() {
    local state
    state="$(awk '{print $3}' "/proc/$IRONLS_PID/stat" 2>/dev/null)" || return 1
    [[ -n "$state" && "$state" != "Z" ]]
}

until [[ -f "$PID_FILE" ]]; do
    if (( SECONDS >= HANG_S )); then
        echo "FAIL: hung: the fake editor wrote no ironls pid (${HANG_S}s deadline)" >&2
        exit 2
    fi
    sleep 0.05
done
IRONLS_PID="$(cat "$PID_FILE")"
if [[ -z "$IRONLS_PID" ]]; then
    echo "FAIL: pid file was empty" >&2
    exit 2
fi

# main() logs "startup", installs the parent watch, then logs
# "rss-cap-init"; each log line is flushed. Once "rss-cap-init" is in
# the log the watch is installed, so the death of P1 below is seen by
# the watch itself and not by the check ironls makes while installing it.
LOG="$TMPDIR/iron-lsp/server-$IRONLS_PID.log"
until grep -q '"event":"rss-cap-init"' "$LOG" 2>/dev/null; do
    if ! ironls_running; then
        echo "FAIL: ironls (pid=$IRONLS_PID) exited before its parent died" >&2
        cat "$LOG" >&2 2>/dev/null || true
        exit 1
    fi
    if (( SECONDS >= HANG_S )); then
        echo "FAIL: hung: ironls (pid=$IRONLS_PID) did not log rss-cap-init (${HANG_S}s deadline)" >&2
        cat "$LOG" >&2 2>/dev/null || true
        exit 1
    fi
    sleep 0.05
done

# With its stdin held open, ironls must still be running here.
if ! ironls_running; then
    echo "FAIL: ironls (pid=$IRONLS_PID) exited while its parent was alive" >&2
    exit 1
fi

# Let P1 exit, and wait until it has: its death is what ironls watches.
echo go > "$GO_FIFO"
wait "$P1_PID" 2>/dev/null || true
P1_PID=""
T0_NS="$(date +%s%N)"

while ironls_running; do
    if (( SECONDS >= HANG_S )); then
        echo "FAIL: hung: ironls (pid=$IRONLS_PID) still running after its parent died (${HANG_S}s deadline)" >&2
        exit 1
    fi
    sleep 0.05
done
ELAPSED_MS=$(( ($(date +%s%N) - T0_NS) / 1000000 ))
IRONLS_PID=""

# HARD-20 asks for an exit within 5 s. That depends on the machine, so
# it is checked only on request (CTest label perf-manual).
if [[ "${IRON_PERF_ASSERT:-}" == "1" ]] && (( ELAPSED_MS > 5000 )); then
    echo "FAIL: ironls took ${ELAPSED_MS}ms to exit (threshold: 5000ms)" >&2
    exit 1
fi

echo "PASS: ironls exited ${ELAPSED_MS}ms after parent death"
exit 0
