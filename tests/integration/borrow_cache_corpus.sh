#!/usr/bin/env bash
# The borrow checker's result cache against the borrow corpora (#959): for
# every fixture the report and the diagnostics of a run without the cache,
# of a cold run and of a warm run are the same. One table is shared by all
# the fixtures, so a result filed under one program's key and found by
# another shows up here.
# Usage: borrow_cache_corpus.sh IRONC_BIN TESTS_DIR
set -uo pipefail
# Small programs keep no table by default; these tests are about the table.
export IRON_BORROW_CACHE_MIN_FUNCS=0
IRONC="$1"
TESTS="$2"
WORK="$(mktemp -d -t iron-borrow-cache-corpus-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "borrow_cache_corpus OK (skipped: no python3)"; exit 0; }

# The report without its `cache` member, then the diagnostics.
run() {   # $1: output name, $2: fixture, rest: flags
    local out=$1 file=$2; shift 2
    "${IRONC}" check "${file}" --report-borrow=json "$@" > "${WORK}/raw" 2> "${WORK}/err"
    local status=$?
    python3 - "${WORK}/raw" "${WORK}/err" "${status}" > "${WORK}/${out}" <<'PY' || fail "no report: ${file} $*"
import json, sys
report = json.load(open(sys.argv[1]))
cache = report.pop("cache", None)
print(json.dumps(report, indent=1, sort_keys=True))
print(open(sys.argv[2]).read())
print("exit", sys.argv[3])
PY
    grep -c '"cache":' "${WORK}/raw" > "${WORK}/${out}.cached" || true
}

count=0
check() {   # $1: fixture, rest: flags
    local file=$1; shift
    run plain "${file}" --no-borrow-cache "$@"
    run cold "${file}" --borrow-cache-dir="${WORK}/table" "$@"
    run warm "${file}" --borrow-cache-dir="${WORK}/table" "$@"
    [ "$(cat "${WORK}/plain.cached")" = 0 ] || fail "--no-borrow-cache used a cache: ${file}"
    [ "$(cat "${WORK}/warm.cached")" = 1 ] || fail "no cache in use: ${file}"
    cmp -s "${WORK}/plain" "${WORK}/cold" || { diff "${WORK}/plain" "${WORK}/cold" | head -20; fail "cold differs: ${file} $*"; }
    cmp -s "${WORK}/plain" "${WORK}/warm" || { diff "${WORK}/plain" "${WORK}/warm" | head -20; fail "warm differs: ${file} $*"; }
    count=$((count + 1))
}

for f in "${TESTS}"/compile_fail/borrow/*.iron; do
    check "${f}"
done
for f in "${TESTS}"/integration/borrow_accept/*.iron "${TESTS}"/integration/borrow_stdlib/*.iron; do
    check "${f}" --borrow-check=on
    check "${f}" --borrow-check=strict
done
# Strict mode against a dependency that is not enforced (#966): E0381 is
# worked out after the cached results, so it must not depend on them.
for f in "${TESTS}"/integration/borrow_strict/*.iron; do
    IRON_MULTI_FILE_TEST=1 check "${f}" --borrow-check=strict --borrow-check-path=dep/=off
done
# Once more, every table entry in place: the first pass left them all.
for f in "${TESTS}"/compile_fail/borrow/*.iron; do
    check "${f}"
done
[ "${count}" -gt 20 ] || fail "only ${count} fixtures"

echo "borrow_cache_corpus OK (${count} checks)"
