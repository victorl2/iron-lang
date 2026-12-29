#!/usr/bin/env bash
# os_failure_convention.sh: OS reports failure by the standard library
# convention (#1876).
#
#   exit        OS.exit(0), (1) and (255) end the program with that status
#               after flushing "before". Every status outside 0..255 is a
#               panic with the Iron line of the call and the code: 256
#               used to end the program with status 0, and -1 with 255.
#   signals     shutdown_signal() is null before a signal, with and
#               without the trap, and 15 after SIGTERM, 2 after SIGINT.
#               The program says "ready" once the trap is installed and the
#               script waits for that line, not for a time.
#   reject/*    a program still written against the Int that
#               shutdown_signal used to give, by error code (first line:
#               `-- expect: E0NNN`)
#
# The program is checked with the borrow checker on and strict (no
# diagnostic allowed) and built in debug and with --release; every run is
# made from both builds.
#
# Usage: os_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/os_failure"
WORK="$(mktemp -d -t iron-os-failure-XXXXXX)"
child=""
cleanup() {
    if [ -n "${child}" ]; then kill -KILL "${child}" 2> /dev/null || true; fi
    rm -rf "${WORK}"
}
trap cleanup EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

cp "${SRC}/process.iron" process.iron
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" process.iron > check.log 2>&1 || [ -s check.log ]; then
        note "process: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
exit_line="$(grep -n -- '-- @exit$' process.iron | cut -d: -f1)"

runs=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} process.iron -o "${WORK}/process_${build}" > build.log 2>&1; then
        note "process: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "process: ${build} build has a diagnostic"; fi
    bin="./process_${build}"

    # A status the system can carry is the status of the program.
    for code in 0 1 255; do
        runs=$((runs + 1))
        status=0
        "${bin}" exit "${code}" > out.txt 2> err.txt || status=$?
        if [ "${status}" != "${code}" ]; then note "exit ${code} (${build}): status ${status}"; fi
        if [ "$(cat out.txt)" != "before" ]; then note "exit ${code} (${build}): stdout"; head -5 out.txt; fi
        if [ -s err.txt ]; then note "exit ${code} (${build}): stderr"; head -5 err.txt; fi
    done

    # A status it cannot carry stops the program where it was asked for.
    for code in 256 -1 257 512 65536 -256 9223372036854775807 -9223372036854775808; do
        runs=$((runs + 1))
        status=0
        bash -c "${bin} exit ${code} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" != "134" ]; then note "exit ${code} (${build}): status ${status}, wanted the abort (134)"; fi
        if [ "$(cat out.txt)" != "before" ]; then note "exit ${code} (${build}): stdout"; head -5 out.txt; fi
        printf 'iron: exit with a status that is not 0 to 255\n  site: process.iron:%s\n  code: %s\n' \
            "${exit_line}" "${code}" > want.txt
        if ! diff -u want.txt err.txt > diff.txt; then note "exit ${code} (${build}): message"; head -12 diff.txt; fi
    done

    runs=$((runs + 1))
    "${bin}" untrapped > out.txt 2> err.txt || note "untrapped (${build}): exits non-zero"
    if [ "$(cat out.txt)" != "untrapped: true" ] || [ -s err.txt ]; then
        note "untrapped (${build}): output"; head -5 out.txt err.txt
    fi

    # The signal is sent once the program has said that the trap is in.
    for sig in TERM:15 INT:2; do
        runs=$((runs + 1))
        name="${sig%%:*}"; number="${sig#*:}"
        : > out.txt
        "${bin}" signal > out.txt 2> err.txt &
        child=$!
        ready=0
        for _ in $(seq 1 600); do
            if grep -qx "ready" out.txt; then ready=1; break; fi
            if ! kill -0 "${child}" 2> /dev/null; then break; fi
            sleep 0.1
        done
        if [ "${ready}" != "1" ]; then
            note "signal ${name} (${build}): never ready"; head -5 out.txt err.txt
            kill -KILL "${child}" 2> /dev/null || true
            wait "${child}" 2> /dev/null || true
            child=""
            continue
        fi
        kill "-${name}" "${child}"
        status=0
        wait "${child}" || status=$?
        child=""
        if [ "${status}" != "0" ]; then note "signal ${name} (${build}): status ${status}"; fi
        printf 'before the signal: true\nready\nsignal: %s\nagain: %s\n' "${number}" "${number}" > want.txt
        if ! diff -u want.txt out.txt > diff.txt; then note "signal ${name} (${build}): output"; head -12 diff.txt; fi
        if [ -s err.txt ]; then note "signal ${name} (${build}): stderr"; head -5 err.txt; fi
    done
done
if [ "${runs}" -lt 28 ]; then note "only ${runs} runs (14 expected per build)"; fi

# The JSON form of the panic (IRON_PANIC_FORMAT=json).
if [ -x ./process_debug ]; then
    bash -c "IRON_PANIC_FORMAT=json ./process_debug exit 256 > /dev/null 2> err.txt" 2> /dev/null || true
    grep -qx "{\"panic\":\"exit_code_range\",\"site\":{\"file\":\"process.iron\",\"line\":${exit_line}},\"code\":256}" err.txt \
        || { note "exit: JSON panic"; head -3 err.txt; }
fi

for file in "${SRC}"/reject/*.iron; do
    name="$(basename "${file}" .iron)"
    want="$(head -1 "${file}" | sed -n 's/^-- expect: \(E[0-9]*\)$/\1/p')"
    if [ -z "${want}" ]; then note "reject/${name}: no '-- expect: E0NNN' first line"; continue; fi
    for mode in "--borrow-check=off" "--borrow-check=strict"; do
        if "${IRONC}" check ${mode} "${file}" > check.log 2>&1; then
            note "reject/${name}: accepted ${mode}"; continue
        fi
        got="$(grep -o '^error\[E[0-9]*\]' check.log | sort -u | tr -d '\n')"
        if [ "${got}" != "error[${want}]" ]; then
            note "reject/${name}: wanted ${want} alone, got ${got} ${mode}"; head -12 check.log
        fi
    done
done

if [ "${fail}" != "0" ]; then exit 1; fi
echo "os_failure_convention OK (${runs} runs)"
