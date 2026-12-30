#!/usr/bin/env bash
# The jobs of a pool that several threads submit (#3580), in one interleaving
# for each seed (IRON_SCHEDULE, docs/dev/schedules.md). A wake-up that is
# missing ends as a deadlock, which the program reports, or in the time
# limit when a thread spins for what never comes.
# Usage: pool_lanes_schedules.sh TEST_RUNTIME_POOL_LANES FIRST LAST
set -u
ulimit -c 0
# macOS has no `timeout`: the limit of the test itself ends a program that hangs.
WATCHDOG=$(command -v timeout || command -v gtimeout || true)
out=$(mktemp) || exit 2
trap 'rm -f "${out}"' EXIT
for seed in $(seq "$2" "$3"); do
    { IRON_SCHEDULE=${seed} ${WATCHDOG:+"${WATCHDOG}" 120} "$1" > "${out}" 2>&1; } 2> /dev/null
    rc=$?
    if [ "${rc}" -ne 0 ] || grep -q 'WARNING: ThreadSanitizer' "${out}"; then
        echo "pool_lanes_schedules FAIL: IRON_SCHEDULE=${seed} $1: exit ${rc}"
        tail -n 60 "${out}"
        exit 1
    fi
done
echo "pool_lanes_schedules OK (seeds $2 to $3)"
