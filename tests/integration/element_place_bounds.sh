#!/usr/bin/env bash
# element_place_bounds.sh: an element of an array of fixed size or of a
# bounded vector that is handed by address (to a `var` parameter, or as the
# receiver of a method that changes it) has its index checked (#2322).
#
# The address is written inside the storage of the variable the array is
# in, and the read of the element that carried the check is not emitted
# when nothing else uses its value. An optimized build then wrote outside
# the array for an index past its end; the unoptimized build stopped.
#
# Each program of tests/integration/element_place_bounds makes one call
# with an index inside the array, prints `ok N`, then one with an index
# past the end. In every build (default, --release, --no-optimize) it must
# print the first line, stop with an out of bounds panic that names the
# line of the second call, and never print `not reached`.
#
# Usage: element_place_bounds.sh IRONC_BIN REPO_ROOT OUT_DIR
set -uo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/element_place_bounds"
OUT="$3"
mkdir -p "$OUT"
fail=0
count=0
for src in "$SRC"/*.iron; do
    name="$(basename "$src" .iron)"
    line="$(grep -n 'println("not reached")' "$src" | cut -d: -f1)"
    line=$((line - 1))
    for mode in default release no-optimize; do
        # (no empty array: bash 3.2 on macOS calls "${flags[@]}" of one
        # unbound under set -u, #2500)
        flag=""
        [ "$mode" = default ] || flag="--$mode"
        exe="$OUT/$name.$mode.bin"
        rm -f "$exe"
        if ! (cd "$OUT" && "$IRONC" build ${flag:+"$flag"} "$src" -o "$exe") > "$OUT/$name.$mode.build" 2>&1; then
            echo "FAIL $name ($mode): build failed"; cat "$OUT/$name.$mode.build"; fail=1; continue
        fi
        # (in a subshell: the shell's own report of the abort is not output)
        rc=$( ( "$exe" > "$OUT/$name.$mode.out" 2> "$OUT/$name.$mode.err"; echo $? ) 2> /dev/null )
        count=$((count + 1))
        if ! head -1 "$OUT/$name.$mode.out" | grep -q '^ok [0-9]'; then
            echo "FAIL $name ($mode): the call inside the array did not print ok"; fail=1
        fi
        if grep -q 'not reached' "$OUT/$name.$mode.out"; then
            echo "FAIL $name ($mode): the call past the end of the array ran"; fail=1
        fi
        if [ "$rc" -eq 0 ]; then
            echo "FAIL $name ($mode): exit status 0"; fail=1
        fi
        if ! grep -q 'out of bounds' "$OUT/$name.$mode.err"; then
            echo "FAIL $name ($mode): no out of bounds panic"; cat "$OUT/$name.$mode.err"; fail=1
        fi
        if ! grep -q "$name.iron:$line\$" "$OUT/$name.$mode.err"; then
            echo "FAIL $name ($mode): the panic does not name line $line"; cat "$OUT/$name.$mode.err"; fail=1
        fi
    done
done
if [ "$fail" -ne 0 ] || [ "$count" -eq 0 ]; then
    echo "element_place_bounds FAILED"
    exit 1
fi
echo "element_place_bounds OK ($count runs)"
