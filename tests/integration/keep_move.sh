#!/usr/bin/env bash
# keep_move.sh IRONC FIXTURE_DIR OUT_DIR
#
# The move of a kept copy (#2034, src/lir/keep_move.c, docs/dev/KEEP-MOVE.md)
# on the programs of tests/integration/keep_move. For each NAME.iron:
#   - an optimized build says which copies can hand the value over and
#     which calls do, and why the others do not (IRON_KEEP_MOVE_REPORT=2):
#     the lines are NAME.moves, so a copy that stops being elided, or one
#     that starts to be where it must not, fails here;
#   - a build that is not asked for the report makes the same C: what the
#     pass does may not depend on whether it says so;
#   - a build without the pass (IRON_LIR_SKIP=keepmove), a --no-optimize
#     build and a --debug build make no owning form;
#   - every build prints NAME.expected: the pass changes no output, and
#     the drops a program can see (`drop` blocks print) come in the same
#     number and order;
#   - with valgrind on the PATH the optimized build and the build without
#     the pass run with no memory error and no leak.
# The programs of keep_move/stops end with a runtime error: every build
# prints the same and stops with the same error and exit status (#2315).
# KEEP_MOVE_UPDATE=1 rewrites the .moves and .expected files from the
# build without the pass and the report.
set -u
ironc=$1 dir=$2 out=$3
rm -rf "$out"
mkdir -p "$out" || exit 1
fail=0
vg=""
command -v valgrind >/dev/null 2>&1 && vg="valgrind -q --error-exitcode=97 --leak-check=full --errors-for-leak-kinds=definite,indirect"
n=0
for src in "$dir"/*.iron; do
    name=$(basename "$src" .iron)
    n=$((n + 1))
    # the pass
    if ! IRON_KEEP_MOVE_REPORT=2 "$ironc" build --borrow-check=off "$src" -o "$out/$name.on" > "$out/$name.on.log" 2>&1; then
        cat "$out/$name.on.log"; echo "keep_move: $name does not build"; fail=1; continue
    fi
    grep '^keep-move: ' "$out/$name.on.log" | sed -e 's/^keep-move: //' -e "s|^.*/$name\.iron:|$name.iron:|" > "$out/$name.moves"
    # the same program, reported or not
    mkdir -p "$out/$name.c1" "$out/$name.c2"
    abs=$(cd "$(dirname "$src")" && pwd)/$name.iron
    (cd "$out/$name.c1" && IRON_KEEP_MOVE_REPORT=2 "$ironc" build --borrow-check=off --emit-c "$abs" > /dev/null 2>&1)
    (cd "$out/$name.c2" && "$ironc" build --borrow-check=off --emit-c "$abs" > /dev/null 2>&1)
    c1=$(find "$out/$name.c1" -name '*.c' | head -1)
    c2=$(find "$out/$name.c2" -name '*.c' | head -1)
    if [ -z "$c1" ] || [ -z "$c2" ] || ! cmp -s "$c1" "$c2"; then
        echo "keep_move: $name: the build that reports and the build that does not make different C"; fail=1
    fi
    # without it
    if ! IRON_LIR_SKIP=keepmove IRON_KEEP_MOVE_REPORT=2 "$ironc" build --borrow-check=off "$src" -o "$out/$name.off" > "$out/$name.off.log" 2>&1; then
        cat "$out/$name.off.log"; echo "keep_move: $name does not build without the pass"; fail=1; continue
    fi
    if grep -q '^keep-move: ' "$out/$name.off.log"; then
        echo "keep_move: $name: IRON_LIR_SKIP=keepmove did not turn the pass off"; fail=1
    fi
    for mode in --no-optimize --debug; do
        if ! IRON_KEEP_MOVE_REPORT=2 "$ironc" build --borrow-check=off $mode "$src" -o "$out/$name$mode" > "$out/$name$mode.log" 2>&1; then
            cat "$out/$name$mode.log"; echo "keep_move: $name does not build with $mode"; fail=1; continue
        fi
        if grep -q '^keep-move: ' "$out/$name$mode.log"; then
            echo "keep_move: $name: the pass ran with $mode"; fail=1
        fi
        "$out/$name$mode" > "$out/$name$mode.out" 2>&1
        if ! cmp -s "$out/$name$mode.out" "$dir/$name.expected" && [ -z "${KEEP_MOVE_UPDATE:-}" ]; then
            diff "$dir/$name.expected" "$out/$name$mode.out"
            echo "keep_move: $name prints something else with $mode"; fail=1
        fi
    done
    $vg "$out/$name.off" > "$out/$name.off.out" 2>&1
    rc_off=$?
    $vg "$out/$name.on" > "$out/$name.on.out" 2>&1
    rc_on=$?
    if [ -n "${KEEP_MOVE_UPDATE:-}" ]; then
        cp "$out/$name.off.out" "$dir/$name.expected"
        cp "$out/$name.moves" "$dir/$name.moves"
    fi
    if [ $rc_off -ne 0 ] || ! diff "$dir/$name.expected" "$out/$name.off.out"; then
        echo "keep_move: $name without the pass: exit $rc_off, or the output is not $name.expected"; fail=1
    fi
    if [ $rc_on -ne 0 ] || ! diff "$dir/$name.expected" "$out/$name.on.out"; then
        echo "keep_move: $name with the pass: exit $rc_on, or the output is not $name.expected"; fail=1
    fi
    if ! diff "$dir/$name.moves" "$out/$name.moves"; then
        echo "keep_move: $name: the copies handed over are not those of $name.moves"; fail=1
    fi
