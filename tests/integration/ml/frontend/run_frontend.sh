#!/bin/sh
# run_frontend.sh -- the ml module's C++ frontend adapters against native
# C++ (#1100, milestone 3).
#
#   run_frontend.sh IRON SRC_DIR [--gpu] [--asan|--tsan]
#
# Each NAME.iron here has a NAME_ref.cpp doing the same through LibTorch's
# C++ API. Both are built against the same backend package and must print
# the same lines. A program taking `write PATH` / `read PATH` (serialize)
# is run both ways: each side writes its file, and each side reads both
# files, so an archive written by C++ reads in Iron and the other way
# round; all four readings must agree. A program that says "reading prints
# what writing prints" makes its modules from other seeds before loading,
# and its reading must then equal its writing. With --asan the Iron programs are
# built with AddressSanitizer and leak checking, with --tsan with
# ThreadSanitizer.
#
# With --gpu (#2812) every program and its twin run on cuda:0 against the
# CUDA package: the device is the last argument of both sides (`cuda:0`
# alone, or `write PATH cuda:0`). Inputs and initial parameters are drawn
# on the CPU by both sides and moved, so the two sides run the same CUDA
# kernels on the same bits and must print the same lines, as on the CPU.
# The exceptions are the lines cuda_bounds.txt names: values of a kernel
# that upstream documents as non-deterministic on CUDA and that has no
# deterministic form, compared within the bound stated there. Every other
# line is compared as text.
# A program without `write PATH` is also run on the CPU by its Iron side:
# a step that prints a value there and `error` on the device must be a
# line of cuda_errors.txt (both sides raising alike would pass unseen).
#
# IRON_ML_FRONTEND_ONLY="NAME ..." runs those programs only, and
# IRON_ML_FRONTEND_EVIDENCE=DIR keeps every output there.
# Exit 77 (skipped) without a backend package or a C++ compiler, or for
# --gpu without a CUDA package or device.
set -u

IRON=$1
SRC=$2
shift 2
GPU=0
ASAN=0
TSAN=0
for a in "$@"; do
    case "$a" in
        --gpu) GPU=1 ;;
        --asan) ASAN=1 ;;
        --tsan) TSAN=1 ;;
        *) echo "usage: run_frontend.sh IRON SRC_DIR [--gpu] [--asan|--tsan]" >&2; exit 2 ;;
    esac
done
if [ $ASAN = 1 ] && [ $TSAN = 1 ]; then
    echo "usage: run_frontend.sh IRON SRC_DIR [--gpu] [--asan|--tsan]" >&2
    exit 2
fi
HERE="$SRC/tests/integration/ml/frontend"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-frontend-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0
mode=
[ $GPU = 1 ] && mode="$mode --gpu"
[ $ASAN = 1 ] && mode="$mode --asan"
[ $TSAN = 1 ] && mode="$mode --tsan"
[ -n "$mode" ] && mode=" (${mode# })"

ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
if [ $GPU = 1 ] && [ -z "${IRON_ML_BACKEND:-}" ]; then
    # The first CUDA package of this ABI installed in the default place.
    for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-cu*-abi"$ABI"; do
        if [ -f "$d/manifest.txt" ]; then
            IRON_ML_BACKEND=$d
            break
        fi
    done
    if [ -z "${IRON_ML_BACKEND:-}" ]; then
        echo "frontend SKIP: no CUDA backend package for bridge ABI $ABI in ~/.iron/ml"
        exit 77
    fi
fi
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
# A package built from other sources of the bridge than this tree's says
# nothing about this tree (#4019).
if [ -n "$root" ] && [ -f "$root/manifest.txt" ]; then
    sh "$SRC/scripts/ml/bridge_sources.sh" "$SRC" --package "$root" || exit 1
