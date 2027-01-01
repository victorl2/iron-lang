#!/usr/bin/env bash
# library_prelude.sh: a library uses the standard library as a program does
# (#2540), prelude and imports. The program links it through its stub and
# calls the same functions itself, in a debug and a --release build. What a
# stub cannot describe yet (Channel, Mutex, RWLock) is refused by name.
# Usage: library_prelude.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
SRC="$(cd "$(dirname "$0")" && pwd)/library_prelude"
WORK="$(mktemp -d -t iron-library-prelude-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
ulimit -c 0
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"
printf '[package]\nname = "sbl"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cp "${SRC}/lib.iron" src/lib.iron

packed() {
    printf '%s\n' "-- @file: \"$1\" @line: 1 @lines: $(wc -l < "$2" | tr -d ' ')"
    cat "$2"
}

for flag in "" --release; do
    rm -rf target .iron-build
    "${IRON}" build ${flag} > build.log 2>&1 || { cat build.log; fail "library ${flag}"; }
    if grep -qE '^error' build.log; then cat build.log; fail "library ${flag} reports an error"; fi
    stub=target/sbl.iron-stub
    [ -f "${stub}" ] || fail "no stub"
    for module in json math; do
        grep -qx "import ${module}" "${stub}" || fail "the stub does not import ${module}"
    done
    # Only declarations of the library, none of the prelude's.
    if grep -E '^(pub )?(nocopy )?object (Map|Set|StringBuilder|Box)|^patch object (String|List|Int)' "${stub}"; then
        fail "the stub declares the standard library"
    fi
    { packed sbl.iron-stub "${stub}"; packed src/main.iron "${SRC}/main.iron"; } > "${WORK}/package.iron"
    "${IRONC}" build ${flag} --packed-source "${WORK}/package.iron" -Ltarget -lsbl -o "${WORK}/app" \
        > build.log 2>&1 || { cat build.log; fail "program ${flag}"; }
    "${WORK}/app" > out.txt 2>&1 || { cat out.txt; fail "program ${flag} does not run"; }
    diff "${SRC}/main.expected" out.txt || fail "program ${flag} prints something else"
done

for type in 'Channel[Int]' 'Mutex[Int]' 'RWLock[Int]'; do
    printf 'pub func give(c: %s) { println("x") }\n' "${type}" > src/lib.iron
    if "${IRON}" build > build.log 2>&1; then fail "a library names ${type}"; fi
    grep -q "error\[E0202\]: a library cannot use '${type%%\[*}' yet" build.log ||
        { cat build.log; fail "${type}: another message"; }
done
echo "library_prelude OK"
