#!/bin/sh
# prune_parity.sh IRONC IRON SRC_DIR -- `ironc check` and `ironc build --emit-c`
# give the same diagnostics, byte for byte, and the same C whether the
# generated ml operators are pruned to those a program names (the
# default) or all there (IRON_ML_NO_PRUNE=1), for every program under
# tests/, examples/ and apps/ that imports ml, and for prune_typos.iron,
# whose misspelled names must get the same help (#1250). The C is the
# same but for the declarations of the pruned operators, which nothing
# uses (c_parity.py). With a backend package installed, the programs the
# ml suite runs (those with a .out) are also built and run both ways,
# and must print the same and exit the same.
set -u
IRONC=$1
IRON=$2
SRC=$3
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-prune-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0

# `build --emit-c` stops before the C compiler but still wants a backend
# package: a fake one, with a manifest and no LibTorch, for the C pass.
FAKE="$WORK/fake-backend"
mkdir -p "$FAKE/lib"
: >"$FAKE/lib/libiron_ml_bridge.so"
abi=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
host=$("$IRONC" toolchain info 2>/dev/null | sed -n 's/^host //p')
printf 'iron-ml-backend 1\nbridge-abi %s\nhost %s\nlibtorch 0\nbridge lib/libiron_ml_bridge.so\n' \
    "$abi" "$host" >"$FAKE/manifest.txt"
# Not the programs that must fail to check (tests/integration/ml/fail).
files=$(cd "$SRC" && grep -rlE '^import ml$' --include='*.iron' tests examples apps 2>/dev/null |
        grep -v '^tests/integration/ml/fail/' | sort)
