#!/bin/bash
# A JsonStream that the compiler cannot follow to its end stops the program
# there unless finish() was called on it (#3332): every shape of
# unfinished.iron, finished and left, in every build mode, with the borrow
# checker off and on.
# usage: tests/json/unfinished.sh IRONC
set -u
here=$(cd "$(dirname "$0")" && pwd)
ironc=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
work=$(mktemp -d "${TMPDIR:-/tmp}/iron_unfinished_XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 2
fail=0
checked=0
ended="JsonStream: a reader ended without finish(), so an error in its text would have gone unnoticed"
used="JsonStream: used after finish()"
for mode in "" --release --no-borrow-check --borrow-check=strict; do
    "$ironc" build $mode "$here/unfinished.iron" -o prog >build.log 2>&1 || {
        echo "FAIL ${mode:-default}: does not build"; cat build.log; fail=1; continue; }
    for shape in field optional replaced list global handle payload again read_again finish_again; do
        out=$(./prog $shape finish 2>&1)
        rc=$?
        if [ $rc -ne 0 ] || [ "$(tail -1 <<<"$out")" != "end of main" ]; then
            echo "FAIL ${mode:-default} $shape, finished: exit $rc: $out"; fail=1
        fi
        want=$ended
        case $shape in *again) want=$used ;; esac
        out=$(./prog $shape leave 2>&1)
        rc=$?
        if [ $rc -eq 0 ] || ! grep -qF "$want" <<<"$out"; then
            echo "FAIL ${mode:-default} $shape, left: exit $rc: $out"; fail=1
        fi
        checked=$((checked + 2))
    done
done
echo "unfinished: $checked runs"
[ $checked -eq 80 ] || fail=1
exit $fail
