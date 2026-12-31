#!/usr/bin/env bash
# concurrency_failure_convention.sh: Channel and spawn report failure by the
# standard library convention (#1878).
#
#   accept/channels   the capacities Channel[T](capacity) accepts, from 1:
#                     a producer that sends more than the channel holds
#                     waits for the consumer
#   panics.iron       every capacity that is refused. A capacity below 1
#                     used to become 1, and one above the C int range
#                     another number; each must stop the program with the
#                     message, the Iron line of the call and the capacity
#                     given (one run per `-- @case NAME | HEADLINE | DETAIL`
#                     line). The same for a send on a closed channel and a
#                     recv on one that is empty too (#3611)
#   pool_panics.iron  a Pool with a worker count out of range stops the same
#                     way: what was printed reaches the output (#1989). The
#                     message names the pool, not a line
#   spawn_names.iron  the name of a bound spawn is handed to the runtime,
#                     which names the task when the system refuses its
#                     thread (the refusal itself is produced in
#                     tests/unit/test_runtime_concurrency_failure.c)
#
# The accepted program is checked with the borrow checker on and strict (no
# diagnostic allowed), built in debug and with --release, run, and compared
# with its .expected file; the debug build also runs under valgrind when it
# is installed. The panics are run from both builds.
#
# Usage: concurrency_failure_convention.sh IRONC_BIN REPO_ROOT
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/concurrency_failure"
WORK="$(mktemp -d -t iron-concurrency-failure-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0

fail=0
note() { echo "FAIL: $*"; fail=1; }

file="${SRC}/accept/channels.iron"
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" "${file}" > check.log 2>&1 || [ -s check.log ]; then
        note "channels: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} "${file}" -o "${WORK}/channels_${build}" > build.log 2>&1; then
        note "channels: ${build} build"; head -20 build.log; continue
    fi
    if grep -E "^(warning|error)" build.log; then note "channels: ${build} build has a diagnostic"; fi
    "./channels_${build}" > out.txt 2>&1 || note "channels: ${build} exits non-zero"
    if ! diff -u "${SRC}/accept/channels.expected" out.txt > diff.txt; then
        note "channels: ${build} output differs"; head -40 diff.txt
    fi
done
if command -v valgrind > /dev/null 2>&1 && [ -x "${WORK}/channels_debug" ]; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./channels_debug > vg.txt 2>&1 \
        || { note "channels: valgrind"; tail -30 vg.txt; }
fi

cp "${SRC}/panics.iron" panics.iron
grep -n -- '-- @case ' panics.iron | grep -v '^[0-9]*:--' > cases.txt
cases=0
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} panics.iron -o "${WORK}/panics_${build}" > build.log 2>&1; then
        note "panics: ${build} build"; head -20 build.log; continue
    fi
    while IFS= read -r entry; do
        line="${entry%%:*}"
        spec="${entry#*@case }"
        name="$(echo "${spec%%|*}" | xargs)"
        rest="${spec#*|}"
        headline="$(echo "${rest%%|*}" | sed 's/^ *//; s/ *$//')"
        detail="$(echo "${rest#*|}" | sed 's/^ *//; s/ *$//')"
        cases=$((cases + 1))
        status=0
        bash -c "./panics_${build} ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" = "0" ]; then note "${name} (${build}): the program did not stop"; continue; fi
        if [ "$(cat out.txt)" != "before" ]; then
            note "${name} (${build}): stdout is not just 'before'"; head -5 out.txt
        fi
        if [ "$(head -1 err.txt)" != "iron: ${headline}" ]; then
            note "${name} (${build}): wanted 'iron: ${headline}'"; head -5 err.txt
        fi
        if ! grep -qxF "  site: panics.iron:${line}" err.txt; then
            note "${name} (${build}): wanted the site panics.iron:${line}"; head -5 err.txt
        fi
        if ! grep -qxF "  ${detail}" err.txt; then
            note "${name} (${build}): wanted '${detail}'"; head -5 err.txt
        fi
    done < cases.txt
