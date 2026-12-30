#!/bin/bash
# The initializer of a global is held to the view rules as a function body
# is (#2639). Two families of fixtures, each line that must be reported
# marked `// E0NNN`:
#   view_global/shapes*.iron  errors of every build (E0369, E0370): exactly
#                             the marked lines with the borrow checker off,
#                             on and strict;
#   view_global/held*.iron    errors of the borrow rules (E0377): exactly
#                             the marked lines with the checker on and
#                             strict; with it off, exactly the lines whose
#                             mark ends `every build` (a view of a global
#                             a call changed, #2840), and nothing if none.
# A line that is not marked gives nothing in any mode.
# Usage: view_global_positions.sh IRONC
IRONC=$1
cd "$(dirname "$0")/view_global" || exit 2
fail=0
count=0
for f in shapes*.iron held*.iron; do
    [ -f "$f" ] || continue
    count=$((count + 1))
    want=$(grep -nE '// E[0-9]{4}' "$f" \
           | sed -E 's/^([0-9]+):.*\/\/ (E[0-9]{4}).*/\2@\1/' | sort -u -t@ -k2n | paste -sd' ' -)
    # Nothing compared is no comparison (#2243).
    [ -n "$want" ] || { echo "FAIL $f: no marked line was read"; fail=1; }
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        want_mode=$want
        want_rc=1
        case "$f" in
            held*)
                if [ "$mode" = "--borrow-check=off" ]; then
                    want_mode=$(grep -nE '// E[0-9]{4} every build' "$f" \
                                | sed -E 's/^([0-9]+):.*\/\/ (E[0-9]{4}).*/\2@\1/' \
                                | sort -u -t@ -k2n | paste -sd' ' -)
                    [ -n "$want_mode" ] || want_rc=0
                fi ;;
        esac
        # (no `timeout`: macOS has none, and ctest holds the time limit, #2500)
        out=$("$IRONC" check $mode "$f" 2>&1)
        rc=$?
        [ "$rc" -eq "$want_rc" ] || { echo "FAIL $f ${mode:-default}: exit $rc, want $want_rc"; fail=1; }
        # (a line reported twice, as its variable and as its value, is one line)
        got=$(printf '%s\n' "$out" | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
              | tr ' ' '\n' | sort -u -t@ -k2n | paste -sd' ' -)
        if [ "$got" != "$want_mode" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want_mode]"
            fail=1
        fi
    done
done
echo "view global positions: $count fixtures"
[ "$count" -eq 2 ] || { echo "FAIL: $count fixtures, want 2"; fail=1; }
exit $fail
