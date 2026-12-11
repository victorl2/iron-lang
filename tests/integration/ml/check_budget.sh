#!/bin/sh
# check_budget.sh IRONC SRC_DIR MAX_MILLIONS -- `ironc check` on each
# program below, which import ml, executes at most MAX_MILLIONS million
# instructions (callgrind). check_only.iron took 3,170 million (Debug)
# when the whole generated operator file was checked, and about 410
# million with the operators pruned to those the program names (#1250).
# The frontend programs cover the hand-written files pruned the same way
# (ml_serialize.iron, ml_autograd.iron). Skipped (exit 77) without
# valgrind.
set -u
IRONC=$1
SRC=$2
MAX=$3
command -v valgrind >/dev/null 2>&1 || { echo "check_budget SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-budget-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 1
status=0
for prog in check_only.iron frontend/autograd.iron frontend/serialize.iron; do
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg.out" \
        "$IRONC" check "$SRC/tests/integration/ml/$prog" >"$WORK/log" 2>&1
    refs=$(sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log" | tr -d ,)
    if [ -z "$refs" ]; then echo "FAIL: no instruction count for $prog"; cat "$WORK/log"; exit 1; fi
    millions=$((refs / 1000000))
    echo "ironc check $prog: $millions million instructions (budget $MAX)"
    if [ "$millions" -gt "$MAX" ]; then echo "FAIL: $prog over budget"; status=1; fi
done
[ "$status" -eq 0 ] && echo "check_budget OK"
exit "$status"
