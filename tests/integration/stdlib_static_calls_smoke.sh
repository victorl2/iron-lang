#!/usr/bin/env bash
# Static calls into the standard library (#1122). Its functions used to be
# written in the removed standalone form `func Type.f(...)`, which the
# parser accepted in stdlib sources only; a static call to one with a body
# (Crypto.hash, Url.parse, Duration.seconds, OS.env, ...) compiled as an
# instance method given a zero-initialized dummy receiver, and clang warned
# "excess elements in struct initializer". They are `static func`s of a
# `patch object` now: no receiver is passed, and the compile is clean.
#
# Usage: stdlib_static_calls_smoke.sh [IRONC_BIN]
set -euo pipefail
IRONC="${1:-./build/ironc}"
IRONC="$(cd "$(dirname "${IRONC}")" && pwd)/$(basename "${IRONC}")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"
cat > calls.iron <<'IRON'
import os
import time
import url
import encoding
import crypto
import json

func main() {
    println("{OS.env_or(\"IRON_1122_UNSET\", \"fallback\")} {OS.env(\"IRON_1122_UNSET\") == null}")
    println("{Duration.seconds(2).to_ms()} {Duration.minutes(1).to_ms()}")
    val u = Url.parse("http://example.org:8080/a/../b?q=1").expect("the URL parses")
    println("{u.host} {u.port != null} {u.path} {Url.parse(\"\").is_err()}")
    println(Url.builder().set_scheme("https").set_host("example.com").set_path("/x").build())
    println("{Hex.encode(\"hi\")} {Base64.encode(\"hello\")}")
    println(Hex.encode(Crypto.hash(HashAlgorithm.Sha256, "abc")))
    println("{Json.int(7).to_string()} {Json.is_space(32)} {Json.parse(\"[1,2,3]\").is_ok()}")
}
IRON
fail=0
"${IRONC}" build --emit-c calls.iron >/dev/null 2>&1 || { echo "FAIL: --emit-c failed"; fail=1; }
# No zero-initialized receiver of a stdlib namespace object in the C.
for t in OS Duration Url UrlError Hex Base64 Crypto Json JsonNative; do
    if grep -qF "((Iron_${t}){0})" .iron-build/calls.c 2>/dev/null; then
        echo "FAIL: dummy receiver (Iron_${t}){0} in generated C"
        fail=1
    fi
done
out="$("${IRONC}" run calls.iron 2>build.err)" || { echo "FAIL: run failed"; cat build.err; fail=1; }
if grep -q "excess elements in struct initializer" build.err; then
    echo "FAIL: clang warned about a dummy receiver:"
    grep -m3 "excess elements" build.err
    fail=1
fi
want="fallback true
2000 60000
example.org true /a/../b true
https://example.com/x
6869 aGVsbG8=
ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
7 true true"
[ "${out}" = "${want}" ] || { echo "FAIL: program printed:"; echo "${out}"; fail=1; }
[ "${fail}" -eq 0 ] && echo "stdlib_static_calls_smoke: PASS"
exit "${fail}"
