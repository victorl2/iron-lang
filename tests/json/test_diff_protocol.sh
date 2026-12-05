#!/bin/bash
set -eu
driver=$(cd "$(dirname "$0")" && pwd)/fuzz/difffuzz.py
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
printf '%s\n' 5b > input.hex
printf '%s\n' 'import sys' 'print(sys.argv[2])' 'sys.exit(int(sys.argv[1]))' > adapter.py
check() {
    python3 "$driver" --batch input.hex --out out \
        --impl "subject=python3 adapter.py $1 '$2'" \
        --impl "reference=python3 adapter.py 0 'ERR invalid'"
}
check 0 'ERR 4000'
for result in 'error text' 'ERROR' 'OK [null:null]' 'OK s:zz' 'OK bigint'; do
    if check 0 "$result"; then
        echo "invalid adapter result counted as agreement: $result" >&2
        exit 1
    fi
done
if check 1 'ERR 4000'; then
    echo "failed adapter counted as agreement" >&2
    exit 1
fi
