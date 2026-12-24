#!/bin/sh
# gpu_run.sh -- every ml test that needs a CUDA device, in one command (#2451).
#
#   scripts/ml/gpu_run.sh BUILD_DIR [OUT_DIR]
#
# No CI runner has a GPU, so this is run by hand on a machine with one: as
# a step of every release (docs/dev/release-runbook.md) and after a change
# to the bridge, the device handling or the package (docs/dev/ml-gpu-run.md).
# It needs BUILD_DIR/iron, the CUDA backend package of this tree's bridge
# ABI in ~/.iron/ml (or IRON_ML_BACKEND naming its directory), the CPU
# package of the same ABI, and a visible device.
#
# The steps run one after another, each with its log in OUT_DIR (default
# BUILD_DIR/ml-gpu-run):
#
#   gpu              run_ml_tests.sh --gpu
#   gpu-asan         the same programs under AddressSanitizer
#   gpu-tsan         the same programs under ThreadSanitizer
#   backend-asan     the CPU programs under AddressSanitizer, CUDA package
#   backend-tsan     the thread programs under ThreadSanitizer, CUDA package
#   frontend-gpu     the front end programs against their native twins on cuda:0
#   frontend-gpu-asan, frontend-gpu-tsan  the same, the Iron side under a sanitizer
#   parity-cpu       the parity cases on the CPU (for cuda-gaps)
#   parity-gpu       the parity cases on cuda:0
#   parity-gpu-asan  the same under AddressSanitizer
#   parity-gpu-tsan  the same under ThreadSanitizer
#   cuda-gaps        no case gives a value on the CPU and an error on cuda:0
#                    but those tests/integration/ml/gpu/cuda_gaps.txt names
#   cuda-cases       what each case did on cuda:0 is what
#                    tests/integration/ml/gpu/cuda_cases.tsv records (the
#                    `cuda` column of the operator inventory is derived
#                    from it; cuda_cases.py --write rewrites it)
#
# A step that is skipped (exit 77: no package, no device) counts as failed:
# a GPU run that tested nothing is not a pass. No step takes its result
# from an earlier run (tests/support/result_cache.sh never applies on a GPU
# or when the parity outputs are kept); the native side of the parity test,
# 20 to 40 minutes of compilation, is built once per package and source
# unless IRON_TEST_NO_RESULT_CACHE=1. The record of the run (OUT_DIR/record.md) names the commit,
# the package, the device and the driver, and each step's result and time;
# it is what goes into docs/dev/ml-gpu-run.md.
# Exit 0 when every step passed, 1 otherwise.
set -u

