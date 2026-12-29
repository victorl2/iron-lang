#!/bin/bash
# The turns of a parallel `for` are compared in every build (#2216): what
# the thread rule reports for them (E0379, manual 6.9.8) is an error with
# no `//iron:borrow` and with `--borrow-check=off`, as unchecked code is
# built. Every borrow/parallel_for_*.iron fixture that expects E0379 is
# checked here in one more writing, with its `//iron:borrow` lines taken
# out: it must be rejected with the same message without the checker and
# under --borrow-check=on and strict. With `parallel` taken out as well
# the unchecked mode accepts it, so the loop is what is rejected.
#
# borrow/parallel_for_unmarked_*.iron are written with no marker and are
# rejected by the corpus test (test_compile_fail) as they stand.
# Usage: parallel_turns_every_build.sh IRONC
IRONC=$1
cd "$(dirname "$0")/borrow" || exit 2
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
fail=0
count=0
for f in parallel_for_*.iron; do
    want=$(cat "${f%.iron}.expected" 2>/dev/null)
    case "$want" in 'error[E0379]'*) ;; *) continue ;; esac
    count=$((count + 1))
    plain="$tmp/$f"
    grep -v '^[[:space:]]*//iron:borrow[[:space:]]*$' "$f" > "$plain"
    if grep -q '//iron:borrow' "$plain"; then
        echo "FAIL $f: a marker is left in the unmarked writing"; fail=1
    fi
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        out=$("$IRONC" check $mode "$plain" 2>&1)
        rc=$?
        # A task the turn starts has an error of its own in the checked
        # modes (parallel_for_task_left_running); with no marker the
        # report is the one of the turns.
        turns='error\[E0379\]: (every|a) turn of the parallel `for`'
        if [ "$rc" -eq 0 ] || { ! printf '%s' "$out" | grep -qF -- "$want" &&
                                { [ "$mode" != "--borrow-check=off" ] || ! printf '%s' "$out" | grep -qE -- "$turns"; }; }; then
            echo "FAIL $f without its marker (${mode:-default}): want $want"
            printf '%s\n' "$out" | head -5
            fail=1
        fi
    done
    serial="$tmp/serial_$f"
    sed -E 's/^([[:space:]]*for .*) parallel \{/\1 {/' "$plain" > "$serial"
    if cmp -s "$plain" "$serial"; then
        echo "FAIL $f: no parallel loop was found to take out"; fail=1
    elif ! out=$("$IRONC" check --borrow-check=off "$serial" 2>&1); then
        echo "FAIL $f without its marker and without parallel: rejected without the checker"
        printf '%s\n' "$out" | head -5
        fail=1
    fi
done
# Nothing compared is no comparison.
if [ "$count" -lt 8 ]; then
    echo "FAIL: only $count fixtures expect E0379"; fail=1
fi
[ "$fail" -eq 0 ] && echo "parallel_turns_every_build OK ($count fixtures)"
exit "$fail"
