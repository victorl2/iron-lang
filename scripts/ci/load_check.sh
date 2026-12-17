#!/usr/bin/env bash
# The suite passes when the machine is slow (#1825): "if the test execution
# takes 3x as long, it shouldn't break anything". This script proves it for
# a build directory: it runs the tests once as they are, then several times
# with every processor they run on kept busy by other work, and fails when
# a test fails under load. docs/dev/ci-gates.md, "No test asserts on
# wall-clock time", has the rule this checks.
#
# Usage: scripts/ci/load_check.sh [options] [-- CTEST_ARG ...]
#   --quick           the quick subset (CTest label `quick`); the default
#   --full            the whole suite, as CI runs it (-E benchmark)
#   --build-dir DIR   a build directory that is configured and built
#                     (default: build-quick for --quick, as
#                     scripts/ci/quick.sh leaves it, and build for --full)
#   --jobs N          ctest workers, and the number of processors the runs
#                     are held to (default: 8, or the number of processors
#                     when that is smaller)
#   --runs N          runs under load (default: 3)
#   --factor F        the slowdown a run under load must reach to count
#                     (default: 3)
#   --burners K       busy loops per processor (default: the factor, which
#                     gives a test one part in K+1 of its processor)
#   --load-threads T  busy loops in all, instead of K per processor (for a
#                     load between two whole numbers per processor)
#   --idle-seconds S  do not run the tests unloaded; take S as the time of
#                     that run (from an earlier call on the same machine)
#   --restrict P      slow the runs by taking processors away and not by
#                     busy loops: under load the tests are held to the first
#                     P of the N processors and no loop is started. For a
#                     machine that others share, or one that moves busy
#                     loops away from the processors they were started on.
#   --load-jobs J     with --restrict: ctest workers under load (default:
#                     N). A test gets about one part in J of a processor
#                     when P is 1, so J is the slowdown of a single test.
#
# How: the tests are held to N processors (taskset) with N workers. Under
# load, K busy loops per processor share those same processors, so every
# test process gets about one part in K+1 of what it had: serial tests are
# slowed as much as parallel ones. No test is retried: a test that fails
# once under load has failed. Without taskset (macOS) the loops run on
# every processor and nothing is pinned.
#
# With --restrict the same N workers' worth of tests share P processors.
# What runs in parallel is slowed N/P times as a whole; a test that ctest
# runs alone and that uses one thread is not slowed at all, which the busy
# loops do and this does not. The factor it prints is still the time of
# the whole run over the unloaded one.
#
# It prints the measured factor of every run (time under load over time
# unloaded) and the tests that used more than half of their time limit
# under load (scripts/ci/timeout_margin.py): those are too close.
#
# Exit status: 0 every run under load passed at the factor or more; 1 a
# test failed under load; 2 usage, or the unloaded run failed (fix that
# first); 3 passed, but a test came within half of its time limit; 4
# passed, but a run was slowed by less than the factor: raise --burners
# (lower --restrict).
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$script_dir/../.." && pwd)
mode=quick
build_dir=
jobs=8
runs=3
factor=3
burners=
load_override=
idle_seconds=
restrict=
load_jobs=
python_bin=${PYTHON3:-python3}

need() { [ "$1" -ge 2 ] || { echo "load_check: $2 needs a value" >&2; exit 2; }; }
while [ "$#" -gt 0 ]; do
    case "$1" in
        --quick)        mode=quick; shift ;;
        --full)         mode=full; shift ;;
        --build-dir)    need "$#" "$1"; build_dir=$2; shift 2 ;;
        --jobs)         need "$#" "$1"; jobs=$2; shift 2 ;;
        --runs)         need "$#" "$1"; runs=$2; shift 2 ;;
        --factor)       need "$#" "$1"; factor=$2; shift 2 ;;
        --burners)      need "$#" "$1"; burners=$2; shift 2 ;;
        --load-threads) need "$#" "$1"; load_override=$2; shift 2 ;;
        --idle-seconds) need "$#" "$1"; idle_seconds=$2; shift 2 ;;
        --restrict)     need "$#" "$1"; restrict=$2; shift 2 ;;
        --load-jobs)    need "$#" "$1"; load_jobs=$2; shift 2 ;;
        --)             shift; break ;;
        -h|--help)      sed -n '2,/^set -uo/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
                        exit 0 ;;
        *)              echo "load_check: unknown option $1" >&2; exit 2 ;;
    esac
done
for value in "$jobs" "$runs" "$factor" "${burners:-1}" "${load_override:-1}" "${idle_seconds:-1}" \
             "${restrict:-1}" "${load_jobs:-1}"; do
    case "$value" in ''|*[!0-9]*|0) echo "load_check: numbers must be positive integers" >&2; exit 2 ;; esac
done
burners_given=$burners
burners=${burners:-$factor}
cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo "$jobs")
[ "$jobs" -gt "$cores" ] && jobs=$cores
if [ -z "$build_dir" ]; then
    [ "$mode" = quick ] && build_dir="$repo/build-quick" || build_dir="$repo/build"
