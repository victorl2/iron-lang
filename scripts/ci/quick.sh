#!/usr/bin/env bash
# The quick subset (#1730): builds what the tests labelled `quick` need,
# runs them, and fails when a test fails or when the tests that ran took
# more than twice what tests/quick/times.txt records for them (#2104). A run
# over five minutes is reported and warned about; it does not fail. This is
# what runs on every pull request before it merges; docs/dev/quick-tests.md
# has the rule and how the subset is chosen.
#
# Usage: scripts/ci/quick.sh [options]
#   --build-dir DIR   build directory (default: build-quick in the checkout)
#   --jobs N          workers for the build and for ctest (default: 8, or
#                     the number of processors when that is smaller)
#   --no-build        run the tests against the build directory as it is
#   --list            print the tests of the subset and stop
#   --record          after a passing run, write the measured times to
#                     tests/quick/times.txt (the record test_quick_budget
#                     checks). Record with --jobs 4 on a hosted runner and a
#                     cold result cache (IRON_TEST_NO_RESULT_CACHE=1).
#
# Before anything is built it reads the file list of the branch against
# origin/main (scripts/ci/undo_check.py, #1778) and fails when the branch
# takes back what a pull request merged shortly before it, and it fails
# when the ml bridge changed under the ABI number of the old one
# (scripts/ml/bridge_sources.sh, #4019).
#
# Environment:
#   QUICK_BASE            the branch the change merges into (default
#                         origin/main), for the file-list check.
#   QUICK_REQUIRE_BASE=1  fail when QUICK_BASE is not a commit of this clone,
#                         instead of saying that the check was not run.
#   QUICK_LIMIT_SECONDS   the run over this many seconds is warned about
#                         (default 300, the owner's five minutes). It does not
#                         fail the run: the record holds the five minutes,
#                         through test_quick_budget (#2104).
#   IRON_TEST_NO_RESULT_CACHE=1   run every fixture, skipping none that is
#                         unchanged since it last passed
#                         (docs/dev/test-result-cache.md).
#
# Exit status: 0 every test passed; 1 a test failed, or the branch takes
# back a merged change; 2 usage, configure or build error, or no readable
# record; 3 every test passed but the tests that ran took more than twice
# their recorded time.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$script_dir/../.." && pwd)
build_dir="$repo/build-quick"
jobs=8
do_build=1
list_only=0
record=0
limit=${QUICK_LIMIT_SECONDS:-300}
python_bin=${PYTHON3:-python3}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --build-dir) [ "$#" -ge 2 ] || { echo "quick: --build-dir needs a value" >&2; exit 2; }
                     build_dir=$2; shift 2 ;;
        --jobs)      [ "$#" -ge 2 ] || { echo "quick: --jobs needs a value" >&2; exit 2; }
                     jobs=$2; shift 2 ;;
        --no-build)  do_build=0; shift ;;
        --list)      list_only=1; shift ;;
        --record)    record=1; shift ;;
        -h|--help)   sed -n '2,/^set -uo/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'
                     exit 0 ;;
        *)           echo "quick: unknown option $1" >&2; exit 2 ;;
    esac
done

