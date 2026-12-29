#!/usr/bin/env bash
# `x is T` and a binding that code the block cannot see can replace (#2022):
#   type_test_narrowing/reject/*.iron   the binding is a global `var`, a
#       `var` a closure captures, or a `var` parameter of interface type
#       (in any function: the rule is read from the signature), and the
#       block uses a field of T. Each is E0348, and nothing else, in the
#       unchecked mode, with --borrow-check=on and with
#       --borrow-check=strict. Before, each was
#       accepted in every mode and read the new value as the old type.
#       The forms_*.iron fixtures (#2031) hold several cases each (the
#       forms of the test, the kinds of closure, bodies the compiler
#       copies) and mark every line that must be reported with `// E0348`:
#       E0348 is reported on exactly those lines.
#   type_test_narrowing/accept/*.iron   what the rule leaves alone (a `val`,
#       a local `var` no closure captures, a read-only parameter, the test
#       itself, the interface's own methods) and the `match` form: accepted
#       in the three modes, and each prints its expected output; under
#       valgrind where there is one, without a memory error or a leak.
#   type_test_narrowing/match_form/*.iron  the `match` the help of E0348
#       names, for a rejected program: a build without the checker accepts it and it
#       prints the value the arm matched; with the checker on the
#       replacement under the arm is E0377.
# A test of a path of fields (`if self.shape is Circle`, `if p.note != null`)
# narrows the path until other code may have replaced the field (#2080):
#   v4-fail/regressions/field_{type_test,null_check,narrowing}_*.iron  the read after a call, an assignment
#       that may write the field, or in a body that runs later, and an
#       operand used in place before a later operand that may replace the
#       field. The regression suite checks the code of each in the default
#       mode; here each is also rejected with the borrow checker on and
#       strict, since the rule must hold in every mode.
#   type_test_narrowing/accept/field_path_kept.iron   what stays narrowed.
# A null check narrows a field of a `var` local and of a `var` parameter
# by the same rule (#1838); a field of a global `var` or of a `var` that a
# closure captures is not narrowed:
#   v4-fail/regressions/field_null_check_var_root_*.iron   the read after
#       the variable is assigned (also in an inner block, in a loop, by a
#       `defer`), after a call, after a write through a second `var`
#       parameter, and under a check that does not count.
#   type_test_narrowing/accept/var_root_field_null_check_kept.iron   what
#       stays narrowed; main rejected it before.
# A null check does not narrow a global `var` (#1588): any function, and
# any thread, may assign it after the check.
#   v4-fail/regressions/global_var_null_check_*.iron  a use of the value
#       under the check (a field, a method, arithmetic, an argument), in
#       each form of the check. Each is the error the use is without the
#       check, in the three modes, with a note at the read that says why
#       the check did not count. Before, the checker accepted each and the
#       generated C did not compile.
#   v4/regressions/global_var_null_check_bound.iron   the form to write
#       (`val v = g`, then test `v`), run by the regression suite.
# A null check does not narrow a `var` that a closure captures, and does
# not count for a `var` in a `defer` body; it ends where the binding is
# given to a `var` parameter of an optional type (#1672, #2161).
#   v4-fail/regressions/binding_null_check_*.iron     each is rejected in
#       the three modes with the error named in its first line, and with
#       the note named in its second line when it has one. Before, the
#       checker accepted each; the captured and `defer` programs printed
#       the value of a null, the `var` argument ones failed in the C
#       compiler.
#   type_test_narrowing/accept/binding_null_check_kept.iron   what stays
#       narrowed, and the forms to write.
# A null check narrows a `var` parameter, which is the caller's variable,
# until the next call or the next write to anything but a local of the
# function (#2219): the rule of a field path.
#   v4-fail/regressions/binding_null_check_var_param_*.iron   the read
#       after a call, a write through another name, a `copy` block, a
#       `to_string`, a match that binds a payload, an inner block with a
#       `defer`, in a loop, and an operand used in place before a later
#       operand that runs code. Checked with the binding fixtures above.
#       Before, each was accepted in every mode and most printed the value
#       of a null.
#   v4-fail/regressions/field_null_check_ends_at_{match_copy,nested_defer}.iron
#       the two places the list of #2080 did not have, for a field path.
#   v4-fail/regressions/{binding_null_check_loop_condition,
#       binding_null_check_var_param_loop_condition,
#       field_null_check_ends_in_loop_condition}.iron   the condition of a
#       loop runs again after the body: a check made before the loop does
#       not count in it for what the body may assign (a local `var` it
#       assigns, a `var` parameter, a field path). Before, each was
#       accepted and the second pass read the value of a null.
#   type_test_narrowing/accept/var_param_null_check_kept.iron   what stays
#       narrowed, and the forms to write.
# An operand given by address (a pointer parameter), a number given by
# address or to a `var` parameter, and a `var` of the function used in
# place are held to the rule of the later operand (#2806):
#   v4-fail/regressions/field_null_check_*_later_operand.iron and
#   v4-fail/regressions/binding_null_check_{var_param_pointer,local_*}_later_operand.iron
#       Before, each was accepted in every mode and the callee read the
#       bytes of no value. Checked with the field and binding fixtures
#       above.
#   type_test_narrowing/accept/operand_in_place_kept.iron   the later
#       operands that end nothing; a field of a `val` of the function is
#       no longer held to the rule.
#   The whole matrix is tests/integration/narrowed_operand_matrix.py.
# Usage: type_test_narrowing.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
dir="${TESTS}/integration/type_test_narrowing"
fail() { echo "FAIL: $*"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

rejected=0
marked=0
for f in "${dir}"/reject/*.iron; do
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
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
                    done | sort -n | paste -sd' ' -)"
            [ -n "${want}" ] || fail "no marked line was read: ${f}"
            got="$(grep -A1 '^error\[E0348\]' <<< "${out}" | grep -oE '\.iron:[0-9]+:' |
                   grep -oE '[0-9]+' | sort -n | paste -sd' ' -)"
            [ "${got}" = "${want}" ] ||
                fail "E0348 on lines [${got}], marked [${want}] (${mode:-default}): ${f}"
            marked=$((marked + 1))
        fi
    done
    rejected=$((rejected + 1))
done
[ "${rejected}" -ge 22 ] || fail "only ${rejected} rejected fixtures found"
[ "${marked}" -ge 15 ] || fail "only ${marked} runs compared line by line"

field_rejected=0
for f in "${TESTS}"/integration/v4-fail/regressions/field_type_test_*.iron "${TESTS}"/integration/v4-fail/regressions/field_null_check_*.iron "${TESTS}"/integration/v4-fail/regressions/field_narrowing_*.iron; do
    want="$(sed -n 's/^-- @expected-error: \(E[0-9]*\).*/\1/p' "${f}" | head -1)"
    [ -n "${want}" ] || fail "no expected error in ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q "error\[${want}\]" <<< "${out}" || { echo "${out}"; fail "no ${want} (${mode:-default}): ${f}"; }
    done
    field_rejected=$((field_rejected + 1))
done
[ "${field_rejected}" -ge 25 ] || fail "only ${field_rejected} rejected field path fixtures found"

global_rejected=0
for f in "${TESTS}"/integration/v4-fail/regressions/global_var_null_check_*.iron; do
    want="$(sed -n 's/^-- @expected-error: \(E[0-9]*\).*/\1/p' "${f}" | head -1)"
    [ -n "${want}" ] || fail "no expected error in ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q "error\[${want}\]" <<< "${out}" || { echo "${out}"; fail "no ${want} (${mode:-default}): ${f}"; }
        grep -q "^note\[${want}\]: the null check of '[a-z]*' does not narrow it: '[a-z]*' is a global \`var\`" <<< "${out}" ||
            { echo "${out}"; fail "no note on the global var (${mode:-default}): ${f}"; }
        grep -q 'help: bind the value and test the binding: `val v = ' <<< "${out}" ||
            { echo "${out}"; fail "the help does not name the binding (${mode:-default}): ${f}"; }
    done
    global_rejected=$((global_rejected + 1))
done
[ "${global_rejected}" -ge 11 ] || fail "only ${global_rejected} rejected global var fixtures found"

binding_rejected=0
for f in "${TESTS}"/integration/v4-fail/regressions/binding_null_check_*.iron; do
    want="$(sed -n 's/^-- @expected-error: \(E[0-9]*\).*/\1/p' "${f}" | head -1)"
    note="$(sed -n 's/^-- @expected-note: \(.*\)$/\1/p' "${f}" | head -1)"
    [ -n "${want}" ] || fail "no expected error in ${f}"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q "error\[${want}\]" <<< "${out}" || { echo "${out}"; fail "no ${want} (${mode:-default}): ${f}"; }
        if [ "${mode}" = "--borrow-check=off" ]; then
            [ "$(grep -c '^error\[' <<< "${out}")" -eq 1 ] ||
                { echo "${out}"; fail "more than one error (default): ${f}"; }
        fi
        if [ -n "${note}" ]; then
            grep -F -q -- "${note}" <<< "${out}" ||
                { echo "${out}"; fail "no note \"${note}\" (${mode:-default}): ${f}"; }
        fi
    done
    binding_rejected=$((binding_rejected + 1))
done
[ "${binding_rejected}" -ge 29 ] || fail "only ${binding_rejected} rejected binding null check fixtures found"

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
        for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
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
[ "${accepted}" -ge 5 ] || fail "only ${accepted} accepted fixtures found"

echo "type_test_narrowing OK (${rejected} rejected with E0348 in three modes; ${field_rejected} field path fixtures rejected in three modes; ${global_rejected} global var null checks rejected in three modes; ${binding_rejected} binding null checks rejected in three modes; ${accepted} accepted (one as the match form) ran clean in two builds)"