fi
case "$build_dir" in /*) ;; *) build_dir="$PWD/$build_dir" ;; esac
[ -f "$build_dir/CMakeCache.txt" ] || {
    echo "load_check: $build_dir is not a configured build directory" >&2; exit 2; }

if [ "$mode" = quick ]; then
    select=(-L '^quick$')
else
    select=(-E benchmark)
fi

# The processors of this process that the runs are held to.
pin=()
cpus=
if command -v taskset > /dev/null 2>&1; then
    cpus=$("$python_bin" -c 'import os,sys; print(",".join(map(str, sorted(os.sched_getaffinity(0))[:int(sys.argv[1])])))' "$jobs")
    pin=(taskset -c "$cpus")
    load_threads=$(( burners * jobs ))
else
    load_threads=$(( burners * cores ))
fi

[ -n "$load_override" ] && load_threads=$load_override

# --restrict: the processors of the runs under load, and no busy loops.
pin_load=(${pin[@]+"${pin[@]}"})
jobs_load=$jobs
how="$load_threads busy loops under load"
if [ -n "$restrict" ]; then
    if [ -z "$cpus" ]; then
        echo "load_check: --restrict needs taskset" >&2; exit 2
    fi
    if [ -n "$burners_given$load_override" ]; then
        echo "load_check: --restrict starts no busy loops: leave out --burners and --load-threads" >&2; exit 2
    fi
    if [ "$restrict" -ge "$jobs" ]; then
        echo "load_check: --restrict $restrict takes no processor away from $jobs" >&2; exit 2
    fi
    cpus_load=$(echo "$cpus" | cut -d, -f1-"$restrict")
    pin_load=(taskset -c "$cpus_load")
    jobs_load=${load_jobs:-$jobs}
    load_threads=0
    how="$jobs_load workers held to processors $cpus_load under load, no busy loops"
elif [ -n "$load_jobs" ]; then
    echo "load_check: --load-jobs goes with --restrict" >&2; exit 2
fi

out="$build_dir/load-check"
rm -rf "$out"
mkdir -p "$out"
# Every run does the same work: no fixture is skipped as unchanged.
export IRON_TEST_NO_RESULT_CACHE=1

burner_pids=()
stop_burners() {
    [ "${#burner_pids[@]}" -eq 0 ] && return
    kill "${burner_pids[@]}" 2> /dev/null
    wait "${burner_pids[@]}" 2> /dev/null
    burner_pids=()
}
trap stop_burners EXIT
trap 'exit 130' INT TERM
start_burners() {
    local i
    [ "$load_threads" -gt 0 ] || return 0
    for i in $(seq "$load_threads"); do
        ${pin[@]+"${pin[@]}"} bash -c 'while :; do :; done' &
        burner_pids+=("$!")
    done
}

# run NAME: one ctest run; its seconds in $run_seconds, its status in $?.
# The runs under load are held to $pin_load with $jobs_load workers, which
# are the processors and the workers of the unloaded run without --restrict.
run() {
    local start end rc name=$1 run_pin=(${pin[@]+"${pin[@]}"}) run_jobs=$jobs
    shift
    case "$name" in loaded-*) run_pin=(${pin_load[@]+"${pin_load[@]}"}); run_jobs=$jobs_load ;; esac
    start=$(date +%s)
    ${run_pin[@]+"${run_pin[@]}"} ctest --test-dir "$build_dir" -j"$run_jobs" "${select[@]}" \
        --output-on-failure --output-junit "$out/$name.xml" "$@" > "$out/$name.log" 2>&1
    rc=$?
    end=$(date +%s)
    run_seconds=$(( end - start ))
    [ "$run_seconds" -gt 0 ] || run_seconds=1
    return "$rc"
}
failed_tests() {
    sed -n '/The following tests FAILED:/,/^Errors while running CTest/p' "$out/$1.log" |
        grep -E '^[[:space:]]+[0-9]+ - ' | sed 's/^[[:space:]]*/  /'
}

echo "load_check: $mode, $jobs workers${cpus:+ on processors $cpus}, $how"
if [ -n "$idle_seconds" ]; then
    echo "load_check: unloaded run not repeated: $idle_seconds s, as given"
else
    name=unloaded
    if run "$name" "$@"; then
        idle_seconds=$run_seconds
        echo "load_check: unloaded: passed in $idle_seconds s"
    else
        echo "load_check: the unloaded run failed; fix that first (log: $out/$name.log)" >&2
        failed_tests "$name" >&2
        exit 2
    fi
fi

status=0
slow=0
close=0
for i in $(seq "$runs"); do
    name="loaded-$i"
    start_burners
    run "$name" "$@"
    rc=$?
    stop_burners
    measured=$(awk -v a="$run_seconds" -v b="$idle_seconds" 'BEGIN { printf "%.2f", a / b }')
    if [ "$rc" -ne 0 ]; then
        echo "load_check: run $i under load: FAILED in $run_seconds s, $measured times the unloaded run (log: $out/$name.log)" >&2
        failed_tests "$name" >&2
        status=1
        continue
    fi
    echo "load_check: run $i under load: passed in $run_seconds s, $measured times the unloaded run"
    if awk -v m="$measured" -v f="$factor" 'BEGIN { exit !(m < f) }'; then
        slow=1
    fi
    "$python_bin" "$script_dir/timeout_margin.py" "$build_dir" "$out/$name.xml" \
        --max-share 0.5 --list 3 | sed 's/^/  /'
    [ "${PIPESTATUS[0]}" -eq 0 ] || close=1
done

if [ "$status" -ne 0 ]; then
    echo "load_check: FAILED: a test's result depends on how fast the machine is" >&2
    exit 1
fi
if [ "$close" -ne 0 ]; then
    echo "load_check: every run passed, but a test used more than half of its time limit under load" >&2
    exit 3
fi
if [ "$slow" -ne 0 ]; then
    echo "load_check: every run passed, but not all were slowed $factor times: raise --burners, or lower --restrict" >&2
    exit 4
fi
echo "load_check: PASSED ($runs runs under load, each at least $factor times slower)"
