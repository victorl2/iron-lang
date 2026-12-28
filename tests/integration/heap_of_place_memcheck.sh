#!/usr/bin/env bash
# `heap v` of a value read from a place (#2934): the allocation owns a copy
# of the value, as a `shared` cell does (manual 6.2, 6.3), and `free` drops
# what the cell holds before it gives the cell back (#2394).
#   heap_of_place/*.iron   every kind of owner: an object that holds a
#       list, a String, a map, an object, an enum payload or an optional;
#       a map, a list (copied or moved explicitly), an enum, a String, a
#       tuple and an optional binding; a field, an element, a parameter
#       and another heap value; a `var` assigned after the allocation;
#       `heap v.take()`. Every mode accepts each. Built in the default
#       mode, with --release, --debug and --no-optimize, each prints its
#       expected output, with one drop for the place and one for the copy,
#       and runs without a memory error or a leak. The compiler before the change
#       gave the allocation the bytes of `v`: both freed the list, and the
#       allocation read what an assignment of `v` freed.
#   heap_of_place/arena_*.iron  the same into an arena with
#       allow_drop_skip: the arena does not drop the copy (6.6), so only a
#       memory error counts, not what is left at exit.
# map.iron, optional.iron and tuple.iron are not built with --debug, which
# does not build a heap Map, optional or tuple (#2942). The values that cannot be copied
# are heap_copy_shapes.iron in tests/compile_fail (E0286, E0328 in every
# mode).
# Usage: heap_of_place_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "heap_of_place_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

count=0
for f in "${TESTS}"/integration/heap_of_place/*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" ||
            { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    leaks=(--leak-check=full --errors-for-leak-kinds=definite)
    case "${name}" in arena_*) leaks=(--leak-check=no) ;; esac
    flavors=("" "--release" "--debug" "--no-optimize")
    # (a heap Map, optional or tuple does not build with --debug yet, #2942)
    case "${name}" in map|optional|tuple) flavors=("" "--release" "--no-optimize") ;; esac
    for flavor in "${flavors[@]}"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 "${leaks[@]}" \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 18 ] || fail "only ${count} fixtures found"
echo "heap_of_place_memcheck OK (${count} heap allocations of a value read from a place own a copy and run clean in four builds)"
