#!/usr/bin/env bash
# A function that is lent a String and otherwise only computes with numbers
# does not count the String (#3532): nothing it does can release what the
# caller holds. One that writes into a list of the caller still does.
#
# Usage: text_read_by_numbers.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
stop() { echo "text_read_by_numbers FAILED: $1"; exit 1; }

for mode in "" --release; do
    "$IRONC" build $mode "$HERE/text_read_by_numbers.iron" -o "$WORK/program" > "$WORK/log" 2>&1 \
        || { cat "$WORK/log"; stop "does not build $mode"; }
    [ "$("$WORK/program")" = "$(printf 'true 678\n47 x2 3')" ] || stop "$mode prints $("$WORK/program")"
done
(cd "$WORK" && "$IRONC" build --emit-c "$HERE/text_read_by_numbers.iron" -o program && cp .iron-build/program.c program.c) > "$WORK/log" 2>&1 \
    || { cat "$WORK/log"; stop "no C"; }
# The body of one function of the generated C.
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' "$WORK/program.c"; }
for name in mixed largest_digits; do
    [ -n "$(body "$name")" ] || stop "$name is not in the C"
    body "$name" | grep -q "iron_string_retain" && { body "$name"; stop "$name counts its text"; }
done
body replaced | grep -q "iron_string_retain" || { body replaced; stop "replaced does not hold its text"; }
echo "text_read_by_numbers OK"
