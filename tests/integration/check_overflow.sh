#!/usr/bin/env bash
# check_overflow.sh: a build that stops on integer overflow (#3613).
#
#   matrix      every integer type and operator at the ends of its range
#               (check_overflow/gen_matrix.py), checked and unchecked, in a
#               plain, --release, --debug and --no-optimize build: the same
#               output where the results fit, the message and the line of
#               each stop, and the wrapped result where nothing is checked
#   accept/*    programs that never overflow or wrap by name: the same
#               output checked (plain, --release, --debug) and unchecked
#   stop/*      one overflow each, in the places arithmetic is written: the
#               first line says `-- stops: LINE TEXT` (--release and --debug)
#   the rest    which builds check, the flags, the manifest key, compile-time
#               evaluation, and that nothing changes in a default build's C
#
# Usage: check_overflow.sh IRON_BIN REPO_ROOT
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
SRC="$(cd "$2" && pwd)/tests/integration/check_overflow"
WORK="$(mktemp -d -t iron-check-overflow-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0 2>/dev/null
unset IRON_PANIC_FORMAT

fail=0
note() { echo "FAIL: $*"; fail=1; }
build() {   # build SOURCE OUT FLAGS...
    local file=$1 out=$2; shift 2
    "${IRONC}" build "$@" "${file}" -o "${WORK}/${out}" > build.log 2>&1 && return 0
    note "build $* ${file}"; grep -A6 '^error' build.log | head -20; return 1
}
# Runs a program that must stop on an overflow at LINE with TEXT.
stops() {   # stops LABEL FILE LINE TEXT PROGRAM ARGS...
    local label=$1 file=$2 line=$3 text=$4 rc=0; shift 4
    { "$@" > out.txt 2> err.txt; } 2>/dev/null || rc=$?
    local want
    want="$(printf 'iron: integer overflow\n  site: %s:%s\n  operation: %s' "${file}" "${line}" "${text}")"
    [ "${rc}" -ge 128 ] && [ "$(cat err.txt)" = "${want}" ] && return 0
    note "${label}: status ${rc}, wanted a stop"; echo "${want}"; echo "  got:"; head -5 err.txt out.txt
}

modes=("" "--release" "--debug" "--no-optimize")
python3 "${SRC}/gen_matrix.py" .
[ "$(wc -l < matrix.cases)" -ge 250 ] || note "matrix: only $(wc -l < matrix.cases) cases"
for mode in "${modes[@]}"; do
    # shellcheck disable=SC2086
    build matrix.iron checked ${mode} --check-overflow || continue
    # shellcheck disable=SC2086
    build matrix.iron wrapping ${mode} --no-check-overflow || continue
    for prog in checked wrapping; do
        "./${prog}" > out.txt 2>&1 || note "matrix ${mode} ${prog}: exits non-zero"
        diff matrix.fits out.txt > diff.txt || { note "matrix ${mode} ${prog}: output"; head -10 diff.txt; }
    done
    while IFS=$'\t' read -r n line text wrapped; do
        stops "matrix ${mode} case ${n}" matrix.iron "${line}" "${text}" ./checked "${n}"
        got="$(./wrapping "${n}" 2>&1)"
        [ "${got}" = "${wrapped}" ] || note "matrix ${mode} case ${n}: ${text}: wrapped to ${got}, not ${wrapped}"
        [ "${fail}" = 0 ] || break
    done < matrix.cases
done

