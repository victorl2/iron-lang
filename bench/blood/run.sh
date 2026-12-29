#!/bin/bash
# run.sh - fetch, build and measure the suites of bench/blood. See README.md
# and METHOD.md.
#
# usage: IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh [capture.py options]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=$("$here/fetch.sh")
export BLOOD_BENCH_DIR=$dir
"$here/build.sh" >&2
exec python3 "$here/capture.py" "$@"
