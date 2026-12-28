#!/bin/bash
# run.sh - build the kernels and measure them. See README.md.
#
# usage: IRONC=build/ironc BLOOD=/path/to/blood bench/blood/clbg-kernels/run.sh [measure.py options]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
bin=$("$here/build.sh" | tail -1)
exec python3 "$here/measure.py" "$bin" "$@"
