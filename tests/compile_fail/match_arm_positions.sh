#!/bin/bash
# A match arm that cannot be of the subject's kind (#1550) or is an integer
# that is not a constant (#1602, manual 4.7): every
# match_arm_*.iron fixture that marks lines with `// E<code>` must be rejected
# with exactly that one error on each marked line and no other, so that a
# binding of the rejected arm is not reported again in the arm body.
# Usage: match_arm_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in match_arm_*.iron; do
    grep -qE '// E[0-9]{4}' "$f" || continue
    count=$((count + 1))
    got=$("$IRONC" check "$f" 2>&1 | grep -A1 '^error' \
          | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
          | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g')
    want=$(grep -noE '// E[0-9]{4}' "$f" | sed 's#^\([0-9]*\):// \(E[0-9]*\)#\2@\1#' | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    if [ "$got" != "$want" ]; then
        echo "FAIL $f: got [$got], want [$want]"
        fail=1
    fi
done
echo "match arm positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
