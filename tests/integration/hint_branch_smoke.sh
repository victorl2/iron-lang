#!/usr/bin/env bash
# Hint.likely and Hint.unlikely are on the branch they are written in, not
# only on the value it tests: a hint on the value alone is lost before clang
# lays the code out.
#
# Usage: hint_branch_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > hints.iron <<'IRON'
func plain(xs: [Int], limit: Int) -> Int {
    var n = 0
    for x in xs {
        if x > limit { n += 1 }
    }
    return n
}

func rare(xs: [Int], limit: Int) -> Int {
    var n = 0
    for x in xs {
        if Hint.unlikely(x > limit) { n += 1 }
    }
    return n
}

func usual(xs: [Int], limit: Int) -> Int {
    var n = 0
    var i = 0
    while Hint.likely(i < xs.len()) {
        if not Hint.likely(xs[i] > limit) { n += 1 }
        i += 1
    }
    return n
}

func both(a: Int, b: Int) -> Bool {
    val ok = Hint.likely(a > 0 and b > 0)
    if ok { return true }
    return false
}

func main() {
    val xs = [1, 5, 9, 2, 8]
    println("{plain(xs, 4)} {rare(xs, 4)} {usual(xs, 4)} {both(1, 2)} {both(1, 0)}")
}
IRON
"${IRONC}" build --release --emit-c hints.iron >/dev/null 2>&1
fail=0
body() { awk -v f="Iron_$1(" 'index($0, f) && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' .iron-build/hints.c; }
want() { body "$1" | grep -qE -- "$2" || { echo "FAIL: $1 has no $2"; fail=1; }; }
want rare 'if \(!?iron_hint_unlikely\('
want usual 'if \(!?iron_hint_likely\('
want usual 'if \(!?iron_hint_unlikely\('
want both 'if \(!?iron_hint_likely\('
! body plain | grep -q iron_hint || { echo "FAIL: plain has a hint"; fail=1; }
out="$("${IRONC}" run hints.iron)"
[ "${out}" = "3 3 2 true false" ] || { echo "FAIL: program printed: ${out}"; fail=1; }
[ "${fail}" -eq 0 ] && echo "hint_branch_smoke: PASS"
exit "${fail}"
