#!/usr/bin/env bash
set -euo pipefail

# shellcheck source=tests/benchmarks/benchmark_output.sh
. "$(dirname "$0")/benchmark_output.sh"

expected=$(mktemp)
trap 'rm -f "$expected"' EXIT

# The first match comes well before the end of a pipe buffer. grep -q
# could quit while echo was still writing and make the check fail (#1962).
output=$(printf 'found\n%2097152s\nend\n' x)
printf 'found\nend\n' > "$expected"
check_correctness "$output" "$expected"

# Treat the expected text literally, including leading dashes. Check the
# last entry even when the file has no newline after it.
printf '\n--result [1]\n' > "$expected"
check_correctness '--result [1]' "$expected"
printf 'absent' >> "$expected"
if check_correctness '--result [1]' "$expected" > /dev/null; then
    echo "Missing output went unnoticed" >&2
    exit 1
fi

# The timing helper also takes captured output. Keep the first reading of
# the most precise unit and let the caller diagnose a missing time.
test "$(extract_time_ms "Total time: 7 ms
Total time: 1234 ns
$output
Total time: 56 ns")" = 0.001234
test "$(extract_time_ms 'Total time: 1.250 ms')" = 1.250
test "$(extract_time_ms 'Total time: 42 ms')" = 42
test -z "$(extract_time_ms 'no timing')"