for path in "${SRC}"/accept/*.iron; do
    file="$(basename "${path}")"; cp "${path}" .
    for flags in "--check-overflow" "--release --check-overflow" "--debug" "--no-check-overflow"; do
        # shellcheck disable=SC2086
        build "${file}" prog ${flags} || continue
        ./prog > out.txt 2>&1 || note "${file} ${flags}: exits non-zero"
        diff "${path%.iron}.expected" out.txt > diff.txt || {
            note "${file} ${flags}: output"; head -10 diff.txt; }
    done
done

for path in "${SRC}"/stop/*.iron; do
    file="$(basename "${path}")"; cp "${path}" .
    read -r line text <<< "$(sed -n '1s/^-- stops: //p' "${path}")"
    [ -n "${text}" ] || { note "${file}: no '-- stops: LINE TEXT' first line"; continue; }
    for flags in "--release --check-overflow" "--debug"; do
        # shellcheck disable=SC2086
        build "${file}" prog ${flags} || continue
        stops "${file} ${flags}" "${file}" "${line}" "${text}" ./prog
        grep -q 'not reached' out.txt && note "${file} ${flags}: ran on after the stop"
    done
    build "${file}" prog || continue
    ./prog > out.txt 2>&1 || note "${file} unchecked: exits non-zero"
done

# ── Which builds check ────────────────────────────────────────────────────
cat > add.iron <<'IRON'
func add(a: Int32, b: Int32) -> Int32 {
    return a + b
}

func main() {
    println("{add(2147483647, 1)}")
}
IRON
while read -r want flags; do
    # shellcheck disable=SC2086
    build add.iron prog ${flags} || continue
    if [ "${want}" = checks ]; then
        stops "add ${flags}" add.iron 2 "2147483647 + 1 does not fit in Int32" ./prog
    elif [ "$(./prog 2>&1)" != "-2147483648" ]; then
        note "add ${flags}: does not wrap"
    fi
done <<'FLAGS'
wraps
wraps --release
wraps --no-optimize
wraps --debug --release
wraps --debug --no-check-overflow
wraps --check-overflow --no-check-overflow
checks --debug
checks --check-overflow
checks --release --check-overflow
checks --debug --release --check-overflow
checks --no-check-overflow --check-overflow
FLAGS
{ "${IRONC}" run --check-overflow add.iron > out.txt 2>&1; } 2>/dev/null && note "ironc run --check-overflow: exits 0"
grep -q 'operation: 2147483647 + 1 does not fit in Int32' out.txt || { note "ironc run --check-overflow"; head out.txt; }
{ IRON_PANIC_FORMAT=json ./prog; } > /dev/null 2> err.txt
grep -qF '{"panic":"integer_overflow","site":{"file":"add.iron","line":2},"operation":"2147483647 + 1 does not fit in Int32"}' err.txt \
    || { note "the stop as JSON"; cat err.txt; }

# ── Nothing changes without the check ─────────────────────────────────────
for d in plain off on; do mkdir -p "${d}"; done
(cd plain && "${IRONC}" build --emit-c ../matrix.iron > /dev/null 2>&1) || note "emit-c"
(cd off && "${IRONC}" build --emit-c --no-check-overflow ../matrix.iron > /dev/null 2>&1) || note "emit-c off"
(cd on && "${IRONC}" build --emit-c --check-overflow ../matrix.iron > /dev/null 2>&1) || note "emit-c on"
cmp -s plain/.iron-build/matrix.c off/.iron-build/matrix.c || note "--no-check-overflow changes the C of a default build"
grep -q 'iron_ck_\|IRON_CHECK_OVERFLOW' plain/.iron-build/matrix.c && note "a default build's C has overflow checks"
grep -q 'iron_ck_add_i8' on/.iron-build/matrix.c || note "a checked build's C has no overflow check"

# ── Checks that cannot fail are not written ───────────────────────────────
cp "${SRC}/proved.iron" .
mkdir -p proved
(cd proved && "${IRONC}" build --emit-c --check-overflow ../proved.iron > /dev/null 2>&1) || note "proved: emit-c"
grep -q 'IRON_NEVER_NEGATIVE' proved/.iron-build/proved.c || note "proved: nothing is said of the loop's counter"
sed -n 's/^.* Iron_kept(.*{$/kept/p; s/^.* Iron_proved_[a-z]*(.*{$/proved/p; /iron_ck_/s/.*/  check/p' \
    proved/.iron-build/proved.c > checks.txt
[ "$(grep -A1 '^kept' checks.txt | grep -c check)" -ge 1 ] || { note "proved: the check of kept() is missing"; cat checks.txt; }
grep -A1 '^proved' checks.txt | grep -q check && { note "proved: a check that cannot fail is kept"; cat checks.txt; }
build proved.iron prog --check-overflow && ./prog > out.txt 2>&1
diff "${SRC}/proved.expected" out.txt || note "proved: output"