n=$(printf '%s\n' $files | grep -c .)
# The programs are independent and the whole operator file is slow to
# check, most of all in a sanitizer build: two workers, as the test
# declares to ctest (PROCESSORS 2), each on every second program and in
# its own directory. Output is kept per worker and printed in order.
check_programs() {   # $1: worker (0 or 1)
    W="$WORK/w$1"
    mkdir -p "$W"
    fails=0
    i=0
    for f in $files; do
        i=$((i + 1))
        [ $((i % 2)) -eq "$1" ] || continue
        for mode in pruned whole; do
            d="$W/$mode"
            rm -rf "$d"; mkdir -p "$d"
            if [ $mode = whole ]; then export IRON_ML_NO_PRUNE=1; else unset IRON_ML_NO_PRUNE; fi
            (cd "$d" && "$IRONC" check "$SRC/$f" >"$W/$mode.check" 2>&1; echo "rc=$?" >>"$W/$mode.check")
            (cd "$d" && IRON_ML_BACKEND="$FAKE" "$IRONC" build --emit-c "$SRC/$f" >"$W/$mode.emit" 2>&1
             echo "rc=$?" >>"$W/$mode.emit")
            cat "$d"/.iron-build/*.c >"$W/$mode.c" 2>/dev/null || : >"$W/$mode.c"
        done
        unset IRON_ML_NO_PRUNE
        cmp -s "$W/pruned.check" "$W/whole.check" ||
            { echo "FAIL check differs: $f"; diff "$W/whole.check" "$W/pruned.check" | head -20; fails=$((fails + 1)); }
        cmp -s "$W/pruned.emit" "$W/whole.emit" ||
            { echo "FAIL build output differs: $f"; diff "$W/whole.emit" "$W/pruned.emit" | head -20; fails=$((fails + 1)); }
        python3 "$SRC/tests/integration/ml/c_parity.py" "$W/whole.c" "$W/pruned.c" >"$W/cdiff" ||
            { echo "FAIL C differs: $f"; head -40 "$W/cdiff"; fails=$((fails + 1)); }
        case $f in
            *prune_typos.iron)
                grep -q "did you mean 'add_tensor'" "$W/pruned.check" ||
                    { echo "FAIL prune_typos: no help for add_tensr"; cat "$W/pruned.check"; fails=$((fails + 1)); }
                grep -q "did you mean 'backward_with'" "$W/pruned.check" ||
                    { echo "FAIL prune_typos: no help for backward_wth"; cat "$W/pruned.check"; fails=$((fails + 1)); }
                grep -q "did you mean 'MlLinear'" "$W/pruned.check" ||
                    { echo "FAIL prune_typos: no help for MlLinea"; cat "$W/pruned.check"; fails=$((fails + 1)); } ;;
            *prune_implementors.iron)
                grep -q 'Iron_MlSequential' "$W/pruned.c" ||
                    { echo "FAIL prune_implementors: MlSequential, an implementor of MlLayer, was pruned"; fails=$((fails + 1)); } ;;
            # A program that must be refused has no C; its diagnostics were compared.
            tests/compile_fail/*)
                grep -q '^rc=1$' "$W/pruned.check" ||
                    { echo "FAIL not refused: $f"; cat "$W/pruned.check"; fails=$((fails + 1)); } ;;
            *)
                [ -s "$W/pruned.c" ] || { echo "FAIL no C for $f"; cat "$W/pruned.emit"; fails=$((fails + 1)); } ;;
        esac
    done
    echo "$fails" >"$W/fails"
}
check_programs 0 >"$WORK/w0.log" 2>&1 &
check_programs 1 >"$WORK/w1.log" 2>&1 &
wait
cat "$WORK/w0.log" "$WORK/w1.log"
for w in 0 1; do
    f=$(cat "$WORK/w$w/fails" 2>/dev/null) || f=1
    [ -n "$f" ] || f=1
    fails=$((fails + f))
done
# Built and run both ways, against the cpu backend package (none
# installed: this part is skipped, as the ml suite is).
IRON_OFFLINE=1
IRON_ML_BACKEND=${IRON_ML_BACKEND:-cpu}
export IRON_OFFLINE IRON_ML_BACKEND
ran=0
# The programs with a .out, and the frontend programs that take no
# arguments.
for src in "$SRC"/tests/integration/ml/*.iron "$SRC"/tests/integration/ml/frontend/*.iron; do
    name=$(basename "$src" .iron)
    case $src in
        */frontend/*) grep -q 'write PATH' "$src" && continue ;;
        *) [ -f "${src%.iron}.out" ] || continue ;;
    esac
    for mode in pruned whole; do
        if [ $mode = whole ]; then export IRON_ML_NO_PRUNE=1; else unset IRON_ML_NO_PRUNE; fi
        if ! ASAN_OPTIONS=detect_leaks=0 "$IRON" build "$src" -o "$WORK/$name.$mode" >"$WORK/build.log" 2>&1; then
            if grep -q "needs the ml backend package" "$WORK/build.log"; then
                echo "note: no ml backend package, programs not run"
                break 2
            fi
            echo "FAIL build $name ($mode)"; cat "$WORK/build.log"; fails=$((fails + 1))
            continue 2
        fi
        # LibTorch's warnings carry a timestamp: left out.
        (cd / && "$WORK/$name.$mode") 2>&1 | grep -v '^\[W[0-9]' >"$WORK/$name.$mode.run"
        echo "exit $?" >>"$WORK/$name.$mode.run"
    done
    unset IRON_ML_NO_PRUNE
    ran=$((ran + 1))
    cmp -s "$WORK/$name.pruned.run" "$WORK/$name.whole.run" ||
        { echo "FAIL run differs: $name"; diff "$WORK/$name.whole.run" "$WORK/$name.pruned.run" | head -20; fails=$((fails + 1)); }
done
unset IRON_ML_NO_PRUNE

[ "$n" -gt 5 ] || { echo "FAIL only $n ml programs found"; fails=$((fails + 1)); }
if [ $fails -ne 0 ]; then echo "ml_prune_parity FAIL: $fails"; exit 1; fi
echo "ml_prune_parity OK ($n programs checked, $ran run)"
