#!/usr/bin/env bash
# The sample of run fixtures of the quick subset is what its rule says
# (#1730): the first fixture of every directory of the corpus and every
# Nth after it, every pinned fixture, each fixture in exactly one of the
# four shards, no fixture that the corpus does not have. A pin that
# names no fixture and a sample size that is no number stop the runner.
#
# Usage: fixture_sample.sh SOURCE_DIR N
set -Eeuo pipefail
# A command that stops the script under `set -e` says nothing by itself
# (#1792: the script died on the hosted runner with no output at all), so
# the script names the line, the status and the command it stopped at.
trap 'status=$?; echo "FAIL: ${BASH_SOURCE[0]##*/}:${LINENO}: exit status ${status}: ${BASH_COMMAND}" >&2; exit "${status}"' ERR
SRC="$(cd "$1" && pwd)"
N="$2"
RUNNER="${SRC}/tests/run_tests.sh"
CORPUS="${SRC}/tests/integration/v4"
PINS="${SRC}/tests/quick/fixtures.txt"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
unset IRON_TEST_SHARD IRON_TEST_SAMPLE IRON_TEST_SAMPLE_PINS

fail() { echo "FAIL: $*" >&2; exit 1; }

# The runner wants a program for its compiler argument and runs none when
# it only lists. `true` is /bin/true on Linux and /usr/bin/true on macOS,
# where this test failed with "iron binary not found" (#1904).
TRUE_BIN="$(type -P true)" || fail "no \`true\` program on PATH"

# list [env...]: the fixtures the runner would run, sorted.
list() {
    env "$@" IRON_TEST_LIST_ONLY=1 "${RUNNER}" v4 "${TRUE_BIN}" | sed -n 's/^FIXTURE //p' | sort
}

list > "${SANDBOX}/corpus"
list IRON_TEST_SAMPLE="${N}" IRON_TEST_SAMPLE_PINS="${PINS}" > "${SANDBOX}/sample"
[ -s "${SANDBOX}/sample" ] || fail "the sample is empty"

# The sample is part of the corpus, and smaller.
[ -z "$(comm -13 "${SANDBOX}/corpus" "${SANDBOX}/sample")" ] || fail "the sample has fixtures the corpus does not"
corpus_count=$(wc -l < "${SANDBOX}/corpus")
sample_count=$(wc -l < "${SANDBOX}/sample")
[ "${sample_count}" -lt "${corpus_count}" ] || fail "the sample is ${sample_count} of ${corpus_count} fixtures"

# Every directory with a fixture has its first fixture in the sample.
# One awk reads the whole list: a reader that stops at the first match
# (`grep | awk '{ print; exit }'`) kills the writer with SIGPIPE whenever it
# is not done writing, which is a failure under pipefail (#1792).
sed 's|/[^/]*$||' "${SANDBOX}/corpus" | sort -u > "${SANDBOX}/dirs"
awk '{ dir = $0; sub(/\/[^\/]*$/, "", dir) } !(dir in seen) { seen[dir] = 1; print }' \
    "${SANDBOX}/corpus" > "${SANDBOX}/firsts"
[ "$(wc -l < "${SANDBOX}/firsts")" -eq "$(wc -l < "${SANDBOX}/dirs")" ] \
    || fail "$(wc -l < "${SANDBOX}/dirs") directories have $(wc -l < "${SANDBOX}/firsts") first fixtures"
while read -r first; do
    grep -qxF -- "${first}" "${SANDBOX}/sample" || fail "no fixture of ${first%/*} is in the sample (${first})"
done < "${SANDBOX}/firsts"

# Every pin is in the sample.
pins=0
while read -r pin; do
    pin="${pin%%#*}"
    pin="$(echo "${pin}" | tr -d '[:space:]')"
    [ -n "${pin}" ] || continue
    pins=$((pins + 1))
    grep -qxF -- "${CORPUS}/${pin}" "${SANDBOX}/sample" || fail "the pinned fixture ${pin} is not in the sample"
done < "${PINS}"
[ "${pins}" -gt 0 ] || fail "no pinned fixture"

