#!/bin/bash
# W0621, a statement that does nothing (#1858): `ironc check` gives it once
# at each line of no_effect.iron marked `// W0621` and at no other, accepts
# the program, and says for `==` how the assignment is written.
# Usage: no_effect.sh IRONC
IRONC=$1
cd "$(dirname "$0")" || exit 2
out=$("$IRONC" check no_effect.iron 2>&1) || { echo "$out"; echo "FAIL: rejected"; exit 1; }
got=$(grep -A1 -E '^warning\[W0621\]' <<< "$out" | grep -oE 'no_effect.iron:[0-9]+' | cut -d: -f2 | sort -n | paste -sd' ' -)
want=$(grep -nE '// W0621$' no_effect.iron | cut -d: -f1 | paste -sd' ' -)
[ -n "$want" ] || { echo "FAIL: no marked line was read"; exit 1; }
[ "$got" = "$want" ] || { echo "FAIL: got lines [$got], want [$want]"; exit 1; }
for text in 'did you mean `self.quantity = n`?' 'did you mean `x = y`?' 'did you mean `xs[0] = 4`?' \
            'a function runs when it is called: `count(...)`'; do
    grep -qF "$text" <<< "$out" || { echo "$out"; echo "FAIL: no help [$text]"; exit 1; }
done
echo "no effect: ok [$got]"
