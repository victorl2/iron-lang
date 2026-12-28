#!/usr/bin/env bash
# A slice whose width the C compiler knows has a check of its own (#3410).
# It must take and refuse exactly the ranges the general check does, with
# the same message: view_slice_width.iron is run in both ways over starts
# around every border, those where start + width wraps included.
#
# Usage: view_slice_width.sh IRONC_BIN
set -u
IRONC="$1"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
ulimit -c 0
MAX=9223372036854775807
MIN=-9223372036854775808
fail=0
ran=0
stopped=0
for mode in "" --release; do
    # shellcheck disable=SC2086
    if ! "$IRONC" build $mode "$HERE/view_slice_width.iron" -o "$WORK/slice" > "$WORK/log" 2>&1; then
        cat "$WORK/log"
        echo "view_slice_width FAILED: does not build"
        exit 1
    fi
    for length in 0 8 63 64 200; do
        for width in 0 1 8 64 -1; do
            for start in "$MIN" $((MIN + 1)) -64 -1 0 1 $((length - width - 1)) $((length - width)) \
                         $((length - width + 1)) "$length" $((length + 1)) $((MAX - 64)) $((MAX - 63)) "$MAX"; do
                for way in known given; do
                    "$WORK/slice" "$way" "$length" "$start" "$width" > "$WORK/$way" 2>&1
                    echo "status $?" >> "$WORK/$way"
                    # The line of the slice differs between the two.
                    sed 's/\.iron:[0-9]*/.iron/' "$WORK/$way" > "$WORK/$way.said"
                done
                ran=$((ran + 1))
                grep -q "status 0" "$WORK/known.said" || stopped=$((stopped + 1))
                inside=no
                # Written without start + width, which wraps.
                if [ "$width" -ge 0 ] && [ "$start" -ge 0 ] && [ "$start" -le $((length - width)) ]; then inside=yes; fi
                took=no
                grep -q "status 0" "$WORK/known.said" && took=yes
                if [ "$inside" != "$took" ] || ! cmp -s "$WORK/known.said" "$WORK/given.said"; then
                    echo "FAIL: length $length start $start width $width $mode"
                    cat "$WORK/known.said" "$WORK/given.said"
                    fail=1
                fi
            done
        done
    done
done
[ "$fail" = 0 ] || { echo "view_slice_width FAILED"; exit 1; }
echo "view_slice_width OK: $ran ranges, $stopped refused"