# Without the pins the sample is one in N of each directory, rounded up.
list IRON_TEST_SAMPLE="${N}" > "${SANDBOX}/unpinned"
want=$(sed 's|/[^/]*$||' "${SANDBOX}/corpus" | sort | uniq -c | awk -v n="${N}" '{ total += int(($1 + n - 1) / n) } END { print total }')
[ "$(wc -l < "${SANDBOX}/unpinned")" -eq "${want}" ] || fail "one in ${N} of each directory is ${want} fixtures, the sample has $(wc -l < "${SANDBOX}/unpinned")"
# A sample of one in one is the corpus.
list IRON_TEST_SAMPLE=1 | cmp -s - "${SANDBOX}/corpus" || fail "IRON_TEST_SAMPLE=1 is not the whole corpus"

# The four shards divide the sample: each fixture in exactly one.
: > "${SANDBOX}/shards"
for shard in 1 2 3 4; do
    list IRON_TEST_SAMPLE="${N}" IRON_TEST_SAMPLE_PINS="${PINS}" IRON_TEST_SHARD="${shard}/4" > "${SANDBOX}/shard${shard}"
    [ -s "${SANDBOX}/shard${shard}" ] || fail "shard ${shard} is empty"
    cat "${SANDBOX}/shard${shard}" >> "${SANDBOX}/shards"
done
sort "${SANDBOX}/shards" | cmp -s - "${SANDBOX}/sample" || fail "the four shards are not a partition of the sample"

# A pin that names no fixture, and a size that is no number, are errors.
echo "regressions/no_such_fixture.iron" > "${SANDBOX}/bad_pins"
if env IRON_TEST_LIST_ONLY=1 IRON_TEST_SAMPLE="${N}" IRON_TEST_SAMPLE_PINS="${SANDBOX}/bad_pins" \
        "${RUNNER}" v4 "${TRUE_BIN}" > /dev/null 2> "${SANDBOX}/err"; then
    fail "a pin that names no fixture was accepted"
fi
grep -q "no such fixture" "${SANDBOX}/err" || fail "a missing pin is not named: $(cat "${SANDBOX}/err")"
if env IRON_TEST_LIST_ONLY=1 IRON_TEST_SAMPLE="${N}" IRON_TEST_SAMPLE_PINS="${SANDBOX}/absent" \
        "${RUNNER}" v4 "${TRUE_BIN}" > /dev/null 2>&1; then
    fail "an unreadable pin file was accepted"
fi
for bad in 0 x 4x -1; do
    if env IRON_TEST_LIST_ONLY=1 IRON_TEST_SAMPLE="${bad}" "${RUNNER}" v4 "${TRUE_BIN}" > /dev/null 2>&1; then
        fail "IRON_TEST_SAMPLE=${bad} was accepted"
    fi
done

# Sample the manual's expression grammar too (#2174). An Iron program
# can compile and run even when the published grammar rejects it.
# Include try in a match arm and try as the subject of a value match.
integration="${SRC}/tests/integration"
python3 "${SRC}/scripts/grammar_check.py" --manual "${SRC}/docs/language_definition.md" \
    "${integration}/v4/try/try_basic.iron" \
    "${integration}/v4/try/try_forms.iron" \
    "${integration}/v4/try/try_positions.iron" \
    "${integration}/v4/try/try_in_match_value.iron" \
    "${integration}/match_value/accept/positions.iron" \
    "${integration}/match_value/accept/subjects.iron"

# The same again with an awk that reads no further than the line it exits
# on, where the awk at hand reads its whole input first (mawk does, and so
# hid the early exit of #1792 everywhere but on the hosted runner).
awk_name=$(awk -W version 2>&1 < /dev/null | sed -n 1p || true)
if [ "${FIXTURE_SAMPLE_INNER:-0}" != 1 ] && command -v mawk > /dev/null 2>&1 \
        && mawk -W interactive 'BEGIN { exit 0 }' < /dev/null > /dev/null 2>&1; then
    mkdir "${SANDBOX}/bin"
    printf '#!/bin/sh\nexec "%s" -W interactive "$@"\n' "$(command -v mawk)" > "${SANDBOX}/bin/awk"
    chmod +x "${SANDBOX}/bin/awk"
    FIXTURE_SAMPLE_INNER=1 PATH="${SANDBOX}/bin:${PATH}" "${BASH_SOURCE[0]}" "${SRC}" "${N}" > "${SANDBOX}/inner" 2>&1 \
        || fail "with an awk that stops reading when it exits: $(cat "${SANDBOX}/inner")"
fi

echo "PASS: ${sample_count} of ${corpus_count} fixtures, ${pins} pinned, $(wc -l < "${SANDBOX}/dirs") directories (awk: ${awk_name:-unknown})"
