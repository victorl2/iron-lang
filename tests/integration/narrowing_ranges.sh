#!/usr/bin/env bash
# A conversion to a narrower integer type warns (W0601) unless the compiler
# knows the value fits (#2120):
#
#   - known.iron: constants through `val` bindings, values a comparison
#     bounds, loop counters, arithmetic that stays in range, variables
#     clamped by assignment. No warning, so it builds under
#     --warnings-as-errors, and it prints the values it converted;
#   - unknown.iron: every line marked `-- W0601` warns and no other line
#     does: unchecked values, checks that do not dominate, assignments,
#     variables a call or a closure may change, ranges that are too wide;
#   - constant.iron: a constant expression that does not fit is E0311 on
#     the marked lines only, with no warning.
#
# Usage: narrowing_ranges.sh IRONC_BIN REPO_ROOT
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
FIX="${ROOT}/tests/integration/narrowing_ranges"
WORK="$(mktemp -d -t iron-narrowing-ranges-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
cd "${WORK}"

# lines_of LEVEL CODE: the lines ${out} reports CODE at, in order.
lines_of() {
    grep -A1 "^$1\[$2\]" <<< "${out}" | sed -n 's/^ *--> .*:\([0-9]*\):[0-9]*$/\1/p' | sort -n | tr '\n' ' '
}
# marked FILE CODE: the lines of FILE that end in `-- CODE`.
marked() {
    grep -n -- "-- $2\$" "$1" | cut -d: -f1 | tr '\n' ' '
}

# 1. Known to fit: nothing is reported, and the values are the values.
out="$("${IRONC}" check --warnings-as-errors "${FIX}/known.iron" 2>&1)" \
    || { echo "${out}"; fail "known.iron does not check under --warnings-as-errors"; }
[ -z "${out}" ] || { echo "${out}"; fail "known.iron reports"; }
"${IRONC}" build --warnings-as-errors "${FIX}/known.iron" -o known > build.log 2>&1 \
    || { cat build.log; fail "known.iron does not build"; }
./known > known.out 2>&1 || { cat known.out; fail "known.iron failed"; }
diff -u "${FIX}/known.expected" known.out || fail "known.iron printed something else"

# 2. Not known to fit: W0601 on the marked lines, and only there.
out="$("${IRONC}" check "${FIX}/unknown.iron" 2>&1)" \
    || { echo "${out}"; fail "unknown.iron does not check"; }
got="$(lines_of warning W0601)"
want="$(marked "${FIX}/unknown.iron" W0601)"
[ -n "${want}" ] || fail "unknown.iron has no marked line"
[ "${got}" = "${want}" ] || { echo "${out}"; fail "W0601 at '${got}', wanted '${want}'"; }
others="$(grep '^warning\|^error' <<< "${out}" | grep -v '^warning\[W0601\]')"
[ -z "${others}" ] || { echo "${others}"; fail "unknown.iron reports something that is not W0601"; }
# A constant binding that does not fit: the warning says what the value is.
grep -q "^warning\[W0601\]: narrowing cast from 'Int' to 'Int16' loses data: the value is 100000$" <<< "${out}" \
    || fail "the warning for a constant binding does not name the value"
if "${IRONC}" check --warnings-as-errors "${FIX}/unknown.iron" > /dev/null 2>&1; then
    fail "unknown.iron checks under --warnings-as-errors"
fi

# 3. A constant expression that does not fit is an error, not a warning.
if out="$("${IRONC}" check "${FIX}/constant.iron" 2>&1)"; then fail "constant.iron accepted"; fi
got="$(lines_of error E0311)"
want="$(marked "${FIX}/constant.iron" E0311)"
[ "${got}" = "${want}" ] || { echo "${out}"; fail "E0311 at '${got}', wanted '${want}'"; }
others="$(grep '^warning\|^error\[' <<< "${out}" | grep -v '^error\[E0311\]')"
[ -z "${others}" ] || { echo "${others}"; fail "constant.iron reports something that is not E0311"; }

echo "narrowing_ranges OK"
