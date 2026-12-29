#!/usr/bin/env bash
# The borrow checker's result cache (#959), through `iron` on a package:
# a run that uses the cache, cold or warm, prints the stamps and the
# diagnostics of a run that does not, and an edit analyzes what it should.
# Usage: borrow_cache.sh IRON_BIN
set -uo pipefail
# Small programs keep no table by default; these tests are about the table.
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
STRICT="$(cd "$(dirname "$0")" && pwd)/borrow_strict"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-borrow-cache-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/pkg/src"
cd "${WORK}/pkg"
TABLE=target/.iron-cache/borrow/table-v1.bin

cat > iron.toml <<'TOML'
[package]
name = "cached"
version = "0.1.0"
borrow_check = "on"
TOML

cat > src/util.iron <<'IRON'
pub object Buffer {
    pub val id: Int
}

func twice(n: Int) -> Int {
    return n * 2
}

pub func fine() -> Int {
    val buf = heap Buffer(1)
    val id = buf.id
    free buf
    return twice(id)
}
IRON

main_iron() {   # $1: lines above `peek`, $2: the value `main` adds
    {
        printf '%s' "$1"
        cat <<IRON
func peek() -> Int {
    val buf = heap Buffer(1)
    free buf
    return buf.id
}

func main() {
    println("{fine() + peek() + $2}")
}
IRON
    } > src/main.iron
}
main_iron "" 1

# One check: the report in $1.json with its `cache` member taken out and put
# in $1.cache, the diagnostics in $1.err. The check fails: `peek` uses a
# freed value and the package enforces the checker.
check() {
    local name=$1; shift
    "${IRON}" check --report-borrow=json "$@" > "${name}.raw" 2> "${name}.err" && fail "${name}: the check passed"
    grep -q '"version": 2' "${name}.raw" || { cat "${name}.err"; fail "${name}: no report"; }
    grep -q 'E0375' "${name}.err" || { cat "${name}.err"; fail "${name}: no E0375"; }
    [ "$(grep -c '^error' "${name}.err")" = 1 ] || { cat "${name}.err"; fail "${name}: other errors"; }
    grep '"cache":' "${name}.raw" > "${name}.cache" || true
    # The member before `cache` loses its comma with it.
    python3 - "${name}.raw" "${name}.json" <<'PY' || fail "${name}: report is not JSON"
import json, sys
report = json.load(open(sys.argv[1]))
report.pop("cache", None)
json.dump(report, open(sys.argv[2], "w"), indent=1, sort_keys=True)
PY
}
analyzed() { sed -n 's/.*"analyzed": \([0-9]*\).*/\1/p' "$1.cache"; }
loaded()   { sed -n 's/.*"loaded": \([0-9]*\).*/\1/p' "$1.cache"; }
same() {   # $1 and $2 printed the same stamps and the same diagnostics
    cmp -s "$1.json" "$2.json" || { diff "$1.json" "$2.json" | head -20; fail "stamps differ: $1 / $2"; }
    cmp -s "$1.err" "$2.err" || { diff "$1.err" "$2.err" | head -20; fail "diagnostics differ: $1 / $2"; }
}
command -v python3 >/dev/null 2>&1 || { echo "borrow_cache OK (skipped: no python3)"; exit 0; }

# ── No cache, cold, warm ──────────────────────────────────────────────────
check plain --no-borrow-cache
[ -s plain.cache ] && fail "--no-borrow-cache reported cache counts"
[ -e "${TABLE}" ] && fail "--no-borrow-cache wrote a table"

check cold
same plain cold
[ -s "${TABLE}" ] || fail "no table after a cold run"
[ "$(loaded cold)" = 0 ] || fail "a cold run loaded $(loaded cold)"
total="$(analyzed cold)"
[ "${total}" -gt 3 ] || fail "a cold run analyzed ${total}"

check warm
same plain warm
rest="$(analyzed warm)"   # global initializers: analyzed on every run
[ "$(( rest + $(loaded warm) ))" = "${total}" ] || fail "warm: ${rest} + $(loaded warm) is not ${total}"
[ "$(( rest * 4 ))" -lt "${total}" ] || fail "a warm run analyzed ${rest} of ${total}"

# ── A body edit: one function ─────────────────────────────────────────────
main_iron "" 2
check plain2 --no-borrow-cache
check edit
same plain2 edit
[ "$(analyzed edit)" = "$(( rest + 1 ))" ] || fail "a body edit analyzed $(analyzed edit), not $(( rest + 1 ))"

