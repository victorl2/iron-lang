#!/usr/bin/env bash
# A generic object that keeps the value it is given (#2869), under valgrind.
# `Box[T](t)` with T a list, or an instance of a generic object that holds
# a box, kept the caller's value as well: both owners freed it. The box is
# now held to the rule of `self.f = t` (E0328, E0286; the rejected shapes
# are tests/compile_fail/box_store_shapes*.iron). This runs the shapes that
# are accepted, so the release glue of the neighbouring instances is
# checked too.
#   generic_owner/{box,opt,list,field}.iron  one owner each: a `Box[T]`, a
#       `T?`, a `[T]` and a field of type T, instantiated with a list, a
#       String, an object with a `drop` block, another instance of a
#       generic object and an interface value. Every mode accepts each.
#       Built without the checker and with --release, each prints its
#       expected output (one drop per value) and runs without a memory
#       error or a leak.
# Usage: generic_owner_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "generic_owner_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

count=0
for f in "${TESTS}"/integration/generic_owner/*.iron; do
    name="$(basename "${f}" .iron)"
    for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" ||
            { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    count=$((count + 1))
done
[ "${count}" -ge 4 ] || fail "only ${count} fixtures found"
echo "generic_owner_memcheck OK (${count} programs)"
