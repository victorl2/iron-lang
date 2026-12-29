#!/bin/bash
# Where Void is not allowed (E0388, manual 2.1.1): every void_*.iron fixture
# that marks lines with `// E0388` must be rejected with exactly one E0388
# on each marked line and no other error. The substring check of
# run_tests.sh cannot tell one diagnostic from a diagnostic and a follow-on.
# Usage: void_positions.sh IRONC
IRONC=$1
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in void_*.iron; do
    grep -q '// E0388' "$f" || continue
    count=$((count + 1))
    got=$("$IRONC" check "$f" 2>&1 | grep -A1 '^error' \
          | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
          | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g')
    want=$(grep -n '// E0388' "$f" | cut -d: -f1 | sed 's/^/E0388@/' | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    if [ "$got" != "$want" ]; then
        echo "FAIL $f: got [$got], want [$want]"
        fail=1
    fi
done
echo "void positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
