#!/bin/sh
# function_value_chain_scaling.sh IRONC -- a `var` of a function type that is
# copied to a `val` and may be assigned back, n times over (#4200). Each of
# those assignments leads to the `var` again, so following every way to the
# value took about 2.2 times as long for each step more: 47.8 s for 12
# steps. Each `var` is followed once now, and 6 steps cost as good as
# nothing. This compares the instructions of 6 steps with those of the
# program without one: 64 times following every way, 1.0 times now.
# The limit is 3. A ratio of runs of one binary does not move with load.
# Skipped (exit 77) without valgrind.
set -u
IRONC=$1
MAX_RATIO_X100=300
command -v valgrind >/dev/null 2>&1 || { echo "function_value_chain_scaling SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-function-chain-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

gen() {
    awk -v n="$1" 'BEGIN {
        print "func nop() {}\nfunc t(n: Int, f: func() -> Void) {\n    var g = f"
        for (i = 0; i < n; i++) printf "    val h%d = g\n    if n > %d { g = h%d }\n", i, i, i
        print "    g()\n}\nfunc main() { t(1, nop) }"
    }' > "$2"
}

refs_of() {
    gen "$1" "$WORK/p$1.iron"
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg$1.out" \
        "$IRONC" check --no-borrow-cache "--borrow-check=$2" "$WORK/p$1.iron" >"$WORK/log$1" 2>&1 || return 1
    sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log$1" | tr -d ,
}

for mode in on off; do
    for n in 0 6; do
        refs=$(refs_of "$n" "$mode") || { echo "FAIL: the program of $n steps does not pass"; cat "$WORK/log$n"; exit 1; }
        [ -n "$refs" ] || { echo "FAIL: no instruction count"; cat "$WORK/log$n"; exit 1; }
        eval "r$n=$refs"
    done
    ratio=$((r6 * 100 / r0))
    echo "ironc check --borrow-check=$mode, no step: $r0 instructions; 6: $r6; ratio $ratio/100 (max $MAX_RATIO_X100/100)"
    if [ "$ratio" -gt "$MAX_RATIO_X100" ]; then echo "FAIL: the check follows every way through the chain"; exit 1; fi
done
echo "function_value_chain_scaling OK"
