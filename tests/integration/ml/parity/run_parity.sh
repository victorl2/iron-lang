#!/bin/sh
# run_parity.sh -- compare the generated ml operators with native C++ (#1100).
#
#   run_parity.sh IRON SRC_DIR [--gpu] [--asan|--tsan]
#
# Builds parity.iron with `iron build` and parity_ref.cpp with the C++
# compiler against the LibTorch of the same backend package,
# runs both on the CPU (or CUDA device 0 with --gpu), and compares their
# outputs case by case: every line a case prints (result sizes, strides,
# offsets, element types, devices, requires_grad, aliasing, the bits of
# every value, changed inputs, gradients, error classes and messages) must
# be the same. Writes the per-case verdicts to
# $IRON_ML_PARITY_EVIDENCE.<cpu|cuda>[-asan|-tsan].txt (default: a temporary
# file) as `ok|FAIL <index> <case> <overload>`, and both outputs next to it
# (.iron.out, .ref.out).
# Exit 77 (skipped) without a backend package or a C++ compiler,
# or for --gpu without a CUDA package or device.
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
        *) echo "usage: run_parity.sh IRON SRC_DIR [--gpu] [--asan|--tsan]" >&2; exit 2 ;;
    esac
done
HERE="$SRC/tests/integration/ml/parity"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-parity-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# The bridge ABI this tree builds; packages of other ABIs are ignored.
ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
if [ $GPU = 1 ] && [ -z "${IRON_ML_BACKEND:-}" ]; then
    # The first CUDA package of this ABI installed in the default place.
    for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-cu*-abi"$ABI"; do
        if [ -f "$d/manifest.txt" ]; then
            IRON_ML_BACKEND=$d
            export IRON_ML_BACKEND
            break
        fi
    done
    if [ -z "${IRON_ML_BACKEND:-}" ]; then
        echo "parity SKIP: no CUDA backend package for bridge ABI $ABI in ~/.iron/ml"
        exit 77
    fi
fi
# The suite never installs a backend (#1168): without a package the
# build says so and the test is skipped. The CPU passes take the cpu
# package, whatever `auto` would choose on a machine with a GPU.
IRON_OFFLINE=1
IRON_ML_BACKEND=${IRON_ML_BACKEND:-cpu}
export IRON_OFFLINE IRON_ML_BACKEND
# LibTorch keeps the kernels it compiles on a CUDA device (prod, det,
# lgamma and about forty more operators) in ~/.cache/torch/kernels and does
# not compile one it finds there. A test reads no such history: with an
# empty cache of its own, an operator that cannot be compiled on this
# machine fails here as it does for a user on a new machine (#2451).
PYTORCH_KERNEL_CACHE_PATH="$WORK/kernels"
export PYTORCH_KERNEL_CACHE_PATH
mkdir -p "$PYTORCH_KERNEL_CACHE_PATH"
if ! command -v "${CXX:-c++}" >/dev/null 2>&1; then
    echo "parity SKIP: needs a C++ compiler for the native side"
    exit 77
fi

if [ $ASAN = 1 ]; then
    IRON_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
    export IRON_CFLAGS
fi
# With --tsan the Iron side is built with ThreadSanitizer (#2812). LibTorch
# is not instrumented: on a CUDA device its autograd engine runs backward
# on a device thread, and the suppressions are those of the GPU programs
# (gpu/tsan_libtorch.supp). A report makes the program exit with 66, which
# fails the test.
if [ $TSAN = 1 ]; then
    IRON_CFLAGS="-fsanitize=thread -g"
    TSAN_OPTIONS="suppressions=$SRC/tests/integration/ml/gpu/tsan_libtorch.supp:print_suppressions=0"
    export IRON_CFLAGS TSAN_OPTIONS
