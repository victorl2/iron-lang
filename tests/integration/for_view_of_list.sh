#!/usr/bin/env bash
# A `for` loop over a view of a list made in the loop header is the loop
# over the list (#2357):
#   for_view_of_list/*.iron   every file has loops over `xs.view()`,
#       `xs.view_mut()` or `xs.view_mut().as_view()`. Built again with the
#       views taken out of the loop headers, the generated C is the same,
#       byte for byte: the loop pins its list and its variable is kept as
#       the variable of a loop over the list is. Before, a loop over a view
#       pinned nothing and had no place for its element, so the list could
#       grow or lose elements under it with nothing to stop the program,
#       and the variable was not kept for the round.
#       The accepted ones (those with an .expected file) are accepted in
#       the three modes, print their expected output and run without a
#       memory error or a leak, in the default build and with --release.
#   for_view_of_list/read_in_place.iron, heap_list.iron   the views a loop
#       still reads as views (a slice, a binding, a parameter, a view of an
#       array of fixed size, of a bounded vector, the bytes of a String; a
#       view of a `heap` list, which is a handle): their first line says
#       "stays a view", and they run as before. A file that says
#       "-- leaks:" is run without leak checking.
#   v4/regressions/for_view_list_*_panics.iron   the list grows, loses
#       elements, is emptied or replaced under such a loop by a function
#       value the checker does not follow: the pin of the loop stops the
#       program (the fixture runner checks the panic; here, that valgrind
#       sees no invalid read before it).
# Usage: for_view_of_list.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
have_valgrind=1
command -v valgrind > /dev/null 2>&1 || have_valgrind=0

header='^( *for [A-Za-z_][A-Za-z0-9_]* in .*)\.view(_mut)?\(\)(\.as_view\(\))? \{'
same=0
for f in "${TESTS}"/integration/for_view_of_list/*.iron; do
    name="$(basename "${f}" .iron)"
    [ "$(head -1 "${f}")" = "-- stays a view" ] && continue
    grep -qE "${header}" "${f}" || fail "no loop over a view of a list: ${f}"
    mkdir -p "${work}/view" "${work}/list"
    cp "${f}" "${work}/view/${name}.iron"
    sed -E "s/${header}/\1 {/" "${f}" > "${work}/list/${name}.iron"
    grep -qE "${header}" "${work}/list/${name}.iron" && fail "a view is left in a loop header: ${f}"
    for side in view list; do
        (cd "${work}/${side}" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
            { cat "${work}/${side}/${name}.log"; fail "does not build (${side}): ${f}"; }
    done
    cmp -s "${work}/view/.iron-build/${name}.c" "${work}/list/.iron-build/${name}.c" ||
        { diff "${work}/view/.iron-build/${name}.c" "${work}/list/.iron-build/${name}.c" | head -20
          fail "the loop over a view is not the loop over the list: ${f}"; }
    grep -q 'iron_list_iter_pin(' "${work}/view/.iron-build/${name}.c" ||
        fail "no loop pins its list: ${f}"
    same=$((same + 1))
done
[ "${same}" -ge 2 ] || fail "only ${same} fixtures found"

ran=0
for f in "${TESTS}"/integration/for_view_of_list/*.expected; do
    src="${f%.expected}.iron"
    name="$(basename "${src}" .iron)"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${src}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${src}"; }
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${src}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${src}"; }
        leak="--leak-check=full --errors-for-leak-kinds=definite"
        grep -q '^-- leaks: ' "${src}" && leak="--leak-check=no"
        if [ "${have_valgrind}" -eq 1 ]; then
            valgrind -q --error-exitcode=77 ${leak} \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error, leak or failure at run time (${flavor:-default}, exit ${rc}): ${src}"; }
        else
            "${work}/${name}.bin" > "${work}/${name}.out" 2> /dev/null || fail "failure at run time (${flavor:-default}): ${src}"
        fi
        cmp -s "${work}/${name}.out" "${f}" ||
            { diff "${work}/${name}.out" "${f}"; fail "unexpected output (${flavor:-default}): ${src}"; }
    done
    ran=$((ran + 1))
done
[ "${ran}" -ge 3 ] || fail "only ${ran} fixtures with an expected output"

stops=0
for f in "${TESTS}"/integration/v4/regressions/for_view_list_*_panics.iron; do
    name="$(basename "${f}" .iron)"
    grep -qE "${header}" "${f}" || fail "no loop over a view of a list: ${f}"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" ||
        { echo "${out}"; fail "rejected with strict, make it a compile_fail fixture: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    if [ "${have_valgrind}" -eq 1 ]; then
        (cd "${work}" && exec valgrind -q "./${name}.bin" > "${name}.out" 2> "${name}.vg") 2> /dev/null
    else
        (cd "${work}" && exec "./${name}.bin" > "${name}.out" 2> "${name}.vg") 2> /dev/null
    fi
    rc=$?
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" && { cat "${work}/${name}.vg"; fail "freed memory read: ${f}"; }
    [ "${rc}" -eq 134 ] && grep -q '^iron: list changed while a pointer to one of its elements is in use' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "not stopped by the pin of the loop (exit ${rc}): ${f}"; }
    stops=$((stops + 1))
done
[ "${stops}" -ge 4 ] || fail "only ${stops} fixtures of a list changed under the loop"

echo "for_view_of_list OK (${same} files generate the C of the loop over the list, ${ran} run clean, ${stops} stopped by the pin)"
