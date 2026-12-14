#!/usr/bin/env bash
# The performance checks: every test that asserts on an elapsed time, a
# ratio of times or a throughput. They are not part of the suite, of the
# quick subset or of any CI workflow, and they are not a gate
# (docs/dev/ci-gates.md, #1825): they fail on a machine that is busy with
# other work. Run them by hand, on an idle machine, when a change may have
# made something slower.
#
# Usage: scripts/perf_manual.sh [options] [-- CTEST_ARG ...]
#   --build-dir DIR   build directory (default: build-perf in the checkout)
#   --jobs N          workers for the build (default: 8, or the number of
#                     processors when that is smaller). The tests always
#                     run one at a time.
#   --list            print the tests and stop
#   --full            also the whole benchmark corpus (benchmark_full,
#                     about 22 minutes)
#
# The tests carry the CTest label `perf-manual` and exist only in a build
# configured with -DIRON_PERF_TESTS=ON, which this script does. They set
# IRON_PERF_ASSERT=1, the switch that turns on the time limits of scripts
# that also run, without them, in the suite. To run one:
#   scripts/perf_manual.sh -- -R '^test_borrow_why_time$'
#
# Exit status: 0 every check passed; 1 a check failed; 2 usage, configure
# or build error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$script_dir/.." && pwd)
build_dir="$repo/build-perf"
jobs=8
list_only=0
full=OFF

while [ "$#" -gt 0 ]; do
    case "$1" in
        --build-dir) [ "$#" -ge 2 ] || { echo "perf_manual: --build-dir needs a value" >&2; exit 2; }
                     build_dir=$2; shift 2 ;;
        --jobs)      [ "$#" -ge 2 ] || { echo "perf_manual: --jobs needs a value" >&2; exit 2; }
                     jobs=$2; shift 2 ;;
        --list)      list_only=1; shift ;;
        --full)      full=ON; shift ;;
        --)          shift; break ;;
        -h|--help)   sed -n '2,/^set -uo/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
                     exit 0 ;;
        *)           echo "perf_manual: unknown option $1" >&2; exit 2 ;;
    esac
done
case "$jobs" in ''|*[!0-9]*|0) echo "perf_manual: --jobs must be a positive integer" >&2; exit 2 ;; esac
cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo "$jobs")
[ "$jobs" -gt "$cores" ] && jobs=$cores
case "$build_dir" in /*) ;; *) build_dir="$PWD/$build_dir" ;; esac

mkdir -p "$build_dir"
generator=()
[ -f "$build_dir/CMakeCache.txt" ] || generator=(-G Ninja)
cmake -S "$repo" -B "$build_dir" "${generator[@]}" \
      -DIRON_PERF_TESTS=ON -DIRON_BENCH_FULL_ROW="$full" \
      > "$build_dir/perf-configure.log" 2>&1 || {
    cat "$build_dir/perf-configure.log" >&2; echo "perf_manual: configure failed" >&2; exit 2; }

if [ "$list_only" -eq 1 ]; then
    # The names only: before the build, `ctest -N` also prints where it
    # looked for every program that is not built yet.
    ctest --test-dir "$build_dir" -L '^perf-manual$' --show-only=json-v1 "$@" |
        "${PYTHON3:-python3}" -c 'import json, sys
for test in json.load(sys.stdin)["tests"]:
    print(test["name"])'
    exit $?
fi

cmake --build "$build_dir" -j"$jobs" > "$build_dir/perf-build.log" 2>&1 || {
    tail -n 60 "$build_dir/perf-build.log" >&2
    echo "perf_manual: build failed (full log: $build_dir/perf-build.log)" >&2
    exit 2
}

load=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null || sysctl -n vm.loadavg 2>/dev/null | awk '{print $2}')
echo "perf_manual: load average ${load:-unknown} on $cores processors; these checks mean something on an idle machine only"
ctest --test-dir "$build_dir" -L '^perf-manual$' -j1 --output-on-failure "$@"
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "perf_manual: FAILED (not a gate: look at the numbers, and at the load)" >&2
    exit 1
fi
echo "perf_manual: PASSED"
