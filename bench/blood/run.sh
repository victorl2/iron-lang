#!/bin/bash
# run.sh - Iron against Blood's own benchmarks: fetch, build, check that all
# programs of a case print the same bytes, measure. See README.md.
#
# usage: IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh [measure.py options]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=$("$here/fetch.sh")
export BLOOD_BENCH_DIR=$dir
"$here/build.sh" >&2
python3 "$here/cases.py" "$dir/bin" "$dir/data" "$dir/archives" > "$dir/cases.json"
exec python3 "$here/measure.py" "$dir/cases.json" "$@"
