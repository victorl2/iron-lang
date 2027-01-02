#!/bin/sh
# run_ml_tests.sh -- the ml module against a backend package (issue #1100).
#
#   run_ml_tests.sh IRON SRC_DIR            CPU acceptance programs
#   run_ml_tests.sh IRON SRC_DIR --asan     the same under AddressSanitizer
#   run_ml_tests.sh IRON SRC_DIR --tsan     the data loader's workers under
#                                           ThreadSanitizer
#   run_ml_tests.sh IRON SRC_DIR --big      an archive with a record over
#                                           4 GiB; by hand only, it takes
#                                           10 GB of memory and 5 GB of
#                                           TMPDIR
#   run_ml_tests.sh IRON SRC_DIR --gpu      GPU acceptance (CUDA package)
#   run_ml_tests.sh IRON SRC_DIR --gpu --asan   the GPU programs under
#                                           AddressSanitizer
#   run_ml_tests.sh IRON SRC_DIR --gpu --tsan   the GPU programs under
#                                           ThreadSanitizer
#
# Each program in tests/integration/ml is built with `iron build`, the
# binary is copied to another directory, the build output is deleted, and
# the copy is run from / and compared with <name>.out. acceptance.iron also
# goes through `iron run`, and the package in project/ through `iron build`
# and `iron run`. Exit 77 (skipped) when no backend package is installed,
# or for --gpu when there is no CUDA package or device.
set -u

IRON=$1
SRC=$2
MODE=${3:-cpu}
# The sanitizer of a GPU pass: --asan, --tsan or none.
GPU_SAN=${4:-}
if [ -n "$GPU_SAN" ] && { [ "$MODE" != "--gpu" ] || { [ "$GPU_SAN" != "--asan" ] && [ "$GPU_SAN" != "--tsan" ]; }; }; then
    echo "usage: run_ml_tests.sh IRON SRC_DIR [--asan|--tsan|--big|--gpu [--asan|--tsan]]" >&2
    exit 2
fi
HERE="$SRC/tests/integration/ml"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/build" "$WORK/elsewhere"
fails=0

# The bridge ABI this tree builds; packages of other ABIs are ignored.
ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
if [ "$MODE" = "--gpu" ] && [ -z "${IRON_ML_BACKEND:-}" ]; then
    # The first CUDA package of this ABI installed in the default place.
    for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-cu*-abi"$ABI"; do
        if [ -f "$d/manifest.txt" ]; then
            IRON_ML_BACKEND=$d
            export IRON_ML_BACKEND
            break
        fi
    done
    if [ -z "${IRON_ML_BACKEND:-}" ]; then
        echo "ml SKIP: no CUDA backend package for bridge ABI $ABI in ~/.iron/ml"
        exit 77
    fi
fi