case "$jobs" in ''|*[!0-9]*|0) echo "quick: --jobs must be a positive integer" >&2; exit 2 ;; esac
case "$limit" in ''|*[!0-9]*|0) echo "quick: QUICK_LIMIT_SECONDS must be a positive integer" >&2; exit 2 ;; esac
cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo "$jobs")
[ "$jobs" -gt "$cores" ] && jobs=$cores
case "$build_dir" in /*) ;; *) build_dir="$PWD/$build_dir" ;; esac

# A change of the ml bridge under the ABI number of an older one would be
# tested against the old bridge (#4019).
if [ "$list_only" -eq 0 ] && ! sh "$repo/scripts/ml/bridge_sources.sh" "$repo"; then
    echo "quick: FAILED (the ml bridge changed and its ABI number did not)" >&2
    exit 1
fi

# The file list first: it costs a second and no build makes up for it.
base=${QUICK_BASE:-origin/main}
if [ "$list_only" -eq 0 ]; then
    if git -C "$repo" rev-parse --verify -q "$base^{commit}" > /dev/null 2>&1; then
        (cd "$repo" && "$python_bin" "$script_dir/undo_check.py" --base "$base")
        undo_rc=$?
        if [ "$undo_rc" -eq 1 ]; then
            echo "quick: FAILED (the branch takes back a merged change)" >&2
            exit 1
        elif [ "$undo_rc" -ne 0 ]; then
            echo "quick: could not compare the branch with $base" >&2
            exit 2
        fi
    elif [ "${QUICK_REQUIRE_BASE:-0}" = "1" ]; then
        echo "quick: $base is not a commit of this clone; fetch it" >&2
        exit 2
    else
        echo "quick: $base is not a commit of this clone: the file-list check was not run"
    fi
fi

if [ "$do_build" -eq 1 ]; then
    # Always configure: the list of quick tests is read at configure time.
    # IRON_QUICK_STRICT: here, and only here, a listed name that is not a
    # registered test is an error (#1789).
    if [ -f "$build_dir/CMakeCache.txt" ]; then
        cmake -S "$repo" -B "$build_dir" -DIRON_QUICK_STRICT=ON > "$build_dir/quick-configure.log" 2>&1
    else
        mkdir -p "$build_dir"
        cmake -S "$repo" -B "$build_dir" -DIRON_QUICK_STRICT=ON -G Ninja > "$build_dir/quick-configure.log" 2>&1
    fi || { cat "$build_dir/quick-configure.log" >&2; echo "quick: configure failed" >&2; exit 2; }
elif [ ! -f "$build_dir/CMakeCache.txt" ]; then
    echo "quick: $build_dir is not a configured build directory" >&2
    exit 2
fi

tests_json="$build_dir/quick-tests.json"
ctest --test-dir "$build_dir" -L '^quick$' --show-only=json-v1 > "$tests_json" || {
    echo "quick: could not list the tests" >&2; exit 2; }

if [ "$list_only" -eq 1 ]; then
    "$python_bin" "$script_dir/quick_tools.py" names "$tests_json"
    exit $?
fi

if [ "$do_build" -eq 1 ]; then
    # Build the programs the subset runs, not the whole tree: every file
    # under the build directory that a quick test names in its command or
    # environment and that the build knows how to make.
    targets_file="$build_dir/quick-targets.txt"
    "$python_bin" "$script_dir/quick_tools.py" targets "$tests_json" "$build_dir" \
        > "$targets_file" || { echo "quick: could not work out what to build" >&2; exit 2; }
    build_start=$(date +%s)
    # shellcheck disable=SC2046
    cmake --build "$build_dir" -j"$jobs" --target $(cat "$targets_file") \
        > "$build_dir/quick-build.log" 2>&1 || {
        tail -n 60 "$build_dir/quick-build.log" >&2
        echo "quick: build failed (full log: $build_dir/quick-build.log)" >&2
        exit 2
    }
    echo "quick: built $(wc -l < "$targets_file" | tr -d ' ') targets in $(( $(date +%s) - build_start )) s"
fi

result_prefix="$build_dir/quick-result/quick"
rm -rf "$build_dir/quick-result"
mkdir -p "$build_dir/quick-result"

# The run that takes the record is not judged by the record it replaces.
if [ "$record" -eq 1 ]; then
    export QUICK_RECORDING=1
else
    unset QUICK_RECORDING
fi

start_ns=$(date +%s%N)
# The output of a passing test is kept whole in the JUnit file (CTest cuts
# it at 1024 bytes otherwise): the fixture runners end with their counts,
# which the report reads from there. Give failures the same room for
# fixture names and diffs when the report prints a retried test (#2512).
"$script_dir/ctest_with_retry.sh" "$build_dir" "$jobs" "$result_prefix" -L '^quick$' \
    --test-output-size-passed 1048576 --test-output-size-failed 1048576 \
    > "$build_dir/quick-ctest.log" 2>&1
ctest_rc=$?
end_ns=$(date +%s%N)
wall_ms=$(( (end_ns - start_ns) / 1000000 ))

report_args=(report "$tests_json" "$result_prefix" "$wall_ms" "$limit" "$jobs" \
    "$repo/tests/quick/times.txt")
if [ "$ctest_rc" -ne 0 ]; then
    grep -E "\*\*\*|tests passed|tests failed|second pass" "$build_dir/quick-ctest.log" >&2
    "$python_bin" "$script_dir/quick_tools.py" "${report_args[@]}"
    echo "quick: FAILED (full log: $build_dir/quick-ctest.log)" >&2
    exit 1
fi

"$python_bin" "$script_dir/quick_tools.py" "${report_args[@]}"
report_rc=$?
if [ "$report_rc" -eq 3 ]; then
    echo "quick: every test passed, but the tests that ran took more than twice their recorded time." >&2
    echo "quick: if the subset or the corpus grew, take tests out of tests/quick/tests.txt or raise IRON_QUICK_SAMPLE; if it did not, the machine is that slow: run it again. Do not raise the factor." >&2
    exit 3
elif [ "$report_rc" -ne 0 ]; then
    exit 2
fi

if [ "$record" -eq 1 ]; then
    "$python_bin" "$script_dir/quick_tools.py" record "$tests_json" "$result_prefix" \
        "$wall_ms" "$jobs" "$repo/tests/quick/times.txt" || exit 2
    QUICK_RECORDING=0 "$python_bin" "$script_dir/quick_tools.py" check \
        "$repo/tests/quick/times.txt" ctest "$build_dir" || exit 3
fi
echo "quick: PASSED"
