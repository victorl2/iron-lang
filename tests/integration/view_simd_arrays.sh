#!/usr/bin/env bash
# The operations of vectors run no code of the program, those given an array
# of numbers included (the indices of a shuffle, the lanes of a vector): a
# view held across one is not pinned, also beside a parameter that owns
# memory (#3637). It is pinned while a function value runs.
#
# Usage: view_simd_arrays.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
stop() { echo "view_simd_arrays FAILED: $1"; exit 1; }

"$IRONC" build "$HERE/view_simd_arrays.iron" -o "$WORK/program" > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "does not build"; }
# 0x66656463 is "cdef" read as one number, the last lane; 48 is "0".
[ "$("$WORK/program")" = "$(printf '%d true\n50 1' $((0x66656463 + 48)))" ] || stop "prints $("$WORK/program")"

(cd "$WORK" && "$IRONC" build --emit-c "$HERE/view_simd_arrays.iron" -o program && cp .iron-build/program.c program.c) > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "no C"; }
# The body of one function of the generated C.
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' "$WORK/program.c"; }
body turned | grep -q "shuffle" || stop "turned has no shuffle"
body lanes | grep -q "from_array" || stop "lanes makes no vector from an array"
for name in turned lanes; do
    # (The push of a name may still pin: what runs before it must not.)
    body "$name" | grep -B3 -E "shuffle|from_array" | grep -q "iron_view_pin" && { body "$name"; stop "$name pins a view"; }
done
body renamed | grep -q "iron_view_pin" || { body renamed; stop "renamed does not pin its view"; }
echo "view_simd_arrays OK"
