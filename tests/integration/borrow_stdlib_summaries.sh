#!/usr/bin/env bash
# Declared summaries of the standard library's runtime stubs (#969).
#   - a handful of key functions report the summary their C code calls for
#   - the number of stubs that declare one matches DECLARED below, so an
#     annotation that is removed (or added without review) is noticed
#   - no `//iron:summary` of the library is rejected (E0382)
# Usage: borrow_stdlib_summaries.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }

# Stubs with a declared summary: 25 in all. all_modules.iron sees the 22
# outside raylib; raylib.iron sees raylib's 3 and those 22 less the 2 of
# json, which it does not import (the two cannot share a file).
DECLARED_ALL=22
DECLARED_RAYLIB=23

report() {
    local f="$1" out
    out="$("${IRONC}" check "${f}" --report-borrow=json 2>&1)" || { echo "${out}"; fail "check failed: ${f}"; }
    grep -q 'E0382' <<< "${out}" && { echo "${out}" | grep -A4 'E0382'; fail "summary rejected in: ${f}"; }
    grep '"group": "stdlib"' <<< "${out}"
}

# NAME SUMMARY: the stdlib function NAME reports exactly SUMMARY.
expect() {
    local rows="$1" name="$2" summary="$3" row
    row="$(grep -F "\"name\": \"${name}\"," <<< "${rows}")"
    [ -n "${row}" ] || fail "no standard library function named ${name}"
    grep -qF "\"summary\": \"${summary}\"" <<< "${row}" || { echo "${row}"; fail "${name}: expected summary ${summary}"; }
    grep -qF '"stamp": "foreign"' <<< "${row}" || { echo "${row}"; fail "${name}: expected a foreign stub"; }
}

count_declared() {
    grep -v '"summary": "none"' <<< "$1" | grep -c '"stamp": "foreign"'
}

rows="$(report "${TESTS}/integration/borrow_stdlib/all_modules.iron")" || { echo "${rows}"; exit 1; }
expect "${rows}" "__Array.map"                "self>result, f>result"
expect "${rows}" "__Array.filter"             "self>result"
expect "${rows}" "__Array.reduce"             "self>result, init>result, f>result"
expect "${rows}" "Channel.send"           "value>self"
expect "${rows}" "Channel.recv"           "self>result"
expect "${rows}" "Mutex.new"              "value>result"
expect "${rows}" "Mutex.lock"             "&self>result"
expect "${rows}" "MutexGuard.set"         "value>self"
expect "${rows}" "RWLock.write"           "&self>result"
expect "${rows}" "Box.unwrap"             "&self>result"
expect "${rows}" "RawPtr.of"              "&x>result"
expect "${rows}" "Arena.reset"            "resets(self)"
expect "${rows}" "Arena.restore"          "resets(self)"
expect "${rows}" "JsonNative.own_array"   "values>result, restructures(values)"
expect "${rows}" "JsonNative.own_object"  "keys>result, restructures(keys), values>result, restructures(values)"
# The default is reported as such.
expect "${rows}" "Arena.save"             "none"
expect "${rows}" "Channel.new"            "none"
n="$(count_declared "${rows}")"
[ "${n}" -eq "${DECLARED_ALL}" ] || {
    grep -v '"summary": "none"' <<< "${rows}" | grep '"stamp": "foreign"'
    fail "${n} standard library stubs declare a summary, expected ${DECLARED_ALL}"
}
# With the stubs described, the library's Iron code that calls them is
# still verified: a function that hands its list to own_array does not
# return a borrow of it.
bad="$(grep '"stamp": "unverified"' <<< "${rows}")"
[ -z "${bad}" ] || { echo "${bad}"; fail "unverified standard library functions"; }

rows="$(report "${TESTS}/integration/borrow_stdlib/raylib.iron")" || { echo "${rows}"; exit 1; }
expect "${rows}" "Audio.attach_mixed_processor" "escapes(cb)"
expect "${rows}" "AudioStream.set_callback"     "escapes(cb)"
expect "${rows}" "AudioStream.attach_processor" "escapes(cb)"
n="$(count_declared "${rows}")"
[ "${n}" -eq "${DECLARED_RAYLIB}" ] || {
    grep -v '"summary": "none"' <<< "${rows}" | grep '"stamp": "foreign"'
    fail "${n} standard library stubs declare a summary with raylib, expected ${DECLARED_RAYLIB}"
}

echo "borrow_stdlib_summaries OK (${DECLARED_ALL} + 3 declared)"