if [ $# -lt 1 ]; then
    echo "usage: gpu_run.sh BUILD_DIR [OUT_DIR]" >&2
    exit 2
fi
BUILD=$(cd "$1" && pwd) || exit 2
SRC=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${2:-$BUILD/ml-gpu-run}
mkdir -p "$OUT" || exit 2
OUT=$(cd "$OUT" && pwd)
IRON="$BUILD/iron"
ML="$SRC/tests/integration/ml"
if [ ! -x "$IRON" ]; then
    echo "gpu_run: no $IRON" >&2
    exit 2
fi

ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
CUDA_PKG=${IRON_ML_BACKEND:-}
if [ -z "$CUDA_PKG" ]; then
    for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-cu*-abi"$ABI"; do
        if [ -f "$d/manifest.txt" ]; then
            CUDA_PKG=$d
            break
        fi
    done
fi
if [ -z "$CUDA_PKG" ] || [ ! -f "$CUDA_PKG/manifest.txt" ]; then
    echo "gpu_run FAIL: no CUDA backend package for bridge ABI $ABI (~/.iron/ml or IRON_ML_BACKEND)" >&2
    exit 1
fi
unset IRON_ML_BACKEND

rm -rf "$OUT/frontend"
rm -f "$OUT"/parity.*.txt "$OUT"/parity.*.out "$OUT"/*.log "$OUT/record.md" "$OUT/steps.txt"

failed=0
# step NAME COMMAND...: run COMMAND with its output in OUT_DIR/NAME.log.
step() {
    name=$1
    shift
    start=$(date +%s)
    "$@" >"$OUT/$name.log" 2>&1
    rc=$?
    secs=$(($(date +%s) - start))
    case $rc in
        0) verdict=pass ;;
        77) verdict="FAIL (skipped)"; failed=$((failed + 1)) ;;
        *) verdict="FAIL (exit $rc)"; failed=$((failed + 1)) ;;
    esac
    note=$(grep -E '^(ml OK|ml FAIL|ml SKIP|frontend OK|frontend FAIL|frontend SKIP|parity OK|parity FAIL|parity SKIP|FAIL parity|cuda_gaps|cuda_cases)' "$OUT/$name.log" | tail -1)
    printf '%s\t%s\t%s\t%s\n' "$name" "$verdict" "$secs" "$note" >>"$OUT/steps.txt"
    echo "gpu_run: $name: $verdict, $secs s${note:+, $note}"
}

step gpu sh "$ML/run_ml_tests.sh" "$IRON" "$SRC" --gpu
step gpu-asan sh "$ML/run_ml_tests.sh" "$IRON" "$SRC" --gpu --asan
step gpu-tsan sh "$ML/run_ml_tests.sh" "$IRON" "$SRC" --gpu --tsan
step backend-asan env IRON_ML_BACKEND="$CUDA_PKG" sh "$ML/run_ml_tests.sh" "$IRON" "$SRC" --asan
step backend-tsan env IRON_ML_BACKEND="$CUDA_PKG" sh "$ML/run_ml_tests.sh" "$IRON" "$SRC" --tsan
step frontend-gpu env IRON_ML_BACKEND="$CUDA_PKG" IRON_ML_FRONTEND_EVIDENCE="$OUT/frontend" \
    sh "$ML/frontend/run_frontend.sh" "$IRON" "$SRC" --gpu
step frontend-gpu-asan env IRON_ML_BACKEND="$CUDA_PKG" sh "$ML/frontend/run_frontend.sh" "$IRON" "$SRC" --gpu --asan
step frontend-gpu-tsan env IRON_ML_BACKEND="$CUDA_PKG" sh "$ML/frontend/run_frontend.sh" "$IRON" "$SRC" --gpu --tsan
step parity-cpu env IRON_ML_PARITY_EVIDENCE="$OUT/parity" sh "$ML/parity/run_parity.sh" "$IRON" "$SRC"
step parity-gpu env IRON_ML_BACKEND="$CUDA_PKG" IRON_ML_PARITY_EVIDENCE="$OUT/parity" \
    sh "$ML/parity/run_parity.sh" "$IRON" "$SRC" --gpu
step parity-gpu-asan env IRON_ML_BACKEND="$CUDA_PKG" IRON_ML_PARITY_EVIDENCE="$OUT/parity" \
    sh "$ML/parity/run_parity.sh" "$IRON" "$SRC" --gpu --asan
step parity-gpu-tsan env IRON_ML_BACKEND="$CUDA_PKG" IRON_ML_PARITY_EVIDENCE="$OUT/parity" \
    sh "$ML/parity/run_parity.sh" "$IRON" "$SRC" --gpu --tsan
step cuda-gaps python3 "$ML/gpu/cuda_gaps.py" "$OUT/parity.cpu.iron.out" "$OUT/parity.cuda.iron.out" \
    "$ML/gpu/cuda_gaps.txt"
step cuda-cases python3 "$ML/gpu/cuda_cases.py" "$OUT/parity.cpu.iron.out" "$OUT/parity.cuda.iron.out" \
    "$OUT/parity.cuda.txt" "$ML/gpu/cuda_gaps.txt" "$ML/gpu/cuda_cases.tsv"

{
    echo "### $(date -u +%Y-%m-%d), $(git -C "$SRC" rev-parse --short HEAD 2>/dev/null || echo unknown)"
    echo
    echo "- compiler: $("$BUILD/ironc" --version 2>/dev/null | head -1)"
    echo "- package: $(basename "$CUDA_PKG") (bridge ABI $ABI," \
         "$(sed -n 's/^libtorch /LibTorch /p; s/^cuda /CUDA /p; s/^cuda-toolkit /toolkit /p' "$CUDA_PKG/manifest.txt" | tr '\n' ' ' | sed 's/ $//'))"
    echo "- device: $(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null | head -1)"
    echo
    echo "| step | result | seconds | |"
    echo "|---|---|---|---|"
    while IFS="$(printf '\t')" read -r name verdict secs note; do
        echo "| $name | $verdict | $secs | $note |"
    done <"$OUT/steps.txt"
} >"$OUT/record.md"
cat "$OUT/record.md"

if [ $failed -ne 0 ]; then
    echo "gpu_run FAIL: $failed step(s); logs in $OUT"
    exit 1
fi
echo "gpu_run OK; record in $OUT/record.md"
