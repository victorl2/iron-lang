#!/bin/bash
# An assignment whose target is not a place (E0389, manual 4.3, #1814): every
# assign_target_*.iron fixture that marks lines with `// E0389` must be
# rejected with exactly one E0389 on each marked line and no other error.
# A line may be marked with another code (`// E0235`: a mutating method on
# the copy `get` returns, #1831), which is then the one error of that line.
# The verdict is the same with the borrow checker off, on and strict.
# The substring check of run_tests.sh cannot tell one diagnostic from a
# diagnostic and a follow-on. Order is not compared: a generic function's
# body is checked after its callers.
# Usage: assign_target_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in assign_target_*.iron; do
    grep -q '// E0389' "$f" || continue
    count=$((count + 1))
    want=$(grep -nE '// E[0-9]{4}' "$f" \
           | sed -E 's/^([0-9]+):.*\/\/ (E[0-9]{4}).*/\2@\1/' | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        got=$("$IRONC" check $mode "$f" 2>&1 | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
              | tr ' ' '\n' | sort -t@ -k2n | paste -sd' ' -)
        if [ "$got" != "$want" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want]"
            fail=1
        fi
    done
done
echo "assign target positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
