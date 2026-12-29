#!/usr/bin/env bash
# The automaton of the regex engine beside its simulation
# (regex_engines.iron, #3396): regex_engines.sh IRONC [COUNT [SEED [FLAG...]]]
#
# Twice: as it is, and with a library that gives the automaton and the table
# of the groups so little memory that they run out of it all the time, and
# chooses its literal by a look at a few bytes. Both give the same answers. For
# 20,000 patterns from seed 1 they are those of the engine in C that this one
# was written after: `recorded` is the digest of what it said. A change of the
# test that makes other patterns needs a new one, taken from a build that is
# known to be right.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ironc="$1"; count="${2:-20000}"; seed="${3:-1}"
shift; shift || true; shift || true
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
export IRON_OFFLINE=1
"${ironc}" build --release --borrow-check=strict "$@" "${here}/regex_engines.iron" -o "${work}/engines"
"${work}/engines" "${count}" "${seed}" | tee "${work}/answers"
recorded=13409305732782530587
if [ "${count} ${seed}" = "20000 1" ] && ! grep -qx "digest ${recorded}" "${work}/answers"; then
    echo "regex engines FAILED: other answers than the recorded ones"; exit 1
fi
cp -R "${here}/../../../src" "${work}/src"
small="${work}/src/stdlib/regex_search.iron"
sed -e 's/^val _RX_DFA_BYTES = .*/val _RX_DFA_BYTES = 6000/' -e 's/^val _RX_SAMPLE = .*/val _RX_SAMPLE = 24/' \
    -e 's/^val _RX_PASS_CELLS = .*/val _RX_PASS_CELLS = 60/' "${small}" > "${small}.new"
[ "$(diff "${small}" "${small}.new" | grep -c '^>')" = 3 ] || { echo "regex engines FAILED: the limits have other names"; exit 1; }
mv "${small}.new" "${small}"
IRON_LIB_DIR="${work}/src" "${ironc}" build --release "$@" "${here}/regex_engines.iron" -o "${work}/engines_small"
echo "with little memory:"
"${work}/engines_small" "${count}" "${seed}" | tee "${work}/answers_small"
[ "$(grep '^digest' "${work}/answers")" = "$(grep '^digest' "${work}/answers_small")" ] ||
    { echo "regex engines FAILED: other answers with little memory"; exit 1; }
