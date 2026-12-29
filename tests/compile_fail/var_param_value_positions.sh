#!/bin/bash
# A function with a `var` parameter used as a value, and a lambda with a
# `var` parameter (E0395, manual 2.5 and 3.7, #1541): every
# var_param_value_*.iron fixture that marks lines with `// E0395` must be
# rejected with exactly the errors its marks name, one for each code written
# after `//` on the line, and no other error, without the checker and under
# --borrow-check=on and strict. The unmarked lines call the same functions
# by name, so a rule that also rejected a call fails here. Order is not
# compared.
# Usage: var_param_value_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in var_param_value_*.iron; do
    grep -q '// E0395' "$f" || continue
    count=$((count + 1))
    want=$(grep -nE '// E[0-9]{4}' "$f" | while IFS=: read -r line text; do
               for code in $(echo "${text##*//}" | grep -oE 'E[0-9]{4}'); do
                   echo "$code@$line"
               done
           done | sort -t@ -k2n -k1,1 | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        got=$("$IRONC" check $mode "$f" 2>&1 | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
              | tr ' ' '\n' | sort -t@ -k2n -k1,1 | paste -sd' ' -)
        if [ "$got" != "$want" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want]"
            fail=1
        fi
    done
done
echo "var parameter value positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
