#!/bin/sh
# bridge_sources_test.sh SRC_DIR -- the tree's ml bridge is the one its ABI
# number was recorded for, and scripts/ml/bridge_sources.sh refuses a changed
# bridge under an old number and a package of other sources (#4019). Needs no
# compiler and no backend package.
set -u
SRC=$1
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-sources-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0
sh "$SRC/scripts/ml/bridge_sources.sh" "$SRC" || exit 1

# A copy of the files it reads, to change.
T="$WORK/tree"
mkdir -p "$T/src/ml" "$T/src/stdlib" "$T/scripts/ml"
cp -R "$SRC/src/ml/bridge" "$T/src/ml/bridge"
cp "$SRC/src/ml/build_backend.sh" "$SRC/src/ml/bridge.sources" "$T/src/ml/"
cp "$SRC/src/stdlib/iron_ml_abi.h" "$SRC/src/stdlib/iron_ml_ops_abi.h" "$T/src/stdlib/"
ABI=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$T/src/stdlib/iron_ml_abi.h")
NEXT=$((ABI + 1))

tool() { sh "$SRC/scripts/ml/bridge_sources.sh" "$T" "$@" >"$WORK/out" 2>&1; }
want() {  # want STATUS TEXT LABEL ARGS...: the tool ends with STATUS and says TEXT
    status=$1 text=$2 label=$3
    shift 3
    tool "$@"
    rc=$?
    if [ $rc -ne "$status" ] || ! grep -q -- "$text" "$WORK/out"; then
        echo "FAIL $label: exit $rc, expected $status and '$text'"
        cat "$WORK/out"
        fails=$((fails + 1))
    else
        echo "ok $label"
    fi
}
package() {  # package DIR ABI [DIGEST]
    mkdir -p "$1"
    { echo "iron-ml-backend 1"; echo "bridge-abi $2"; [ -z "${3:-}" ] || echo "bridge-sources $3"; } >"$1/manifest.txt"
}
digest() { sh "$T/src/ml/build_backend.sh" --bridge-digest; }

old=$(digest)
package "$WORK/old" "$ABI" "$old"
want 0 "bridge sources OK" "a package of this tree" --package "$WORK/old"
package "$WORK/unnamed" 27
want 0 "not known" "a package made before the manifest named its sources" --package "$WORK/unnamed"
package "$WORK/late" 28
want 1 "^FAIL" "a later package that names none" --package "$WORK/late"

# The bridge changes and the number does not.
echo "// changed" >>"$T/src/ml/bridge/iron_ml_optim.cpp"
want 1 "is still $ABI" "a changed bridge under the old number"
want 1 "^FAIL" "the package of the old bridge" --package "$WORK/old"
package "$WORK/new" "$ABI" "$(digest)"
want 0 "bridge sources OK" "a package of the changed bridge" --package "$WORK/new"
want 1 "raise the number" "recording it as if the number were new" --record
want 0 "recorded" "saying why an old package will do" --same-abi "only a comment changed"
want 0 "bridge sources OK" "the changed bridge with a reason"
want 0 "bridge sources OK" "the package of the old bridge with a reason" --package "$WORK/old"

# A header of the bridge counts, and the number is raised.
echo "/* changed */" >>"$T/src/stdlib/iron_ml_ops_abi.h"
want 1 "is still $ABI" "a changed header under the old number"
sed "s/^#define IRON_ML_ABI_VERSION .*/#define IRON_ML_ABI_VERSION $NEXT/" "$T/src/stdlib/iron_ml_abi.h" >"$WORK/h" &&
    cp "$WORK/h" "$T/src/stdlib/iron_ml_abi.h"
want 1 "no line for bridge ABI $NEXT" "a new number without its record"
want 0 "recorded" "recording it" --record
want 0 "bridge sources OK" "a new number with its record"
want 1 "^FAIL" "a package of the bridge before it" --package "$WORK/new"

[ $fails -eq 0 ] || exit 1
echo "bridge_sources OK"
