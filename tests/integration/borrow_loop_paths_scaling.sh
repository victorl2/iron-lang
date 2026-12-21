#!/bin/sh
# borrow_loop_paths_scaling.sh IRONC -- the loops a method runs while it
# calls a function it is given are found once each. An object has K list
# fields of its own type, and its method hands the function it is given on
# to itself down each field: the loop over `self.xs` is then a loop under
# K + K*K + K*K*K paths from the receiver (#2372). Looking for each new
# path among all those found took, for K=16 against K=8, 29.2 times the
# instructions (callgrind) of `ironc check --borrow-check=strict`; with
# the paths looked up by a hash it takes 5.3 times (3.7 before the paths
# were followed at all). The limit is 9. A ratio of two runs of one binary
# does not move with where the linker put the compiler's data, as an
# absolute budget does. Skipped (exit 77) without valgrind.
set -u
IRONC=$1
K=8
MAX_RATIO_X100=900
command -v valgrind >/dev/null 2>&1 || { echo "borrow_loop_paths_scaling SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-loop-paths-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

gen() {
    awk -v k="$1" 'BEGIN {
        print "func name(i: Int) -> String { return \"name number {i} long enough for the heap\" }"
        print "object P {\n    var name: String\n    init(i: Int) { self.name = name(i) }\n}"
        print "object Nd {\n    var xs: [P]"
        for (i = 1; i <= k; i++) printf "    var k%d: [Nd]\n", i
        print "    init() {\n        self.xs = [P(1), P(2)]"
        for (i = 1; i <= k; i++) printf "        self.k%d = []\n", i
        print "    }\n    func walk(f: func() -> Void) {\n        for s in self.xs.view() {\n            f()\n            println(s.name.upper())\n        }"
        for (i = 1; i <= k; i++) printf "        if self.k%d.len() > 0 { self.k%d[0].walk(f) }\n", i, i
        print "    }\n}\nvar root = Nd()"
        print "func npop() { root.k1[0].k1[0].xs.pop() }"
        print "func build() {\n    root.k1.push(Nd())\n    root.k1[0].k1.push(Nd())\n}"
        print "func main() {\n    build()\n    root.walk(npop)\n}"
    }' > "$2"
}

# The program is rejected (E0377 at `root.walk(npop)`): the path from the
# receiver to the list the function changes is one of those followed.
refs_of() {
    gen "$1" "$WORK/p$1.iron"
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg.out" \
        "$IRONC" check --no-borrow-cache --borrow-check=strict "$WORK/p$1.iron" >"$WORK/log" 2>&1
    grep -q 'error\[E0377\]' "$WORK/log" || return 1
    sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log" | tr -d ,
}

small=$(refs_of "$K") || { echo "FAIL: the program of $K fields is not rejected with E0377"; cat "$WORK/log"; exit 1; }
large=$(refs_of $((2 * K))) || { echo "FAIL: the program of $((2 * K)) fields is not rejected with E0377"; cat "$WORK/log"; exit 1; }
if [ -z "$small" ] || [ -z "$large" ]; then
    echo "FAIL: no instruction count"; cat "$WORK/log"; exit 1
fi
ratio=$((large * 100 / small))
echo "ironc check, $K list fields: $small instructions; $((2 * K)): $large; ratio $ratio/100 (max $MAX_RATIO_X100/100)"
if [ "$ratio" -gt "$MAX_RATIO_X100" ]; then echo "FAIL: the check grows faster than the paths it follows"; exit 1; fi
echo "borrow_loop_paths_scaling OK"
