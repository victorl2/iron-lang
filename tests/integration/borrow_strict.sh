#!/usr/bin/env bash
# Strict mode and the fully verified fact (#966), on tests/integration/borrow_strict:
#   strict_*.iron  a package checked as strict that calls into a dependency
#                  which does not check itself (dep/, not enforced). Rejected
#                  with E0381 and the text of the sibling .expected; the same
#                  program passes under --borrow-check=on.
#   replaced_*.iron  a call on a part of an interface value that may run code
#                  which replaces the value (#3447): one E0381 under strict,
#                  accepted under on, where `main` is not fully verified.
#   accept_*.iron  accepted under strict, and `main` is fully verified.
# The fixtures hold several files (`-- @file:` markers).
# Usage: borrow_strict.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
DIR="$2/integration/borrow_strict"
export IRON_MULTI_FILE_TEST=1
fail() { echo "FAIL: $*"; exit 1; }

rejected=0
for f in "${DIR}"/strict_*.iron; do
    want="$(cat "${f%.iron}.expected")" || fail "no .expected for ${f}"
    out="$("${IRONC}" check "${f}" --borrow-check=strict --borrow-check-path=dep/=off 2>&1)" \
        && { echo "${out}"; fail "accepted under strict: ${f}"; }
    grep -qF "${want}" <<< "${out}" || { echo "${out}"; fail "expected text missing: ${f}"; }
    [ "$(grep -c 'error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "more than one error: ${f}"; }
    out="$("${IRONC}" check "${f}" --borrow-check=on --borrow-check-path=dep/=off 2>&1)" \
        || { echo "${out}"; fail "rejected under on: ${f}"; }
    # Without the path rule the dependency is strict too: its own failure is
    # reported, and its callers are not told a second time.
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" && fail "dependency accepted: ${f}"
    grep -q 'E0375' <<< "${out}" || { echo "${out}"; fail "no E0375: ${f}"; }
    grep -q 'E0381' <<< "${out}" && { echo "${out}"; fail "E0381 repeats an enforced failure: ${f}"; }
    rejected=$((rejected + 1))
done
[ "${rejected}" -gt 0 ] || fail "no rejecting fixtures found"

# A call that nothing shows to be right or wrong (#3447): the error is of the
# function's own body, whatever its callers are.
replaced=0
for f in "${DIR}"/replaced_*.iron; do
    want="$(cat "${f%.iron}.expected")" || fail "no .expected for ${f}"
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" \
        && { echo "${out}"; fail "accepted under strict: ${f}"; }
    grep -qF "${want}" <<< "${out}" || { echo "${out}"; fail "expected text missing: ${f}"; }
    [ "$(grep -c 'error\[' <<< "${out}")" = 1 ] || { echo "${out}"; fail "more than one error: ${f}"; }
    out="$("${IRONC}" check "${f}" --borrow-check=on --report-borrow=json 2>&1)" \
        || { echo "${out}"; fail "rejected under on: ${f}"; }
    grep '"name": "main"' <<< "${out}" | grep '"fully_verified": false' > /dev/null \
        || { grep '"name": "main"' <<< "${out}"; fail "main is fully verified: ${f}"; }
    replaced=$((replaced + 1))
done
[ "${replaced}" -ge 10 ] || fail "only ${replaced} replaced fixtures found"

accepted=0
for f in "${DIR}"/accept_*.iron; do
    err="$("${IRONC}" check "${f}" --borrow-check=strict --borrow-check-path=dep/=off 2>&1)" \
        || { echo "${err}"; fail "rejected under strict: ${f}"; }
    [ -z "${err}" ] || { echo "${err}"; fail "diagnostic in: ${f}"; }
    out="$("${IRONC}" check "${f}" --borrow-check=strict --borrow-check-path=dep/=off \
           --report-borrow=json 2>/dev/null)" || fail "no report: ${f}"
    # Not `| grep -q`: it ends at the first match, and with pipefail the
    # first grep, still writing, would fail the pipe.
    grep '"name": "main"' <<< "${out}" | grep '"fully_verified": true' > /dev/null \
        || { grep '"name": "main"' <<< "${out}"; fail "main is not fully verified: ${f}"; }
    bad="$(grep '"group": "stdlib"' <<< "${out}" | grep '"stamp": "verified"' | grep '"fully_verified": false')"
    [ -z "${bad}" ] || { echo "${bad}"; fail "standard library function not fully verified (${f})"; }
    accepted=$((accepted + 1))
done
[ "${accepted}" -gt 0 ] || fail "no accepting fixtures found"

# What the package reaches that has no Iron body is counted.
out="$("${IRONC}" check "${DIR}/accept_stdlib.iron" --borrow-check=strict --report-borrow 2>&1)" \
    || { echo "${out}"; fail "report"; }
grep -qE '^package: 1 of 1 verified functions are fully verified$' <<< "${out}" \
    || { echo "${out}"; fail "report: fully verified total"; }
grep -qE '^foreign boundary: the package reaches [1-9][0-9]* runtime functions and 0 extern functions$' <<< "${out}" \
    || { echo "${out}"; fail "report: foreign boundary"; }

# A program that only prints: what it reaches in the runtime is listed by name.
out="$("${IRONC}" check "${DIR}/accept_only_prints.iron" --borrow-check=strict --report-borrow=json 2>&1)" \
    || { echo "${out}"; fail "json report of accept_only_prints"; }
grep -qF '"foreign_boundary": {"runtime": 1, "extern": 0, "assumed": 0, "functions": [{"name": "println", "kind": "runtime"}]}' <<< "${out}" \
    || { echo "${out}"; fail "report: foreign boundary by name"; }
grep '"name": "main"' <<< "${out}" | grep -F '"foreign": ["println"]' > /dev/null \
    || { echo "${out}"; fail "report: the foreign functions main calls"; }
out="$("${IRONC}" check "${DIR}/accept_only_prints.iron" --borrow-check=strict --report-borrow 2>&1)" \
    || { echo "${out}"; fail "report of accept_only_prints"; }
grep -qF 'foreign boundary: the package reaches 1 runtime functions and 0 extern functions' <<< "${out}" \
    || { echo "${out}"; fail "report: foreign boundary of a program that prints"; }

# The text report names the way to the unverified function.
out="$("${IRONC}" check "${DIR}/strict_call_chain.iron" --borrow-check-path=dep/=off --report-borrow 2>&1)" \
    || { echo "${out}"; fail "report of strict_call_chain"; }
grep -qF 'not fully verified: reaches total -> via_bad -> bad_read (E0375 at dep/lib.iron:' <<< "${out}" \
    || { echo "${out}"; fail "report: path"; }

echo "borrow_strict OK (${rejected} rejected, ${replaced} not shown, ${accepted} accepted)"
