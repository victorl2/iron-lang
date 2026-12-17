#!/usr/bin/env bash
# time_failure_convention.sh: Time under the standard library's failure
# convention (#1877), in a built program.
#
#   sleep_signal.iron   the four clocks answer; Time.sleep of zero or a
#                       negative time returns at once; a sleep with no
#                       signal lasts its time; after
#                       OS.trap_shutdown_signals() a SIGTERM sent to the
#                       process ends the one hour sleep of the main
#                       thread, the signal is recorded, and the next sleep
#                       is a whole one
#
# The program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, started, sent
# SIGTERM when it has printed "ready" and its main thread is asleep (the
# state in /proc/PID/stat: after "ready" the program blocks nowhere but in
# the sleep), and its output is compared with the .expected file. Nothing
# is decided by a length of time: a sleep the signal does not end runs into
# the limit of the test. That a clock the system refuses stops the program is a
# unit test (tests/unit/test_stdlib_time_failure.c): no program can make
# CLOCK_REALTIME or CLOCK_MONOTONIC fail.
#
# A signal sent to a process is handled by one thread the system picks.
# Linux picks the main thread when it does not block the signal, which is
# what this test relies on; elsewhere the test is skipped, and the unit
# test signals the sleeping thread itself.
#
# Usage: time_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/time_failure"

if [ "$(uname -s)" != "Linux" ]; then
    echo "time_failure_convention OK (skipped: not Linux)"
    exit 0
fi

WORK="$(mktemp -d -t iron-time-failure-XXXXXX)"
pid=""
cleanup() {
    if [ -n "${pid}" ]; then kill -KILL "${pid}" 2> /dev/null || true; fi
    rm -rf "${WORK}"
}
trap cleanup EXIT
cd "${WORK}"
ulimit -c 0

# The state of the main thread of a process: R running, S asleep.
thread_state() {
    local stat
    stat="$(cat "/proc/$1/stat" 2> /dev/null)" || return 0
    stat="${stat##*) }"
    echo "${stat%% *}"
}

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/sleep_signal.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "sleep_signal: --borrow-check=${mode} reports"; head -20 check.log
    fi
done

runs=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/sleep_${build}" > build.log 2>&1; then
        note "sleep_signal: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "sleep_signal: ${build} build has a diagnostic"; fi

    : > out.txt
    "./sleep_${build}" > out.txt 2> err.txt &
    pid=$!
    ready=0
    while kill -0 "${pid}" 2> /dev/null; do
        if grep -qx "ready" out.txt && [ "$(thread_state "${pid}")" = "S" ]; then ready=1; break; fi
        sleep 0.05
    done
    if [ "${ready}" != "1" ]; then
        note "sleep_signal (${build}): ended before it slept"; head -20 out.txt err.txt
        wait "${pid}" 2> /dev/null || true; pid=""
        continue
    fi
    kill -TERM "${pid}"
    status=0
    wait "${pid}" || status=$?
    pid=""
    if [ "${status}" != "0" ]; then note "sleep_signal (${build}): exit status ${status}"; head -5 err.txt; fi
    if [ -s err.txt ]; then note "sleep_signal (${build}): wrote to standard error"; head -5 err.txt; fi
    if ! diff -u "${SRC}/sleep_signal.expected" out.txt > diff.txt; then
        note "sleep_signal (${build}): output differs"; head -40 diff.txt
    fi
    runs=$((runs + 1))
done
if [ "${runs}" -lt 2 ]; then note "only ${runs} of 2 builds ran"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "time_failure_convention OK (${runs} builds: clocks, sleep of zero or less, a trapped SIGTERM ends the sleep)"
