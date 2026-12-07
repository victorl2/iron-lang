#!/usr/bin/env bash
# Borrow-check corpora (#954):
#   borrow_accept/  programs every rule accepts under --borrow-check=strict
#   borrow_stdlib/  programs that import the standard library; no function of
#                   the library may be stamped unverified
#   every fixture the older checks reject (E0369, E0328, E0286) draws no
#                   second error from the borrow rules
# The rejecting corpus is tests/compile_fail/borrow, run by run_tests.sh.
# Usage: borrow_corpus.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }

count=0
for f in "${TESTS}"/integration/borrow_accept/*.iron; do
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" || { echo "${out}"; fail "rejected: ${f}"; }
    grep -q 'E03[78][0-9]' <<< "${out}" && { echo "${out}"; fail "borrow diagnostic in: ${f}"; }
    count=$((count + 1))
done
[ "${count}" -gt 0 ] || fail "no accepting fixtures found"

for f in "${TESTS}"/integration/borrow_stdlib/*.iron; do
    out="$("${IRONC}" check "${f}" --report-borrow=json 2>/dev/null)" || fail "check failed: ${f}"
    grep -q '"version": 1' <<< "${out}" || fail "no report for: ${f}"
    bad="$(grep '"group": "stdlib"' <<< "${out}" | grep '"stamp": "unverified"')"
    [ -z "${bad}" ] || { echo "${bad}"; fail "unverified standard library functions (${f})"; }
done

# A store the older checks already reject (a view kept, E0369; a list
# aliased, E0328; a nocopy value captured, E0286) is reported once: the
# borrow rules add nothing to it (#963).
older=0
while IFS= read -r exp; do
    f="${exp%.expected}.iron"
    [ -f "${f}" ] || continue
    out="$("${IRONC}" check "${f}" --borrow-check=on 2>&1)"
    grep -qE 'E0369|E0328|E0286' <<< "${out}" || continue
    grep -qE 'E037[4-9]|E038[01]' <<< "${out}" && { echo "${out}"; fail "reported twice: ${f}"; }
    older=$((older + 1))
done < <(grep -rlE 'E0369|E0328|E0286' "${TESTS}" --include='*.expected')
[ "${older}" -gt 10 ] || fail "only ${older} fixtures of the older checks found"

echo "borrow_corpus OK (${count} accepted, ${older} reported once)"
