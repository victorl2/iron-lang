#!/bin/bash
# run.sh - build the cells and measure them. See README.md.
#
# usage: IRONC=build/ironc bench/blood/sqlite/run.sh [measure.py options]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=$("$here/build.sh" | tail -1)
exec python3 "$here/measure.py" "$dir" "$@"