fi
L="$root/libtorch"
libs="-ltorch -ltorch_cpu -lc10"
[ -e "$L/lib/libtorch_cuda.so" ] && libs="$libs -ltorch_cuda -lc10_cuda"
case "$(uname -s)" in
    Darwin) asneeded= ;;
    *) asneeded=-Wl,--no-as-needed; libs="$libs -ldl" ;;
esac
# The sanitizer options of the Iron side's runs. protect_shadow_gap=0: the
# CUDA driver maps memory where AddressSanitizer reserves its shadow gap,
# and CUDA does not start without it. Under AddressSanitizer the package's
# LibTorch directory is on the library path, so that libtorch_cuda.so finds
# libtorch_cuda_linalg.so at the first linalg call (run_parity.sh, #2451).
# Under ThreadSanitizer LibTorch is not instrumented: the suppressions are
# those of the GPU programs (gpu/tsan_libtorch.supp). It needs the same
# library path: its dlopen searches from the program too, and libnvrtc
# loads its builtins by name from its own directory when an operator's
# kernel is compiled on the device (prod and the complex abs and neg of
# dtypes.iron, #2835). Without it those steps are errors on the Iron side
# and values on the native side, which is not instrumented.
RUN_ASAN_OPTIONS=detect_leaks=1
iron_libs=${LD_LIBRARY_PATH:-}
if [ $ASAN = 1 ]; then
    IRON_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
    export IRON_CFLAGS
    RUN_ASAN_OPTIONS=detect_leaks=1:protect_shadow_gap=0
    LSAN_OPTIONS="suppressions=$SRC/tests/integration/ml/gpu/lsan_libtorch.supp:print_suppressions=0"
    export LSAN_OPTIONS
    [ $GPU = 1 ] && iron_libs="$L/lib${iron_libs:+:$iron_libs}"
fi
if [ $TSAN = 1 ]; then
    IRON_CFLAGS="-fsanitize=thread -g"
    TSAN_OPTIONS="suppressions=$SRC/tests/integration/ml/gpu/tsan_libtorch.supp:print_suppressions=0"
    export IRON_CFLAGS TSAN_OPTIONS
    [ $GPU = 1 ] && iron_libs="$L/lib${iron_libs:+:$iron_libs}"
fi
OMP_NUM_THREADS=1
# The archives PyTorch wrote that a program loads (jit: fixtures/jit_*.pt).
IRON_ML_FIXTURES="$SRC/tests/integration/ml/fixtures"
export OMP_NUM_THREADS IRON_ML_FIXTURES
# An empty kernel cache of the test's own, as run_parity.sh (#2451).
PYTORCH_KERNEL_CACHE_PATH="$WORK/kernels"
export PYTORCH_KERNEL_CACHE_PATH
mkdir -p "$PYTORCH_KERNEL_CACHE_PATH"
# The device both sides are given: nothing on the CPU, so the CPU runs are
# what they were before the programs took a device.
DEV=
if [ $GPU = 1 ]; then
    DEV=cuda:0
    printf 'import ml\n\nfunc main() {\n    if Ml.cuda_is_available() {\n        println("cuda")\n    } else {\n        println("SKIP")\n    }\n}\n' >"$WORK/probe.iron"
    if ! (unset IRON_CFLAGS; "$IRON" build "$WORK/probe.iron" -o "$WORK/probe") >"$WORK/probe.build" 2>&1; then
        if grep -q "needs the ml backend package" "$WORK/probe.build"; then
            echo "frontend SKIP: no ml backend package"
            exit 77
        fi
        echo "FAIL frontend: the device probe does not build"
        cat "$WORK/probe.build"
        exit 1
    fi
    if [ "$( (cd / && "$WORK/probe") 2>/dev/null)" != cuda ]; then
        echo "frontend SKIP: no CUDA device"
        exit 77
    fi
