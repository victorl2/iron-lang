#!/bin/sh
# check_without_backend.sh IRONC IRON SRC_DIR -- `import ml` needs no
# LibTorch to check (issue #1100); building against a package directory
# that holds none stops with a diagnostic that names the package and how
# to install one (a directory is never installed into).
set -u
IRONC=$1
IRON=$2
HERE="$3/tests/integration/ml"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron-ml-check-XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0
fail() { echo "FAIL $*"; fails=$((fails + 1)); }

IRON_ML_BACKEND="$WORK/no-backend-here"
export IRON_ML_BACKEND

for f in check_only acceptance shape_error view_lifetime ownership loop element_types gpu/gpu parity/parity gpu/gpu_hooks one_function \
         hooks hook_threads hook_panic frontend/function; do
    "$IRONC" check "$HERE/$f.iron" >"$WORK/check.log" 2>&1 || { fail "check $f"; cat "$WORK/check.log"; }
done
cp -R "$HERE/project" "$WORK/project"
(cd "$WORK/project" && "$IRON" check) >"$WORK/pcheck.log" 2>&1 || { fail "check project"; cat "$WORK/pcheck.log"; }

if "$IRON" build "$HERE/acceptance.iron" -o "$WORK/acc" >"$WORK/build.log" 2>&1; then
    fail "build succeeded without a backend"
fi
for want in "needs the ml backend package" "LibTorch" "bridge ABI" "$WORK/no-backend-here" \
            "iron ml install" "iron check"; do
    grep -qF "$want" "$WORK/build.log" || fail "build diagnostic lacks '$want'"
done
[ -e "$WORK/acc" ] && fail "an executable was written"
cat "$WORK/build.log"

IRON_ML_BACKEND=no-such-flavor
if "$IRON" build "$HERE/acceptance.iron" -o "$WORK/acc" >"$WORK/flavor.log" 2>&1 ||
   ! grep -q "neither a directory nor a flavor" "$WORK/flavor.log"; then
    fail "unknown flavor"
    cat "$WORK/flavor.log"
fi

# An MlAutogradContext is nocopy: it cannot be returned or captured by a
# closure that outlives the call it was lent to.
for f in context_returned context_captured; do
    if "$IRONC" check "$HERE/fail/$f.iron" >"$WORK/fail.log" 2>&1 ||
       ! grep -q "E0286" "$WORK/fail.log"; then
        fail "fail/$f is not E0286"
        cat "$WORK/fail.log"
    fi
done

[ $fails -eq 0 ] && echo "ml_check OK" || { echo "ml_check FAIL: $fails"; exit 1; }
