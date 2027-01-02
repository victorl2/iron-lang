#!/bin/bash
# A type written as a value is one E0202 on each marked line and no other
# error, with a generic instance in the program, which makes the checker go
# round again, and without one (#4272: the second round lost the error).
# Usage: type_as_value_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
f=type_as_value_beside_instance.iron
twin=$(mktemp "${TMPDIR:-/tmp}/iron-type-value-XXXXXX.iron")
trap 'rm -f "$twin"' EXIT
sed 's/id\[Int\](2)/2/' "$f" >"$twin"
if cmp -s "$f" "$twin"; then echo "FAIL: $f has no generic instance to take out"; exit 1; fi
want=$(grep -n '// E0202' "$f" | cut -d: -f1 | sed 's/^/E0202@/' | paste -sd' ' -)
[ -n "$want" ] || { echo "FAIL $f: no marked line was read"; exit 1; }
fail=0
for p in "$f" "$twin"; do
    for mode in off on strict; do
        got=$("$IRONC" check --borrow-check=$mode "$p" 2>&1 | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g')
        if [ "$got" != "$want" ]; then
            echo "FAIL $p, $mode: got [$got], want [$want]"
            fail=1
        fi
    done
done
[ $fail -eq 0 ] && echo "type as value positions OK: $(wc -w <<<"$want") lines, 2 programs, 3 modes"
exit $fail