# ── Comments and blank lines: nothing ─────────────────────────────────────
sed -i.bak -e 's|^    return n \* 2$|    // doubled\n\n    return   n * 2   // here|' src/util.iron && rm -f src/util.iron.bak
check plain3 --no-borrow-cache
check relaid
same plain3 relaid
[ "$(analyzed relaid)" = "${rest}" ] || fail "a comment analyzed $(analyzed relaid), not ${rest}"

# ── The failing function moves: its diagnostics follow it ─────────────────
main_iron $'// moved down\n\n\n' 2
check plain4 --no-borrow-cache
check moved
same plain4 moved
[ "$(analyzed moved)" = "${rest}" ] || fail "a move analyzed $(analyzed moved), not ${rest}"
grep -q 'src/main.iron:7' moved.err || { cat moved.err; fail "the replayed diagnostic is not on the new line"; }
cmp -s plain2.err moved.err && fail "the diagnostics did not move"

# ── A damaged table is ignored and written again ──────────────────────────
head -c 64 /dev/urandom > "${TABLE}"
check damaged
same plain4 damaged
[ "$(loaded damaged)" = 0 ] || fail "a damaged table gave $(loaded damaged) results"
check healed
same plain4 healed
[ "$(analyzed healed)" = "${rest}" ] || fail "after a damaged table: analyzed $(analyzed healed), not ${rest}"

# ── Runs at the same time on one package ──────────────────────────────────
rm -f "${TABLE}"
pids=()
for i in 1 2 3 4 5 6; do
    ( "${IRON}" check --report-borrow=json > "par${i}.raw" 2> "par${i}.err"; true ) &
    pids+=("$!")
done
for pid in "${pids[@]}"; do wait "${pid}"; done
for i in 1 2 3 4 5 6; do
    python3 - "par${i}.raw" "par${i}.json" <<'PY' || fail "parallel run ${i}: report is not JSON"
import json, sys
report = json.load(open(sys.argv[1]))
report.pop("cache", None)
json.dump(report, open(sys.argv[2], "w"), indent=1, sort_keys=True)
PY
    same plain4 "par${i}"
done
ls target/.iron-cache/borrow/*.tmp >/dev/null 2>&1 && fail "a temporary table was left behind"
check after
same plain4 after
[ "$(analyzed after)" = "${rest}" ] || fail "after parallel runs: analyzed $(analyzed after), not ${rest}"

# ── The other commands take the flag ──────────────────────────────────────
out="$("${IRON}" build --no-borrow-cache 2>&1)" && fail "iron build passed with a use after free"
grep -q 'E0375' <<< "${out}" || { echo "${out}"; fail "iron build --no-borrow-cache"; }
out="$("${IRON}" build 2>&1)" && fail "iron build passed with a use after free"
grep -q 'E0375' <<< "${out}" || { echo "${out}"; fail "iron build"; }

# What strict reports of a call it cannot show to be right is kept too: a
# part of an interface value the call may replace (#3447). `iron check` may keep
# a table of its own in place of this one (#3515), so that is off for the two
# runs; a plain check has the same verdict.
for name in replaced_method replaced_known_write replaced_deep_lent accept_interface_part; do
    rm -rf "${WORK}/${name}"
    mkdir -p "${WORK}/${name}/src"
    cd "${WORK}/${name}"
    printf '[package]\nname = "kept"\nversion = "0.1.0"\nborrow_check = "strict"\n' > iron.toml
    cp "${STRICT}/${name}.iron" src/main.iron
    cold="$(IRON_CHECK_REUSE=off iron check 2>&1; echo "status $?")"
    [ -f "${TABLE}" ] || fail "${name}: no table"
    warm="$(IRON_CHECK_REUSE=off iron check 2>&1; echo "status $?")"
    [ "${cold}" = "${warm}" ] || { echo "${cold}"; echo "${warm}"; fail "${name}: another verdict from the table"; }
    for turn in first second; do
        plain="$(iron check 2>&1; echo "status $?")"
        [ "${cold}" = "${plain}" ] || { echo "${cold}"; echo "${plain}"; fail "${name}: another verdict, ${turn} plain check"; }
    done
    case "${name}" in
        replaced_*) grep -q 'error\[E0381\]' <<< "${warm}" || { echo "${warm}"; fail "${name}: accepted"; } ;;
        *) grep -q '^status 0$' <<< "${warm}" || { echo "${warm}"; fail "${name}: rejected"; } ;;
    esac
done

echo "borrow_cache OK (${total} functions, ${rest} analyzed warm)"
