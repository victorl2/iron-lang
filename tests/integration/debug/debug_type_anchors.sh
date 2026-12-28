#!/usr/bin/env bash
# A debug build names for the debugger the type a pointer, a heap handle or a
# lock holds. The C named an enum, an optional, a map and a tuple above their
# declaration, and a program that built without --debug did not build with it
# (#2492). The program builds and prints the same both ways.
#
# Usage: debug_type_anchors.sh <ironc> <repo>
set -euo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
SRC="$(cd "$2" && pwd)/tests/integration/debug/type_anchors.iron"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$work"
want="1 2 3 4
5 6 7 8
locked
1"
for mode in off on; do
    for flag in "" --debug; do
        # shellcheck disable=SC2086
        "$IRONC" build "$SRC" $flag --borrow-check=$mode -o prog >build.log 2>&1 || {
            echo "FAIL: the build with '$flag' --borrow-check=$mode"; head -40 build.log; exit 1; }
        out="$(./prog)"
        [ "$out" = "$want" ] || {
            echo "FAIL: '$flag' --borrow-check=$mode prints:"; echo "$out"; exit 1; }
    done
done
"$IRONC" build "$SRC" --debug --emit-c -o named >/dev/null
for t in Iron_Color Iron_Move Iron_Map_Iron_String_int64_t Iron_Optional_Iron_Holder \
         Iron_Mutex__Iron_Optional_Iron_Shape; do
    grep -q "iron_dbg_type_$t = 0;" .iron-build/named.c || {
        echo "FAIL: the debug build no longer names $t"; exit 1; }
done
echo "PASS"
