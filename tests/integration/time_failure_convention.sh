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
#   sleep_signal_task.iron   the same sleep of the main thread while a
#                       task polls in short steps, and SIGTERM is sent to
#                       the thread of the task (tgkill): the handler hands
#                       it to the main thread, whose sleep ends (#2224)
#
#   signal_awake.iron   SIGTERM arrives while the main thread is awake:
#                       it is recorded and the sleep after it is whole
#
# Each program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, started, sent
# SIGTERM when it has printed "ready" and (but for signal_awake) its main
# thread is asleep (the
# state in /proc/PID/stat: after "ready" the main thread blocks nowhere but
# in the sleep), and its output is compared with the .expected file. Nothing
# is decided by a length of time: a sleep the signal does not end runs into
# the limit of the test. That a clock the system refuses stops the program is a
# unit test (tests/unit/test_stdlib_time_failure.c): no program can make
# CLOCK_REALTIME or CLOCK_MONOTONIC fail.
#
# A signal sent to a process is handled by one thread the system picks.
# Linux picks the main thread when it does not block the signal; the second
# program names the thread itself. /proc and tgkill are Linux: elsewhere
# the test is skipped, and the unit test shows the hand-over to the main
# thread on every POSIX system. Windows: tests/windows/sleep_signal.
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

# The thread of a process with a given name, or nothing.
thread_named() {
    local t
    for t in "/proc/$1/task"/*; do
        if [ "$(cat "${t}/comm" 2> /dev/null)" = "$2" ]; then basename "${t}"; return 0; fi
    done
}

# The main thread can sleep before the new task has set its name.
# Keep the tid from the successful observation for tgkill below.
ready_to_signal() {
    local name=$1 pid=$2
    grep -qx ready out.txt || return 1
    if [ "$name" = signal_awake ]; then return 0; fi
    [ "$(thread_state "$pid")" = S ] || return 1
    if [ "$name" = sleep_signal_task ]; then
        tid="$(thread_named "$pid" poller)"
        [ -n "$tid" ] && [ "$tid" != "$pid" ] || return 1
    fi
    return 0
}

# A ready main thread alone must not end the wait (#3627).
(
    echo ready > out.txt
    thread_state() { echo S; }
    thread_named() { echo "$visible"; }
    for visible in "" 42; do
        if ready_to_signal sleep_signal_task 42; then exit 1; fi
    done
    visible=43
    ready_to_signal sleep_signal_task 42 && [ "$tid" = 43 ]
) || { echo "FAIL: poller readiness"; exit 1; }

# Send SIGTERM to one thread of a process (tgkill): what a system does that
# gives a signal sent to the process to another thread than the main one.
signal_thread() {
    python3 -c '
import ctypes, platform, sys
number = {"x86_64": 234, "aarch64": 131}[platform.machine()]
libc = ctypes.CDLL(None, use_errno=True)
if libc.syscall(number, int(sys.argv[1]), int(sys.argv[2]), 15) != 0:
    sys.exit("tgkill: errno %d" % ctypes.get_errno())
' "$1" "$2"
}

runs=0
for name in sleep_signal sleep_signal_task signal_awake; do
    file="${SRC}/${name}.iron"
    for mode in on strict; do
        if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
            note "${name}: --borrow-check=${mode} reports"; head -20 check.log
        fi
    done

    for build in debug release; do
        flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
        if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/${name}_${build}" > build.log 2>&1; then
            note "${name}: ${build} build"; head -20 build.log; continue
        fi
        if grep -E "^(warning|error)" build.log; then note "${name}: ${build} build has a diagnostic"; fi

        : > out.txt
        "./${name}_${build}" > out.txt 2> err.txt &
        pid=$!
        ready=0
        while kill -0 "${pid}" 2> /dev/null; do
            if ready_to_signal "$name" "$pid"; then ready=1; break; fi
            sleep 0.05
        done
        if [ "${ready}" != "1" ]; then
            note "${name} (${build}): ended before its signal"; head -20 out.txt err.txt
            wait "${pid}" 2> /dev/null || true; pid=""
            continue
        fi
        if [ "${name}" = "sleep_signal_task" ]; then
            if ! signal_thread "${pid}" "${tid}"; then note "${name} (${build}): the signal was not sent"; fi
        else
            kill -TERM "${pid}"
        fi
        status=0
        wait "${pid}" || status=$?
        pid=""
        if [ "${status}" != "0" ]; then note "${name} (${build}): exit status ${status}"; head -5 err.txt; fi
        if [ -s err.txt ]; then note "${name} (${build}): wrote to standard error"; head -5 err.txt; fi
        if ! diff -u "${SRC}/${name}.expected" out.txt > diff.txt; then
            note "${name} (${build}): output differs"; head -40 diff.txt
        fi
        runs=$((runs + 1))
    done
done
if [ "${runs}" -lt 6 ]; then note "only ${runs} of 6 builds ran"; fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "time_failure_convention OK (${runs} builds: clocks, sleep of zero or less, a trapped SIGTERM ends the sleep of the main thread, also when another thread got it; one that came while awake cuts no sleep)"