fi
# Each native side depends on its source, the C++ compiler and the package,
# and is kept once built (#1560, tests/support/result_cache.sh). Both
# sides still run every time.
. "$SRC/tests/support/result_cache.sh"
# Every argument of a native side's compilation but its source and output.
ref_defs=
[ -e "$L/lib/libtorch_cuda.so" ] && ref_defs=-DIRON_REF_CUDA_PACKAGE
ref_flags="-std=c++20 -O1 -w $ref_defs -I$L/include -I$L/include/torch/csrc/api/include -L$L/lib $asneeded $libs -Wl,-rpath,$L/lib"
ran=0

for src in "$HERE"/*.iron; do
    name=$(basename "$src" .iron)
    [ -f "$HERE/${name}_ref.cpp" ] || continue
    if [ -n "${IRON_ML_FRONTEND_ONLY:-}" ]; then
        case " $IRON_ML_FRONTEND_ONLY " in
            *" $name "*) ;;
            *) continue ;;
        esac
    fi
    ran=$((ran + 1))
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
        ref_digest=$(iron_rc_digest "ml frontend native side" "file:$HERE/${name}_ref.cpp" "file:$HERE/ref_cuda.h" \
            "file:$root/manifest.txt" "text:$root" "text:$(iron_rc_cxx)" "text:$ref_flags") || ref_digest=
    fi
    # shellcheck disable=SC2086
    if ! (unset IRON_CFLAGS; iron_rc_artifact "$ref_digest" "$WORK/${name}_ref" \
            "${CXX:-c++}" $ref_flags "$HERE/${name}_ref.cpp" -o "$WORK/${name}_ref" \
            ) >"$WORK/$name.ref.build" 2>&1; then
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
        case "$label" in
            *.iron|*.iron.*) (cd / && LD_LIBRARY_PATH="$iron_libs" ASAN_OPTIONS=$RUN_ASAN_OPTIONS "$@") >"$WORK/$label.out" 2>"$WORK/$label.err" ;;
            *) (cd / && "$@") >"$WORK/$label.out" 2>"$WORK/$label.err" ;;
        esac
        echo "exit $?" >>"$WORK/$label.out"
    }
    same() {
        if [ $GPU = 1 ]; then
            python3 "$HERE/compare_cuda.py" "$name" "$HERE/cuda_bounds.txt" "$WORK/$1.out" "$WORK/$2.out" >"$WORK/diff" 2>&1
        else
            diff -u "$WORK/$1.out" "$WORK/$2.out" >"$WORK/diff" 2>&1
        fi
        # shellcheck disable=SC2181
        if [ $? -eq 0 ]; then
            echo "ok $name: $1 = $2$(sed -n 's/^within bounds: / (/p' "$WORK/diff" | sed 's/$/)/')"
        else
            echo "FAIL $name: $1 differs from $2"
            cat "$WORK/diff" "$WORK/$1.err" "$WORK/$2.err"
            fails=$((fails + 1))
        fi
    }
    if grep -q 'write PATH' "$src"; then
        # shellcheck disable=SC2086
        run "$name.iron.write" "$WORK/$name" write "$WORK/$name.iron.pt" $DEV
        # shellcheck disable=SC2086
        run "$name.ref.write" "$WORK/${name}_ref" write "$WORK/$name.ref.pt" $DEV
        same "$name.ref.write" "$name.iron.write"
        for file in iron ref; do
            # shellcheck disable=SC2086
            run "$name.iron.read.$file" "$WORK/$name" read "$WORK/$name.$file.pt" $DEV
            # shellcheck disable=SC2086
            run "$name.ref.read.$file" "$WORK/${name}_ref" read "$WORK/$name.$file.pt" $DEV
            same "$name.ref.read.$file" "$name.iron.read.$file"
        done
        same "$name.ref.read.ref" "$name.ref.read.iron"
        # A program whose modules are made from other seeds when reading
        # prints the writing's lines only if load restored every tensor.
        if grep -q 'reading prints what writing prints' "$src"; then
            same "$name.ref.write" "$name.ref.read.ref"
        fi
        # NAME_pytorch.out: what PyTorch 2.15.0 printed for the writing on
        # the CPU (NAME_pytorch.py), recorded on an Intel processor with
        # the CPU kernels pinned to AVX2 as the repro golden is (ATen's
        # dispatch, MKL's code path and oneDNN's ISA each change the bits,
        # and processors of other vendors give their own bits under the
        # same pins, #1556). The writing runs again on the CPU under those
        # pins and must print exactly those lines; on other processors the
        # comparison is skipped, and a --gpu run does not make it.
        if [ $GPU = 0 ] && [ -f "$HERE/${name}_pytorch.out" ]; then
            vendor=$(sed -n 's/^vendor_id[[:space:]]*: //p' /proc/cpuinfo 2>/dev/null | head -1)
            if [ "$(uname -m)" = x86_64 ] && [ "$vendor" = GenuineIntel ] && grep -qw avx2 /proc/cpuinfo; then
                run "$name.iron.pinned" env ATEN_CPU_CAPABILITY=avx2 MKL_CBWR=AVX2,STRICT ONEDNN_MAX_CPU_ISA=AVX2 \
                    "$WORK/$name" write "$WORK/$name.pinned.pt"
                { cat "$HERE/${name}_pytorch.out"; echo "exit 0"; } >"$WORK/$name.pytorch.out"
                same "$name.pytorch" "$name.iron.pinned"
            else
                echo "ok $name: the comparison with PyTorch skipped (recorded on GenuineIntel with AVX2; this is $(uname -m) ${vendor:-of an unknown vendor})"
            fi
        fi
    else
        # shellcheck disable=SC2086
        run "$name.iron" "$WORK/$name" $DEV
        # shellcheck disable=SC2086
        run "$name.ref" "$WORK/${name}_ref" $DEV
        same "$name.ref" "$name.iron"
        if [ $GPU = 1 ]; then
            # What the Iron side prints on the CPU: a step that is a value
            # there and an error on the device is named in cuda_errors.txt.
            run "$name.iron.cpu" "$WORK/$name"
            if python3 "$HERE/compare_cuda.py" --errors "$name" "$HERE/cuda_errors.txt" \
                    "$WORK/$name.iron.cpu.out" "$WORK/$name.iron.out" >"$WORK/diff" 2>&1; then
                [ -s "$WORK/diff" ] && echo "ok $name: $(cat "$WORK/diff")"
            else
                echo "FAIL $name: errors on the device that the CPU does not give"
                cat "$WORK/diff"
                fails=$((fails + 1))
            fi
        fi
    fi
    # A sanitizer report is a failure whatever the program printed.
    if grep -l "ThreadSanitizer\|AddressSanitizer\|LeakSanitizer" "$WORK/$name".iron*.err >"$WORK/reports" 2>/dev/null; then
        echo "FAIL $name: sanitizer report"
        while read -r f; do
            head -n 60 "$f"
        done <"$WORK/reports"
        fails=$((fails + 1))
    fi
    if [ $GPU = 1 ] && ! grep -q "cuda:0" "$WORK/$name".iron*.out; then
        echo "FAIL $name: no line names cuda:0, so nothing shows it ran on the device"
        fails=$((fails + 1))
    fi
    if [ -n "${IRON_ML_FRONTEND_EVIDENCE:-}" ]; then
        mkdir -p "$IRON_ML_FRONTEND_EVIDENCE"
        cp "$WORK/$name".*.out "$WORK/$name".*.err "$IRON_ML_FRONTEND_EVIDENCE"/ 2>/dev/null
    fi
done

if [ $fails -ne 0 ]; then
    echo "frontend FAIL: $fails$mode"
    exit 1
fi
if [ $ran -eq 0 ]; then
    echo "frontend FAIL: no program ran$mode"
    exit 1
fi
echo "frontend OK$mode: $ran programs"
