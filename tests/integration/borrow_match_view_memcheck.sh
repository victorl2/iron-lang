#!/usr/bin/env bash
# A match arm that reads a payload in place after its subject was replaced
# (#1571), under valgrind:
#   compile_fail/borrow/match_view_*.iron   each is rejected (E0377) in the
#       unchecked mode, with --borrow-check=on and with strict. What the same
#       program does when it is built without the rule:
#     unkept (the others)   carry no hint: an error on every build. The
#       subject is private to the function (a local, a part of one), so the
#       generated code does not hold it, and built with --no-borrow-check
#       the program reads freed memory: the rejection stands for a real
#       failure. If code generation comes to hold or copy such a payload,
#       this fails and the rule can be relaxed.
#     kept (KEPT below)     carry no hint: an error on every build. The
#       subject is a place other code can reach (a field of the receiver or
#       of a handle, a global, a `var` parameter, a variable a closure
#       shares), which the generated code holds for the arm (#1994): built
#       with --no-borrow-check the release of the replaced subject waits
#       for the end of the arm, and the program runs to its end without a
#       memory error or a leak.
#     match_view_pinned_*   carry //iron:borrow. Without it the unchecked mode
#       accepts them, and the program stops at the pin of the list the
#       subject is an element of.
#     match_view_may_*      carry //iron:borrow. The change only may reach
#       the subject (another handle, a function value): without the hint
#       the unchecked mode accepts them, and the hold keeps the payload for
#       the arm (#1994): they run to their end without a memory error or a
#       leak. They read freed memory before the hold.
#   match_held/*.iron                       the shapes of #1994: a default
#       build accepts each, and the subject is replaced while an arm reads
#       its payload in place, through a second handle, a `var` parameter
#       given the same variable, a function value, an element assignment.
#       Built without the checker and with --release, each prints its
#       expected output and runs without a memory error or a leak: the
#       release of the replaced subject waits for the end of the arm.
#   match_held_private.iron                 subjects nothing else can reach:
#       the generated code takes no hold.
#   match_held_quiet.iron                   subjects other code could
#       reach, in arms that can release nothing: exactly one hold is left,
#       in the arm that calls a function value.
#   borrow_accept/match_view_*.iron         accepted in the three modes,
#       prints its expected output and runs without a memory error.
# Usage: borrow_match_view_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_match_view_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
PIN='list changed while a pointer to one of its elements is in use'

KEPT="closure field_by_method for_over_payload global_by_callee holder_freed"
KEPT=" ${KEPT} later_operand lent_to_function lent_to_method var_parameter "
always=0
pinned=0
may=0
kept=0
for f in "${TESTS}"/compile_fail/borrow/match_view_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
    done
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    kind=always
    case "${name}" in
        match_view_pinned_*) kind=pinned ;;
        match_view_may_*) kind=may ;;
    esac
    if [ "${kind}" = always ]; then
        grep -q '^ *//iron:borrow' "${f}" && fail "an error on every build needs no hint: ${f}"
        # Nothing but the flag that waives the checker builds it.
        (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) &&
            fail "builds without the checker: ${f}"
        (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
    else
        (cd "${work}" && "${IRONC}" check "${name}.iron" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "rejected without the checker without the hint: ${f}"; }
        (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    fi
    held=no
    case "${KEPT}" in *" ${name#match_view_} "*) held=yes ;; esac
    [ "${kind}" = may ] && held=yes
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    if [ "${held}" = yes ]; then
        # The place of the subject is held for the arm: nothing is read
        # after it was freed, and what was parked is released.
        [ "${rc}" -eq 0 ] ||
            { cat "${work}/${name}.vg"; fail "held subject, but the run fails (exit ${rc}): ${f}"; }
        [ -s "${work}/${name}.vg" ] &&
            { cat "${work}/${name}.vg"; fail "held subject, but valgrind reports: ${f}"; }
        if [ "${kind}" = may ]; then may=$((may + 1)); else kept=$((kept + 1)); fi
    elif [ "${rc}" -eq 134 ] && grep -q "${PIN}" "${work}/${name}.vg"; then
        # A run-time pin stops the program at the change: of the list the
        # subject is an element of.
        pinned=$((pinned + 1))
    else
        [ "${kind}" = pinned ] && { cat "${work}/${name}.vg"; fail "not stopped by the pin (exit ${rc}): ${f}"; }
        grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "no invalid access at run time (exit ${rc}): ${f}"; }
    fi
    [ "${kind}" = always ] && always=$((always + 1))