done
# Programs that stop with a runtime error (#2315): the build that hands
# values over stops where the builds that copy them stop, with the same
# output before it. NAME.expected is the output and the error of the build
# without the pass.
m=0
for src in "$dir"/stops/*.iron; do
    [ -e "$src" ] || continue
    name=$(basename "$src" .iron)
    m=$((m + 1))
    abs=$(cd "$(dirname "$src")" && pwd)/$name.iron
    if ! IRON_KEEP_MOVE_REPORT=1 "$ironc" build --borrow-check=off "$abs" -o "$out/$name.on" > "$out/$name.on.log" 2>&1 ||
       ! IRON_LIR_SKIP=keepmove "$ironc" build --borrow-check=off "$abs" -o "$out/$name.off" > "$out/$name.off.log" 2>&1 ||
       ! "$ironc" build --borrow-check=off --debug "$abs" -o "$out/$name.debug" > "$out/$name.debug.log" 2>&1 ||
       ! "$ironc" build --borrow-check=off --no-optimize "$abs" -o "$out/$name.noopt" > "$out/$name.noopt.log" 2>&1; then
        cat "$out/$name".*.log; echo "keep_move: stops/$name does not build"; fail=1; continue
    fi
    if ! grep -q '^keep-move: .* hands ' "$out/$name.on.log"; then
        echo "keep_move: stops/$name: no argument is handed over, so the program tests nothing"; fail=1
    fi
    for b in on off debug noopt; do
        ("$out/$name.$b" 2>&1; echo "exit $?") 2> /dev/null | sed -e '/^exit/!s/^\( *site: \).*\//\1/' > "$out/$name.$b.out"
    done
    [ -n "${KEEP_MOVE_UPDATE:-}" ] && cp "$out/$name.off.out" "$dir/stops/$name.expected"
    if grep -q '^exit 0$' "$out/$name.off.out"; then
        echo "keep_move: stops/$name runs to the end: it belongs with the other programs"; fail=1
    fi
    for b in on off debug noopt; do
        if ! diff "$dir/stops/$name.expected" "$out/$name.$b.out"; then
            echo "keep_move: stops/$name ($b build) does not stop as stops/$name.expected says"; fail=1
        fi
    done
done
[ $n -gt 0 ] || { echo "keep_move: no fixture in $dir"; exit 1; }
[ -n "$vg" ] || echo "keep_move: valgrind is not installed: memory was not checked"
[ $fail -eq 0 ] && echo "keep_move: $n programs, same output with and without the pass; $m programs stop the same"
exit $fail
