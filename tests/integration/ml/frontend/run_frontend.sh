#!/bin/sh
# run_frontend.sh -- the ml module's C++ frontend adapters against native
# C++ (#1100, milestone 3).
#
#   run_frontend.sh IRON SRC_DIR [--asan]
#
# Each NAME.iron here has a NAME_ref.cpp doing the same through LibTorch's
# C++ API. Both are built against the same backend package and must print
# the same lines. A program taking `write PATH` / `read PATH` (serialize)
# is run both ways: each side writes its file, and each side reads both
# files, so an archive written by C++ reads in Iron and the other way
# round; all four readings must agree. A program that says "reading prints
# what writing prints" makes its modules from other seeds before loading,
# and its reading must then equal its writing. With --asan the Iron programs are
# built with AddressSanitizer and leak checking.
# Exit 77 (skipped) without a backend package or a C++ compiler.
set -u

IRON=$1
SRC=$2
ASAN=0
[ "${3:-}" = "--asan" ] && ASAN=1
HERE="$SRC/tests/integration/ml/frontend"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-frontend-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0

ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
IRON_OFFLINE=1
IRON_ML_BACKEND=${IRON_ML_BACKEND:-cpu}
export IRON_OFFLINE IRON_ML_BACKEND
if ! command -v "${CXX:-c++}" >/dev/null 2>&1; then
    echo "frontend SKIP: needs a C++ compiler for the native side"
    exit 77
fi
case "$IRON_ML_BACKEND" in
    */*) root=$IRON_ML_BACKEND ;;
    *)
        root=
        for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-"$IRON_ML_BACKEND"-abi"$ABI"; do
            [ -f "$d/manifest.txt" ] && root=$d
        done ;;
esac
if [ -z "$root" ] || [ ! -d "$root/libtorch" ]; then
    echo "frontend SKIP: no ml backend package for bridge ABI $ABI"
    exit 77
fi
L="$root/libtorch"
libs="-ltorch -ltorch_cpu -lc10"
[ -e "$L/lib/libtorch_cuda.so" ] && libs="$libs -ltorch_cuda -lc10_cuda"
case "$(uname -s)" in
    Darwin) asneeded= ;;
    *) asneeded=-Wl,--no-as-needed; libs="$libs -ldl" ;;
esac
if [ $ASAN = 1 ]; then
    IRON_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
    export IRON_CFLAGS
fi
OMP_NUM_THREADS=1
export OMP_NUM_THREADS
# Each native side depends on its source, the C++ compiler and the package,
# and is kept once built (#1560, tests/support/result_cache.sh). Both
# sides still run every time.
. "$SRC/tests/support/result_cache.sh"
# Every argument of a native side's compilation but its source and output.
ref_flags="-std=c++20 -O1 -w -I$L/include -I$L/include/torch/csrc/api/include -L$L/lib $asneeded $libs -Wl,-rpath,$L/lib"

for src in "$HERE"/*.iron; do
    name=$(basename "$src" .iron)
    [ -f "$HERE/${name}_ref.cpp" ] || continue
    if ! ASAN_OPTIONS=detect_leaks=0 "$IRON" build "$src" -o "$WORK/$name" >"$WORK/$name.build" 2>&1; then
        if grep -q "needs the ml backend package" "$WORK/$name.build"; then
            echo "frontend SKIP: no ml backend package"
            exit 77
        fi
        echo "FAIL $name: iron build"
        cat "$WORK/$name.build"
        fails=$((fails + 1))
        continue
    fi
    ref_digest=
    if iron_rc_enabled; then
        ref_digest=$(iron_rc_digest "ml frontend native side" "file:$HERE/${name}_ref.cpp" \
            "file:$root/manifest.txt" "text:$root" "text:$(iron_rc_cxx)" "text:$ref_flags") || ref_digest=
    fi
    # shellcheck disable=SC2086
    if ! iron_rc_artifact "$ref_digest" "$WORK/${name}_ref" \
            "${CXX:-c++}" $ref_flags "$HERE/${name}_ref.cpp" -o "$WORK/${name}_ref" \
            >"$WORK/$name.ref.build" 2>&1; then
        echo "FAIL $name: the native side does not build"
        tail -n 40 "$WORK/$name.ref.build"
        fails=$((fails + 1))
        continue
    fi
    # run LABEL PROGRAM ARGS...: output in $WORK/LABEL.out, exit status
    # appended.
    run() {
        label=$1
        shift
        (cd / && ASAN_OPTIONS=detect_leaks=1 "$@") >"$WORK/$label.out" 2>"$WORK/$label.err"
        echo "exit $?" >>"$WORK/$label.out"
    }
    same() {
        if diff -u "$WORK/$1.out" "$WORK/$2.out" >"$WORK/diff" 2>&1; then
            echo "ok $name: $1 = $2"
        else
            echo "FAIL $name: $1 differs from $2"
            cat "$WORK/diff" "$WORK/$1.err" "$WORK/$2.err"
            fails=$((fails + 1))
        fi
    }
    if grep -q 'write PATH' "$src"; then
        run "$name.iron.write" "$WORK/$name" write "$WORK/$name.iron.pt"
        run "$name.ref.write" "$WORK/${name}_ref" write "$WORK/$name.ref.pt"
        same "$name.ref.write" "$name.iron.write"
        for file in iron ref; do
            run "$name.iron.read.$file" "$WORK/$name" read "$WORK/$name.$file.pt"
            run "$name.ref.read.$file" "$WORK/${name}_ref" read "$WORK/$name.$file.pt"
            same "$name.ref.read.$file" "$name.iron.read.$file"
        done
        same "$name.ref.read.ref" "$name.ref.read.iron"
        # A program whose modules are made from other seeds when reading
        # prints the writing's lines only if load restored every tensor.
        if grep -q 'reading prints what writing prints' "$src"; then
            same "$name.ref.write" "$name.ref.read.ref"
        fi
    else
        run "$name.iron" "$WORK/$name"
        run "$name.ref" "$WORK/${name}_ref"
        same "$name.ref" "$name.iron"
    fi
done

if [ $fails -ne 0 ]; then
    echo "frontend FAIL: $fails"
    exit 1
fi
echo "frontend OK"
