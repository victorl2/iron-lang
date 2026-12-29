#!/bin/bash
# A lambda is held to the view rules of a function signature and of a
# function body (#2640). Every view_lambda_shapes* fixture must be rejected
# with exactly the marked error (`// E0369`, `// E0370`) on each marked
# line and no other error, with the borrow checker off, on and strict: the
# rules hold on every build.
# Usage: view_lambda_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in view_lambda_shapes*.iron; do
    [ -f "$f" ] || continue
    count=$((count + 1))
    want=$(grep -nE '// E[0-9]{4}' "$f" \
           | sed -E 's/^([0-9]+):.*\/\/ (E[0-9]{4}).*/\2@\1/' | sort -t@ -k2n | paste -sd' ' -)
    # Nothing compared is no comparison (#2243).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        # (no `timeout`: macOS has none, and ctest holds the time limit, #2500)
        out=$("$IRONC" check $mode "$f" 2>&1)
        rc=$?
        [ "$rc" -eq 1 ] || { echo "FAIL $f ${mode:-default}: exit $rc, want 1"; fail=1; }
        got=$(printf '%s\n' "$out" | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
              | tr ' ' '\n' | sort -t@ -k2n | paste -sd' ' -)
        if [ "$got" != "$want" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want]"
            fail=1
        fi
    done
done
echo "view lambda positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
