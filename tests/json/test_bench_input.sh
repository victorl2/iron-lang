#!/bin/bash
set -eu
ironc=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

# Clang also checks the synthesized receivers generated for stdlib JSON calls.
IRON_CC_FLAGS=-Werror=uninitialized "$ironc" build --release "$root/bench/json/bench_iron.iron" -o bench
printf '%s\n' '{"k": [1, 2, null]}' > valid.json
printf '%s\n' '{"k":' > invalid.json
for mode in parse tape tape_vector parse_vector structurals validate serialize traverse small_parse small_validate small_select small_serialize; do
    ./bench "$mode" valid.json 1 2 > result
    grep -q "^RESULT iron $mode valid.json " result
    if ./bench "$mode" invalid.json 1 2 > result; then
        echo "$mode timed a rejected input" >&2
        exit 1
    fi
done
