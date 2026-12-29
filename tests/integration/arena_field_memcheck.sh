#!/usr/bin/env bash
# An arena held by an object is destroyed once, with the object (#1872), and
# one with several handles with the last of them (#3168, #3169):
# v4/regressions/arena_field_owner.iron and arena_alloc_order.iron under
# valgrind (and lock_field_assigned.iron: the lock a field held ends when
# the field is assigned, #2317), the expected output, no memory error and no leak, in the default, --no-optimize, --release and
# --borrow-check=on builds.
# Usage: arena_field_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
DIR="$2/integration/v4/regressions"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "arena_field_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
cd "${work}" || exit 1
for name in arena_field_owner arena_alloc_order lock_field_assigned; do
for flag in "" --no-optimize --release --borrow-check=on; do
    SRC="${DIR}/${name}"
    "${IRONC}" build "${SRC}.iron" ${flag} -o app > build.log 2>&1 ||
        { cat build.log; fail "${name} does not build (${flag:-default})"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect,possible \
        ./app > out 2> vg || { cat vg; fail "${name}: memory error or leak (${flag:-default})"; }
    diff "${SRC}.expected" out || fail "${name}: output differs (${flag:-default})"
done
done
echo "arena_field_memcheck OK"
