#!/usr/bin/env bash
# `x is T` and a binding that code the block cannot see can replace (#2022):
#   type_test_narrowing/reject/*.iron   the binding is a global `var`, a
#       `var` a closure captures, or a `var` parameter of a function that
#       has another parameter through which the caller's variable can be
#       reached or that calls a function value, and the block uses a field
#       of T. Each is E0348, and nothing else, in the default mode, with
#       --borrow-check=on and with --borrow-check=strict. Before, each was
#       accepted in every mode and read the new value as the old type.
#       The forms_*.iron fixtures (#2031) hold several cases each (the
#       forms of the test, the kinds of closure, bodies the compiler
#       copies) and mark every line that must be reported with `// E0348`:
#       E0348 is reported on exactly those lines.
#   type_test_narrowing/accept/*.iron   what the rule leaves alone (a `val`,
#       a `var` nothing else reaches, a `var` parameter alone, the test
#       itself, the interface's own methods) and the `match` form: accepted
#       in the three modes, and each prints its expected output; under
#       valgrind where there is one, without a memory error or a leak.
#   type_test_narrowing/match_form/*.iron  the `match` the help of E0348
#       names, for a rejected program: a default build accepts it and it
#       prints the value the arm matched; with the checker on the
#       replacement under the arm is E0377.
#   type_test_narrowing/gaps/*.iron     KNOWN GAPS: shapes the rule does
#       not cover yet (a global given to a `var` parameter, a function value
#       handed on or called by a method, a `shared` handle parameter). They
#       are accepted today and read invalid memory. When one is rejected
#       this test fails so that the fixture is moved to reject/.
# A test of a path of fields (`if self.shape is Circle`, `if p.note != null`)
# narrows the path until other code may have replaced the field (#2080):
#   v4-fail/regressions/field_{type_test,null_check,narrowing}_*.iron  the read after a call, an assignment
#       that may write the field, or in a body that runs later, and an
#       operand used in place before a later operand that may replace the
#       field. The regression suite checks the code of each in the default
#       mode; here each is also rejected with the borrow checker on and
#       strict, since the rule must hold in every mode.
#   type_test_narrowing/accept/field_path_kept.iron   what stays narrowed.
# Usage: type_test_narrowing.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
dir="${TESTS}/integration/type_test_narrowing"
fail() { echo "FAIL: $*"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

rejected=0
marked=0
for f in "${dir}"/reject/*.iron; do
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0348\]' <<< "${out}" || { echo "${out}"; fail "no E0348 (${mode:-default}): ${f}"; }
        grep 'error\[' <<< "${out}" | grep -qv 'error\[E0348\]' &&
            { echo "${out}"; fail "an error other than E0348 (${mode:-default}): ${f}"; }
        grep -q 'help: use `match ' <<< "${out}" || { echo "${out}"; fail "the help does not name match (${mode:-default}): ${f}"; }
        # A fixture that marks lines with `// E0348` (one code for each
        # error on the line) is reported on exactly those lines: the
        # unmarked lines beside them read the same binding through the
        # interface, or narrow a binding nothing can replace.
        if grep -q '// E0348' "${f}"; then
            want="$(grep -n '// E0348' "${f}" | while IFS=: read -r line text; do
                        for code in $(grep -oE 'E[0-9]{4}' <<< "${text##*//}"); do echo "${line}"; done
                    done | sort -n | paste -sd' ')"
            got="$(grep -A1 '^error\[E0348\]' <<< "${out}" | grep -oE '\.iron:[0-9]+:' |
                   grep -oE '[0-9]+' | sort -n | paste -sd' ')"
            [ "${got}" = "${want}" ] ||
                fail "E0348 on lines [${got}], marked [${want}] (${mode:-default}): ${f}"
            marked=$((marked + 1))
        fi
    done
    rejected=$((rejected + 1))
done
[ "${rejected}" -ge 17 ] || fail "only ${rejected} rejected fixtures found"
[ "${marked}" -ge 15 ] || fail "only ${marked} runs compared line by line"

field_rejected=0
for f in "${TESTS}"/integration/v4-fail/regressions/field_type_test_*.iron "${TESTS}"/integration/v4-fail/regressions/field_null_check_*.iron "${TESTS}"/integration/v4-fail/regressions/field_narrowing_*.iron; do
    want="$(sed -n 's/^-- @expected-error: \(E[0-9]*\).*/\1/p' "${f}" | head -1)"
    [ -n "${want}" ] || fail "no expected error in ${f}"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q "error\[${want}\]" <<< "${out}" || { echo "${out}"; fail "no ${want} (${mode:-default}): ${f}"; }
    done
    field_rejected=$((field_rejected + 1))
done
[ "${field_rejected}" -ge 13 ] || fail "only ${field_rejected} rejected field path fixtures found"

have_valgrind=0
command -v valgrind > /dev/null 2>&1 && have_valgrind=1
accepted=0
for f in "${dir}"/accept/*.iron "${dir}"/match_form/*.iron; do
    name="$(basename "${f}" .iron)"
    if [ "$(basename "$(dirname "${f}")")" = "match_form" ]; then
        out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected (default): ${f}"; }
        for mode in "--borrow-check=on" "--borrow-check=strict"; do
            out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
            grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode}): ${f}"; }
        done
    else
        for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
            out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
        done
    fi
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        if [ "${have_valgrind}" -eq 1 ]; then
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        else
            "${work}/${name}.bin" > "${work}/${name}.out" 2> /dev/null ||
                fail "failure at run time (${flavor:-default}): ${f}"
        fi
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    accepted=$((accepted + 1))
done
[ "${accepted}" -ge 3 ] || fail "only ${accepted} accepted fixtures found"

gaps=0
for f in "${dir}"/gaps/*.iron; do
    out="$("${IRONC}" check "${f}" 2>&1)" ||
        { echo "${out}"; fail "a known gap is closed, move the fixture to type_test_narrowing/reject: ${f}"; }
    gaps=$((gaps + 1))
done

echo "type_test_narrowing OK (${rejected} rejected with E0348 in three modes; ${field_rejected} field path fixtures rejected in three modes; ${accepted} accepted (one as the match form) ran clean in two builds; ${gaps} known gaps still accepted)"
