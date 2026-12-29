#!/usr/bin/env bash
# min, max, clamp and abs of Ints are comparisons in the code that asks for
# them, not calls into the runtime (#3521): the program has their results
# and none of their names.
# Usage: int_builtins_inline.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 2
cat > builtins.iron <<'X'
func folded(xs: [Int], limit: Int) -> Int {
    var total = 0
    for x in xs { total += clamp(abs(x), 2, limit) * max(x, 0) + min(x, limit) }
    return total
}

func main() {
    println("{min(3, 7)} {min(7, 3)} {max(-5, 0)} {max(0, -5)}")
    println("{clamp(-3, 0, 10)} {clamp(5, 0, 10)} {clamp(15, 0, 10)} {abs(-5)} {abs(5)} {abs(0)}")
    println("{folded([1, -4, 9], 6)}")
}
X
want="3 3 0 0
0 5 10 5 5 0
59"
for mode in "" --release --debug; do
    "$IRONC" build $mode builtins.iron -o builtins > log 2>&1 || { cat log; echo "int_builtins_inline FAILED: does not build ($mode)"; exit 1; }
    [ "$(./builtins)" = "$want" ] || { ./builtins; echo "int_builtins_inline FAILED: wrong values ($mode)"; exit 1; }
done
"$IRONC" build --release builtins.iron -o builtins > log 2>&1
if nm builtins | grep -E ' _?Iron_(min|max|clamp|abs)$'; then echo "int_builtins_inline FAILED: called"; exit 1; fi
echo "int_builtins_inline OK"
