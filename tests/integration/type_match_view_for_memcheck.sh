#!/usr/bin/env bash
# An arm of a type match on the variable of a `for` loop, where code the
# arm runs replaces the element the variable is a copy of (#2192), under
# valgrind:
#   type_match_view_for/*.iron        the loop is over a list of interface
#       values, a list of optionals of one, an array of fixed size, a
#       bounded vector, a view, the variable of an outer loop, a field of
#       the receiver, of a global or of an object behind a handle, a
#       parameter taken by value, or a list of the function's own given to
#       a `var` parameter; the arm calls a function, a method or a function
#       value that assigns the element. A default build accepts each (with
#       --borrow-check=on each is E0377, but for the loop over a view,
#       #2204). The variable is the bytes of the element, copied without a
#       retain, so the arm reads its binding through a view held at the
#       element, which goes to the parked value when the element is
#       assigned: built in the default mode, with --release, --debug and
#       --no-optimize, each prints its expected output and runs without a
#       memory error or a leak. Before, all but plain_data.iron read freed
#       memory.
#   type_match_view_for_quiet.iron    arms that release nothing, a loop
#       over a temporary and one over an unordered list: every mode accepts
#       the file and its generated code holds no view.
# Usage: type_match_view_for_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "type_match_view_for_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

viewed=0
for f in "${TESTS}"/integration/type_match_view_for/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected in the default mode: ${f}"; }
    # The checker does not follow a loop over a view yet (#2204).
    if [ "${name}" != "view" ]; then
        for mode in "--borrow-check=on" "--borrow-check=strict"; do
            out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
            grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
        done
    fi
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    (cd "${work}" && cp "${f}" "${name}.iron" && "${IRONC}" build --emit-c "${name}.iron" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    grep -qE 'iron_match_hold(_view)?\(' "${work}/.iron-build/${name}.c" ||
        fail "no arm holds the element of its subject: ${f}"
    viewed=$((viewed + 1))
done
[ "${viewed}" -ge 14 ] || fail "only ${viewed} fixtures found"

quiet="${TESTS}/integration/type_match_view_for_quiet.iron"
for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
    out="$("${IRONC}" check "${quiet}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${quiet}"; }
done
(cd "${work}" && cp "${quiet}" quiet.iron && "${IRONC}" build --emit-c quiet.iron > quiet.log 2>&1) ||
    { cat "${work}/quiet.log"; fail "does not build: ${quiet}"; }
grep -qE 'iron_match_hold(_view)?\(' "${work}/.iron-build/quiet.c" &&
    fail "an arm that releases nothing holds a view: ${quiet}"
for flavor in "" "--release" "--debug" "--no-optimize"; do
    (cd "${work}" && "${IRONC}" build ${flavor} quiet.iron -o quiet.bin > quiet.log 2>&1) ||
        { cat "${work}/quiet.log"; fail "does not build (${flavor:-default}): ${quiet}"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/quiet.bin" > "${work}/quiet.out" 2> "${work}/quiet.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/quiet.vg" ] ||
        { cat "${work}/quiet.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${quiet}"; }
    printf '13\n6521\n6638\nnote 2\n7 11\n12\nnote 2\n1 9\nnote 2\n2 10\n' | cmp -s - "${work}/quiet.out" ||
        { cat "${work}/quiet.out"; fail "unexpected output (${flavor:-default}): ${quiet}"; }
done

echo "type_match_view_for_memcheck OK (${viewed} loops whose arm's element is replaced run clean in four builds, the arms that release nothing hold no view)"
