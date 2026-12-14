#!/usr/bin/env bash
# One program through each path of the compiler (#1730): `check`, `build`,
# `build --release`, `build --no-optimize` and `run`. Every binary must
# print the program's expected output. The quick subset has this so that a
# path that stops working altogether is seen within its five minutes; the
# corpus runs of the full suite compare the paths fixture by fixture.
#
# Usage: backend_paths.sh IRONC_BIN IRON_BIN PROGRAM.iron
#   PROGRAM.iron has its expected output in the sibling PROGRAM.expected.
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRON="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
PROGRAM="$(cd "$(dirname "$3")" && pwd)/$(basename "$3")"
WANT="$(cat "${PROGRAM%.iron}.expected")"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
cd "${SANDBOX}"

fail() { echo "FAIL: $*" >&2; exit 1; }

"${IRONC}" check "${PROGRAM}" > check.log 2>&1 || { cat check.log >&2; fail "check rejected the program"; }

# built <label> [build flags...]: the binary exists and prints WANT.
built() {
    local label=$1 got; shift
    rm -f prog
    "${IRONC}" build "$@" -o prog "${PROGRAM}" > build.log 2>&1 || {
        cat build.log >&2; fail "${label}: build failed"; }
    [ -x prog ] || fail "${label}: no binary"
    got=$(./prog 2>&1) || fail "${label}: the program exited with $?: ${got}"
    [ "${got}" = "${WANT}" ] || {
        diff <(printf '%s\n' "${WANT}") <(printf '%s\n' "${got}") >&2 || true
        fail "${label}: wrong output"; }
    echo "${label}: ok"
}

built "build"
built "build --release" --release
built "build --no-optimize" --no-optimize
built "build --release --no-optimize" --release --no-optimize

got=$("${IRON}" run "${PROGRAM}" 2> run.err) || { cat run.err >&2; fail "run: exited with $?"; }
[ "${got}" = "${WANT}" ] || fail "run: wrong output: ${got}"
echo "run: ok"
echo "PASS"
