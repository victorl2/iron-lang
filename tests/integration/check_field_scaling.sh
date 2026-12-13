#!/bin/sh
# check_field_scaling.sh IRONC -- the cost of `ironc check` grows about
# linearly with the field accesses of a program. Each of N objects is built
# once and has its one field read once; the check of 2N objects must take
# at most 2.2 times the instructions (callgrind) of N. A ratio of two runs of
# one binary does not move with where the linker put the compiler's data, as
# an absolute budget does. Asking, at each field access, whether the type's
# name is declared twice walked every declaration of the program (#1592):
# 2.51 for N=1500 against N=3000 then, 1.93 once the names were counted
# once. Skipped (exit 77) without valgrind.
set -u
IRONC=$1
N=1500
MAX_RATIO_X100=220
command -v valgrind >/dev/null 2>&1 || { echo "check_field_scaling SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-field-scaling-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

gen() {
    awk -v n="$1" 'BEGIN {
        for (i = 0; i < n; i++) printf "object O%d {\n    val x: Int\n}\n\n", i
        print "func main() {"
        print "    var t = 0"
        for (i = 0; i < n; i++) printf "    val o%d = O%d(%d)\n    t += o%d.x\n", i, i, i, i
        print "    println(\"{t}\")"
        print "}"
    }' > "$2"
}

refs_of() {
    gen "$1" "$WORK/p$1.iron"
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg.out" \
        "$IRONC" check "$WORK/p$1.iron" >"$WORK/log" 2>&1 || return 1
    sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log" | tr -d ,
}

small=$(refs_of "$N") || { echo "FAIL: the program of $N objects does not check"; cat "$WORK/log"; exit 1; }
large=$(refs_of $((2 * N))) || { echo "FAIL: the program of $((2 * N)) objects does not check"; cat "$WORK/log"; exit 1; }
if [ -z "$small" ] || [ -z "$large" ]; then
    echo "FAIL: no instruction count"; cat "$WORK/log"; exit 1
fi
ratio=$((large * 100 / small))
echo "ironc check, $N objects: $small instructions; $((2 * N)): $large; ratio $ratio/100 (max $MAX_RATIO_X100/100)"
if [ "$ratio" -gt "$MAX_RATIO_X100" ]; then echo "FAIL: check cost grows faster than the field accesses"; exit 1; fi
echo "check_field_scaling OK"