done
if [ "${cases}" -lt 32 ]; then note "only ${cases} panic cases ran (16 expected per build)"; fi

# The JSON form of the panic (IRON_PANIC_FORMAT=json).
if [ -x ./panics_debug ]; then
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug minus_one > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"channel_capacity","site":{.*},"capacity":-1}$' err.txt \
        || { note "Channel: JSON panic"; head -3 err.txt; }
    bash -c "IRON_PANIC_FORMAT=json ./panics_debug wraps_to_one > /dev/null 2> err.txt" 2> /dev/null || true
    grep -q '^{"panic":"channel_capacity","site":{.*},"capacity":4294967297}$' err.txt \
        || { note "Channel: JSON panic above the int range"; head -3 err.txt; }
    for call in send recv; do
        bash -c "IRON_PANIC_FORMAT=json ./panics_debug ${call}_closed > /dev/null 2> err.txt" 2> /dev/null || true
        grep -q '^{"panic":"channel_closed","call":"'"${call}"'","site":{.*}}$' err.txt \
            || { note "Channel: JSON panic of ${call} on a closed one"; head -3 err.txt; }
    done
fi

# Pool(name, workers): the output is a file, so what the panic does not flush
# is lost.
cp "${SRC}/pool_panics.iron" pool_panics.iron
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    if ! "${IRONC}" build ${flag} pool_panics.iron -o "${WORK}/pool_${build}" > build.log 2>&1; then
        note "pool_panics: ${build} build"; head -20 build.log; continue
    fi
    for workers in 0 -3 2147483648; do
        status=0
        bash -c "./pool_${build} ${workers} > out.txt 2> err.txt" 2> /dev/null || status=$?
        if [ "${status}" = "0" ]; then note "Pool of ${workers} (${build}): the program did not stop"; fi
        if [ "$(cat out.txt)" != "before" ]; then
            note "Pool of ${workers} (${build}): stdout is not just 'before'"; head -5 out.txt
        fi
        printf 'iron: Pool("jobs") with workers outside 1 to 2147483647\n  workers: %s\n' "${workers}" > want.txt
        if ! diff want.txt err.txt > diff.txt; then
            note "Pool of ${workers} (${build}): message"; head -5 diff.txt
        fi
    done
    if [ "$("./pool_${build}" 2 2>&1)" != "before
after" ]; then note "Pool of 2 (${build})"; fi
done

# A bound spawn hands its name to the runtime in each of its three forms.
cp "${SRC}/spawn_names.iron" spawn_names.iron
for mode in on strict; do
    if ! "${IRONC}" check "--borrow-check=${mode}" spawn_names.iron > check.log 2>&1 || [ -s check.log ]; then
        note "spawn_names: --borrow-check=${mode} reports"; head -20 check.log
    fi
done
if ! "${IRONC}" build --emit-c spawn_names.iron > build.log 2>&1; then
    note "spawn_names: --emit-c"; head -20 build.log
else
    c_file=".iron-build/spawn_names.c"
    grep -qE 'iron_handle_create_self_ref\(.*, "plain-task"\);' "${c_file}" \
        || note "spawn_names: the spawn with no capture does not pass its name"
    grep -qE 'Iron_handle_create_result\(.*, "capturing-task"\);' "${c_file}" \
        || note "spawn_names: the spawn with a result does not pass its name"
    grep -qE 'Iron_handle_create\(.*, "silent \\"quoted\\" task"\);' "${c_file}" \
        || note "spawn_names: the spawn without a result does not pass its name"
fi
if ! "${IRONC}" build spawn_names.iron -o "${WORK}/spawn_names" > build.log 2>&1; then
    note "spawn_names: build"; head -20 build.log
elif [ "$(./spawn_names 2>&1)" != "1 21 20" ]; then
    note "spawn_names: output"; ./spawn_names 2>&1 | head -5
fi

if [ "${fail}" != "0" ]; then exit 1; fi
echo "concurrency_failure_convention OK (${cases} panic runs)"
