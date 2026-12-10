#!/usr/bin/env bash
# Dropping run-time checks in fully verified code (#1133): the manifest key,
# the flags, the reports, and that nothing changes outside a release build
# or while no rule is eligible. The measurement compiler, when present,
# shows the pass dropping checks under IRON_ELIDE_FORCE.
# Usage: elide_checks_smoke.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN_DIR="$(dirname "${IRON}")"
IRONC="${BIN_DIR}/ironc"
MEASURE="${BIN_DIR}/ironc_elide_measure"
export PATH="${BIN_DIR}:${PATH}"
WORK="$(mktemp -d -t iron-elide-checks-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
expect_fail() {
    local re=$1; shift
    local out
    if out="$("$@" 2>&1)"; then fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
# Runs a command that must succeed; its standard error is in ${err}.
run_ok() {
    err="$("$@" 2>&1 >/dev/null)" || { echo "${err}"; fail "failed: $*"; }
}
has() { grep -qE -- "$1" <<< "${err}" || { echo "${err}"; fail "no '$1' ($2)"; }; }
cd "${WORK}"

cat > prog.iron <<'IRON'
object Point {
    var x: Int
    var y: Int
    init(x: Int, y: Int) {
        self.x = x
        self.y = y
    }
}

func total(p: *Point) -> Int {
    return p.x + p.y
}

func main() {
    var h = heap Point(5, 6)
    var acc = 0
    var i = 0
    while i < 3 {
        acc = acc + total(h)
        h.x = h.x + 1
        i = i + 1
    }
    println("{acc}")
    free h
}
IRON

# ── ironc: the flags, and why nothing is dropped ──────────────────────────
run_ok "${IRONC}" build --report-elided prog.iron
has 'no check dropped: elide_checks is off' "default"
run_ok "${IRONC}" build --elide-checks --report-elided prog.iron
has 'no check dropped: not a release build' "debug build"
run_ok "${IRONC}" build --release --elide-checks --no-elide-checks --report-elided prog.iron
has 'no check dropped: elide_checks is off' "--no-elide-checks after --elide-checks"
run_ok "${IRONC}" build --release --elide-checks --test --report-elided prog.iron
has 'no check dropped: a test build keeps every check' "test build"
run_ok "${IRONC}" build --release --elide-checks --debug --report-elided prog.iron
has 'no check dropped: a debug build keeps every check' "--debug"
run_ok "${IRONC}" build --release --elide-checks --no-optimize --report-elided prog.iron
has 'no check dropped: an unoptimized build keeps every check' "--no-optimize"
# A release build with the toggle on: the functions qualify, no rule does.
run_ok "${IRONC}" build --release --elide-checks --report-elided prog.iron
has '^kept +total +prog.iron:10 +pointer \[B1 B2 B4\] [0-9]+: no rule its checks stand for is eligible$' "kept total"
has '^kept +main +prog.iron:14 +.*heap \[B1 B2\]' "kept main"
has '^note: --report-elided: 0 checks dropped in 0 functions, [1-9][0-9]* kept in 2 functions; no rule is eligible' "summary"
[ "$(./prog)" = 36 ] || fail "the program's output"
# With no rule eligible the toggle changes nothing in the C.
mkdir -p plain toggled
(cd plain && "${IRONC}" build --release --emit-c ../prog.iron >/dev/null 2>&1) || fail "emit-c"
(cd toggled && "${IRONC}" build --release --elide-checks --emit-c ../prog.iron >/dev/null 2>&1) || fail "emit-c --elide-checks"
cmp -s plain/.iron-build/prog.c toggled/.iron-build/prog.c || fail "the toggle changed the C with no rule eligible"
# The measurement switch does nothing in ironc.
IRON_ELIDE_FORCE=all run_ok "${IRONC}" build --release --elide-checks --report-elided prog.iron
has 'no rule is eligible' "IRON_ELIDE_FORCE in ironc"

# ── The eligibility table ─────────────────────────────────────────────────
out="$("${IRONC}" check --report-borrow prog.iron 2>/dev/null)" || fail "check --report-borrow"
grep -qE '^elision: 0 of 7 rules eligible to drop run-time checks \(elide_checks\)$' <<< "${out}" \
    || { echo "${out}"; fail "report: elision line"; }
for r in B1 B2 B3 B4 B5 B6 B7; do
    grep -qE "^  ${r} not eligible  " <<< "${out}" || { echo "${out}"; fail "report: ${r}"; }
done
if command -v python3 >/dev/null 2>&1; then
    "${IRONC}" check --report-borrow=json prog.iron 2>/dev/null | python3 -c '
import json, sys
d = json.load(sys.stdin)["elision"]
assert [r["rule"] for r in d["rules"]] == ["B1", "B2", "B3", "B4", "B5", "B6", "B7"], d
assert not any(r["eligible"] for r in d["rules"]), d
assert all(r["blocked"] for r in d["rules"]), d
assert {c["check"] for c in d["checks"]} == {"pointer", "heap", "arena", "loop-pin", "receiver-pin", "interface-pin"}, d
' || fail "report: json elision"
fi

# ── Package: the manifest key and the command line ─────────────────────────
mkdir -p pkg/src
cp prog.iron pkg/src/main.iron
cd pkg
manifest() { printf '[package]\nname = "pkg"\nversion = "0.1.0"\n%s\n' "$1" > iron.toml; }
manifest 'elide_checks = "on"'
run_ok "${IRON}" build --release --report-elided
has '^kept +total +([^ ]*/)?src/main.iron:10 ' "manifest on reaches ironc"
run_ok "${IRON}" build --release --no-elide-checks --report-elided
has 'no check dropped: elide_checks is off' "the command line wins over the manifest"
run_ok "${IRON}" build --report-elided
has 'no check dropped: not a release build' "iron build without --release"
run_ok "${IRON}" run --release --report-elided
has '^kept +total ' "iron run --release"
manifest 'elide_checks = "off"'
run_ok "${IRON}" build --release --report-elided
has 'no check dropped: elide_checks is off' "manifest off"
run_ok "${IRON}" build --release --elide-checks --report-elided
has '^kept +total ' "--elide-checks over a manifest that says off"
manifest ''
run_ok "${IRON}" build --release --report-elided
has 'no check dropped: elide_checks is off' "absent key"
run_ok "${IRON}" test --elide-checks
run_ok "${IRON}" test --no-elide-checks
expect_fail "unknown flag '--elide-check'" "${IRON}" build --elide-check
expect_fail "unknown flag '--report-elided'" "${IRON}" test --report-elided
manifest 'elide_checks = "yes"'
expect_fail 'line 4: elide_checks must be "off" or "on" \(E0373\)' "${IRON}" build --release
cd ..

# ── The measurement compiler drops what the conditions allow ───────────────
if [ -x "${MEASURE}" ]; then
    IRON_ELIDE_FORCE=rules run_ok "${MEASURE}" build --release --elide-checks --report-elided prog.iron
    has '^elided +total +prog.iron:10 +pointer \[B1 B2 B4\] [0-9]+$' "forced: total"
    has '^note: --report-elided: [1-9][0-9]* checks dropped in 2 functions, 0 kept' "forced: summary"
    has 'IRON_ELIDE_FORCE=rules, measurement only' "forced: says so"
    [ "$(./prog)" = 36 ] || fail "forced: the program's output"
    # A test build keeps every check, forced or not.
    IRON_ELIDE_FORCE=rules run_ok "${MEASURE}" build --release --elide-checks --test --report-elided prog.iron
    has 'a test build keeps every check' "forced: test build"
    # A vouched callee keeps the caller's checks.
    cat > vouched.iron <<'IRON'
object Box2 {
    val n: Int
}

//iron:noborrow
func reviewed(b: *Box2) -> Int {
    return b.n
}

func main() {
    val b = heap Box2(4)
    println("{reviewed(b) + b.n}")
    free b
}
IRON
    IRON_ELIDE_FORCE=rules run_ok "${MEASURE}" build --release --elide-checks --report-elided vouched.iron
    has '^kept +main +vouched.iron:10 .*: reaches reviewed \(vouched\)$' "forced: vouched callee"
    expect_fail 'IRON_ELIDE_FORCE takes none, rules or all' env IRON_ELIDE_FORCE=maybe "${MEASURE}" build prog.iron
fi

echo "elide_checks_smoke OK"
