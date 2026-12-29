#!/usr/bin/env bash
# Borrow-check enforcement switches (#955): the flags, the manifest key, the
# hints, the default and the rules iron writes for vendored packages.
# Usage: borrow_switches_smoke.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-borrow-switches-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
expect_fail() {
    local re=$1; shift
    local out
    if out="$("$@" 2>&1)"; then fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
expect_ok() {
    local out
    out="$("$@" 2>&1)" || { echo "${out}"; fail "failed: $*"; }
}
cd "${WORK}"

# On Linux, sysfs reports a page of storage for this short text file.
# The checker must fail the short read before parsing the partial source.
if [ -r /sys/devices/system/cpu/online ]; then
    ln -s /sys/devices/system/cpu/online short.iron
    expect_fail 'cannot read complete source file' "${IRONC}" check short.iron
fi

# ── Single file: flags and hints ──────────────────────────────────────────
cat > ok.iron <<'IRON'
//iron:borrow
func checked() -> Int {
    return 1
}

//iron:noborrow
func raw() -> Int {
    return 2
}

//iron:noborrow
object Cell {
    val x: Int
    func get() -> Int {
        return self.x
    }
}

func main() {
    println("{checked() + raw() + Cell(3).get()}")
}
IRON
for flag in --borrow-check --borrow-check=on --borrow-check=strict --borrow-check=off --no-borrow-check; do
    expect_ok "${IRONC}" check ok.iron "${flag}"
    expect_ok "${IRON}" check ok.iron "${flag}"
done
[ "$("${IRONC}" run ok.iron --borrow-check=strict)" = 6 ] || fail "ironc run --borrow-check=strict"
[ "$("${IRONC}" run ok.iron)" = 6 ] || fail "ironc run"
expect_fail "takes off, on or strict, not 'maybe'" "${IRONC}" check ok.iron --borrow-check=maybe
expect_fail "takes off, on or strict, not ''" "${IRONC}" check ok.iron --borrow-check=
expect_fail "borrow-check-path takes" "${IRONC}" check ok.iron --borrow-check-path=vendor/
expect_ok "${IRONC}" check ok.iron --borrow-check-path=vendor/=off

# The hints draw no diagnostic, restated or not.
for flag in --borrow-check --no-borrow-check; do
    out="$("${IRONC}" check ok.iron "${flag}" 2>&1)"
    [ -z "${out}" ] || { echo "${out}"; fail "ironc check ok.iron ${flag} printed diagnostics"; }
done

printf '//iron:borrow\n//iron:noborrow\nfunc main() {\n}\n' > both.iron
expect_fail 'E0373' "${IRONC}" check both.iron
expect_fail 'contradict each other' "${IRONC}" check both.iron
printf '//iron:borow\nfunc main() {\n}\n' > typo.iron
out="$("${IRONC}" check typo.iron 2>&1)" || fail "a misspelled hint is a warning"
grep -q 'W0617' <<< "${out}" || { echo "${out}"; fail "no W0617 for //iron:borow"; }
grep -q 'borrow, noborrow' <<< "${out}" || { echo "${out}"; fail "hint list does not name the borrow hints"; }

# The formatter keeps both hints.
cp ok.iron fmt.iron
expect_ok "${IRONC}" fmt fmt.iron
[ "$(grep -c '^//iron:borrow$' fmt.iron)" = 1 ] || fail "fmt dropped //iron:borrow"
[ "$(grep -c '//iron:noborrow$' fmt.iron)" = 2 ] || fail "fmt dropped //iron:noborrow"

# ── Package: manifest key, flags, vendored code ───────────────────────────
mkdir -p pkg/src pkg/vendor/plain pkg/vendor/own/src
cd pkg
printf 'func main() {\n    println("{plain_one() + own_one()}")\n}\n' > src/main.iron
printf 'pub func plain_one() -> Int {\n    return 1\n}\n' > vendor/plain/plain.iron
printf 'pub func own_one() -> Int {\n    return 1\n}\n' > vendor/own/src/lib.iron
manifest() { printf '[package]\nname = "pkg"\nversion = "0.1.0"\n%s\n' "$1" > iron.toml; }
vendored() { printf '[package]\nname = "own"\nversion = "0.1.0"\ntype = "lib"\n%s\n' "$1" > vendor/own/iron.toml; }
vendored ''

for value in off on strict; do
    manifest "borrow_check = \"${value}\""
    expect_ok "${IRON}" check
    [ "$("${IRON}" run 2>/dev/null)" = 2 ] || fail "iron run with borrow_check = ${value}"
done
manifest ''
for flag in --borrow-check --borrow-check=strict --no-borrow-check; do
    expect_ok "${IRON}" check "${flag}"
    expect_ok "${IRON}" build "${flag}"
    expect_ok "${IRON}" test "${flag}"
done
expect_fail "unknown flag '--borrow-chek'" "${IRON}" check --borrow-chek
expect_fail "takes off, on or strict" "${IRON}" check --borrow-check=maybe

manifest 'borrow_check = "yes"'
expect_fail 'line 4: borrow_check must be "off", "on", "strict" or "changed" \(E0373\)' "${IRON}" check
expect_fail 'E0373' "${IRON}" build
expect_fail 'E0373' "${IRON}" test
manifest 'borrow_check = "on"'

# iron writes the package default, then the vendored rules.
out="$("${IRON}" build --verbose --borrow-check=strict 2>&1)" || { echo "${out}"; fail "iron build --verbose"; }
vendored 'borrow_check = "strict"'
expect_ok "${IRON}" check
vendored 'borrow_check = "nope"'
expect_fail 'invalid vendor/own/iron.toml: line 5: borrow_check must be' "${IRON}" check
expect_fail 'invalid vendor/own/iron.toml: line 5: borrow_check must be' "${IRON}" build
expect_fail 'invalid vendor/own/iron.toml: line 5: borrow_check must be' "${IRON}" test

# ── --report-borrow (#956) ────────────────────────────────────────────────
vendored 'borrow_check = "on"'
out="$("${IRON}" check --report-borrow 2>/dev/null)" || fail "iron check --report-borrow"
grep -qE '^verified +main +src/main.iron:1 +\[on\]$' <<< "${out}" || { echo "${out}"; fail "report: main"; }
grep -qE '^verified +own_one +vendor/own/src/lib.iron:1 +\[on\]$' <<< "${out}" || { echo "${out}"; fail "report: vendored with its own manifest"; }
grep -qE '^verified +plain_one +vendor/plain/plain.iron:1$' <<< "${out}" || { echo "${out}"; fail "report: vendored without a manifest is not enforced"; }
grep -qE '^package: 1 verified, 0 vouched, 0 unverified, 0 foreign$' <<< "${out}" || { echo "${out}"; fail "report: package totals"; }
grep -qE '^vendored: 2 verified, 0 vouched, 0 unverified, 0 foreign$' <<< "${out}" || { echo "${out}"; fail "report: vendored totals"; }
grep -qE '^standard library: [0-9]+ verified, [0-9]+ vouched, 0 unverified, [1-9][0-9]* foreign$' <<< "${out}" || { echo "${out}"; fail "report: standard library totals"; }
grep -q 'println' <<< "${out}" && fail "the text report lists standard library functions"
# The command line replaces the package default, not a vendored manifest.
out="$("${IRON}" check --report-borrow --no-borrow-check 2>/dev/null)" || fail "iron check --report-borrow --no-borrow-check"
grep -qE '^verified +main +src/main.iron:1$' <<< "${out}" || { echo "${out}"; fail "report: --no-borrow-check"; }
grep -qE '^verified +own_one +vendor/own/src/lib.iron:1 +\[on\]$' <<< "${out}" || { echo "${out}"; fail "report: flag reached vendored code"; }
if command -v python3 >/dev/null 2>&1; then
    "${IRON}" check --report-borrow=json 2>/dev/null > report.json || fail "iron check --report-borrow=json"
    python3 - report.json <<'PY' || fail "report.json"
import json, sys
r = json.load(open(sys.argv[1]))
assert r["version"] == 2
names = {(f["group"], f["name"]): f for f in r["functions"]}
assert names[("package", "main")]["stamp"] == "verified"
assert names[("package", "main")]["enforcement"] == "on"
assert names[("vendor", "plain_one")]["enforcement"] == "off"
assert r["totals"]["stdlib"]["foreign"] > 0
assert r["totals"]["stdlib"]["unverified"] == 0
keys = [(["package", "vendor", "stdlib"].index(f["group"]), f["file"], f["line"], f["name"]) for f in r["functions"]]
assert keys == sorted(keys)
PY
    "${IRON}" check --report-borrow=json 2>/dev/null > report2.json
    cmp -s report.json report2.json || fail "the JSON report differs between two runs"
fi
cd "${WORK}"
out="$("${IRONC}" check ok.iron --report-borrow 2>&1)" || fail "ironc check --report-borrow"
grep -qE '^vouched +raw ' <<< "${out}" || { echo "${out}"; fail "report: vouched function"; }
grep -qE '^vouched +Cell.get ' <<< "${out}" || { echo "${out}"; fail "report: method of a vouched object"; }
grep -qE '^verified +checked +ok.iron:2 +\[on\]$' <<< "${out}" || { echo "${out}"; fail "report: hinted function"; }
[ -z "$("${IRONC}" check ok.iron)" ] || fail "check without --report-borrow prints"
# Summaries (#964): the JSON form gives one for every function, the text
# form only one that is not the default. A declared summary comes from the
# standard library; user code may not declare one (#1132).
cat > summary.iron <<'IRON'
func first(p: *Int) -> *Int {
    return p
}

extern func getpid() -> Int32

func main() {
    val a = Arena(4096)
    a.reset()
}
IRON
out="$("${IRONC}" check summary.iron --report-borrow 2>&1)" || { echo "${out}"; fail "ironc check summary.iron"; }
grep -qE '^ +summary: p>result$' <<< "${out}" || { echo "${out}"; fail "report: inferred summary"; }
[ "$(grep -c 'summary:' <<< "${out}")" = 1 ] || { echo "${out}"; fail "report: a default summary is listed"; }
out="$("${IRONC}" check summary.iron --report-borrow=json 2>&1)" || fail "ironc check summary.iron json"
grep -q '"name": "Arena.reset", .*"summary": "resets(self)"' <<< "${out}" || { echo "${out}"; fail "json: declared summary of the standard library"; }
grep -q '"name": "first", .*"summary": "p>result"' <<< "${out}" || { echo "${out}"; fail "json: inferred summary"; }
grep -q '"name": "getpid", .*"summary": "none"' <<< "${out}" || { echo "${out}"; fail "json: default summary"; }
grep -q '"name": "main", .*"summary": "none"' <<< "${out}" || { echo "${out}"; fail "json: summary of a function with a body"; }
cat > bad_summary.iron <<'IRON'
//iron:summary text>result, globals(r)
extern func getenv(text: String) -> String

func main() {}
IRON
expect_fail 'E0382.*`//iron:summary` on `getenv`: summaries are inferred for Iron code and declared only by the standard library' "${IRONC}" check bad_summary.iron
expect_fail 'E0382' "${IRONC}" check bad_summary.iron --no-borrow-check
expect_fail 'belongs to the check command' "${IRONC}" build ok.iron --report-borrow
expect_fail 'takes text or json' "${IRONC}" check ok.iron --report-borrow=xml
cd pkg
expect_fail "unknown flag '--report-borrow'" "${IRON}" build --report-borrow
expect_fail "unknown flag '--report-borrow'" "${IRON}" test --report-borrow
mkdir -p tests
cat > tests/test_policy.iron <<'IRON'
func main() {
    val boxed = Box(1)
    val p = boxed.unwrap()
    boxed.free()
}
IRON
manifest 'borrow_check = "strict"'
expect_fail 'E0374' "${IRON}" test
expect_ok "${IRON}" test --no-borrow-check
manifest 'borrow_check = "off"'
expect_fail 'E0374' "${IRON}" test --borrow-check=strict
cd "${WORK}"

# ── The default is on, not strict (#3252) ─────────────────────────────────
# Precedence: the flag, then the manifest, then the default.
cat > freed.iron <<'IRON'
object Buffer {
    val id: Int
}

func main() {
    val buf = heap Buffer(99)
    free buf
    println("{buf.id}")
}
IRON
for verb in check build run test; do
    expect_fail 'E0375' "${IRONC}" "${verb}" freed.iron
done
expect_fail 'E0375' "${IRON}" check freed.iron
expect_fail 'E0375' "${IRON}" run freed.iron
expect_ok "${IRONC}" check freed.iron --borrow-check=off
expect_ok "${IRONC}" build freed.iron --borrow-check=off -o freed
# The build without the checker stops, with a message.
if out="$(./freed 2>&1)"; then fail "a freed object was read without a stop"; fi
grep -q 'stale pointer\|freed' <<< "${out}" || { echo "${out}"; fail "no message for a read of a freed object"; }

mkdir -p deflt/src deflt/tests deflt/vendor/lib
cd deflt
cp ../freed.iron src/main.iron
printf '[package]\nname = "deflt"\nversion = "0.1.0"\n' > iron.toml
for verb in check build run test; do
    expect_fail 'E0375' "${IRON}" "${verb}"
done
expect_ok "${IRON}" check --borrow-check=off
expect_ok "${IRON}" build --borrow-check=off
expect_ok "${IRON}" build --no-borrow-check
printf 'borrow_check = "off"\n' >> iron.toml
expect_ok "${IRON}" check
expect_ok "${IRON}" build
expect_fail 'E0375' "${IRON}" check --borrow-check=on
# A default is not strict: main calls vendored code that is not verified,
# and vendored code does not take the default.
printf '[package]\nname = "deflt"\nversion = "0.1.0"\n' > iron.toml
printf 'func main() {\n    println("{lib_read()}")\n}\n' > src/main.iron
cat > vendor/lib/lib.iron <<'IRON'
object LibBuffer {
    val id: Int
}

pub func lib_read() -> Int {
    val buf = heap LibBuffer(7)
    val id = buf.id
    free buf
    if id == 0 { return buf.id }
    return id
}
IRON
expect_ok "${IRON}" check
expect_fail 'E0381' "${IRON}" check --borrow-check=strict
cd "${WORK}"

echo "borrow_switches_smoke OK"
