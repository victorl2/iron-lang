#!/usr/bin/env bash
# A benchmark can have a plausible time and the wrong answer on either side.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export IRONC_BINARY="$1"
unset IRON_BENCH_PROBLEMS
cp "$here"/*.sh "$here/benchmark_process.py" "$tmp/"
p="$tmp/problems/answer"
mkdir -p "$p"
echo '{"timeout_sec": 10, "max_ratio": 2}' > "$p/config.json"
echo 'answer=42' > "$p/expected_output.txt"

wrong_answer() {
    cat > "$p/solution.c" <<C
#include <stdio.h>
int main(void) {
    puts("answer=$1");
    puts("Total time: 1 ms");
    return 0;
}
C
    cat > "$p/main.iron" <<IRON
func main() {
    println("answer=$2")
    println("Total time: 1 ms")
}
IRON
    if bash "$tmp/run_benchmarks.sh" --advisory-thresholds --verbose > "$tmp/log" 2>&1; then
        echo "accepted an incorrect $3 reference"
        return 1
    fi
    grep -F "[ERROR] answer: $3 output incorrect" "$tmp/log" || { cat "$tmp/log"; return 1; }
}

wrong_answer 0 42 C
wrong_answer 42 0 Iron
grep -F "$("$IRONC_BINARY" toolchain path)/bin/clang -std=gnu17 -O3" "$tmp/log"
grep -F 'build --release (native -O3)' "$tmp/log"

bash "$here/run_benchmarks.sh" --check-references --problem sieve_of_eratosthenes > "$tmp/log" ||
    { cat "$tmp/log"; exit 1; }
grep -F 'C references: 1/1 passed' "$tmp/log"
