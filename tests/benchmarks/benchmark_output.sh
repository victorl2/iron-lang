# Output checks shared by the benchmark runner and its regression test.
# Under pipefail, a reader that stops at its first match can leave the
# writer with SIGPIPE. Give it the captured text directly (#1962).
check_correctness() {
    local actual_output="$1" expected_file="$2" expected_line
    while IFS= read -r expected_line || [ -n "$expected_line" ]; do
        [ -z "$expected_line" ] && continue
        if ! grep -qF -- "$expected_line" <<< "$actual_output"; then
            echo "  CORRECTNESS FAILURE: expected line not found: $expected_line"
            return 1
        fi
    done < "$expected_file"
    return 0
}

# Iron prints both units. Prefer the integer ns reading for precision.
# C references and older Iron benchmarks print only decimal ms. Leave
# the result empty when neither matches so the runner reports a failure.
extract_time_ms() {
    local output="$1"
    local ns='Total time: ([0-9]+) ns' ms='Total time: ([0-9]+(\.[0-9]+)?) ms'
    if [[ $output =~ $ns ]]; then
        awk -v ns="${BASH_REMATCH[1]}" 'BEGIN { printf "%.6f", ns / 1000000.0 }'
    elif [[ $output =~ $ms ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
    fi
}