fi
# One intra-op thread on both sides: the same reduction order.
OMP_NUM_THREADS=1
export OMP_NUM_THREADS
# The package `iron build` uses: IRON_ML_BACKEND as a directory, else the
# installed package of the flavor (IRON_ML_BACKEND=cpu|cu132, default cpu).
case "${IRON_ML_BACKEND:-}" in
    */*) root=$IRON_ML_BACKEND ;;
    *)
        root=
        for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-"${IRON_ML_BACKEND:-cpu}"-abi"$ABI"; do
            [ -f "$d/manifest.txt" ] && root=$d
        done ;;
esac
# A package built from other sources of the bridge than this tree's says
# nothing about this tree (#4019).
if [ -n "$root" ] && [ -f "$root/manifest.txt" ]; then
    sh "$SRC/scripts/ml/bridge_sources.sh" "$SRC" --package "$root" || exit 1
fi
# Result reuse (#1560, tests/support/result_cache.sh). The native side
# depends on its source, the C++ compiler and the package, and is kept once
# built. A CPU run that agreed is not repeated while the Iron side's build
# key, both sources, the package, the C++ compiler and the processor are
# the same. Never on a GPU, and never when the evidence files are wanted.
. "$SRC/tests/support/result_cache.sh"
# The native side is compiled directly against the package's LibTorch (its
# CMake configuration would also want the CUDA toolkit for a CUDA package).
L="$root/libtorch"
libs="-ltorch -ltorch_cpu -lc10"
[ -e "$L/lib/libtorch_cuda.so" ] && libs="$libs -ltorch_cuda -lc10_cuda"
case "$(uname -s)" in
    Darwin) asneeded= ;;
    *) asneeded=-Wl,--no-as-needed; libs="$libs -ldl" ;;
esac
# Every argument of the native side's compilation but its source and output.
ref_flags="-std=c++20 -O1 -w -I$L/include -I$L/include/torch/csrc/api/include -L$L/lib $asneeded $libs -Wl,-rpath,$L/lib"
ref_digest=
rc_dir=
if iron_rc_enabled && [ -n "$root" ]; then
    ref_digest=$(iron_rc_digest "ml parity native side" "file:$HERE/parity_ref.cpp" \
        "file:$root/manifest.txt" "text:$root" "text:$(iron_rc_cxx)" "text:$ref_flags") || ref_digest=
    if [ $GPU = 0 ] && [ -z "${IRON_ML_PARITY_EVIDENCE:-}" ] && [ -n "$ref_digest" ]; then
        rc_dir=$(iron_rc_dir "$(iron_rc_inputs "ml parity asan=$ASAN tsan=$TSAN" "file:$0" \
            "file:$SRC/tests/support/result_cache.sh" "file:$HERE/parity.iron" \
            "file:$HERE/../native_facts.py" "file:$SRC/src/ml/gen/ml_ops.py" "file:$SRC/src/ml/gen/policy.txt" \
            "text:$ref_digest" "text:$(iron_rc_cpu)")") || rc_dir=
    fi
fi
if ! ASAN_OPTIONS=detect_leaks=0 IRON_BUILD_KEY_FILE="$WORK/key" IRON_BUILD_KEY_DIR="$rc_dir" \
        "$IRON" build "$HERE/parity.iron" -o "$WORK/parity" >"$WORK/build.log" 2>&1; then
    if grep -q "needs the ml backend package" "$WORK/build.log"; then
        echo "parity SKIP: no ml backend package"
        exit 77
    fi
    echo "FAIL parity: iron build"
    cat "$WORK/build.log"
    exit 1
fi
if [ -n "$rc_dir" ] && iron_rc_unlinked "$WORK/key"; then
    iron_rc_touch "$rc_dir" "$WORK/key"
    echo "parity OK: UNCHANGED since the cases last agreed (same Iron build, native side, package and processor); not run. IRON_TEST_NO_RESULT_CACHE=1 runs it"
    exit 0
fi
if [ -z "$root" ] || [ ! -d "$root/libtorch" ]; then
    echo "FAIL parity: cannot find the backend package's libtorch (${root:-none})"
    exit 1
fi
unset IRON_CFLAGS
# shellcheck disable=SC2086
if ! iron_rc_artifact "$ref_digest" "$WORK/parity_ref" \
        "${CXX:-c++}" $ref_flags "$HERE/parity_ref.cpp" -o "$WORK/parity_ref" \
        >"$WORK/ref.log" 2>&1; then
    echo "FAIL parity: the native side does not build"
    tail -n 50 "$WORK/ref.log"
    exit 1
fi

if [ $GPU = 1 ]; then
    IRON_ML_PARITY_DEVICE=cuda
else
    IRON_ML_PARITY_DEVICE=cpu
fi
export IRON_ML_PARITY_DEVICE
# protect_shadow_gap=0: the CUDA driver maps memory where AddressSanitizer
# would otherwise reserve its shadow gap, so with a cuda package CUDA
# itself fails ("out of memory" from cudaGetDeviceCount) and the cases
# that reach it (pin_memory) differ from the uninstrumented C++ side.
# Under AddressSanitizer the package's LibTorch directory is also on the
# library path: libtorch_cuda.so loads libtorch_cuda_linalg.so at the first
# linalg call by name, found through its own run path, and
# AddressSanitizer's dlopen makes the search start from the program, whose
# run path names the bridge only. Without this the 76 linalg cases fail on
# cuda:0 with "Error in dlopen: libtorch_cuda_linalg.so" (#2451). The same
# holds for ThreadSanitizer's dlopen.
# LeakSanitizer reads gpu/lsan_libtorch.supp, as the GPU programs of
# run_ml_tests.sh do: with cuDNN (#2811) the convolution cases leave
# LibTorch's cache of cuDNN execution plans behind, reported as indirect
# leaks in cudnn_frontend with no direct one (the file says why).
iron_libs=${LD_LIBRARY_PATH:-}
[ $ASAN = 1 ] || [ $TSAN = 1 ] && iron_libs="$L/lib${iron_libs:+:$iron_libs}"
(cd / && LD_LIBRARY_PATH="$iron_libs" ASAN_OPTIONS=detect_leaks=1:protect_shadow_gap=0 \
    LSAN_OPTIONS="suppressions=$HERE/../gpu/lsan_libtorch.supp:print_suppressions=0" \
    "$WORK/parity") >"$WORK/iron.out" 2>"$WORK/iron.err"
irc=$?
(cd / && "$WORK/parity_ref") >"$WORK/ref.out" 2>"$WORK/ref.err"
rrc=$?
if grep -q "^SKIP" "$WORK/iron.out" && grep -q "^SKIP" "$WORK/ref.out"; then
    echo "parity SKIP: no CUDA device"
    exit 77
fi

# One evidence file per device and sanitizer, so parallel runs do not mix.
suffix=$IRON_ML_PARITY_DEVICE
[ $ASAN = 1 ] && suffix="$suffix-asan"
[ $TSAN = 1 ] && suffix="$suffix-tsan"
evidence=${IRON_ML_PARITY_EVIDENCE:-$WORK/evidence}.$suffix.txt
# Split both outputs into cases and compare each case's lines.
awk -v ev="$evidence" '
    FNR == 1 { file++ }
    /^case / { name = $2; id = $3; if (file == 1) { order[++n] = name; ids[name] = id } next }
    /^device / || /^live tensors/ { if (file == 1) iron_tail = iron_tail $0 "\n"; else ref_tail = ref_tail $0 "\n"; next }
    { if (file == 1) a[name] = a[name] $0 "\n"; else b[name] = b[name] $0 "\n" }
    END {
        bad = 0
        for (i = 1; i <= n; i++) {
            c = order[i]
            if (a[c] == b[c] && a[c] != "") { print "ok " i " " c " " ids[c] > ev }
            else {
                bad++
                print "FAIL " i " " c " " ids[c] > ev
                printf "FAIL %s (%s)\n--- iron\n%s--- c++\n%s", c, ids[c], a[c], b[c]
            }
        }
        if (iron_tail != ref_tail) { bad++; printf "FAIL device or live tensors:\n--- iron\n%s--- c++\n%s", iron_tail, ref_tail }
        print bad > "/dev/stderr"
    }' "$WORK/iron.out" "$WORK/ref.out" >"$WORK/diff.txt" 2>"$WORK/bad.txt"
bad=$(cat "$WORK/bad.txt")
if [ -n "${IRON_ML_PARITY_EVIDENCE:-}" ]; then
    cp "$WORK/iron.out" "${evidence%.txt}.iron.out"
    cp "$WORK/ref.out" "${evidence%.txt}.ref.out"
fi
cases=$(grep -c "^case " "$WORK/iron.out")
refcases=$(grep -c "^case " "$WORK/ref.out")
if [ $irc -ne 0 ] || [ $rrc -ne 0 ] || [ "$cases" != "$refcases" ]; then
    echo "FAIL parity: exit iron $irc, c++ $rrc; cases iron $cases, c++ $refcases"
    for f in iron.out iron.err ref.out ref.err; do
        echo "--- $f"
        tail -n 20 "$WORK/$f"
    done
    exit 1
fi
values=$(grep -c "values=\[" "$WORK/iron.out")
errors=$(grep -c " error kind=" "$WORK/iron.out")
if [ "$bad" != "0" ]; then
    head -200 "$WORK/diff.txt"
    echo "parity FAIL: $bad of $cases cases differ ($IRON_ML_PARITY_DEVICE)"
    exit 1
fi
# What the thread rule is told of each operator is what LibTorch did (#4184).
if ! python3 "$HERE/../native_facts.py" "$WORK/ref.out"; then
    echo "parity FAIL: the storage facts of the native entries"
    exit 1
fi
iron_rc_record "$rc_dir" "$WORK/key"
echo "parity OK: $cases cases on $IRON_ML_PARITY_DEVICE agree ($values tensors compared, $errors expected errors)"
