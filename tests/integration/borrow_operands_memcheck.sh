#!/usr/bin/env bash
# An operand read in place and changed by a later operand (#1522), under
# valgrind:
#   compile_fail/borrow/operand_*.iron  each is rejected (E0377), and the
#       same program built with the checker off reads freed memory: the
#       rejection stands for a real failure. If code generation comes to
#       keep such an operand alive, this fails and the rule can be relaxed.
#   borrow_accept/operand_*.iron        accepted under --borrow-check=strict,
#       prints its expected output and runs without a memory error.
# Usage: borrow_operands_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "borrow_operands_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

rejected=0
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
    [ "${rc}" -eq 77 ] || { cat "${work}/${name}.vg"; fail "no memory error at run time (exit ${rc}): ${f}"; }
    grep -qE 'Invalid (read|write)' "${work}/${name}.vg" ||
        { cat "${work}/${name}.vg"; fail "valgrind reports something other than an invalid access: ${f}"; }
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
echo "borrow_operands_memcheck OK (${rejected} rejected read freed memory with the checker off, ${accepted} accepted ran clean)"
