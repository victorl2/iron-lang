#!/bin/sh
# lambda_chain_scaling.sh IRONC -- a chain of lambdas that each hand their
# view parameter on to the one before. The parameter of each may be the
# view of every lambda around it, so 2^n ways lead through n of them, all
# to the same places, and the flow asks the same question of them on each
# pass (#3060). Following every way, `ironc check` took 21 s for a correct
# program of nine such lambdas, in every mode. This compares the
# instructions of 6 lambdas with those of 4, less those of a program with
# none: 24.2 times following every way, 5.6 times now (the flow still reads
# the body of the innermost lambda twice as often for each one more). The
# limit is 10. A ratio of runs of one binary does not move with load or with where
# the linker put the compiler's data. Skipped (exit 77) without valgrind.
set -u
IRONC=$1
MAX_RATIO_X100=1000
command -v valgrind >/dev/null 2>&1 || { echo "lambda_chain_scaling SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-lambda-chain-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# n lambdas (0: the same program without one). The first copies the element
# before the change, so the program is correct.
gen() {
    awk -v n="$1" 'BEGIN {
        print "func name(i: Int) -> String { return \"name number {i} long enough for the heap\" }"
        print "var g: [String; 2] = [name(1), name(2)]"
        print "func chg() { g[0] = name(77) }"
        print "func main() {"
        if (n == 0) { print "    chg()\n    println(g[0])\n}"; exit }
        print "    val c1 = func(q1: View[String]) {\n        val item = q1[0]\n        val b = item.bytes()"
        print "        chg()\n        println(\"{b[0]}\")\n    }"
        for (i = 2; i <= n; i++) printf "    val c%d = func(q%d: View[String]) { c%d(q%d) }\n", i, i, i - 1, i
        printf "    c%d(g.view())\n}\n", n
    }' > "$2"
}

refs_of() {
    gen "$1" "$WORK/p$1.iron"
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg$1.out" \
        "$IRONC" check --no-borrow-cache --borrow-check=on "$WORK/p$1.iron" >"$WORK/log$1" 2>&1 || return 1
    sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log$1" | tr -d ,
}

for n in 0 4 6; do
    refs=$(refs_of "$n") || { echo "FAIL: the program of $n lambdas does not pass"; cat "$WORK/log$n"; exit 1; }
    [ -n "$refs" ] || { echo "FAIL: no instruction count"; cat "$WORK/log$n"; exit 1; }
    eval "r$n=$refs"
done
ratio=$(((r6 - r0) * 100 / (r4 - r0)))
echo "ironc check, no lambda: $r0 instructions; 4 in a chain: $r4; 6: $r6; ratio $ratio/100 (max $MAX_RATIO_X100/100)"
if [ "$ratio" -gt "$MAX_RATIO_X100" ]; then echo "FAIL: the check follows every way through the chain"; exit 1; fi
echo "lambda_chain_scaling OK"