# A common range guard can take the checks off the two counters, but
# not the accumulator. Above the limit the loop must still stop in order.
(cd on && "${IRONC}" build --emit-c --check-overflow ../counters.iron > /dev/null 2>&1) || note "counters: emit-c"
grep -q 'IRON_CK_RANGE(.*iron_ck_mul_i64' on/.iron-build/counters.c || note "counters: no range guard"
grep -q '= iron_ck_add_i64(' on/.iron-build/counters.c || note "counters: accumulator lost its check"

# ── Compile-time evaluation ───────────────────────────────────────────────
cat > ct.iron <<'IRON'
func next(a: Int) -> Int { return a * 9223372036854775807 }

func main() {
    val table = comptime next(3)
    println("{table}")
}
IRON
build ct.iron prog && [ "$(./prog)" = 9223372036854775805 ] || note "comptime wraps in a default build"
"${IRONC}" build --check-overflow ct.iron -o prog > build.log 2>&1 && note "comptime overflow accepted in a checked build"
grep -q '^error\[E0232\]: comptime: integer overflow: the result does not fit in Int' build.log \
    || { note "comptime overflow: message"; head build.log; }

# ── What wrapping_add and the like take ───────────────────────────────────
rejects() {   # rejects CODE STATEMENT
    printf 'func main() {\n    val a: Int8 = 5\n    val f = 1.5\n    val b: Int = 7\n    %s\n}\n' "$2" > bad.iron
    "${IRONC}" check bad.iron > check.log 2>&1 && { note "accepted: $2"; return; }
    grep -q "^error\[$1\]" check.log || { note "$2: wanted $1"; head -8 check.log; }
}
rejects E0217 'println("{a.wrapping_add(b)}")'
rejects E0216 'println("{a.wrapping_add()}")'
rejects E0216 'println("{a.wrapping_neg(a)}")'
rejects E0220 'println("{f.wrapping_mul(f)}")'

# ── A package: the key and the command line ───────────────────────────────
mkdir -p pkg/src
cp add.iron pkg/src/main.iron
cat >> pkg/src/main.iron <<'IRON'

test "adding" {
    assert(add(2147483647, 1) < 0)
}
IRON
cd pkg
manifest() { printf '[package]\nname = "pkg"\nversion = "0.1.0"\n\n[build]\n%s\n' "$1" > iron.toml; }
says() {   # says checks|wraps LABEL COMMAND...
    local want=$1 label=$2; shift 2
    { "$@" > ../out.txt 2>&1; } 2>/dev/null
    if grep -q 'operation: 2147483647 + 1 does not fit in Int32' ../out.txt; then got=checks; else got=wraps; fi
    [ "${got}" = "${want}" ] || { note "${label}: ${got}"; head -20 ../out.txt; }
}
manifest ''
says wraps "run without the key" "${IRON}" run
says checks "run --check-overflow" "${IRON}" run --check-overflow
says wraps "test without the key" "${IRON}" test
says checks "test --check-overflow" "${IRON}" test --check-overflow
manifest 'check_overflow = "on"'
says checks "the key on: run" "${IRON}" run
says checks "the key on: run --release" "${IRON}" run --release
says checks "the key on: test" "${IRON}" test
says wraps "the command line over the key" "${IRON}" run --no-check-overflow
says wraps "the command line over the key, test" "${IRON}" test --no-check-overflow
"${IRON}" build > ../build.log 2>&1 || { note "iron build with the key"; head ../build.log; }
manifest 'check_overflow = "off"'
says wraps "the key off: run --debug" "${IRON}" run --debug
says checks "--check-overflow over a key that says off" "${IRON}" run --check-overflow
manifest 'check_overflow = "yes"'
"${IRON}" build > ../build.log 2>&1 && note "check_overflow = \"yes\" accepted"
grep -q 'line 6: check_overflow must be "off" or "on" (E0373)' ../build.log || { note "the key's message"; head ../build.log; }
cd ..

[ "${fail}" = 0 ] || exit 1
echo "check_overflow OK"
