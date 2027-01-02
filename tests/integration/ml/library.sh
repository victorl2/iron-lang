#!/bin/sh
# library.sh IRON IRONC SRC_DIR -- a package of `type = "lib"` imports ml
# (#4206): `iron check` and `iron build` both accept it, and a program that
# imports ml as well links it through its stub and runs. Without a backend
# package only the check is made, and the test is skipped (exit 77).
set -u
IRON=$1
IRONC=$2
HERE="$3/tests/integration/ml"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-library-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
IRON_OFFLINE=1
IRON_ML_BACKEND=${IRON_ML_BACKEND:-cpu}
export IRON_OFFLINE IRON_ML_BACKEND
mkdir -p "$WORK/lib/src"
cd "$WORK/lib" || exit 1
printf '[package]\nname = "tl"\nversion = "0.1.0"\ntype = "lib"\n' > iron.toml
cp "$HERE/library/lib.iron" src/lib.iron

fail() { echo "FAIL: $1"; cat "$WORK/log"; exit 1; }

"$IRON" check >"$WORK/log" 2>&1 || fail "iron check refuses the library"
if ! "$IRON" build >"$WORK/log" 2>&1; then
    if grep -q "needs the ml backend package" "$WORK/log"; then
        echo "ml SKIP: no ml backend package"
        exit 77
    fi
    fail "iron build refuses the library that iron check accepts"
fi
grep -qx "import ml" target/tl.iron-stub || { cp target/tl.iron-stub "$WORK/log"; fail "the stub does not import ml"; }

packed() {
    echo "-- @file: \"$1\" @line: 1 @lines: $(wc -l < "$2" | tr -d ' ')"
    cat "$2"
}
{ packed tl.iron-stub target/tl.iron-stub; packed src/main.iron "$HERE/library/main.iron"; } > "$WORK/package.iron"
for mode in on off; do
    "$IRONC" build "--borrow-check=$mode" --packed-source "$WORK/package.iron" -Ltarget -ltl -o "$WORK/app" \
        >"$WORK/log" 2>&1 || fail "the program does not build ($mode)"
    (cd / && "$WORK/app") >"$WORK/log" 2>&1 || fail "the program does not run ($mode)"
    diff -u "$HERE/library/main.out" "$WORK/log" || fail "the program prints something else ($mode)"
done
echo "ml_library OK"
