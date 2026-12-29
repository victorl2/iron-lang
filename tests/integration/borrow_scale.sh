#!/usr/bin/env bash
# The borrow checker on programs shaped to cost more than their size: a
# call chain as long as the program, a ring of functions that call each
# other, a type nested deeper than usual. Each must be checked, in time
# that follows the size of the program, with the cache changing nothing.
# Usage: borrow_scale.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-borrow-scale-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
# The limit on one check, in milliseconds. A shape that is not handled in
# time linear in the program takes hours (the innermost of 24 nested loops
# walked 2^24 times), so in the suite the limit is ten minutes: it ends a
# blow-up and no machine is slow enough to reach it (#1825). The three
# seconds a check may really take are a performance check, applied with
# IRON_PERF_ASSERT=1 (perf_borrow_scale, scripts/perf_manual.sh), scaled
# for a sanitizer build of the compiler.
if [ "${IRON_PERF_ASSERT:-0}" = 1 ]; then
    LIMIT_MS=$(( 3000 * ${IRON_TEST_TIME_SCALE:-1} ))
else
    LIMIT_MS=600000
fi
command -v python3 >/dev/null 2>&1 || { echo "borrow_scale OK (skipped: no python3)"; exit 0; }

package() {   # $1: name; the source on standard input (not through a pipe: it changes directory)
    mkdir -p "${WORK}/$1/src"
    cd "${WORK}/$1"
    printf '[package]\nname = "%s"\nversion = "0.1.0"\nborrow_check = "on"\n' "$1" > iron.toml
    cat > src/main.iron
}
# One check with the cache; the time the checker took, in whole
# milliseconds, in $MS, and the counts in $ANALYZED and $LOADED.
check() {
    # A variable that differs each time: the result of the whole command is
    # not taken from the time before (#3515), only what the checker stored.
    RUN=$((${RUN:-0} + 1))
    BORROW_SCALE_RUN=${RUN} IRON_BORROW_TRACE=1 "${IRON}" check "$@" > out.txt 2>&1
    STATUS=$?
    local line
    line="$(grep '^borrow-check:' out.txt | head -1)"
    MS="$(printf '%s' "${line}" | sed -n 's/^borrow-check: \([0-9]*\).*/\1/p')"
    ANALYZED="$(printf '%s' "${line}" | sed -n 's/.* \([0-9]*\) analyzed.*/\1/p')"
    LOADED="$(printf '%s' "${line}" | sed -n 's/.* \([0-9]*\) loaded.*/\1/p')"
}

# ── A chain of 100000 calls: no recursion as deep as the chain ────────────
python3 - > "${WORK}/gen.iron" <<'PY'
n = 100000
for i in range(n):
    print(f"func f{i}(var xs: [Int]) {{\n    f{i + 1}(xs)\n}}")
print(f"func f{n}(var xs: [Int]) {{\n    xs.push(1)\n}}")
print('func main() {\n    var xs = [1]\n    for x in xs {\n        println("{x}")\n    }\n    f0(xs)\n}')
PY
package chain < "${WORK}/gen.iron"
check
[ "${STATUS}" = 0 ] || { tail -5 out.txt; fail "chain: the check failed"; }
[ "${ANALYZED:-0}" -gt 100000 ] || fail "chain: analyzed ${ANALYZED:-nothing}"
check
[ "${STATUS}" = 0 ] || { tail -5 out.txt; fail "chain, warm: the check failed"; }
# The change at the end of the chain is seen from its start.
sed -i.bak -e 's|^    f0(xs)$||' -e 's|^        println("{x}")$|        f0(xs)|' src/main.iron && rm -f src/main.iron.bak
check
[ "${STATUS}" != 0 ] || fail "chain: a push 100000 calls away during the loop was accepted"
grep -q 'E0377' out.txt || { tail -5 out.txt; fail "chain: no E0377"; }

# ── A ring of 3000 functions: keys in time linear in the ring ─────────────
python3 - > "${WORK}/gen.iron" <<'PY'
n = 3000
for i in range(n):
    print(f"func r{i}(n: Int) -> Int {{\n    if n > 0 {{\n        return r{(i + 1) % n}(n - 1)\n    }}\n    return {i}\n}}")
print('func main() {\n    println("{r0(3)}")\n}')
PY
package ring < "${WORK}/gen.iron"
check
[ "${STATUS}" = 0 ] || { tail -5 out.txt; fail "ring: the check failed"; }
[ "${MS:-99999}" -lt "${LIMIT_MS}" ] || fail "ring: a cold check took ${MS} ms"
check
[ "${LOADED:-0}" -ge 3000 ] || fail "ring, warm: loaded ${LOADED:-nothing}"
[ "${MS:-99999}" -lt "${LIMIT_MS}" ] || fail "ring: a warm check took ${MS} ms"
# An edit to one member analyzes the ring again.
sed -i.bak -e 's|^    return 7$|    return 70|' src/main.iron && rm -f src/main.iron.bak
check
[ "${ANALYZED:-0}" -ge 3000 ] || fail "ring: an edit to a member analyzed ${ANALYZED:-nothing}"

# ── A type 16 objects deep: a change at the bottom is not a cache hit ─────
deep() {   # $1: the type of the innermost field
    python3 - "$1" <<'PY'
import sys
n = 16
print("object P {\n    var hp: Int\n    init(hp: Int) {\n        self.hp = hp\n    }\n}")
print(f"object T{n} {{\n    val leaf: {sys.argv[1]}\n}}")
for i in range(n - 1, 1, -1):
    print(f"object T{i} {{\n    val next: T{i + 1}\n}}")
print("object T1 {\n    val id: Int\n    val next: T2\n}")
print('func go(w: T1) {\n    spawn("detached") {\n        println("{w.id}")\n        return 0\n    }\n}')
print("func main() {\n}")
PY
}
deep Int > "${WORK}/gen.iron"
package deep < "${WORK}/gen.iron"
check
[ "${STATUS}" = 0 ] || { tail -5 out.txt; fail "deep: the check failed"; }
deep '*P' > src/main.iron
check
[ "${STATUS}" != 0 ] || fail "deep: a pointer 16 objects down crossed threads on a warm cache"
grep -q 'E0379' out.txt || { tail -5 out.txt; fail "deep: no E0379"; }

# ── 24 nested loops: the innermost body is not walked 2^24 times ──────────
python3 - > "${WORK}/gen.iron" <<'PY'
depth = 24
print("func main() {\n    var safe = 1\n    var p: *Int = safe\n    var k = 0")
for i in range(depth):
    print("    " * (i + 1) + f"while k < {i + 1} {{")
pad = "    " * (depth + 1)
print(f"{pad}var t = 5\n{pad}p = t\n{pad}k = k + 1")
for i in range(depth - 1, -1, -1):
    print("    " * (i + 1) + "}")
print('    println("{p}")\n}')
PY
package nested < "${WORK}/gen.iron"
check --no-borrow-cache
grep -q 'E0376' out.txt || { tail -5 out.txt; fail "nested: no E0376"; }
[ "$(grep -c '^error' out.txt)" = 1 ] || { grep '^error' out.txt; fail "nested: not one error"; }
[ "${MS:-99999}" -lt "${LIMIT_MS}" ] || fail "nested: the check took ${MS} ms"

echo "borrow_scale OK"
