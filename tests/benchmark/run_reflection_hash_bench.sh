#!/usr/bin/env bash
# The derived hash of an object equals the hand-written one, and (only with
# IRON_PERF_ASSERT=1, the CTest label perf-manual: no test of the suite
# passes or fails by a time, #1825) neither is more than twice as slow as
# the other, best of five trials.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
IRONC=${1:-$SCRIPT_DIR/../../build/ironc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

cd "$WORK"
"$IRONC" build --release "$SCRIPT_DIR/reflection_hash_bench.iron"
BEST_RATIO=
TRIALS="1"
[ "${IRON_PERF_ASSERT:-0}" = 1 ] && TRIALS="1 2 3 4 5"
for trial in $TRIALS; do
    OUTPUT=$(./reflection_hash_bench)

    DERIVED_HASH=$(printf '%s\n' "$OUTPUT" | sed -n 's/^derived_hash=//p')
    MANUAL_HASH=$(printf '%s\n' "$OUTPUT" | sed -n 's/^manual_hash=//p')
    DERIVED_SUM=$(printf '%s\n' "$OUTPUT" | sed -n 's/^derived_sum=//p')
    MANUAL_SUM=$(printf '%s\n' "$OUTPUT" | sed -n 's/^manual_sum=//p')
    DERIVED_NS=$(printf '%s\n' "$OUTPUT" | sed -n 's/^derived_ns=//p')
    MANUAL_NS=$(printf '%s\n' "$OUTPUT" | sed -n 's/^manual_ns=//p')

    test "$DERIVED_HASH" = "$MANUAL_HASH"
    test "$DERIVED_SUM" = "$MANUAL_SUM"
    test "$DERIVED_NS" -gt 0
    test "$MANUAL_NS" -gt 0

    RATIO=$(awk -v d="$DERIVED_NS" -v m="$MANUAL_NS" 'BEGIN { if (d > m) print d / m; else print m / d }')
    if [ -z "$BEST_RATIO" ] || awk -v ratio="$RATIO" -v best="$BEST_RATIO" 'BEGIN { exit !(ratio < best) }'; then
        BEST_RATIO=$RATIO
    fi
done

echo "reflection hash matches manual hash: $DERIVED_HASH"
if [ "${IRON_PERF_ASSERT:-0}" = 1 ]; then
    awk -v ratio="$BEST_RATIO" 'BEGIN { exit !(ratio <= 2.0) }'
    echo "best derived/manual slower-side ratio from 5 trials: $BEST_RATIO"
else
    echo "derived/manual slower-side ratio, one trial, no limit: $BEST_RATIO"
fi
