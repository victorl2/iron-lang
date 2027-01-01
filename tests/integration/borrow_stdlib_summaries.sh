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

# Count the reviewed list and channel summaries as we check them below.
# The rest are fixed per import set. An unreviewed addition or removal
# still changes the count (docs/dev/BORROW-STDLIB-STUBS.md).
# The report has 3 more, which declare nothing: a method of the library that
# is native, neither `readonly` nor `pure`, changes its object (#2446).
# raylib.iron sees `Box.free` alone. (`Channel.close` is counted below.)
DECLARED_ALL=$((19 + 3))
DECLARED_RAYLIB=$((348 + 1))

report() {
    local f="$1" out
    out="$("${IRONC}" check "${f}" --report-borrow=json 2>&1)" || { echo "${out}"; fail "check failed: ${f}"; }
    grep -q 'E0382' <<< "${out}" && { echo "${out}" | grep -A4 'E0382'; fail "summary rejected in: ${f}"; }
    grep '"group": "stdlib"' <<< "${out}"
}

# NAME SUMMARY: the stdlib function NAME reports exactly SUMMARY.
expect() {
    local rows="$1" name="$2" summary="$3" row
    case "$name" in
        __Array.*|Channel.*)
            if [ "$summary" != none ]; then
                ((DECLARED_ALL += 1))
                ((DECLARED_RAYLIB += 1))
            fi ;;
    esac
    row="$(grep -F "\"name\": \"${name}\"," <<< "${rows}")"
    [ -n "${row}" ] || fail "no standard library function named ${name}"
    grep -qF "\"summary\": \"${summary}\"" <<< "${row}" || { echo "${row}"; fail "${name}: expected summary ${summary}"; }
    grep -qF '"stamp": "foreign"' <<< "${row}" || { echo "${row}"; fail "${name}: expected a foreign stub"; }
}

# (The entries of the ml library are checked by test_ml_native_facts.)
count_declared() {
    grep -v '"summary": "none"' <<< "$1" | grep -v '"name": "MlNative\.' | grep -c '"stamp": "foreign"'
}

rows="$(report "${TESTS}/integration/borrow_stdlib/all_modules.iron")" || { echo "${rows}"; exit 1; }
expect "${rows}" "__Array.map"                "self>result, f>result, calls(f)"
expect "${rows}" "__Array.filter"             "self>result, calls(f)"
expect "${rows}" "__Array.reduce"             "self>result, init>result, f>result, calls(f)"
expect "${rows}" "__Array.forEach"            "calls(f)"
expect "${rows}" "__Array.sort_by"            "calls(key)"
expect "${rows}" "Channel.send"           "value>self"
expect "${rows}" "Channel.recv"           "self>result"
expect "${rows}" "Channel.send_or_stop"   "value>self"
expect "${rows}" "Channel.recv_or_stop"   "self>result"
expect "${rows}" "Channel.recv_timeout"   "self>result"
expect "${rows}" "Channel.next"           "self>result"
expect "${rows}" "Mutex.new"              "value>result"
expect "${rows}" "Mutex.lock"             "self>result, result>self"
expect "${rows}" "MutexGuard.get"         "self>result"
expect "${rows}" "MutexGuard.set"         "value>self, replaces(value>self)"
expect "${rows}" "RWLock.read"            "self>result"
expect "${rows}" "RWLock.write"           "self>result, result>self"
expect "${rows}" "Box.unwrap"             "&self>result"
expect "${rows}" "Ptr.of"              "&x>result"
expect "${rows}" "Arena.reset"            "resets(self)"
expect "${rows}" "Arena.restore"          "resets(point)"
expect "${rows}" "JsonNative.own_array"   "values>result, restructures(values)"
expect "${rows}" "JsonNative.own_object"  "keys>result, restructures(keys), values>result, restructures(values)"
expect "${rows}" "JsonNative.take_object" "keys>result, restructures(keys), values>result, restructures(values)"
expect "${rows}" "JsonNative.small_object" "k1>result, v1>result, k2>result, v2>result"
for m in Timer.update Timer.reset Box.free Channel.close; do expect "${rows}" "${m}" "changes(self)"; done
# The default is reported as such.
expect "${rows}" "JsonNative.number_pair" "none"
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
expect "${rows}" "Audio.attach_mixed_processor" "escapes(cb), task(cb)"
expect "${rows}" "AudioStream.set_callback"     "escapes(cb), task(cb)"
expect "${rows}" "AudioStream.attach_processor" "escapes(cb), task(cb)"
# The window, input and drawing calls belong to the main thread; work on
# an image or a vector does not.
expect "${rows}" "Window._init"     "main-thread"
expect "${rows}" "Draw.rectangle"   "main-thread"
expect "${rows}" "Keyboard.is_down" "main-thread"
expect "${rows}" "Texture._load"    "main-thread"
expect "${rows}" "Image._load"      "none"
expect "${rows}" "Image.resize"     "consumes(self)"
expect "${rows}" "Image.unload"     "consumes(self)"
expect "${rows}" "Texture.unload"   "consumes(self), main-thread"
expect "${rows}" "Model.from_mesh"  "consumes(mesh)"
expect "${rows}" "Material.set_texture" "consumes(self), consumes(texture), main-thread"
expect "${rows}" "ModelAnimation.unload_all" "consumes(anims)"
expect "${rows}" "Window.get_time"  "none"
n="$(count_declared "${rows}")"
[ "${n}" -eq "${DECLARED_RAYLIB}" ] || {
    grep -v '"summary": "none"' <<< "${rows}" | grep '"stamp": "foreign"'
    fail "${n} standard library stubs declare a summary with raylib, expected ${DECLARED_RAYLIB}"
}

# The two stubs of ml that run a function they are given (#2176), and what
# the method around one says for it.
DECLARED_ML=2
rows="$(report "${TESTS}/integration/borrow_stdlib/ml.iron")" || { echo "${rows}"; exit 1; }
expect "${rows}" "MlNative.function_apply"         "calls(forward), hands-part(inputs>result)"
expect "${rows}" "MlNative.optimizer_step_closure" "writes-within(o), calls(closure)"
grep -F '"name": "MlOptimizer.step_with",' <<< "${rows}" | grep -qF '"summary": "calls(closure), runs(closure)"' ||
    fail "MlOptimizer.step_with does not say that it calls its closure"
n="$(grep -F '"name": "MlNative.' <<< "${rows}" | grep -c 'calls(')"
[ "${n}" -eq "${DECLARED_ML}" ] || fail "${n} ml stubs say that they call a function, expected ${DECLARED_ML}"

echo "borrow_stdlib_summaries OK (${DECLARED_ALL} declared, ${DECLARED_RAYLIB} with raylib)"
