#!/usr/bin/env bash
# The borrow audit (#1124; docs/dev/BORROW-CHECK.md, "Run-time checks as an
# oracle"): a build with --borrow-audit, IRON_BORROW_AUDIT=1 or `test`
# names the function a run-time check stopped in, with its stamp, and says
# when the run reached only verified code. A plain build and a --release
# build print what they always printed.
#
# The verified program that stops at a check uses a listed gap (manual
# 6.9.12 and 6.9.5: the only `shared` handle is an element of a list, where
# handles are not followed). If the checker learns to follow it, the program
# is rejected and this test fails at "gap.iron is no longer verified": use
# another gap of the list.
# Usage: borrow_audit.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
WORK="$(mktemp -d -t iron-borrow-audit-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
unset IRON_BORROW_AUDIT IRON_PANIC_FORMAT
cd "${WORK}"

cat > common.iron <<'EOF'
object Cell {
    val v: Int
}

object Pair {
    val c: Cell
}

func cond(n: Int) -> Bool {
    return n % 3 == 1
}

func ptr(p: *Cell) -> *Cell {
    return p
}

//iron:noborrow
func peek(q: ?*Cell) -> Int {
    if q != null {
        return q.v
    }
    return 0
}
EOF

# the last handle, held by a list element, is replaced
cat common.iron - > gap.iron <<'EOF'

func scenario() {
    var q: ?*Cell = null
    var hs = [shared Pair(Cell(5))]
    q = ptr(hs[0].c)
    hs[0] = shared Pair(Cell(0))
    if q != null {
        println("{q.v}")
    }
}

func main() {
    scenario()
}
EOF

# the same read in a vouched function
cat common.iron - > vouched.iron <<'EOF'

func scenario() {
    var q: ?*Cell = null
    var hs = [shared Pair(Cell(5))]
    q = ptr(hs[0].c)
    hs[0] = shared Pair(Cell(0))
    println("{peek(q)}")
}

func main() {
    scenario()
}
EOF

# an unverified caller hands a freed pointer to a verified callee
cat common.iron - > unverified.iron <<'EOF'

func read(p: *Cell) -> Int {
    return p.v
}

func main() {
    val c = heap Cell(4)
    free c
    println("{read(c)}")
}
EOF

# tests: one with the gap, one unverified that passes, one that is fine
cat common.iron - > tests.iron <<'EOF'

test "gap" {
    var q: ?*Cell = null
    var hs = [shared Pair(Cell(5))]
    q = ptr(hs[0].c)
    hs[0] = shared Pair(Cell(0))
    if q != null {
        println("{q.v}")
    }
}

test "unverified but fine" {
    val c = heap Cell(4)
    free c
    if cond(2) {
        println("{c.v}")
    }
}

test "fine" {
    assert(1 + 1 == 2)
}
EOF

report="$("${IRONC}" check --report-borrow gap.iron 2>&1)"
grep -qE '^verified +scenario' <<< "${report}" || { echo "${report}"; fail "gap.iron is no longer verified"; }

run() {   # run BINARY: its stderr, whatever the exit status
    "./$1" 2>&1 >/dev/null || true
}

# --borrow-audit: the function, its stamp and the verdict
"${IRONC}" build --borrow-audit gap.iron -o gap_audit >/dev/null 2>&1 || fail "build --borrow-audit"
out="$(run gap_audit)"
grep -q 'stale pointer dereference' <<< "${out}" || { echo "${out}"; fail "no panic"; }
grep -q '  function: scenario \[verified, fully verified\]' <<< "${out}" ||
    { echo "${out}"; fail "no function line"; }
grep -q 'borrow audit: rule B1/B2 broken in verified code' <<< "${out}" ||
    { echo "${out}"; fail "no verdict"; }

# the JSON channel: one more line after the panic's
out="$(IRON_PANIC_FORMAT=json "./gap_audit" 2>&1 >/dev/null || true)"
grep -q '^{"borrow_audit":{"function":"scenario","stamp":"verified","fully_verified":true,"rule":"B1/B2","checker_bug":true}}$' <<< "${out}" ||
    { echo "${out}"; fail "no JSON audit line"; }

# IRON_BORROW_AUDIT=1 does the same
IRON_BORROW_AUDIT=1 "${IRONC}" build gap.iron -o gap_env >/dev/null 2>&1 || fail "build with IRON_BORROW_AUDIT"
grep -q 'borrow audit:' <<< "$(run gap_env)" || fail "IRON_BORROW_AUDIT=1 has no effect"

# no flag: the panic as before; --release: never the table
"${IRONC}" build gap.iron -o gap_plain >/dev/null 2>&1 || fail "plain build"
out="$(run gap_plain)"
grep -q 'stale pointer dereference' <<< "${out}" || fail "plain build: no panic"
grep -qE 'function:|borrow audit' <<< "${out}" && { echo "${out}"; fail "plain build reports the audit"; }
IRON_BORROW_AUDIT=1 "${IRONC}" build --release --borrow-audit gap.iron -o gap_release >/dev/null 2>&1 ||
    fail "release build"
out="$(run gap_release)"
grep -qE 'function:|borrow audit' <<< "${out}" && { echo "${out}"; fail "release build carries the table"; }
nm gap_release 2>/dev/null | grep iron_borrow_audit_fns > /dev/null && fail "release binary has the table"

# a check in a vouched function: its stamp, no verdict
"${IRONC}" build --borrow-audit vouched.iron -o vouched >/dev/null 2>&1 || fail "build vouched.iron"
out="$(run vouched)"
grep -q '  function: peek \[vouched\]' <<< "${out}" || { echo "${out}"; fail "vouched: no function line"; }
grep -q 'borrow audit:' <<< "${out}" && { echo "${out}"; fail "vouched code reported as a checker bug"; }

# an unverified function on the way: the stamp of the site, no verdict
"${IRONC}" build --borrow-audit unverified.iron -o unverified >/dev/null 2>&1 || fail "build unverified.iron"
out="$(run unverified)"
grep -q '  function: read \[verified, fully verified\]' <<< "${out}" ||
    { echo "${out}"; fail "unverified: no function line"; }
grep -q 'borrow audit:' <<< "${out}" && { echo "${out}"; fail "unverified caller reported as a checker bug"; }

# iron test: always audited, per test; the unverified test does not hide the gap
out="$("${IRONC}" test tests.iron 2>&1)"
grep -q 'test gap ... FAILED' <<< "${out}" || { echo "${out}"; fail "test gap did not fail"; }
grep -q 'function: test "gap" \[verified, fully verified\]' <<< "${out}" ||
    { echo "${out}"; fail "test: no function line"; }
grep -q 'borrow audit: rule' <<< "${out}" || { echo "${out}"; fail "test: no verdict"; }
grep -q '1 of the failed tests stopped at a run-time check in code the borrow checker verified' <<< "${out}" ||
    { echo "${out}"; fail "test: no count"; }
grep -q '2 passed, 1 failed' <<< "${out}" || { echo "${out}"; fail "test: totals"; }

echo "borrow_audit OK"
