#!/usr/bin/env bash
# library_list_before_element.sh IRON_BIN -- a library with a type that holds
# a list of objects declared after it (an enum whose payload is a list of
# objects that hold the enum). The functions of such a list are declared
# ahead of the list, and the archive did not compile: they are `static`
# there (#4206). The program that links it copies and drops such values.
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
SRC="$(cd "$(dirname "$0")" && pwd)/library_list_before_element"
WORK="$(mktemp -d -t iron-library-list-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/src"
cd "${WORK}"
printf '[package]\nname = "trees"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cp "${SRC}/lib.iron" src/lib.iron

packed() {
    printf '%s\n' "-- @file: \"$1\" @line: 1 @lines: $(wc -l < "$2" | tr -d ' ')"
    cat "$2"
}

for flag in "" --release; do
    rm -rf target .iron-build
    "${IRON}" build ${flag} > build.log 2>&1 || { cat build.log; fail "library ${flag}"; }
    if grep -qE '(error|warning):' build.log; then cat build.log; fail "the C of the library ${flag} has a message"; fi
    { packed trees.iron-stub target/trees.iron-stub; packed src/main.iron "${SRC}/main.iron"; } > package.iron
    "${IRONC}" build ${flag} --packed-source package.iron -Ltarget -ltrees -o app > build.log 2>&1 ||
        { cat build.log; fail "program ${flag}"; }
    ./app > out.txt 2>&1 || { cat out.txt; fail "program ${flag} does not run"; }
    diff "${SRC}/main.expected" out.txt || fail "program ${flag} prints something else"
done
echo "library_list_before_element OK"
