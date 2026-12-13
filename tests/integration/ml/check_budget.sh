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
# Adam, guards any program that trains. one_loader.iron, a data loader
# with workers over a tensor dataset, guards any program that loads data,
# and one_function.iron, a hook and a custom function, any program that
# uses them, both within MAX_MILLIONS. frontend/nn.iron,
# frontend/layers.iron and frontend/optim.iron exercise most of the layers
# or optimizers on purpose, against native C++. Each of these has a budget
# of its own, about 10% above what it took once interface default bodies
# were copied as AST clones instead of printed and reparsed (#1385):
# one_layer 270, one_optimizer 296, nn 402, layers 465, optim 436 million
# (280, 306, 414, 475 and 445 before); layers keeps the 500 it had.
# optim had drifted to 480.9 of its 480 and failed when a change moved the
# strings of the binary, which changes what strcmp costs (#1603). The
# check for a field private to the standard library read every declaration
# at every field access; asked only where it can matter, the programs take
# one_layer 232, one_optimizer 262, nn 400, layers 452, optim 446, data 284.
# The budgets stay as they were.
# Every other program has MAX_MILLIONS.
set -u
IRONC=$1
SRC=$2
MAX=$3
command -v valgrind >/dev/null 2>&1 || { echo "check_budget SKIP: no valgrind"; exit 77; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-budget-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 1
status=0
for prog in check_only.iron one_layer.iron one_optimizer.iron one_loader.iron one_function.iron \
            frontend/autograd.iron frontend/serialize.iron frontend/nn.iron frontend/layers.iron \
            frontend/optim.iron frontend/data.iron frontend/function.iron; do
    case $prog in
        one_layer.iron) budget=297 ;;
        one_optimizer.iron) budget=326 ;;
        frontend/nn.iron) budget=442 ;;
        frontend/layers.iron) budget=500 ;;
        frontend/optim.iron) budget=480 ;;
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
