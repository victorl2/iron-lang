#!/bin/bash
# A match arm that cannot be of the subject's kind (#1550, manual 4.7): every
# match_arm_*.iron fixture that marks lines with `// E0202` must be rejected
# with exactly one E0202 on each marked line and no other error, so that a
# binding of the rejected arm is not reported again in the arm body.
# Usage: match_arm_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in match_arm_*.iron; do
    grep -q '// E0202' "$f" || continue
    count=$((count + 1))
    got=$("$IRONC" check "$f" 2>&1 | grep -A1 '^error' \
          | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' \
          | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g')
    want=$(grep -n '// E0202' "$f" | cut -d: -f1 | sed 's/^/E0202@/' | paste -sd' ')
    if [ "$got" != "$want" ]; then
        echo "FAIL $f: got [$got], want [$want]"
        fail=1
    fi
done
echo "match arm positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
