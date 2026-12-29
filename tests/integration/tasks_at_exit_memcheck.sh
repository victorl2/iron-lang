#!/usr/bin/env bash
# A task that is still running when main returns, under valgrind (#1929,
# #2049). Such a task is stopped with the program and until then it reads
# the globals and uses the runtime: its interned strings and its worker
# pools (a parallel for runs on the default pool, a name lookup on the io
# pool). Nothing of that is released under it. The moment main returns
# falls anywhere in the task, so each program runs several times with
# valgrind's fair scheduler, which lets the task run while main ends:
# before #2049 one run in three (lookup) and one in two (parallel for) of
# these read or wrote freed memory.
#
# valgrind's own cleanup of the C library at exit is turned off: it runs
# after valgrind has stopped the other threads, and it waits for ever for
# a lock of the C library that a task stopped inside a name lookup held
# (one run in twenty of the lookup program hung). A program run without
# valgrind has no such step.
#
#   v4/regressions/globals_kept_for_running_task.iron
#   v4/regressions/pools_kept_for_running_task_lookup.iron
#   v4/regressions/pools_kept_for_running_task_parallel_for.iron
# Usage: tasks_at_exit_memcheck.sh IRONC_BIN TESTS_DIR [RUNS]
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
RUNS="${3:-8}"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "tasks_at_exit_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0

programs=0
runs=0
for name in globals_kept_for_running_task pools_kept_for_running_task_lookup \
            pools_kept_for_running_task_parallel_for; do
    f="${TESTS}/integration/v4/regressions/${name}.iron"
    [ -f "${f}" ] || fail "fixture not found: ${f}"
    (cd "${work}" && "${IRONC}" build "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
        { cat "${work}/${name}.log"; fail "does not build: ${f}"; }
    for i in $(seq 1 "${RUNS}"); do
        valgrind -q --fair-sched=yes --run-libc-freeres=no --run-cxx-freeres=no \
            --error-exitcode=77 "${work}/${name}.bin" \
            > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 0 ] && ! grep -qE '^==[0-9]+== ' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "memory error or failure (exit ${rc}, run ${i}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (run ${i}): ${f}"; }
        runs=$((runs + 1))
    done
    programs=$((programs + 1))
done
echo "tasks_at_exit_memcheck OK (${programs} programs, ${runs} runs clean)"
