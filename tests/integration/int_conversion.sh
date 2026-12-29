#!/usr/bin/env bash
# int_conversion.sh: the checked conversions between integer types,
# `n.to_int32() -> Result[Int32, RangeError]` and `n.to_int32_or(default)`
# (#2160).
#
#   matrix             every one of the 100 pairs of integer types, both
#                      forms, at the ends of the source and of the target
#                      type: the program and the output it must print are
#                      written by int_conversion/gen_matrix.py from the
#                      ranges alone
#   accept/uses        the receivers a program writes (literal, field,
#                      element, call, operation, narrower and unsigned
#                      types), `try`, `match`, `expect`, generic functions,
#                      a lambda
#   reject/*           what is not accepted, by error code (first line of
#                      each file: `-- expect: E0NNN`)
#   unused, one        the prelude holds the functions behind the methods a
#                      program writes and no other (analyzer/int_convert.h)
#
# Each accepted program is checked with the borrow checker on and strict,
# built in debug and with --release with warnings as errors (the library's
# own conversions must not warn), run, and its output compared. expect() on
# a value that does not fit must stop the program with its message, and a
# conversion whose Result is dropped warns (W0620).
#
# Usage: int_conversion.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/int_conversion"
WORK="$(mktemp -d -t iron-intconv-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

fail=0
note() { echo "FAIL: $*"; fail=1; }

python3 "${SRC}/gen_matrix.py" matrix.iron matrix.expected
lines="$(wc -l < matrix.expected | tr -d ' ')"
if [ "${lines}" -lt 600 ]; then note "matrix: only ${lines} conversions generated"; fi
cp "${SRC}/accept/uses.iron" "${SRC}/accept/uses.expected" .

for name in matrix uses; do
    file="${name}.iron"
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 \
            || grep -qE '^(warning|error)' check.log; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done
    for build in debug release; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        if ! "${IRONC}" build ${flag} --warnings-as-errors "${file}" -o "${WORK}/${name}_${build}" > build.log 2>&1; then
            note "${name}: ${build} build"; head -20 build.log; continue
        fi
        if grep -qE '^(warning|error)' build.log; then
            grep -E '^(warning|error)' build.log | head; note "${name}: ${build} build has a diagnostic"
        fi
        "./${name}_${build}" > out.txt 2>&1 || note "${name}: ${build} exits non-zero"
        if ! diff -u "${name}.expected" out.txt > diff.txt; then
            note "${name}: ${build} output differs"; head -40 diff.txt
        fi
    done
done

for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    want="$(head -1 "${file}" | sed -n 's/^-- expect: \(E[0-9]*\)$/\1/p')"
    if [ -z "${want}" ]; then note "reject/${name}: no '-- expect: E0NNN' first line"; continue; fi
    for mode in "--borrow-check=off" "--borrow-check=strict"; do
        if "${IRONC}" check ${mode} "${file}" > check.log 2>&1; then
            note "reject/${name}: accepted ${mode}"; continue
        fi
        got="$(grep -o '^error\[E[0-9]*\]' check.log | sort -u | tr -d '\n')"
        if [ "${got}" != "error[${want}]" ]; then
            note "reject/${name}: wanted ${want} alone, got ${got} ${mode}"; head -12 check.log
        fi
    done
done

# The fallback's argument is counted as the program wrote it.
"${IRONC}" check "${SRC}/reject/wrong_default.iron" > check.log 2>&1 || true
if ! grep -q "argument 1 type mismatch: expected 'Int8', got 'String'" check.log; then
    note "wrong_default: the message does not name argument 1 and Int8"
fi

# expect() on a value that does not fit stops the program: the message, a
# non-zero status, and nothing after it runs.
cat > stop.iron <<'IRON'
func wire(quantity: Int) -> Int32 {
    return quantity.to_int32().expect("the quantity fits the wire format")
}

func main() {
    println("{wire(2147483647)}")
    println("{wire(2147483648)}")
    println("not reached")
}
IRON
if "${IRONC}" build stop.iron -o "${WORK}/stop" > build.log 2>&1; then
    rc=0; bash -c "./stop > stop.out 2>&1" 2> /dev/null || rc=$?
    if [ "${rc}" = "0" ] || ! grep -q "the quantity fits the wire format" stop.out \
        || grep -q "not reached" stop.out || [ "$(head -1 stop.out)" != "2147483647" ]; then
        note "stop: expect on a value that does not fit (status ${rc})"; cat stop.out
    fi
else
    note "stop: build"; head -20 build.log
fi

# A conversion nobody reads warns like any other dropped Result, and plain
# Int32(x) keeps its meaning and its warning.
cat > dropped.iron <<'IRON'
func main() {
    val n = 300
    n.to_int8()
    println("{Int8(n)}")
}
IRON
"${IRONC}" check dropped.iron > check.log 2>&1 || note "dropped: check fails"
if [ "$(grep -c '^warning\[W0620\]' check.log)" != "1" ]; then
    note "dropped: no W0620 for a dropped conversion"; cat check.log
fi
if [ "$(grep -c '^warning\[W0601\]' check.log)" != "1" ]; then
    note "dropped: no W0601 for Int8(n)"; cat check.log
fi

# The prelude of a program holds only the conversions it writes (the forty
# functions cost every check about a third of an empty program's). A method
# is known by its name alone, so String.to_int() keeps the two functions of
# to_int: a program that converts no integer has those two and no other,
# and one that writes to_uint16_or has two more.
python3 - > unused.iron <<'PY'
names = []
for t in "int8 int16 int32 int64 int uint8 uint16 uint32 uint64 uint".split():
    for src in ("int", "uint"):
        names += ["__%s_to_%s" % (src, t), "__%s_to_%s_or" % (src, t)]
print("-- Other methods whose names start alike are not conversions of an integer.")
print("func main() {")
for i, n in enumerate(names):
    print("    val a%d = %s" % (i, n))
print('    println("{(7).to_string()} {\\"7\\".to_float().is_ok()} {\\"7\\".to_int().is_ok()}")')
print("}")
PY
"${IRONC}" check unused.iron > check.log 2>&1 || true
if [ "$(grep -c '^error\[E0200\]' check.log)" != "38" ] || [ "$(grep -c '^error\[E0320\]' check.log)" != "2" ] \
    || [ "$(grep -c "'__u\{0,1\}int_to_int' is private" check.log)" != "2" ]; then
    note "unused: a program that converts nothing has conversion functions in its prelude"
    grep -A2 '^error\[E0320\]' check.log | head -12
fi
sed 's/^func main() {$/func main() {\n    println("{(1).to_uint16_or(0)}")/' unused.iron > one.iron
"${IRONC}" check one.iron > check.log 2>&1 || true
if [ "$(grep -c '^error\[E0200\]' check.log)" != "36" ] || [ "$(grep -c '^error\[E0320\]' check.log)" != "4" ] \
    || [ "$(grep -c "'__u\{0,1\}int_to_uint16_or' is private" check.log)" != "2" ]; then
    note "one: a program that writes to_uint16_or has other functions than its two"
    grep '^error' check.log | sort | uniq -c | head
fi

if [ "${fail}" != "0" ]; then
    echo "int_conversion FAILED"
    exit 1
fi
echo "int_conversion OK"
