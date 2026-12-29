#!/usr/bin/env bash
# Builds one Iron program with `ironc build --release` and runs it; the
# output goes to standard output for the test's PASS_REGULAR_EXPRESSION.
# For the programs of this directory: performance checks, run by hand
# under the CTest label perf-manual (scripts/perf_manual.sh).
# Usage: run_program.sh IRONC FILE.iron
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SRC="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
WORK="$(mktemp -d -t iron-perf-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
"${IRONC}" build --release --borrow-check=off "${SRC}"
"./$(basename "${SRC}" .iron)"