# The suite never installs a backend (#1168): without a package the
# build says so and the test is skipped. The CPU passes take the cpu
# package, whatever `auto` would choose on a machine with a GPU.
IRON_OFFLINE=1
IRON_ML_BACKEND=${IRON_ML_BACKEND:-cpu}
export IRON_OFFLINE IRON_ML_BACKEND
# A package built from other sources of the bridge than this tree's says
# nothing about this tree (#4019).
case "$IRON_ML_BACKEND" in
    */*) set -- "$IRON_ML_BACKEND" ;;
    *) set -- "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-"$IRON_ML_BACKEND"-abi"$ABI" ;;
esac
for d in "$@"; do
    [ -f "$d/manifest.txt" ] || continue
    sh "$SRC/scripts/ml/bridge_sources.sh" "$SRC" --package "$d" || exit 1
done
# LibTorch keeps the kernels it compiles on a CUDA device (prod, det,
# lgamma and about forty more operators) in ~/.cache/torch/kernels and does
# not compile one it finds there. A test reads no such history: with an
# empty cache of its own, an operator that cannot be compiled on this
# machine fails here as it does for a user on a new machine (#2451).
PYTORCH_KERNEL_CACHE_PATH="$WORK/kernels"
export PYTORCH_KERNEL_CACHE_PATH
mkdir -p "$PYTORCH_KERNEL_CACHE_PATH"

# build NAME SOURCE: binary in $WORK/elsewhere/NAME, build output removed.
build() {
    name=$1
    src=$2
    out="$WORK/build/$name"
    # The leak check applies to the program, not to the compiler (which
    # may itself be built with sanitizers).
    if ! ASAN_OPTIONS=detect_leaks=0 "$IRON" build "$src" -o "$out" >"$WORK/$name.build.log" 2>&1; then
        if grep -q "needs the ml backend package" "$WORK/$name.build.log"; then
            echo "ml SKIP: no ml backend package"
            sed -n '1,3p' "$WORK/$name.build.log"
            exit 77
        fi
        echo "FAIL $name: build"
        cat "$WORK/$name.build.log"
        fails=$((fails + 1))
        return 1
    fi
    cp "$out" "$WORK/elsewhere/$name"
    rm -f "$out"
    return 0
}

# check NAME: run the copy from / and compare with NAME.out.
check() {
    name=$1
    expected="$HERE/$name.out"
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/$name") \
        >"$WORK/$name.actual" 2>"$WORK/$name.stderr"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "FAIL $name: exit $rc"
        cat "$WORK/$name.actual" "$WORK/$name.stderr"
        fails=$((fails + 1))
    elif ! diff -u "$expected" "$WORK/$name.actual"; then
        echo "FAIL $name: output differs"
        cat "$WORK/$name.stderr"
        fails=$((fails + 1))
    else
        echo "ok $name"
    fi
}

# same LABEL A B: files A and B are identical.
same() {
    if cmp -s "$2" "$3"; then
        echo "ok $1"
    else
        echo "FAIL $1"
        diff -u "$2" "$3"
        fails=$((fails + 1))
    fi
}

# repro_run NAME ARGS...: run the repro copy from / with ARGS; output in
# $WORK/NAME.actual.
repro_run() {
    name=$1
    shift
    (cd / && env -u CUBLAS_WORKSPACE_CONFIG "$WORK/elsewhere/repro" "$@") \
        >"$WORK/$name.actual" 2>"$WORK/$name.stderr"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "FAIL repro $name: exit $rc"
        cat "$WORK/$name.actual" "$WORK/$name.stderr"
        fails=$((fails + 1))
    fi
}

# repro_checks DEVICE THREADS: two training runs agree bit for bit, a
# restart from the step-10 checkpoint repeats steps 11-20 and the
# inference, and a fresh process gives the same inference.
repro_checks() {
    dev=$1
    threads=$2
    mkdir -p "$WORK/r1-$dev" "$WORK/r2-$dev"
    repro_run "train1-$dev" train "$WORK/r1-$dev" "$dev" "$threads"
    repro_run "train2-$dev" train "$WORK/r2-$dev" "$dev" "$threads"
    same "repro $dev: two runs" "$WORK/train1-$dev.actual" "$WORK/train2-$dev.actual"
    repro_run "resume-$dev" resume "$WORK/r1-$dev" "$dev" "$threads"
    grep -E '^step (1[1-9]|20) |^inference' "$WORK/train1-$dev.actual" >"$WORK/tail1-$dev"
    grep -E '^step |^inference' "$WORK/resume-$dev.actual" >"$WORK/tail2-$dev"
    same "repro $dev: restart from step 10" "$WORK/tail1-$dev" "$WORK/tail2-$dev"
    repro_run "infer-$dev" infer "$WORK/r1-$dev" "$dev" "$threads"
    grep '^inference' "$WORK/train1-$dev.actual" >"$WORK/inf1-$dev"
    grep '^inference' "$WORK/infer-$dev.actual" >"$WORK/inf2-$dev"
    same "repro $dev: inference in a fresh process" "$WORK/inf1-$dev" "$WORK/inf2-$dev"
}

# check_panic NAME ARGS MESSAGE: the program, run with ARGS, prints its
# .out, exits 134 and names MESSAGE on standard error.
check_panic() {
    (cd / && "$WORK/elsewhere/$1" $2) >"$WORK/$1.actual" 2>"$WORK/$1.stderr"
    rc=$?
    if [ $rc -eq 134 ] && diff -u "$HERE/$1.out" "$WORK/$1.actual" &&
       grep -q "$3" "$WORK/$1.stderr"; then
        echo "ok $1 $2"
    else
        echo "FAIL $1 $2: exit $rc"
        cat "$WORK/$1.actual" "$WORK/$1.stderr"
        fails=$((fails + 1))
    fi
}

# checkpoint_checks DEVICE: checkpoint files that cannot be written or
# were damaged (#1780). A save to a full device and a save past a file size
# limit are errors, leave no partial file and leave the files that were
# there as they were; a model file with one changed byte in a tensor is
# refused when it is loaded.
checkpoint_checks() {
    dev=$1
    build checkpoint_errors "$HERE/checkpoint_errors.iron" || return
    d="$WORK/checkpoints-$dev"
    out="$WORK/checkpoint_errors.actual"
    mkdir -p "$d"
    bin="$WORK/elsewhere/checkpoint_errors"
    ckpt_rc=0
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" write "$d" "$dev") >"$out" 2>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    if grep -q "^SKIP" "$out"; then
        echo "ok checkpoint_errors $dev (skipped: no device)"
        return
    fi
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" full "$d" "$dev") >>"$out" 2>>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    # A file size limit of 64 blocks, far below the model's 263 kB. The
    # signal a write past the limit sends is ignored, so the write fails
    # with an error code, as on a full disk; the output goes through a
    # pipe, which the limit does not apply to.
    (cd / && trap '' XFSZ && ulimit -f 64 && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" limited "$d" "$dev" 2>&1 | cat) >>"$out" 2>>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    # A file protected against writing is not replaced (renaming over it
    # would need only the directory). The administrator may write to any
    # file, so there the two lines are printed without the save.
    cp "$d/model.pt" "$d/protected.pt"
    chmod 444 "$d/protected.pt"
    if [ "$(id -u)" = 0 ]; then
        echo "over a file protected against writing: error" >>"$out"
        echo "the protected file holds the saved model: true" >>"$out"
    else
        (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" protected "$d" "$dev") >>"$out" 2>>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    fi
    rm -f "$d/protected.pt"
    echo "files left: $(ls "$d" | sort | tr '\n' ' ')" >>"$out"
    # One byte of the first tensor (its bytes start at offset 64 of the
    # file) replaced by another value.
    cp "$d/model.pt" "$d/damaged.pt"
    byte=$(od -An -tu1 -j70 -N1 "$d/damaged.pt" | tr -d ' ')
    printf "$(printf '\\%03o' $(((byte + 1) % 256)))" | dd of="$d/damaged.pt" bs=1 seek=70 conv=notrunc 2>/dev/null
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" load "$d/model.pt" "$dev") >>"$out" 2>>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" load "$d/damaged.pt" "$dev") >>"$out" 2>>"$WORK/checkpoint_errors.stderr" || ckpt_rc=$?
    if [ $ckpt_rc -ne 0 ]; then
        echo "FAIL checkpoint_errors $dev: exit $ckpt_rc"
        cat "$out" "$WORK/checkpoint_errors.stderr"
        fails=$((fails + 1))
    elif ! diff -u "$HERE/checkpoint_errors.out" "$out"; then
        echo "FAIL checkpoint_errors $dev: output differs"
        cat "$WORK/checkpoint_errors.stderr"
        fails=$((fails + 1))
    else
        echo "ok checkpoint_errors $dev"
    fi
}

# param_groups DEVICE: an optimizer's parameter groups, anomaly mode and
# a sampler in an archive print their .out on DEVICE.
param_groups() {
    build param_groups "$HERE/param_groups.iron" || return
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/param_groups" "$1" "$WORK") \
        >"$WORK/param_groups.actual" 2>"$WORK/param_groups.stderr"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "FAIL param_groups $1: exit $rc"
        cat "$WORK/param_groups.actual" "$WORK/param_groups.stderr"
        fails=$((fails + 1))
    elif ! diff -u "$HERE/param_groups.out" "$WORK/param_groups.actual"; then
        echo "FAIL param_groups $1: output differs"
        cat "$WORK/param_groups.stderr"
        fails=$((fails + 1))
    else
        echo "ok param_groups $1"
    fi
}

# tied DEVICE: a tensor under two names (#2839) is listed once, saves and
# loads under every name, and is refused twice in an optimizer, on DEVICE.
# The training numbers are compared with native C++ and with PyTorch by
# frontend/tied.iron (run_frontend.sh, on the CPU and with --gpu on cuda:0).
tied_checks() {
    build tied "$HERE/tied.iron" || return
    mkdir -p "$WORK/tied-$1"
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/tied" "$1" "$WORK/tied-$1") \
        >"$WORK/tied.actual" 2>"$WORK/tied.stderr"
    rc=$?
    if [ $rc -eq 0 ] && diff -u "$HERE/tied.out" "$WORK/tied.actual"; then
        echo "ok tied $1"
    else
        echo "FAIL tied $1: exit $rc"
        cat "$WORK/tied.stderr"
        fails=$((fails + 1))
    fi
}

# to_dtype DEVICE: what MlModule.to_dtype converts on DEVICE (#4159). The
# scenarios of to_dtype_pytorch.py print what PyTorch printed, and the rest
# prints to_dtype.out.
to_dtype_checks() {
    build to_dtype "$HERE/to_dtype.iron" || return
    mkdir -p "$WORK/to_dtype-$1"
    for part in pytorch rules; do
        expected="$HERE/to_dtype.out"
        dir="$WORK/to_dtype-$1"
        if [ $part = pytorch ]; then
            expected="$HERE/to_dtype_pytorch.out"
            dir=
        fi
        (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/to_dtype" $part "$1" $dir) \
            >"$WORK/to_dtype.actual" 2>"$WORK/to_dtype.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "$expected" "$WORK/to_dtype.actual"; then
            echo "ok to_dtype $part $1"
        else
            echo "FAIL to_dtype $part $1: exit $rc"
            cat "$WORK/to_dtype.stderr"
            fails=$((fails + 1))
        fi
    done
}

# fault LIB ARGS RC WANT...: the faults program, run with ARGS under the
# fault LIB of faults/fault_inject.c (NONE: as built), exits RC and prints every WANT (on
# standard output or standard error); a line "NOT text" is text that must
# not be printed.
fault() {
    lib=$1
    args=$2
    want_rc=$3
    shift 3
    pre="$WORK/fault_$lib.so"
    [ "$lib" = NONE ] && pre=
    (cd / && LD_PRELOAD="$pre" "$WORK/elsewhere/faults" $args) \
        >"$WORK/faults.actual" 2>&1
    rc=$?
    bad=
    [ $rc -eq "$want_rc" ] || bad="exit $rc, not $want_rc"
    for want in "$@"; do
        case "$want" in
            "NOT "*) grep -qF -- "${want#NOT }" "$WORK/faults.actual" && bad="$bad; printed '${want#NOT }'" ;;
            *) grep -qF -- "$want" "$WORK/faults.actual" || bad="$bad; no '$want'" ;;
        esac
    done
    if [ -z "$bad" ]; then
        echo "ok faults $lib $args"
    else
        echo "FAIL faults $lib $args: $bad"
        cat "$WORK/faults.actual"
        fails=$((fails + 1))
    fi
}

# fault_checks: a backend that fails underneath the program (#1925). A
# bridge of another ABI version or operator table is refused by the first
# ml call of the program, whatever that call is, and by none of them
# silently; a mode guard that was not made stops the program; a hook or a
# custom function on a thread the runtime cannot register does not run,
# and backward or apply says so. The faults are put in with LD_PRELOAD, so
# this runs where the dynamic loader has it (Linux) and a C compiler is
# installed.
fault_checks() {
    if [ "$(uname -s)" != Linux ] || ! command -v "${CC:-cc}" >/dev/null 2>&1; then
        echo "ok faults (skipped: needs Linux and a C compiler)"
        return
    fi
    for f in ABI OPS GUARD GRAD SEED REPORT ADOPT; do
        if ! "${CC:-cc}" -shared -fPIC -fexceptions -O1 -DFAULT_$f -o "$WORK/fault_$f.so" \
            "$HERE/faults/fault_inject.c" -ldl 2>"$WORK/fault_$f.log"; then
            echo "FAIL faults: building fault_$f.so"
            cat "$WORK/fault_$f.log"
            fails=$((fails + 1))
            return
        fi
    done
    build faults "$HERE/faults/faults.iron" || return
    # Without a fault the program does what it says.
    fault NONE zeros 0 "zeros: made a tensor of 6 elements"
    fault NONE guard 0 "gradients under the guard: false"
    fault NONE hook 0 "hook ran" "backward: no error" "gradient of x: 6 6"
    fault NONE function 0 "backward: no error"
    fault NONE seed 0 "seed: no error"
    fault NONE determinism 0 "determinism: no error" "deterministic algorithms: true"
    fault NONE grad 0 "a gradient before backward: false" "a gradient after backward: true"
    needs="this program needs $ABI (operators"
    for first in zeros arange linear synchronize seed seed_then_zeros; do
        fault ABI $first 0 "the ml backend implements bridge ABI 999" "$needs" "NOT made a" "NOT no error"
    done
    fault ABI archive 134 "MlOutputArchive.new: the ml backend implements bridge ABI 999" "NOT made an archive"
    fault ABI guard 134 "the mode guard could not be made: the ml backend implements bridge ABI 999" \
        "NOT gradients under the guard"
    fault OPS zeros 0 "the ml backend implements bridge ABI $ABI (operators another-table)" "$needs" "NOT made a"
    fault OPS linear 0 "(operators another-table)" "NOT made a"
    fault GUARD guard 134 "gradients before the guard: true" \
        "the mode guard could not be made: the ml backend is out of memory" "NOT gradients under the guard"
    fault GRAD grad 134 "Tensor.grad: out of memory" "NOT a gradient before backward"
    fault SEED seed 0 "seed: Ml.manual_seed: the generator cannot be seeded"
    fault SEED determinism 0 "not applied: the generator cannot be seeded" "deterministic algorithms: true"
    fault REPORT hook 0 "backward: Tensor.backward: the hook reported a failure" "NOT backward: no error"
    fault ADOPT hook 0 "backward: Tensor.backward: could not register callback thread cleanup" \
        "NOT hook ran" "NOT backward: no error"
    fault ADOPT function 0 "apply: Ml.apply: could not register callback thread cleanup"
}

# checkpoint_match DEVICE: files that differ from the module or the
# optimizer that loads them are refused and change nothing (#2450), on
# DEVICE; and an Adam state native C++ wrote loads.
checkpoint_match() {
    build checkpoint_match "$HERE/checkpoint_match.iron" || return
    d="$WORK/match-$1"
    out="$WORK/checkpoint_match.actual"
    mkdir -p "$d"
    bin="$WORK/elsewhere/checkpoint_match"
    match_rc=0
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" "$d" "$1") >"$out" 2>"$WORK/checkpoint_match.stderr" || match_rc=$?
    if grep -q "^SKIP" "$out"; then
        echo "ok checkpoint_match $1 (skipped: no device)"
        return
    fi
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$bin" "$d" "$1" fixture "$HERE/fixtures/optimizer_2_15.pt") >>"$out" 2>>"$WORK/checkpoint_match.stderr" || match_rc=$?
    expected="$HERE/checkpoint_match.out"
    [ "$1" = cuda ] && expected="$HERE/gpu/checkpoint_match_cuda.out"
    if [ $match_rc -ne 0 ]; then
        echo "FAIL checkpoint_match $1: exit $match_rc"
        cat "$out" "$WORK/checkpoint_match.stderr"
        fails=$((fails + 1))
    elif ! diff -u "$expected" "$out"; then
        echo "FAIL checkpoint_match $1: output differs"
        cat "$WORK/checkpoint_match.stderr"
        fails=$((fails + 1))
    else
        echo "ok checkpoint_match $1"
    fi
}

# amp_checks DEVICE: mixed-precision training (#2814). `amp pytorch`
# prints what amp_pytorch.py printed under PyTorch 2.15.0 on DEVICE (the
# recorded lines), `amp checks` the rest of the scaler and autocast
# surface; frontend/amp trains a model with both and must print what
# amp_ref.cpp, LibTorch's C++ API with a transcription of
# torch.amp.GradScaler, prints on the same device and package (the CPU
# run of that pair is in frontend/run_frontend.sh).
amp_checks() {
    build amp "$HERE/amp.iron" || return
    if [ "$1" = cuda ]; then
        set -- cuda "$HERE/gpu/amp_pytorch_cuda.out" "$HERE/gpu/amp_cuda.out"
    else
        set -- cpu "$HERE/amp_pytorch.out" "$HERE/amp.out"
    fi
    for mode in pytorch:"$2" checks:"$3"; do
        (cd / && TMPDIR="$WORK" ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" \
            "$WORK/elsewhere/amp" "${mode%%:*}" "$1") >"$WORK/amp.actual" 2>"$WORK/amp.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "${mode#*:}" "$WORK/amp.actual"; then
            echo "ok amp ${mode%%:*} $1"
        else
            echo "FAIL amp ${mode%%:*} $1: exit $rc"
            cat "$WORK/amp.stderr"
            fails=$((fails + 1))
        fi
    done
    [ "$1" = cuda ] || return
    build amp_frontend "$HERE/frontend/amp.iron" || return
    L="$IRON_ML_BACKEND/libtorch"
    # IRON_REF_CUDA_PACKAGE: frontend/ref_cuda.h then treats cuDNN as the
    # bridge does, as in run_frontend.sh.
    if ! "${CXX:-c++}" -std=c++20 -O1 -w -DIRON_REF_CUDA_PACKAGE \
            -I"$L/include" -I"$L/include/torch/csrc/api/include" \
            -L"$L/lib" -Wl,--no-as-needed -ltorch -ltorch_cpu -lc10 -ltorch_cuda -lc10_cuda -ldl \
            -Wl,-rpath,"$L/lib" "$HERE/frontend/amp_ref.cpp" -o "$WORK/elsewhere/amp_ref" \
            >"$WORK/amp_ref.build.log" 2>&1; then
        echo "FAIL amp frontend cuda: the native side does not build"
        tail -n 40 "$WORK/amp_ref.build.log"
        fails=$((fails + 1))
        return
    fi
    (cd / && TMPDIR="$WORK" OMP_NUM_THREADS=1 ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" \
        "$WORK/elsewhere/amp_frontend" cuda) >"$WORK/amp_frontend.actual" 2>"$WORK/amp_frontend.stderr"
    rc=$?
    (cd / && OMP_NUM_THREADS=1 "$WORK/elsewhere/amp_ref" cuda) >"$WORK/amp_ref.actual" 2>"$WORK/amp_ref.stderr"
    ref_rc=$?
    if [ $rc -eq 0 ] && [ $ref_rc -eq 0 ] && diff -u "$WORK/amp_ref.actual" "$WORK/amp_frontend.actual"; then
        echo "ok amp frontend cuda: iron = native"
    else
        echo "FAIL amp frontend cuda: exit $rc, native exit $ref_rc"
        cat "$WORK/amp_frontend.stderr" "$WORK/amp_ref.stderr"
        fails=$((fails + 1))
    fi
}

# gpu_train_check NAME: training, checkpoints across devices and a data
# loader on the GPU, built as NAME against the selected package.
gpu_train_check() {
    tname=$1
    if build "$tname" "$HERE/gpu/gpu_train.iron"; then
        (cd / && TMPDIR="$WORK" "$WORK/elsewhere/$tname") >"$WORK/$tname.actual" 2>"$WORK/$tname.stderr"
        rc=$?
        cat "$WORK/$tname.actual"
        for want in "model moved to the gpu: true" "same initial parameters: true" "loss on cuda:0" \
                    "losses allclose(rtol 1e-4, atol 1e-5): true" \
                    "adam on gpu = adam on cpu (rtol 1e-4, atol 1e-5): true" \
                    "gpu checkpoint loaded on the cpu: true" "gpu checkpoint = gpu model: true" \
                    "next step on cpu from the gpu checkpoint = next step on gpu: true" \
                    "cpu checkpoint loaded on the gpu: true" "cpu checkpoint = cpu model: true" \
                    "prediction on cuda:0" "loader batches run on the gpu: true"; do
            if ! grep -qF "$want" "$WORK/$tname.actual"; then
                echo "FAIL $tname: no line '$want'"
                fails=$((fails + 1))
            fi
        done
        if grep -q "FAIL" "$WORK/$tname.actual" || [ $rc -ne 0 ]; then
            echo "FAIL $tname: exit $rc"
            cat "$WORK/$tname.stderr"
            fails=$((fails + 1))
        fi
    fi
}

# switches_gpu_check SUFFIX: the switches on the GPU, with
# CUBLAS_WORKSPACE_CONFIG unset, compared with switches_gpu_<mode>SUFFIX.out.
switches_gpu_check() {
    sfx=$1
    if build "switches_gpu$sfx" "$HERE/gpu/switches_gpu.iron"; then
        for mode in early late; do
            (cd / && env -u CUBLAS_WORKSPACE_CONFIG "$WORK/elsewhere/switches_gpu$sfx" $mode) \
                >"$WORK/switches_gpu_$mode$sfx.actual" 2>"$WORK/switches_gpu$sfx.stderr"
            rc=$?
            if [ $rc -eq 0 ] && diff -u "$HERE/gpu/switches_gpu_$mode$sfx.out" "$WORK/switches_gpu_$mode$sfx.actual"; then
                echo "ok switches_gpu $mode$sfx"
            else
                echo "FAIL switches_gpu $mode$sfx: exit $rc"
                cat "$WORK/switches_gpu$sfx.stderr"
                fails=$((fails + 1))
            fi
        done
    fi
}

# determinism_check SUFFIX: determinism.iron on, compared with
# determinismSUFFIX.out.
determinism_check() {
    sfx=$1
    if build "determinism$sfx" "$HERE/gpu/determinism.iron"; then
        (cd / && env -u CUBLAS_WORKSPACE_CONFIG "$WORK/elsewhere/determinism$sfx" on) \
            >"$WORK/determinism$sfx.actual" 2>"$WORK/determinism$sfx.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "$HERE/gpu/determinism$sfx.out" "$WORK/determinism$sfx.actual"; then
            echo "ok determinism$sfx"
        else
            echo "FAIL determinism$sfx: exit $rc"
            cat "$WORK/determinism$sfx.stderr"
            fails=$((fails + 1))
        fi
    fi
}

# expected_check NAME EXPECTED: run the copy of NAME from / and compare its
# output, without the lines that start with "measured" (printed instead),
# with EXPECTED.
expected_check() {
    (cd / && "$WORK/elsewhere/$1") >"$WORK/$1.all" 2>"$WORK/$1.stderr"
    rc=$?
    grep '^measured' "$WORK/$1.all"
    grep -v '^measured' "$WORK/$1.all" >"$WORK/$1.actual"
    if [ $rc -eq 0 ] && diff -u "$2" "$WORK/$1.actual"; then
        echo "ok $1"
    else
        echo "FAIL $1: exit $rc"
        cat "$WORK/$1.stderr"
        fails=$((fails + 1))
    fi
}

# nonvrtc_package PACKAGE DIR: DIR becomes PACKAGE without
# libnvrtc-builtins (#2835), as LibTorch's archive is. The bridge is
# copied, so that it finds LibTorch relative to DIR; LibTorch's libraries
# are linked (hard links where the file system allows, else symbolic
# ones), and libnvrtc looks for its builtins in the directory it was
# loaded from, which is DIR's. Should the loader find PACKAGE's builtins
# all the same, nvrtc.iron gives values where nvrtc_absent.out has errors.
nonvrtc_package() {
    if [ ! -f "$1/manifest.txt" ] || ! ls "$1"/libtorch/lib/libnvrtc-builtins.so* >/dev/null 2>&1; then
        echo "FAIL nonvrtc: $1 is not a CUDA package directory with libnvrtc-builtins"
        fails=$((fails + 1))
        return 1
    fi
    rm -rf "$2"
    mkdir -p "$2/lib" "$2/libtorch/lib"
    sed '/^nvrtc /d' "$1/manifest.txt" >"$2/manifest.txt"
    cp "$1"/lib/* "$2/lib/"
    for f in "$1"/libtorch/lib/*; do
        case "$(basename "$f")" in
            libnvrtc-builtins*) ;;
            *) ln "$f" "$2/libtorch/lib/" 2>/dev/null || ln -s "$f" "$2/libtorch/lib/" ;;
        esac
    done
}

# nocudnn_package PACKAGE DIR [PART]: DIR becomes PACKAGE without cuDNN's
# libraries beside libcudnn.so.9 (#2810), or, with PART, without that one
# of them only. The bridge and libcudnn.so.9 are copied, so that the
# libraries they look for relative to themselves are looked for in DIR;
# the rest of LibTorch is linked (hard links where the file system allows,
# else symbolic ones). Should a symbolic link lead the loader back to
# PACKAGE's cuDNN, cudnn_absent.iron fails on its first line.
nocudnn_package() {
    if [ ! -f "$1/manifest.txt" ] || [ ! -f "$1/libtorch/lib/libcudnn.so.9" ]; then
        echo "FAIL nocudnn: $1 is not a CUDA package directory"
        fails=$((fails + 1))
        return 1
    fi
    rm -rf "$2"
    mkdir -p "$2/lib" "$2/libtorch/lib"
    sed '/^cudnn /d' "$1/manifest.txt" >"$2/manifest.txt"
    cp "$1"/lib/* "$2/lib/"
    for f in "$1"/libtorch/lib/*; do
        case "$(basename "$f")" in
            libcudnn.so.9) cp "$f" "$2/libtorch/lib/" ;;
            "${3:-libcudnn}"*) ;;
            *) ln "$f" "$2/libtorch/lib/" 2>/dev/null || ln -s "$f" "$2/libtorch/lib/" ;;
        esac
    done
}

# node_hooks_cuda: hooks on autograd nodes, refused replacements and hooks
# two tasks register, on cuda:0, where they run on LibTorch's device thread.
node_hooks_cuda() {
    build node_hooks "$HERE/node_hooks.iron" || return
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/node_hooks" cuda) \
        >"$WORK/node_hooks.actual" 2>"$WORK/node_hooks.stderr"
    rc=$?
    if [ $rc -eq 0 ] && diff -u "$HERE/gpu/node_hooks_cuda.out" "$WORK/node_hooks.actual"; then
        echo "ok node_hooks cuda"
    else
        echo "FAIL node_hooks cuda: exit $rc"
        cat "$WORK/node_hooks.stderr"
        fails=$((fails + 1))
    fi
}

# jit_cudnn_check [SUFFIX]: TorchScript graphs that reach cuDNN whatever its
# switch says (#2927), with cuDNN (no suffix) and in a package without all of
# its libraries, where the error names the one that is missing.
jit_cudnn_check() {
    sfx=${1:-}
    expected="$HERE/gpu/jit_cudnn.out"
    if [ "$sfx" = _onepart ]; then
        sed 's/libcudnn_graph\.so\.9 is missing/libcudnn_engines_precompiled.so.9 is missing/' \
            "$HERE/gpu/jit_cudnn_nocudnn.out" >"$WORK/jit_cudnn_onepart.out"
        expected="$WORK/jit_cudnn_onepart.out"
    elif [ -n "$sfx" ]; then
        expected="$HERE/gpu/jit_cudnn$sfx.out"
    fi
    build "jit_cudnn$sfx" "$HERE/gpu/jit_cudnn.iron" || return
    (cd / && ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" "$WORK/elsewhere/jit_cudnn$sfx" "$HERE/fixtures") \
        >"$WORK/jit_cudnn$sfx.actual" 2>"$WORK/jit_cudnn$sfx.stderr"
    rc=$?
    if [ $rc -eq 0 ] && diff -u "$expected" "$WORK/jit_cudnn$sfx.actual"; then
        echo "ok jit_cudnn$sfx"
    else
        echo "FAIL jit_cudnn$sfx: exit $rc"
        cat "$WORK/jit_cudnn$sfx.stderr"
        fails=$((fails + 1))
    fi
}

# cpu_lines FILE: the lines a CPU run is compared with. The CPU programs also
# run against a CUDA package (the backend-asan step of scripts/ml/gpu_run.sh),
# where what FILE says of the CPU package does not hold.
cpu_lines() {
    if [ "$IRON_ML_BACKEND" != cpu ] && ! grep -q '^backend cpu' "$IRON_ML_BACKEND/manifest.txt" 2>/dev/null; then
        sed '/ with the CPU package: /d' "$1" >"$WORK/cpu_lines.out"
        echo "$WORK/cpu_lines.out"
    else
        echo "$1"
    fi
}

# jit_checks DEVICE: TorchScript modules exported from Python (#2815).
# `jit pytorch` runs the archives fixtures/make_jit_fixtures.py wrote with
# PyTorch 2.15.0 and must print what PyTorch printed on DEVICE (the
# recorded lines); `jit checks` the rest of the surface, with a copy of the
# scripted archive whose first record has one changed byte. frontend/jit
# compares a scripted LSTM with torch::jit::load in C++ (run_frontend.sh,
# on the CPU and with --gpu on cuda:0).
jit_checks() {
    build jit "$HERE/jit.iron" || return
    F="$HERE/fixtures"
    if [ "$1" = cuda ]; then
        set -- cuda "$HERE/gpu/jit_pytorch_cuda.out" "$HERE/gpu/jit_cuda.out"
    else
        set -- cpu "$HERE/jit_pytorch.out" "$(cpu_lines "$HERE/jit.out")"
    fi
    d="$WORK/jit-$1"
    mkdir -p "$d"
    # One byte inside the first record (its bytes start at offset 64).
    cp "$F/jit_model_2_15.pt" "$d/damaged.pt"
    byte=$(od -An -tu1 -j70 -N1 "$d/damaged.pt" | tr -d ' ')
    printf "$(printf '\\%03o' $(((byte + 1) % 256)))" | dd of="$d/damaged.pt" bs=1 seek=70 conv=notrunc 2>/dev/null
    for mode in pytorch:"$2" checks:"$3" loops:"$HERE/jit_loops.out"; do
        asan="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}"
        # A list that contains itself is never freed, in C++ neither.
        case "$mode" in loops:*) asan="${asan:+$asan:}detect_leaks=0" ;; esac
        (cd / && OMP_NUM_THREADS=1 ASAN_OPTIONS="$asan" \
            "$WORK/elsewhere/jit" "${mode%%:*}" "$F" "$1" "$d") >"$WORK/jit.actual" 2>"$WORK/jit.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "${mode#*:}" "$WORK/jit.actual"; then
            echo "ok jit ${mode%%:*} $1"
        else
            echo "FAIL jit ${mode%%:*} $1: exit $rc"
            cat "$WORK/jit.stderr"
            fails=$((fails + 1))
        fi
    done
}

# pickle_checks DEVICE: files torch.save wrote in Python, read with
# Ml.pickle_load, and Ml.pickle_save (#2815). `pickle pytorch` must print what
# fixtures/make_pickle_fixtures.py printed with PyTorch 2.15.0 on DEVICE. The
# lines of `pickle checks` on cuda are the CPU's with each tensor on cuda:0,
# without those about the CPU package.
pickle_checks() {
    build pickle "$HERE/pickle.iron" || return
    F="$HERE/fixtures"
    if [ "$1" = cuda ]; then
        sed -e 's/Tensor \([A-Za-z0-9]*\) \[/Tensor \1 device=cuda:0 [/' \
            -e '/ with the CPU package: /d' "$HERE/pickle.out" >"$WORK/pickle_cuda.out"
        set -- cuda "$HERE/gpu/pickle_pytorch_cuda.out" "$WORK/pickle_cuda.out"
    else
        set -- cpu "$HERE/pickle_pytorch.out" "$(cpu_lines "$HERE/pickle.out")"
    fi
    d="$WORK/pickle-$1"
    mkdir -p "$d"
    # One byte inside the first record (its bytes start at offset 64).
    cp "$F/pickle_nested_2_15.pt" "$d/damaged.pt"
    byte=$(od -An -tu1 -j70 -N1 "$d/damaged.pt" | tr -d ' ')
    printf "$(printf '\\%03o' $(((byte + 1) % 256)))" | dd of="$d/damaged.pt" bs=1 seek=70 conv=notrunc 2>/dev/null
    for mode in pytorch:"$2" checks:"$3"; do
        (cd / && OMP_NUM_THREADS=1 ASAN_OPTIONS="${RUN_ASAN_OPTIONS:-${ASAN_OPTIONS:-}}" \
            "$WORK/elsewhere/pickle" "${mode%%:*}" "$F" "$1" "$d") >"$WORK/pickle.actual" 2>"$WORK/pickle.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "${mode#*:}" "$WORK/pickle.actual"; then
            echo "ok pickle ${mode%%:*} $1"
        else
            echo "FAIL pickle ${mode%%:*} $1: exit $rc"
            cat "$WORK/pickle.stderr"
            fails=$((fails + 1))
        fi
    done
}

case "$MODE" in
cpu)
    for name in acceptance shape_error view_lifetime ownership loop element_types data_workers \
                hooks hook_threads node_hooks class_labels new_outputs; do
        build "$name" "$HERE/$name.iron" && check "$name"
    done
    # An archive native C++ wrote against an older package still loads.
    if build archive_fixture "$HERE/archive_fixture.iron"; then
        (cd / && "$WORK/elsewhere/archive_fixture" "$HERE/fixtures/archive_2_15.pt") \
            >"$WORK/archive_fixture.actual" 2>"$WORK/archive_fixture.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "$HERE/archive_fixture.out" "$WORK/archive_fixture.actual"; then
            echo "ok archive_fixture"
        else
            echo "FAIL archive_fixture: exit $rc"
            cat "$WORK/archive_fixture.stderr"
            fails=$((fails + 1))
        fi
    fi
    checkpoint_checks cpu
    checkpoint_match cpu
    param_groups cpu
    tied_checks cpu
    to_dtype_checks cpu
    fault_checks
    # Switches round-trip and fail where LibTorch fails.
    build switches "$HERE/switches.iron" && check switches
    amp_checks cpu
    jit_checks cpu
    pickle_checks cpu
    # Reproducible training and inference (#1449).
    if build repro "$HERE/repro.iron"; then
        # LibTorch's default thread count: two runs, a restart and a fresh
        # inference agree with each other.
        repro_checks cpu 0
        # The golden: the bits of the 20 steps and of the inference, on
        # one thread, with the CPU kernels pinned to AVX2 (ATen's
        # dispatch, MKL's code path and oneDNN's ISA each change the
        # bits). The pins do not make the bits the same on every
        # processor: under them an Intel and an AMD machine each repeat
        # their own bits and differ from each other (#1556). So there is
        # one golden per vendor: repro_cpu.out (GenuineIntel, recorded on
        # a Core i7-13700K) and repro_cpu_amd.out (AuthenticAMD, recorded
        # on GitHub's hosted runners). A golden is expected to change
        # only when the LibTorch version or the bridge ABI's numeric
        # behaviour changes, and such a change goes in the release notes.
        # Checked on x86-64 machines of those vendors with AVX2;
        # elsewhere only the checks above apply. A mismatch prints the
        # processor, since a model of a known vendor that gives other
        # bits is a finding about the pins, not about the bridge.
        vendor=$(sed -n 's/^vendor_id[[:space:]]*: //p' /proc/cpuinfo 2>/dev/null | head -1)
        case "$vendor" in
            GenuineIntel) golden="$HERE/repro_cpu.out" ;;
            AuthenticAMD) golden="$HERE/repro_cpu_amd.out" ;;
            *) golden= ;;
        esac
        if [ "$(uname -m)" = x86_64 ] && [ -n "$golden" ] && grep -qw avx2 /proc/cpuinfo 2>/dev/null; then
            before=$fails
            mkdir -p "$WORK/golden"
            (cd / && env -u CUBLAS_WORKSPACE_CONFIG ATEN_CPU_CAPABILITY=avx2 MKL_CBWR=AVX2,STRICT \
                ONEDNN_MAX_CPU_ISA=AVX2 "$WORK/elsewhere/repro" train "$WORK/golden" cpu 1) \
                >"$WORK/golden.actual" 2>"$WORK/golden.stderr"
            same "repro cpu: golden bits" "$golden" "$WORK/golden.actual"
            # Inference does not depend on the thread count: the golden
            # model in a fresh process, on 1 and on 4 threads.
            for t in 1 4; do
                (cd / && env -u CUBLAS_WORKSPACE_CONFIG ATEN_CPU_CAPABILITY=avx2 MKL_CBWR=AVX2,STRICT \
                    ONEDNN_MAX_CPU_ISA=AVX2 "$WORK/elsewhere/repro" infer "$WORK/golden" cpu $t) \
                    >"$WORK/golden-infer$t.actual" 2>"$WORK/golden.stderr"
                grep '^inference' "$WORK/golden-infer$t.actual" >"$WORK/golden-inf$t"
            done
            grep '^inference' "$golden" >"$WORK/golden-inf"
            same "repro cpu: inference on 1 thread" "$WORK/golden-inf" "$WORK/golden-inf1"
            same "repro cpu: inference on 4 threads" "$WORK/golden-inf" "$WORK/golden-inf4"
            if [ "$fails" -ne "$before" ]; then
                echo "repro cpu: golden $(basename "$golden") on: $(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -1)"
            fi
        else
            echo "ok repro cpu: golden bits skipped (no golden for this processor: $(uname -m) ${vendor:-unknown vendor})"
        fi
    fi
    # `iron run` builds in a temporary directory and runs from there.
    if (cd "$WORK" && "$IRON" run "$HERE/acceptance.iron") >"$WORK/run.actual" 2>"$WORK/run.stderr" &&
       diff -u "$HERE/acceptance.out" "$WORK/run.actual"; then
        echo "ok iron run"
    else
        echo "FAIL iron run"
        cat "$WORK/run.stderr"
        fails=$((fails + 1))
    fi
    # A package whose second file imports ml.
    cp -R "$HERE/project" "$WORK/project"
    rm -rf "$WORK/project/target"
    if (cd "$WORK/project" && "$IRON" build) >"$WORK/project.log" 2>&1; then
        bin=$(find "$WORK/project/target" -type f -name ml_project | head -1)
        cp "$bin" "$WORK/elsewhere/project"
        rm -rf "$WORK/project/target"
        check project
    else
        echo "FAIL project: build"
        cat "$WORK/project.log"
        fails=$((fails + 1))
    fi
    # A panic in a loss closure, with LBFGS's C++ step on the stack, stops
    # the program as any panic does: what was printed is flushed, the
    # message is on standard error, and the exit status is 134 (abort).
    if build closure_panic "$HERE/closure_panic.iron"; then
        (cd / && "$WORK/elsewhere/closure_panic") >"$WORK/closure_panic.actual" \
            2>"$WORK/closure_panic.stderr"
        rc=$?
        if [ $rc -eq 134 ] && diff -u "$HERE/closure_panic.out" "$WORK/closure_panic.actual" &&
           grep -q "the loss closure panics" "$WORK/closure_panic.stderr"; then
            echo "ok closure_panic"
        else
            echo "FAIL closure_panic: exit $rc"
            cat "$WORK/closure_panic.actual" "$WORK/closure_panic.stderr"
            fails=$((fails + 1))
        fi
    fi
    # And in a hook or a custom backward, which LibTorch's autograd engine
    # calls from inside its C++ backward: an assert, a failed run-time
    # check, and a Mutex the thread already holds.
    if build hook_panic "$HERE/hook_panic.iron"; then
        for mode in hook:"the hook panics" function:"the custom backward panics" \
                    check:"index out of bounds" lock:"Mutex lock already held"; do
            check_panic hook_panic "${mode%%:*}" "${mode#*:}"
        done
    fi
    # The same for a panic in a dataset's get on a data loader worker.
    if build data_panic "$HERE/data_panic.iron"; then
        (cd / && "$WORK/elsewhere/data_panic") >"$WORK/data_panic.actual" 2>"$WORK/data_panic.stderr"
        rc=$?
        if [ $rc -eq 134 ] && diff -u "$HERE/data_panic.out" "$WORK/data_panic.actual" &&
           grep -q "the dataset panics" "$WORK/data_panic.stderr"; then
            echo "ok data_panic"
        else
            echo "FAIL data_panic: exit $rc"
            cat "$WORK/data_panic.actual" "$WORK/data_panic.stderr"
            fails=$((fails + 1))
        fi
    fi
    ;;
--asan)
    IRON_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
    export IRON_CFLAGS
    # With leak checking: every program frees every handle and payload.
    # protect_shadow_gap=0: with a CUDA package (IRON_ML_BACKEND names
    # one) the driver maps memory where AddressSanitizer would reserve its
    # shadow gap, CUDA's start fails, and LibTorch's warning about it lands
    # in the output of checkpoint_errors (#2451). It changes nothing with a
    # CPU package.
    RUN_ASAN_OPTIONS=detect_leaks=1:protect_shadow_gap=0
    for name in acceptance shape_error view_lifetime ownership loop element_types data_workers \
                hooks hook_threads node_hooks class_labels new_outputs; do
        build "$name" "$HERE/$name.iron" && check "$name"
    done
    checkpoint_checks cpu
    checkpoint_match cpu
    param_groups cpu
    tied_checks cpu
    to_dtype_checks cpu
    amp_checks cpu
    jit_checks cpu
    pickle_checks cpu
    ;;
--tsan)
    # The Iron side (the loader, its workers and the channels between
    # them) is instrumented; LibTorch is not. A report makes the program
    # exit with 66, which check counts as a failure.
    IRON_CFLAGS="-fsanitize=thread -g"
    export IRON_CFLAGS
    for name in data_workers hook_threads; do
        if build $name "$HERE/$name.iron"; then
            check $name
            if grep -q "ThreadSanitizer" "$WORK/$name.stderr"; then
                echo "FAIL $name: ThreadSanitizer report"
                cat "$WORK/$name.stderr"
                fails=$((fails + 1))
            fi
        fi
    done
    ;;
--big)
    # The zip64 fields of an archive (#2815): sizes and offsets that do not
    # fit 32 bits. Writing and reading are two processes. The bridge's own
    # check of the records reads those fields too, and leaves a file it
    # cannot follow to LibTorch, which checks nothing: one changed byte past
    # 4 GiB, in the big record and then in the small one after it, shows
    # that it followed them.
    if build big_archive "$HERE/big_archive.iron"; then
        big="$WORK/big.pt"
        # change_byte OFFSET: add 1 to a byte of $big.
        change_byte() {
            byte=$(od -An -tu1 -j"$1" -N1 "$big" | tr -d ' ')
            # shellcheck disable=SC2059
            printf "$(printf '\\%03o' $(((byte + 1) % 256)))" | dd of="$big" bs=1 seek="$1" conv=notrunc 2>/dev/null
        }
        (
            cd / || exit 1
            "$WORK/elsewhere/big_archive" write "$big" || echo "write: exit $?"
            "$WORK/elsewhere/big_archive" read "$big" || echo "read: exit $?"
            # Inside the big record, whose bytes start at 192, and below
            # inside those of "after", which start at 4600000320.
            change_byte 4500000000
            "$WORK/elsewhere/big_archive" read "$big" || echo "read: exit $?"
        ) >"$WORK/big_archive.actual" 2>"$WORK/big_archive.stderr"
        rm -f "$big"
        (
            cd / || exit 1
            "$WORK/elsewhere/big_archive" write "$big" >/dev/null || echo "write: exit $?"
            change_byte 4600000325
            "$WORK/elsewhere/big_archive" read "$big" || echo "read: exit $?"
        ) >>"$WORK/big_archive.actual" 2>>"$WORK/big_archive.stderr"
        rm -f "$big"
        if diff -u "$HERE/big_archive.out" "$WORK/big_archive.actual"; then
            echo "ok big_archive"
        else
            echo "FAIL big_archive"
            cat "$WORK/big_archive.stderr"
            fails=$((fails + 1))
        fi
    fi
    ;;
--gpu)
    case "$GPU_SAN" in
    --asan)
        # Every program of the GPU pass under AddressSanitizer with leak
        # checking (#2451). protect_shadow_gap=0 as above: without it CUDA
        # does not start under AddressSanitizer.
        IRON_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
        RUN_ASAN_OPTIONS=detect_leaks=1:protect_shadow_gap=0
        ASAN_OPTIONS=$RUN_ASAN_OPTIONS
        LSAN_OPTIONS="suppressions=$HERE/gpu/lsan_libtorch.supp:print_suppressions=0"
        export IRON_CFLAGS ASAN_OPTIONS LSAN_OPTIONS
        ;;
    --tsan)
        # And under ThreadSanitizer (#2451): the Iron side is instrumented,
        # LibTorch is not. On a CUDA device LibTorch's autograd engine runs
        # backward on its own device thread, which is where hooks, custom
        # functions and the loss closures of the programs run. A report
        # makes a program exit with 66, which fails its check.
        IRON_CFLAGS="-fsanitize=thread -g"
        TSAN_OPTIONS="suppressions=$HERE/gpu/tsan_libtorch.supp:print_suppressions=0"
        export IRON_CFLAGS TSAN_OPTIONS
        ;;
    esac
    # A sanitizer's dlopen searches from the program, not from the library
    # that calls it, so cuDNN's front would not find the rest of cuDNN
    # beside it and the bridge turns cuDNN off (#2811), and libnvrtc would
    # not find its builtins (#2835). LibTorch's directory on the loader's
    # path gives the sanitized programs both.
    gpu_ld_path=${LD_LIBRARY_PATH:-}
    case "$GPU_SAN" in
    --asan|--tsan)
        LD_LIBRARY_PATH="$IRON_ML_BACKEND/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        export LD_LIBRARY_PATH
        ;;
    esac
    build gpu "$HERE/gpu/gpu.iron" || exit 1
    (cd / && "$WORK/elsewhere/gpu") >"$WORK/gpu.actual" 2>"$WORK/gpu.stderr"
    rc=$?
    cat "$WORK/gpu.actual"
    if grep -q "^SKIP" "$WORK/gpu.actual"; then
        echo "ml SKIP: no CUDA device"
        exit 77
    fi
    # Every check prints `true`, nothing prints FAIL, no handle survives.
    # That the GPU is faster than the CPU is a time: the test of the suite
    # only requires that both were measured, and IRON_PERF_ASSERT=1
    # (perf_ml_gpu, CTest label perf-manual) requires `true` (#1825).
    faster="gpu faster than cpu: \(true\|false\)"
    [ "${IRON_PERF_ASSERT:-0}" = 1 ] && faster="gpu faster than cpu: true"
    for want in "gpu sum of squares: 14" "gpu grad: \[2, 4, 6\]" "gpu grad on cuda:0" \
                "matmul allclose(rtol 1e-4, atol 1e-3): true" \
                "backward allclose(rtol 1e-9, atol 1e-9): true" \
                "$faster" \
                "host copy after the gpu owner is dropped: \[1.5, 2.5, 3.5, 4.5\]" \
                "missing device: true" "to missing device: true" \
                "name of missing device: true" "live tensors at exit: 0"; do
        if ! grep -q "$want" "$WORK/gpu.actual"; then
            echo "FAIL gpu: no line '$want'"
            fails=$((fails + 1))
        fi
    done
    if [ -n "${IRON_ML_EXPECT_GPU:-}" ] && ! grep -q "^device 0: .*$IRON_ML_EXPECT_GPU" "$WORK/gpu.actual"; then
        echo "FAIL gpu: device 0 is not '$IRON_ML_EXPECT_GPU'"
        fails=$((fails + 1))
    fi
    if grep -q "FAIL" "$WORK/gpu.actual" || [ $rc -ne 0 ]; then
        echo "FAIL gpu: exit $rc"
        cat "$WORK/gpu.stderr"
        fails=$((fails + 1))
    fi
    # Training, checkpoints across devices and a data loader on the GPU.
    gpu_train_check gpu_train
    # Checkpoints of a model on the GPU that cannot be written or were
    # damaged.
    if [ "$GPU_SAN" = "--tsan" ]; then
        # One of its runs is under a file size limit of 64 blocks, and no
        # program built with ThreadSanitizer starts under one (its runtime
        # stops with a bus error before main). The plain pass and the
        # AddressSanitizer pass run it.
        echo "ok checkpoint_errors cuda (not run under ThreadSanitizer: its runtime does not start under a file size limit)"
    else
        checkpoint_checks cuda
    fi
    checkpoint_match cuda
    param_groups cuda
    tied_checks cuda
    to_dtype_checks cuda
    # Hooks and custom functions on LibTorch's device thread, which the
    # Iron runtime did not start.
    if build gpu_hooks "$HERE/gpu/gpu_hooks.iron"; then
        (cd / && "$WORK/elsewhere/gpu_hooks") >"$WORK/gpu_hooks.actual" 2>"$WORK/gpu_hooks.stderr"
        rc=$?
        cat "$WORK/gpu_hooks.actual"
        for want in "hook gradients on cuda:0 doubled: true" "counter locked by hooks and a task: true" \
                    "custom output on cuda: true" "custom backward on cuda: true" \
                    "hook error on cuda reaches the caller: true"; do
            if ! grep -qF "$want" "$WORK/gpu_hooks.actual"; then
                echo "FAIL gpu_hooks: no line '$want'"
                fails=$((fails + 1))
            fi
        done
        if grep -q "FAIL" "$WORK/gpu_hooks.actual" || [ $rc -ne 0 ]; then
            echo "FAIL gpu_hooks: exit $rc"
            cat "$WORK/gpu_hooks.stderr"
            fails=$((fails + 1))
        fi
    fi
    # Reproducibility on cuda:0 (#1449). The bits depend on the GPU, the
    # driver and the toolkit, so there is no golden: two runs, a restart
    # and a fresh inference agree, and the versions are printed.
    echo "gpu: $(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null | head -1)," \
         "$(sed -n 's/^cuda /cuda runtime /p; s/^libtorch /libtorch /p; s/^cuda-toolkit /toolkit /p' "$IRON_ML_BACKEND/manifest.txt" | tr '\n' ' ')"
    if build repro "$HERE/repro.iron"; then
        repro_checks cuda 0
        # CPU against GPU: the bound docs/ml.md quotes, on the measured
        # numbers (printed).
        repro_checks cpu 1
        (cd / && "$WORK/elsewhere/repro" compare "$WORK/r1-cpu" "$WORK/r1-cuda") \
            >"$WORK/compare.actual" 2>"$WORK/compare.stderr"
        cat "$WORK/compare.actual"
        # Measured on an RTX 4080: 1.2e-7 for one forward pass, 7.7e-3
        # after 20 Adam steps, against values up to 0.68.
        if ! awk '/^forward.*max difference/ { d = $(NF-3); sub(",", "", d); if (d + 0 > 1e-5) bad = 1; n++ }
                  /^20 steps.*max difference/ { d = $(NF-3); sub(",", "", d); if (d + 0 > 5e-2) bad = 1; n++ }
                  END { exit (bad || n != 2) }' "$WORK/compare.actual"; then
            echo "FAIL repro: cpu and cuda:0 differ by more than 1e-5 (forward) or 5e-2 (20 steps)"
            cat "$WORK/compare.stderr"
            fails=$((fails + 1))
        fi
    fi
    # The switches on the GPU, with CUBLAS_WORKSPACE_CONFIG unset: before
    # and after the first CUDA work, the CUDA generator, autocast.
    switches_gpu_check ""
    # The allocator's counters (#2498): a tensor made and dropped, the
    # peaks, the cache given back, and a training loop that holds the same
    # memory at step 100 and at step 10,000.
    if build gpu_memory "$HERE/gpu/gpu_memory.iron"; then
        (cd / && "$WORK/elsewhere/gpu_memory") >"$WORK/gpu_memory.actual" 2>"$WORK/gpu_memory.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "$HERE/gpu/gpu_memory.out" "$WORK/gpu_memory.actual"; then
            echo "ok gpu_memory"
        else
            echo "FAIL gpu_memory: exit $rc"
            cat "$WORK/gpu_memory.stderr"
            fails=$((fails + 1))
        fi
    fi
    # The same counters read on one thread while tasks allocate, the first
    # CUDA tensor of the process among them.
    if build gpu_memory_threads "$HERE/gpu/gpu_memory_threads.iron"; then
        (cd / && "$WORK/elsewhere/gpu_memory_threads") >"$WORK/gpu_memory_threads.actual" 2>"$WORK/gpu_memory_threads.stderr"
        rc=$?
        if [ $rc -eq 0 ] && diff -u "$HERE/gpu/gpu_memory_threads.out" "$WORK/gpu_memory_threads.actual"; then
            echo "ok gpu_memory_threads"
        else
            echo "FAIL gpu_memory_threads: exit $rc"
            cat "$WORK/gpu_memory_threads.stderr"
            fails=$((fails + 1))
        fi
    fi
    amp_checks cuda
    jit_checks cuda
    jit_cudnn_check
    pickle_checks cuda
    node_hooks_cuda
    # Which CUDA operations raise or repeat under deterministic
    # algorithms, the table docs/ml.md gives; each one, and every entry
    # point that would pick cuDNN by its own switch, runs on cuda:0.
    determinism_check ""
    # cuDNN, which the package installs (#2811): every cuDNN path against
    # the CPU, TF32 on and off, Float16 and BFloat16, channels-last,
    # benchmark mode and deterministic repeats.
    if build cudnn "$HERE/gpu/cudnn.iron"; then
        expected_check cudnn "$HERE/gpu/cudnn.out"
    fi
    # The operators whose kernel LibTorch compiles on the device at first
    # use (#2835), with the builtins the package installs: values on
    # cuda:0 that agree with the CPU's. The kernel cache is this run's
    # own and starts empty, so each kernel is compiled here. Under a
    # sanitizer the loader has LibTorch's directory (set above): the
    # sanitizer's dlopen searches from the program, not from libnvrtc,
    # which looks for its builtins beside itself.
    if ! ls "$IRON_ML_BACKEND"/libtorch/lib/libnvrtc-builtins.so* >/dev/null 2>&1; then
        echo "FAIL nvrtc: $IRON_ML_BACKEND holds no libnvrtc-builtins: \`iron ml install\` puts it there, and" \
             "docs/dev/ml-gpu-run.md says how to add it to a package made by hand"
        fails=$((fails + 1))
    elif build nvrtc "$HERE/gpu/nvrtc.iron"; then
        expected_check nvrtc "$HERE/gpu/nvrtc.out"
        if ! ls "$PYTORCH_KERNEL_CACHE_PATH" | grep -q nvrtc; then
            echo "FAIL nvrtc: no kernel was compiled into $PYTORCH_KERNEL_CACHE_PATH"
            fails=$((fails + 1))
        fi
    fi
    # The same package without libnvrtc-builtins, as LibTorch's archive is
    # and as a package installed before #2835 was: the same operators
    # return a short error that names the library and how to install it,
    # and the rest runs. With a kernel cache of its own, empty: a kernel
    # the pass above compiled would run here without the library.
    if nonvrtc_package "$IRON_ML_BACKEND" "$WORK/nonvrtc"; then
        full_package=$IRON_ML_BACKEND
        full_cache=$PYTORCH_KERNEL_CACHE_PATH
        IRON_ML_BACKEND="$WORK/nonvrtc"
        PYTORCH_KERNEL_CACHE_PATH="$WORK/kernels-nonvrtc"
        mkdir -p "$PYTORCH_KERNEL_CACHE_PATH"
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$WORK/nonvrtc/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
        if build nvrtc_absent "$HERE/gpu/nvrtc.iron"; then
            expected_check nvrtc_absent "$HERE/gpu/nvrtc_absent.out"
        fi
        IRON_ML_BACKEND=$full_package
        PYTORCH_KERNEL_CACHE_PATH=$full_cache
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$IRON_ML_BACKEND/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
    fi
    # A panic and a failed run-time check there stop the program as on
    # any thread.
    if build hook_panic "$HERE/hook_panic.iron"; then
        for mode in hook:"the hook panics" function:"the custom backward panics" \
                    check:"index out of bounds"; do
            check_panic hook_panic "cuda ${mode%%:*}" "${mode#*:}"
        done
    fi
    # The same package with cuDNN genuinely missing (#2810): a copy of it
    # without cuDNN's libraries beside libcudnn.so.9, as a package
    # installed without them was. cuDNN's own operators fail instead of
    # ending the process, the rest runs LibTorch's own kernels, and the
    # programs that print the cuDNN state run in this state too.
    if nocudnn_package "$IRON_ML_BACKEND" "$WORK/nocudnn"; then
        full_package=$IRON_ML_BACKEND
        IRON_ML_BACKEND="$WORK/nocudnn"
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$WORK/nocudnn/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
        if build cudnn_absent "$HERE/gpu/cudnn_absent.iron"; then
            expected_check cudnn_absent "$HERE/gpu/cudnn_absent.out"
        fi
        # TorchScript graphs that reach cuDNN past its switch (#2927), and
        # every other check of TorchScript, whose traced module has a
        # convolution.
        jit_cudnn_check _nocudnn
        jit_checks cuda
        switches_gpu_check _nocudnn
        determinism_check _nocudnn
        gpu_train_check gpu_train_nocudnn
        IRON_ML_BACKEND=$full_package
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$IRON_ML_BACKEND/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
    fi
    # And with one of cuDNN's libraries missing, the last one its front
    # loads: the bridge checks every one of them, so cuDNN is off here too
    # and the same lines come out. A bridge that looked for the first
    # library only leaves cuDNN on, and then the backward pass of a
    # convolution fails inside cuDNN ("unable to find an engine").
    if nocudnn_package "$IRON_ML_BACKEND" "$WORK/onepart" libcudnn_engines_precompiled; then
        full_package=$IRON_ML_BACKEND
        IRON_ML_BACKEND="$WORK/onepart"
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$WORK/onepart/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
        if build cudnn_one_part_absent "$HERE/gpu/cudnn_absent.iron"; then
            expected_check cudnn_one_part_absent "$HERE/gpu/cudnn_absent.out"
        fi
        jit_cudnn_check _onepart
        IRON_ML_BACKEND=$full_package
        if [ -n "$GPU_SAN" ]; then
            LD_LIBRARY_PATH="$IRON_ML_BACKEND/libtorch/lib${gpu_ld_path:+:$gpu_ld_path}"
        fi
    fi
    ;;
*)
    echo "usage: run_ml_tests.sh IRON SRC_DIR [--asan|--tsan|--big|--gpu [--asan|--tsan]]" >&2
    exit 2
    ;;
esac

if [ $fails -ne 0 ]; then
    echo "ml FAIL: $fails"
    exit 1
fi
echo "ml OK ($MODE${GPU_SAN:+ $GPU_SAN})"
