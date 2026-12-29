#!/bin/bash
# A function cannot keep a nocopy argument (#2299, decided: no language
# change; the kept value is a `shared` handle). Every keep_nocopy_shapes*
# fixture must be rejected with exactly the marked error (`// E0286` or
# `// E0338`) on each marked line and no other error, with the borrow
# checker off, on and strict. The substring check of run_tests.sh cannot
# tell ten errors from one.
# global_nocopy_shapes.iron (#3832) is held the same way, to E0286.
# list_store_shapes.iron (#2782) and box_store_shapes*.iron (#2869) are held
# the same way, to E0328 and E0286, and list_get_shapes.iron (#1982) to
# E0328.
# pub_setter_nocopy_shapes.iron (#2880) is held the same way, to E0286.
# return_lent_nocopy.iron (#2784) is held the same way, to E0286.
# json_stream_shapes.iron and json_lent_shapes.iron (#3332) are held the same
# way, to E0315, E0316 and E0317, and to E0369 and E0370.
# Usage: keep_nocopy_positions.sh IRONC [FIXTURE_PREFIX]
IRONC=$1
prefix=${2:-keep_nocopy_shapes}
cd "$(dirname "$0")" || exit 2
fail=0
count=0
for f in "$prefix"*.iron; do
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
echo "$prefix positions: $count fixtures"
[ "$count" -gt 0 ] || fail=1
exit $fail
