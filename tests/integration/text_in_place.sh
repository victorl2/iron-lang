#!/usr/bin/env bash
# An element of a list of texts that a function only reads is given to it
# where it lies (#3537): no copy, and no change of what is printed where the
# list may change between the read of the element and its use.
#
# Usage: text_in_place.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
stop() { echo "text_in_place FAILED: $1"; exit 1; }
WANT="1468
a longer text that is kept in the heap 345
-1 345
31 77
92
2 20305
24
270
7"

for mode in "" --release --no-optimize --debug-build --borrow-check=off; do
    "$IRONC" build $mode "$HERE/text_in_place.iron" -o "$WORK/program" > "$WORK/log" 2>&1 \
        || { cat "$WORK/log"; stop "does not build $mode"; }
    [ "$("$WORK/program")" = "$WANT" ] || stop "$mode prints $("$WORK/program")"
    if [ "$mode" = --borrow-check=off ] && command -v valgrind > /dev/null 2>&1; then
        valgrind -q --error-exitcode=9 "$WORK/program" > /dev/null 2> "$WORK/log" \
            || { cat "$WORK/log"; stop "invalid access"; }
    fi
done
(cd "$WORK" && "$IRONC" build --emit-c "$HERE/text_in_place.iron" -o program && cp .iron-build/program.c program.c) > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "no C"; }
# The body of one function of the generated C.
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' "$WORK/program.c"; }
for name in sums shared_parts; do
    body "$name" | grep -q "__at_[0-9]* = &" || { body "$name"; stop "$name copies its element"; }
done
body sums | grep -q "Iron_digits__text(&(\*__at_" || { body sums; stop "digits is given a copy"; }
for name in copied_bound copied_replaced copied_grown copied_kept copied_swapped; do
    [ -n "$(body "$name")" ] || stop "$name is not in the C"
    body "$name" | grep -q "__at_" && { body "$name"; stop "$name reads an element in place"; }
done
grep -q "Iron_bytes_of__text" "$WORK/program.c" && stop "a function that returns a view is given the element"
echo "text_in_place OK"
