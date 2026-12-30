#!/bin/bash
# What a `pure` method may not write (E0243 for its parameters, E0242 for
# a function that writes a global; manual 5.3, #1987). Every
# pure_write_*.iron fixture must be rejected with exactly the errors its
# marks name, one for each code written after `//` on the line, and no
# other error, without the checker and under --borrow-check=on and strict.
# The unmarked lines read the same parameters and globals and change local
# copies, so a rule that also rejected a read fails here. Order is not
# compared.
#
# The pure_write_param_*.iron fixtures are checked in two more writings,
# which show that each marked line is a write of the parameter and nothing
# else:
#   - with `pure func` replaced by `func` in object P the file has no error: what is
#     marked is what a method with no tier may do to a `var` parameter;
#   - with the `var` of the parameters removed as well, every line marked
#     E0243 has an error and no other line has one: the marked statement
#     needs the parameter to be writable.
# Usage: pure_write_positions.sh IRONC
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
for f in pure_write_*.iron; do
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
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        got=$(errors_of "$mode" "$f")
        if [ "$got" != "$want" ]; then
            echo "FAIL $f ${mode:-default}: got [$got], want [$want]"
            fail=1
        fi
    done
    case "$f" in pure_write_param_*) ;; *) continue ;; esac
    sed '/^object P {/,/^}/s/^\( *\)pure func /\1func /' "$f" > "$tmp/$f"
    got=$(errors_of "" "$tmp/$f")
    if [ -n "$got" ]; then
        echo "FAIL $f without pure: got [$got], want no error"
        fail=1
    fi
    # (One command for each -e: BSD sed takes no `}` after a command on
    # the same line.)
    sed -e '/^object P {/,/^}/{' -e '/^ *pure func /{' -e 's/pure func /func /' \
        -e 's/(var /(/' -e 's/, var /, /g' -e '}' -e '}' "$f" > "$tmp/$f"
    want=$(grep -nE '// (E[0-9]{4} )*E0243$' "$f" | cut -d: -f1 | paste -sd' ' -)
    got=$(errors_of "" "$tmp/$f" | tr ' ' '\n' | sed 's/.*@//' | sort -nu | paste -sd' ' -)
    if [ "$got" != "$want" ]; then
        echo "FAIL $f with read-only parameters: errors on lines [$got], want [$want]"
        fail=1
    fi
done
echo "pure write positions: $count fixtures"
[ "$count" -eq 5 ] || fail=1
exit $fail
