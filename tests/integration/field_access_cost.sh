#!/bin/sh
# #1603: what `ironc check` pays for one field access must not grow with
# the number of types the program declares. The test for a field the
# standard library keeps private read every declaration of the program at
# every field access: 239 thousand instructions an access with 3000 types
# declared, 52 thousand once the scan is left to the accesses that need it.
#
# The cost of one access is the difference between a program with 1500
# accesses and one with 500, over 1000. It is measured with 200 and with
# 2000 types declared, and the second may be at most 1.5 times the first
# (it was 2.6 times, 182 against 71 thousand; it is 1.0 times now). A ratio of differences
# does not move with where the linker puts the strings of the binary.
set -eu
command -v valgrind >/dev/null 2>&1 || exit 77
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
refs() { # TYPES ACCESSES
    awk -v n="$1" -v a="$2" 'BEGIN {
        for (i = 0; i < n; i++) print "object O" i " {\n    val x: Int\n}"
        print "func main() {\n    val o = O0(1)\n    var t = 0"
        for (i = 0; i < a; i++) print "    t += o.x"
        print "    println(\"{t}\")\n}"
    }' >"$work/p.iron"
    if ! valgrind --tool=callgrind --callgrind-out-file="$work/cg" --log-file="$work/log" \
            "$ironc" check "$work/p.iron" >"$work/out" 2>&1; then
        cat "$work/out" >&2
        echo "FAIL: check of $1 types, $2 accesses" >&2
        exit 1
    fi
    sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$work/log" | tr -d ,
}
ironc=$1
few_lo=$(refs 200 500)
few_hi=$(refs 200 1500)
many_lo=$(refs 2000 500)
many_hi=$(refs 2000 1500)
few=$(((few_hi - few_lo) / 1000))
many=$(((many_hi - many_lo) / 1000))
echo "one field access: $few instructions with 200 types, $many with 2000 (limit 1.5 times)"
if [ "$few" -le 0 ] || [ "$many" -le 0 ]; then echo "FAIL: no cost measured"; exit 1; fi
if [ $((many * 2)) -gt $((few * 3)) ]; then echo "FAIL: a field access costs more with more types declared"; exit 1; fi
echo "field_access_cost OK"