done
# (24 before #2710: a view made out of the payload is a view of the subject
# since then, and its fixture, view_of_payload_subject_replaced, is E0370.)
[ "${always}" -ge 23 ] || fail "only ${always} fixtures that are errors on every build"
[ "${pinned}" -ge 6 ] || fail "only ${pinned} fixtures stopped by a pin"
[ "${kept}" -ge 9 ] || fail "only ${kept} fixtures whose subject is held"
[ "${may}" -ge 2 ] || fail "only ${may} fixtures of the unchecked mode's limit"

accepted=0
for f in "${TESTS}"/integration/borrow_accept/match_view_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    [ "${rc}" -eq 0 ] || { cat "${work}/${name}.vg"; fail "memory error or failure at run time (exit ${rc}): ${f}"; }
    cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
        { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output: ${f}"; }
    accepted=$((accepted + 1))
done
[ "${accepted}" -ge 1 ] || fail "no accepted fixture found"

held=0
for f in "${TESTS}"/integration/match_held/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "held_${name}.bin" > "held_${name}.log" 2>&1) ||
            { cat "${work}/held_${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/held_${name}.bin" > "${work}/held_${name}.out" 2> "${work}/held_${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/held_${name}.vg" ] ||
            { cat "${work}/held_${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/held_${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/held_${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    held=$((held + 1))
done
[ "${held}" -ge 24 ] || fail "only ${held} held fixtures found"

private="${TESTS}/integration/match_held_private.iron"
(cd "${work}" && cp "${private}" private.iron && "${IRONC}" build --emit-c private.iron > private.log 2>&1) ||
    { cat "${work}/private.log"; fail "does not build: ${private}"; }
grep -q 'iron_match_hold(' "${work}/.iron-build/private.c" &&
    fail "a subject private to its function is held: ${private}"
grep -q 'iron_match_park(' "${work}/.iron-build/private.c" ||
    fail "the release of an enum does not look for a hold: ${private}"

quiet="${TESTS}/integration/match_held_quiet.iron"
for flags in "" "--release"; do
    (cd "${work}" && cp "${quiet}" quiet.iron && "${IRONC}" build ${flags} --emit-c quiet.iron > quiet.log 2>&1) ||
        { cat "${work}/quiet.log"; fail "does not build: ${quiet} ${flags}"; }
    n="$(grep -c 'iron_match_hold(' "${work}/.iron-build/quiet.c")"
    [ "${n}" = 1 ] || fail "${n} holds left in ${quiet} ${flags}, expected 1"
    (cd "${work}" && "${IRONC}" build ${flags} quiet.iron -o quiet.bin > quiet.log 2>&1) ||
        { cat "${work}/quiet.log"; fail "does not build: ${quiet} ${flags}"; }
    valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/quiet.bin" > "${work}/quiet.out" 2> "${work}/quiet.err" ||
        { cat "${work}/quiet.err"; fail "memory error: ${quiet} ${flags}"; }
    diff -q "${work}/quiet.out" "${quiet%.iron}.expected" > /dev/null ||
        fail "wrong output: ${quiet} ${flags}"
done

echo "borrow_match_view_memcheck OK (${always} errors on every build, ${kept} of them held at run time, ${pinned} stopped by a pin, ${may} only with the checker and held, ${accepted} accepted, ${held} held shapes of a build without the checker run clean)"
