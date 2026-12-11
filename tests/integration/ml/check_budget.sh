#!/bin/sh
# check_budget.sh IRONC SRC_DIR MAX_MILLIONS -- `ironc check` on each
# program below, which import ml, executes at most MAX_MILLIONS million
# instructions (callgrind). check_only.iron took 3,170 million (Debug)
# when the whole generated operator file was checked, and about 410
# million with the operators pruned to those the program names (#1250).
# The frontend programs cover the hand-written files pruned the same way
# (ml_serialize.iron, ml_autograd.iron, ml_nn.iron). Skipped (exit 77) without
# valgrind.
#
# The numbers are for the default build (no CMAKE_BUILD_TYPE, as CI and
# the full suite configure it); a Release ironc executes about half as many.
# one_layer.iron, which uses one layer, guards any program using a layer:
# keeping a used interface keeps all of its implementors (ml_prune.c), and
# this measures what that costs. one_optimizer.iron, one layer trained by
# Adam, guards any program that trains (350 million). frontend/nn.iron,
# frontend/layers.iron and frontend/optim.iron exercise most of the layers
# or optimizers on purpose, against native C++, and have 500 million. Every
# other program has MAX_MILLIONS.
#
# The guards and the 500 million are ceilings, to be lowered when the
# per-function overhead of a check (#1385) is fixed. Measured when they
# were set: one_layer 280, one_optimizer 306, nn 412, layers 473, optim
# 445 million.
set -u
IRONC=$1
SRC=$2
MAX=$3
command -v valgrind >/dev/null 2>&1 || { echo "check_budget SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-budget-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 1
status=0
for prog in check_only.iron one_layer.iron one_optimizer.iron frontend/autograd.iron \
            frontend/serialize.iron frontend/nn.iron frontend/layers.iron frontend/optim.iron; do
    case $prog in
        one_optimizer.iron) budget=350 ;;
        frontend/nn.iron | frontend/layers.iron | frontend/optim.iron) budget=500 ;;
        *) budget=$MAX ;;
    esac
    valgrind --tool=callgrind --callgrind-out-file="$WORK/cg.out" \
        "$IRONC" check "$SRC/tests/integration/ml/$prog" >"$WORK/log" 2>&1
    refs=$(sed -n 's/.*I *refs: *\([0-9,]*\).*/\1/p' "$WORK/log" | tr -d ,)
    if [ -z "$refs" ]; then echo "FAIL: no instruction count for $prog"; cat "$WORK/log"; exit 1; fi
    millions=$((refs / 1000000))
    echo "ironc check $prog: $millions million instructions (budget $budget)"
    if [ "$millions" -gt "$budget" ]; then echo "FAIL: $prog over budget"; status=1; fi
done
[ "$status" -eq 0 ] && echo "check_budget OK"
exit "$status"
