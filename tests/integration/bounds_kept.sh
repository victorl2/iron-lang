#!/bin/bash
# bounds_kept.sh IRONC TESTS_DIR - programs whose index leaves the list or
# view, in loops the bounds check elimination looks at (#3531). Each must stop
# with "index out of bounds" in every build, and not read past the end.
set -u
ironc=$1
src=$2/integration/bounds_kept
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0
count=0
for program in "$src"/*.iron; do
    name=$(basename "$program" .iron)
    for mode in "" --release "--release --no-borrow-check" --debug --no-optimize; do
        count=$((count + 1))
        # shellcheck disable=SC2086
        if ! (cd "$work" && "$ironc" build $mode "$program" -o "$work/$name") >"$work/log" 2>&1; then
            echo "FAIL $name [$mode]: does not build"
            cat "$work/log"
            failed=1
            continue
        fi
        { "$work/$name" >"$work/out" 2>"$work/err"; status=$?; } 2>/dev/null
        if [ "$status" -eq 0 ] || ! grep -q "index out of bounds" "$work/err"; then
            echo "FAIL $name [$mode]: status $status, printed $(cat "$work/out")"
            failed=1
        fi
    done
done
if [ "$count" -lt 35 ]; then echo "FAIL: only $count builds"; failed=1; fi
if [ "$failed" -eq 0 ]; then echo "bounds_kept OK ($count builds)"; else exit 1; fi
