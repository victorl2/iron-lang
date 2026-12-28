#!/usr/bin/env bash
# `min`, `max`, `clamp` and `abs` of numbers run no code of the program: a
# view held across one is not pinned, nor across a call of a function that
# calls one (#3409). A parameter of function type with the name of a
# built-in is a function value, and the view is pinned while it runs.
#
# Usage: view_numeric_builtins.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
stop() { echo "view_numeric_builtins FAILED: $1"; exit 1; }

"$IRONC" build "$HERE/view_numeric_builtins.iron" -o "$WORK/program" > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "does not build"; }
[ "$("$WORK/program")" = "$(printf '18 26\n7')" ] || stop "prints $("$WORK/program")"

(cd "$WORK" && "$IRONC" build --emit-c "$HERE/view_numeric_builtins.iron" -o program && cp .iron-build/program.c program.c) > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "no C"; }
# The body of one function of the generated C.
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' "$WORK/program.c"; }
for name in nearest sum_of chosen; do
    [ -n "$(body "$name")" ] || stop "$name is not in the C"
done
body sum_of | grep -q "iron_view_pin" && { body sum_of; stop "sum_of pins a view"; }
body chosen | grep -q "iron_view_pin" || { body chosen; stop "chosen does not pin its view"; }
echo "view_numeric_builtins OK"
