#!/usr/bin/env bash
# Phase 7 Plan 07-02 Task 01 (HARD-15, D-03) -- CTest invariant: running
# `ironls` with IRON_LSP_RSS_CAP_BYTES=65536 (64 KiB, tiny cap that any
# real LSP allocation will exceed almost immediately) trips the cap
# inside the 5-second sampling window and exits with code exactly 42.
#
# The test does NOT even need to send LSP traffic: the server's own
# initialize-path allocations (stb_ds maps, arena blocks, yyjson
# allocator pools) push RSS well above 64 KiB within the first
# sampling interval.
#
# Usage: test_rss_cap_trips_exit_42.sh <path/to/ironls>
#
# Exit codes:
#   0  - ironls exited with code 42; marker file present
#   1  - wrong exit code, no marker file, or hung (ironls still running
#        at the hang deadline)
#   2  - harness error (ironls binary missing, fifo failure, etc.)

set -euo pipefail

IRONLS="${1:-}"
if [[ -z "$IRONLS" || ! -x "$IRONLS" ]]; then
    echo "FAIL: ironls binary missing or not executable: '$IRONLS'" >&2
    exit 2
fi

TMPDIR="$(mktemp -d)"
HOLDER_PID=""
IRONLS_PID=""
cleanup() {
    [[ -n "$IRONLS_PID" ]] && kill -KILL "$IRONLS_PID" 2>/dev/null || true
    [[ -n "$HOLDER_PID" ]] && kill "$HOLDER_PID" 2>/dev/null || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT
mkdir -p "$TMPDIR/iron-lsp"
export XDG_STATE_HOME="$TMPDIR"

# Tiny cap: 64 KiB. The process will exceed this during normal startup.
export IRON_LSP_RSS_CAP_BYTES=65536

# Keep a FIFO open on stdin so ironls's reader thread doesn't hit EOF
# before the sampler thread's first 5-second tick. (See
# test_crash_dump_written.sh for the same idiom.) The holder never exits
# on its own, so however long ironls takes it never sees EOF; the trap
# kills the holder. Its open of the FIFO completes when ironls opens the
# other end, so no delay is needed between the two.
FIFO="$TMPDIR/in"
mkfifo "$FIFO"
tail -f /dev/null > "$FIFO" &
HOLDER_PID=$!

"$IRONLS" --log-level=INFO < "$FIFO" > "$TMPDIR/out.txt" 2> "$TMPDIR/err.txt" &
IRONLS_PID=$!

# Poll for exit (the sampler first sleeps 5s, then checks; the cap
# should trip on the first check). The deadline only catches a hang: it
# is far beyond the sampling interval so that a slow machine never
# reaches it.
HANG_S=300
EXIT_CODE=""
SECONDS=0
while (( SECONDS < HANG_S )); do
    if ! kill -0 "$IRONLS_PID" 2>/dev/null; then
        # Process has exited -- collect exit code via wait.
        set +e
        wait "$IRONLS_PID"
        EXIT_CODE=$?
        set -e
        break
    fi
    sleep 0.5
done

if [[ -z "$EXIT_CODE" ]]; then
    echo "FAIL: hung: ironls still running after ${HANG_S}s; expected exit 42" >&2
    kill -KILL "$IRONLS_PID" 2>/dev/null || true
    echo "--- stdout ---" >&2
    cat "$TMPDIR/out.txt" >&2 || true
    echo "--- stderr ---" >&2
    cat "$TMPDIR/err.txt" >&2 || true
    exit 1
fi

IRONLS_PID=""

if [[ "$EXIT_CODE" != "42" ]]; then
    echo "FAIL: ironls exited $EXIT_CODE, expected 42" >&2
    echo "--- stdout ---" >&2
    cat "$TMPDIR/out.txt" >&2 || true
    echo "--- stderr ---" >&2
    cat "$TMPDIR/err.txt" >&2 || true
    exit 1
fi

# Find the marker file under $XDG_STATE_HOME/iron-lsp/.
MARKER="$(find "$TMPDIR/iron-lsp" -maxdepth 1 -name 'rss-restart-*.log' -type f | head -n1)"
if [[ -z "$MARKER" ]]; then
    echo "FAIL: no rss-restart-*.log marker under $TMPDIR/iron-lsp/" >&2
    ls -la "$TMPDIR/iron-lsp" >&2 || true
    exit 1
fi

# Sanity-check that the marker contains the expected header.
if ! grep -q 'Iron LSP RSS-cap restart marker' "$MARKER"; then
    echo "FAIL: marker file $MARKER missing header line" >&2
    cat "$MARKER" >&2 || true
    exit 1
fi

echo "PASS: ironls exited 42 at $EXIT_CODE; marker=$MARKER"
exit 0
