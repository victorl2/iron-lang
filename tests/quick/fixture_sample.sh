#!/usr/bin/env bash
# The sample of run fixtures of the quick subset is what its rule says
# (#1730): the first fixture of every directory of the corpus and every
# Nth after it, every pinned fixture, each fixture in exactly one of the
# four shards, no fixture that the corpus does not have. A pin that
# names no fixture and a sample size that is no number stop the runner.
#
# Usage: fixture_sample.sh SOURCE_DIR N
set -euo pipefail
SRC="$(cd "$1" && pwd)"
N="$2"
RUNNER="${SRC}/tests/run_tests.sh"
CORPUS="${SRC}/tests/integration/v4"
PINS="${SRC}/tests/quick/fixtures.txt"
SANDBOX="$(mktemp -d)"
trap 'rm -rf "${SANDBOX}"' EXIT
unset IRON_TEST_SHARD IRON_TEST_SAMPLE IRON_TEST_SAMPLE_PINS

fail() { echo "FAIL: $*" >&2; exit 1; }

# list [env...]: the fixtures the runner would run, sorted.
list() {
    env "$@" IRON_TEST_LIST_ONLY=1 "${RUNNER}" v4 /bin/true | sed -n 's/^FIXTURE //p' | sort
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
sed 's|/[^/]*$||' "${SANDBOX}/corpus" | sort -u > "${SANDBOX}/dirs"
while read -r dir; do
    first=$(grep -F -- "${dir}/" "${SANDBOX}/corpus" | awk -v d="${dir}" '
        { rest = substr($0, length(d) + 2) } index(rest, "/") == 0 { print; exit }')
    grep -qxF -- "${first}" "${SANDBOX}/sample" || fail "no fixture of ${dir} is in the sample (${first})"
done < "${SANDBOX}/dirs"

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
        "${RUNNER}" v4 /bin/true > /dev/null 2> "${SANDBOX}/err"; then
    fail "a pin that names no fixture was accepted"
fi
grep -q "no such fixture" "${SANDBOX}/err" || fail "a missing pin is not named: $(cat "${SANDBOX}/err")"
if env IRON_TEST_LIST_ONLY=1 IRON_TEST_SAMPLE="${N}" IRON_TEST_SAMPLE_PINS="${SANDBOX}/absent" \
        "${RUNNER}" v4 /bin/true > /dev/null 2>&1; then
    fail "an unreadable pin file was accepted"
fi
for bad in 0 x 4x -1; do
    if env IRON_TEST_LIST_ONLY=1 IRON_TEST_SAMPLE="${bad}" "${RUNNER}" v4 /bin/true > /dev/null 2>&1; then
        fail "IRON_TEST_SAMPLE=${bad} was accepted"
    fi
done

echo "PASS: ${sample_count} of ${corpus_count} fixtures, ${pins} pinned, $(wc -l < "${SANDBOX}/dirs") directories"
