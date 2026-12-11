#!/bin/sh
# check_frontend_inventory.sh -- src/ml/frontend_inventory.tsv is true (#1100).
#
#   check_frontend_inventory.sh SRC_DIR          against the standard library
#                                                and the tests
#   check_frontend_inventory.sh SRC_DIR --pin    also against the installed
#                                                backend package's headers
#
# Exit 77 (skipped) without python3, or for --pin without a CPU backend
# package (IRON_ML_BACKEND as a directory, else ~/.iron/ml).
set -u
SRC=$1
MODE=${2:-}
if ! command -v python3 >/dev/null 2>&1; then
    echo "frontend_inventory SKIP: no python3"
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
    inc="$root/libtorch/include"
    if [ -z "$root" ] || [ ! -d "$inc/torch/csrc/api/include/torch/nn/modules" ]; then
        echo "frontend_inventory SKIP: no backend package with $inc"
        exit 77
    fi
    exec python3 "$SRC/tests/integration/ml/check_frontend_inventory.py" "$SRC" --headers "$inc"
fi
exec python3 "$SRC/tests/integration/ml/check_frontend_inventory.py" "$SRC"
