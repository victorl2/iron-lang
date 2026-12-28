#!/usr/bin/env bash
# A list of a library's objects that a library function returns (#2967),
# under valgrind. A program that only received such lists, and never wrote a
# list of that type itself, was given a list type without the glue of its
# elements: their `drop` blocks did not run, what they owned was lost, and
# a copy of the list shared the buffers of its elements with the original.
#
#   library_object_lists/lib.iron     the library: objects that own a list,
#       a String or other objects, one that owns nothing and has a `drop`
#       block, a nocopy one, and the functions that return lists of them
#   library_object_lists/programs/    one way of using such a list for each
#       program, each on its own: a list literal of the same type anywhere
#       in the program hid the fault
#
# Each program is built against the library with nothing set, with
# --release, with --borrow-check=on and with --borrow-check=off. It prints
# what the library's source and the program print when built as one program,
# and runs without a memory error or a leak.
# Usage: library_object_lists_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
SRC="$2/integration/library_object_lists"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "library_object_lists_memcheck SKIPPED (no valgrind)"; exit 0; }
IRON="$(dirname "${IRONC}")/iron"
[ -x "${IRON}" ] || fail "no iron next to ${IRONC}"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
mkdir -p "${work}/rows/src"
cp "${SRC}/lib.iron" "${work}/rows/src/lib.iron"
printf '[package]\nname = "rows"\nversion = "0.1.0"\ntype = "lib"\n' > "${work}/rows/iron.toml"
(cd "${work}/rows" && PATH="$(dirname "${IRONC}"):${PATH}" "${IRON}" build > build.log 2>&1) ||
    { cat "${work}/rows/build.log"; fail "the library does not build"; }
stub="${work}/rows/target/rows.iron-stub"
[ -f "${stub}" ] || fail "the library wrote no stub"
cd "${work}" || fail "no work directory"
count=0
failed=0
for f in "${SRC}"/programs/*.iron; do
    name="$(basename "${f}" .iron)"
    cat "${SRC}/lib.iron" "${f}" > one.iron
    "${IRONC}" build one.iron -o one.bin > one.log 2>&1 ||
        { cat one.log; fail "does not build as one program: ${f}"; }
    ./one.bin > want || fail "fails as one program: ${f}"
    [ -s want ] || fail "prints nothing: ${f}"
    {
        printf '%s\n' "-- @file: \"rows.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
        cat "${stub}"
        printf '%s\n' "-- @file: \"${name}.iron\" @line: 1"
        cat "${f}"
    } > package.iron
    for flag in "" --release --borrow-check=on --borrow-check=off; do
        "${IRONC}" build ${flag} --packed-source package.iron -Lrows/target -lrows \
            -o linked.bin > linked.log 2>&1 ||
            { cat linked.log; fail "does not build (${flag:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            ./linked.bin > got 2> vg
        rc=$?
        if [ "${rc}" -ne 0 ] || [ -s vg ] || ! cmp -s want got; then
            echo "FAIL: ${name} (${flag:-default}): exit ${rc}"
            head -20 vg
            diff want got | head -20
            failed=$((failed + 1))
        fi
    done
    count=$((count + 1))
done
[ "${count}" -ge 21 ] || fail "only ${count} programs found"
[ "${failed}" -eq 0 ] || fail "${failed} runs failed"
echo "library_object_lists_memcheck OK (${count} programs, four builds each)"
