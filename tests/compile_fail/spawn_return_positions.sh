#!/bin/bash
# What a spawn body returns (manual 7.1, #1545): every spawn_return_*.iron
# fixture that marks lines with `// E0nnn` must be rejected with exactly
# that error on each marked line and no other error. The substring check of
# run_tests.sh cannot tell one diagnostic from a diagnostic and a follow-on
# (an `await` of a task whose `return value` did not check was reported a
# second time, as a task that returns nothing).
# Usage: spawn_return_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in spawn_return_*.iron; do
    grep -qE '// E[0-9]{4}$' "$f" || continue
    count=$((count + 1))
    got=$("$IRONC" check "$f" 2>&1 | grep -A1 '^error' \
          | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
          | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
          | tr ' ' '\n' | sort -t@ -k2n | paste -sd' ' -)
    want=$(grep -nE '// E[0-9]{4}$' "$f" | sed -E 's/^([0-9]+):.*(E[0-9]{4})$/\2@\1/' | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    if [ "$got" != "$want" ]; then
        echo "FAIL $f: got [$got], want [$want]"
        fail=1
    fi
done
echo "spawn return positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
