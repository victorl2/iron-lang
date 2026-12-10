#!/bin/sh
# check_inventory.sh -- the generated ml operator layer is up to date (#1100).
#
#   check_inventory.sh SRC_DIR            regenerate in memory: no diff with
#                                         the checked-in sources
#   check_inventory.sh SRC_DIR --pin      also: the inventory lists exactly
#                                         the overloads of the installed
#                                         backend package's LibTorch
#
# Exit 77 (skipped) without python3, or for --pin without a CPU backend
# package (IRON_ML_BACKEND as a directory, else ~/.iron/ml).
set -u
SRC=$1
MODE=${2:-}
if ! command -v python3 >/dev/null 2>&1; then
    echo "ml_ops SKIP: no python3"
    exit 77
fi
if [ "$MODE" = "--pin" ]; then
    ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$SRC/src/stdlib/iron_ml_abi.h")
    case "${IRON_ML_BACKEND:-}" in
        */*) root=$IRON_ML_BACKEND ;;
        *)
            root=
            for d in "${HOME:-/nonexistent}"/.iron/ml/libtorch-*-"${IRON_ML_BACKEND:-cpu}"-abi"$ABI"; do
                [ -f "$d/manifest.txt" ] && root=$d
            done ;;
    esac
    reg="$root/libtorch/include/ATen/RegistrationDeclarations.h"
    if [ -z "$root" ] || [ ! -f "$reg" ]; then
        echo "ml_ops SKIP: no backend package with $reg"
        exit 77
    fi
    exec python3 "$SRC/src/ml/gen/ml_ops.py" check --registrations "$reg"
fi
exec python3 "$SRC/src/ml/gen/ml_ops.py" check
