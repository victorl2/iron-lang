#!/usr/bin/env bash
# The engine of the regex module written in Iron beside the one in C
# (regex_engines.iron, #3396): regex_engines.sh IRONC [COUNT [SEED [FLAG...]]]
#
# Twice: as it is, and with a library that gives the automaton and the table
# of the groups so little memory that they run out of it all the time, and
# chooses its literal by a look at a few bytes.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ironc="$1"; count="${2:-20000}"; seed="${3:-1}"
shift; shift || true; shift || true
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
export IRON_OFFLINE=1
"${ironc}" build --release --borrow-check=strict "$@" "${here}/regex_engines.iron" -o "${work}/engines"
"${work}/engines" "${count}" "${seed}"
cp -R "${here}/../../../src" "${work}/src"
small="${work}/src/stdlib/regex_search.iron"
sed -e 's/^val _RX_DFA_BYTES = .*/val _RX_DFA_BYTES = 6000/' -e 's/^val _RX_SAMPLE = .*/val _RX_SAMPLE = 24/' \
    -e 's/^val _RX_PASS_CELLS = .*/val _RX_PASS_CELLS = 60/' "${small}" > "${small}.new"
[ "$(diff "${small}" "${small}.new" | grep -c '^>')" = 3 ] || { echo "regex engines FAILED: the limits have other names"; exit 1; }
mv "${small}.new" "${small}"
IRON_LIB_DIR="${work}/src" "${ironc}" build --release "$@" "${here}/regex_engines.iron" -o "${work}/engines_small"
echo "with little memory:"
"${work}/engines_small" "${count}" "$((seed + 1))"
