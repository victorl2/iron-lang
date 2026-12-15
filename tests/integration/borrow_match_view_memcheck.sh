#!/usr/bin/env bash
# A match arm that reads a payload in place after its subject was replaced
# (#1571), under valgrind:
#   compile_fail/borrow/match_view_*.iron   each is rejected (E0377) in the
#       default mode, with --borrow-check=on and with strict, and the same
#       program built with --no-borrow-check reads freed memory or is
#       stopped by a run-time pin: the rejection stands for a real failure.
#       If code generation comes to copy such a payload, this fails and the
#       rule can be relaxed.
#     match_view_pinned_*   carry //iron:borrow. Without it the default mode
#       accepts them, and the program stops at the pin of the list the
#       subject is an element of.
#     match_view_may_*      carry //iron:borrow. The change only may reach
#       the subject (another handle, a function value): without the hint
#       the default mode accepts them, and they read freed memory. That is
#       the limit of the default mode recorded in BORROW-CHECK.md.
#     the others            carry no hint: an error on every build.
#   borrow_accept/match_view_*.iron         accepted in the three modes,
#       prints its expected output and runs without a memory error.
# Usage: borrow_match_view_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_match_view_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
PIN='list changed while a pointer to one of its elements is in use'

always=0
pinned=0
may=0
for f in "${TESTS}"/compile_fail/borrow/match_view_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "" "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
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
            fail "builds in the default mode: ${f}"
        (cd "${work}" && "${IRONC}" build --no-borrow-check "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build with --no-borrow-check: ${f}"; }
    else
        (cd "${work}" && "${IRONC}" check "${name}.iron" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "rejected in the default mode without the hint: ${f}"; }
        (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    fi
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    if [ "${rc}" -eq 134 ] && grep -q "${PIN}" "${work}/${name}.vg"; then
        # A run-time pin stops the program at the change: of the list the
        # subject is an element of, or of the list the arm bound, which a
        # `for` loop over it pinned.
        [ "${kind}" = may ] && fail "stopped by a pin, so not a limit of the default mode: ${f}"
        pinned=$((pinned + 1))
    else
        [ "${kind}" = pinned ] && { cat "${work}/${name}.vg"; fail "not stopped by the pin (exit ${rc}): ${f}"; }
        grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "no invalid access at run time (exit ${rc}): ${f}"; }
        [ "${kind}" = may ] && may=$((may + 1))
    fi
    [ "${kind}" = always ] && always=$((always + 1))
done
[ "${always}" -ge 24 ] || fail "only ${always} fixtures that are errors on every build"
[ "${pinned}" -ge 6 ] || fail "only ${pinned} fixtures stopped by a pin"
[ "${may}" -ge 2 ] || fail "only ${may} fixtures of the default mode's limit"

accepted=0
for f in "${TESTS}"/integration/borrow_accept/match_view_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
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

echo "borrow_match_view_memcheck OK (${always} errors on every build, ${pinned} stopped by a pin, ${may} only with the checker, ${accepted} accepted)"
