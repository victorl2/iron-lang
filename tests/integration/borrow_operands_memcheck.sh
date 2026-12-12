#!/usr/bin/env bash
# An operand read in place and changed by a later operand (#1522), under
# valgrind:
#   compile_fail/borrow/operand_*.iron  each is rejected (E0377), and the
#       same program built with the checker off reads freed memory, or is
#       stopped by the run-time pin of the list it changes: the rejection
#       stands for a real failure. If code generation comes to
#       keep such an operand alive, this fails and the rule can be relaxed.
#   borrow_accept/operand_*.iron        accepted under --borrow-check=strict,
#       prints its expected output and runs without a memory error.
#   borrow_operand_gaps/*.iron          known gaps (BORROW-CHECK.md, "Not
#       followed"): accepted under --borrow-check=strict and reading freed
#       memory all the same. When one is rejected the gap is closed: move it
#       to compile_fail/borrow and take it off the list of gaps.
# Usage: borrow_operands_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_operands_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

rejected=0
pinned=0
for f in "${TESTS}"/compile_fail/borrow/operand_*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode:-default}): ${f}"
        grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "no E0377 (${mode:-default}): ${f}"; }
    done
    # Without the hint the checker is off for the program, and it builds.
    grep -v '^ *//iron:borrow' "${f}" > "${work}/${name}.iron"
    (cd "${work}" && "${IRONC}" build "${name}.iron" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build with the checker off: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    if [ "${rc}" -eq 134 ] && grep -q 'list changed while a pointer to one of its elements is in use' "${work}/${name}.vg"; then
        # The run-time pin of the list stops the program at the change
        # (a list of interface values has one since #1562).
        pinned=$((pinned + 1))
    else
        [ "${rc}" -eq 77 ] || { cat "${work}/${name}.vg"; fail "no memory error at run time (exit ${rc}): ${f}"; }
        grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "valgrind reports something other than an invalid access: ${f}"; }
    fi
    rejected=$((rejected + 1))
done
[ "${rejected}" -ge 30 ] || fail "only ${rejected} rejected fixtures found"

accepted=0
for f in "${TESTS}"/integration/borrow_accept/operand_*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" || { echo "${out}"; fail "rejected: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    [ "${rc}" -eq 0 ] || { cat "${work}/${name}.vg"; fail "memory error or failure at run time (exit ${rc}): ${f}"; }
    cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
        { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs: ${f}"; }
    accepted=$((accepted + 1))
done
[ "${accepted}" -gt 0 ] || fail "no accepted fixtures found"
gaps=0
for f in "${TESTS}"/integration/borrow_operand_gaps/*.iron; do
    [ -e "${f}" ] || continue
    name="gap_$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" ||
        { echo "${out}"; fail "a known gap is closed, move the fixture to compile_fail/borrow: ${f}"; }
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
    rc=$?
    { [ "${rc}" -eq 77 ] && grep -qE 'Invalid (read|write)' "${work}/${name}.vg"; } ||
        { cat "${work}/${name}.vg"; fail "a known gap no longer reads freed memory (exit ${rc}): ${f}"; }
    gaps=$((gaps + 1))
done
echo "borrow_operands_memcheck OK (${rejected} rejected read freed memory or were stopped by a list pin (${pinned}) with the checker off, ${accepted} accepted ran clean, ${gaps} known gaps accepted and reading freed memory)"
