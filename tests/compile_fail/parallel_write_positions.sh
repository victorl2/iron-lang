#!/bin/bash
# What the body of a parallel `for` may not write (E0208, manual 7.4,
# #2016): an outer binding given to a `var` parameter, and a method that
# changes an outer binding called anywhere in an expression or a
# condition. Every parallel_write_*.iron fixture must be rejected with
# exactly the errors its marks name, one for each code written after `//`
# on the line, and no other error, without the checker and under
# --borrow-check=on and strict. The unmarked lines do the same to locals
# of the iteration and to its own element, and read the outer bindings,
# so a rule that also rejected those fails here. Order is not compared.
#
# Each fixture is checked in one more writing: with `parallel` removed
# from the loop it has no error, so every marked line is rejected only
# because the loop is parallel.
#
# parallel_closure_writes.iron is held to the same with the checker off
# alone: the checked modes also have the thread rule's errors for a closure
# that crosses threads (#3790).
# Usage: parallel_write_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
fail=0
count=0
errors_of() {
    "$IRONC" check $1 "$2" 2>&1 | grep -A1 '^error' \
        | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
        | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
        | tr ' ' '\n' | sort -t@ -k2n -k1,1 | paste -sd' ' -
}
for f in parallel_write_*.iron parallel_closure_writes.iron; do
    grep -qE '// E[0-9]{4}' "$f" || continue
    count=$((count + 1))
    want=$(grep -nE '// E[0-9]{4}' "$f" | while IFS=: read -r line text; do
               for code in $(echo "${text##*//}" | grep -oE 'E[0-9]{4}'); do
                   echo "$code@$line"
               done
           done | sort -t@ -k2n -k1,1 | paste -sd' ' -)
    # Nothing compared is no comparison (#2243: a pipeline that fails gives
    # an empty text on both sides).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    modes=(--borrow-check=off --borrow-check=on --borrow-check=strict)
    [ "$f" = parallel_closure_writes.iron ] && modes=(--borrow-check=off)
    for mode in "${modes[@]}"; do
        got=$(errors_of "$mode" "$f")
        if [ "$got" != "$want" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want]"
            fail=1
        fi
    done
    sed 's/^\( *for .*\) parallel {$/\1 {/' "$f" > "$tmp/$f"
    if cmp -s "$f" "$tmp/$f"; then
        echo "FAIL $f: no parallel loop found"
        fail=1
    fi
    got=$(errors_of "${modes[0]}" "$tmp/$f")
    if [ -n "$got" ]; then
        echo "FAIL $f without parallel: got [$got], want no error"
        fail=1
    fi
done
echo "parallel write positions: $count fixtures"
[ "$count" -eq 8 ] || fail=1
exit $fail
