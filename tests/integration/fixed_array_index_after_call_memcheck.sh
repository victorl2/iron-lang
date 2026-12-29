#!/usr/bin/env bash
# An element or a slice of an array of fixed size or a bounded vector whose
# index or bound is computed by code that replaces an element of the array
# (#2899, tracked under #2892). The array keeps its elements in itself, so
# a read of it made before the index ran was a copy of its elements, and
# the element the index replaced and freed was then taken out of that copy:
# a build without the checker read freed memory. The array is now read after the index
# or the bounds, where the element then lies.
#
#   fixed_array_index_after_call/*.iron   a global, a local changed by a
#       closure, a `var` parameter, a bounded vector, a field of an element,
#       a bounded vector in a field of an object the index replaces whole,
#       elements that are enums and arrays, a slice (either bound), an array
#       inside an element of a list that the index replaces, computed and
#       variable indexes below the array (run once, before the index, as
#       written), and the element read as an argument, in an interpolation,
#       as a receiver and as an operand. Each builds in the default, the
#       release and the unoptimized build, prints its .expected, and runs
#       under valgrind with no memory error and no leak. Built by the
#       compiler before the change, every one of them read freed memory and
#       freed an element twice. The checker rejects each where it runs
#       (E0377 with --borrow-check=on): what it reports is unchanged.
#   The element assignment of such an array (`g[bump()] = x`) and its `get`
#   and `get_unchecked` are the same (#2892): the target of a store is found
#   after its index, and the two methods are the subscript.
#   narrowed_*.iron   the array in a `var` that a null check or a type test
#       narrowed (#2997).
# Usage: fixed_array_index_after_call_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "fixed_array_index_after_call_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
dir="${TESTS}/integration/fixed_array_index_after_call"

count=0
for f in "${dir}"/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=on 2>&1)" &&
        { echo "${out}"; fail "accepted with --borrow-check=on: ${f}"; }
    grep -q "E0377" <<< "${out}" || { echo "${out}"; fail "not E0377 with --borrow-check=on: ${f}"; }
    for flag in "" "--release" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "memory error, leak or stop (${flag:-default}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (${flag:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 18 ] || fail "only ${count} fixtures found"

echo "fixed_array_index_after_call_memcheck OK (${count} programs, default, release and unoptimized, under valgrind)"
