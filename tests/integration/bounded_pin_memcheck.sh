#!/usr/bin/env bash
# An element that leaves its bounded vector, or moves in it, under a call
# that uses it where it is (#2483, #3000). A method that changes its receiver, a `var` parameter and
# a pointer parameter are given the address of the element, which lies in
# the vector. Code the call runs, or a later argument of the call, may
# reach the vector under another name and shorten it, or remove or insert
# an element before. The call pins the element, also while its later
# arguments run, and the operation that takes it out of its slot stops the
# program (iron_runtime.h, iron_bvec_pin, IRON_BVEC_SHIFT_CHECK).
#
#   bounded_pin/stopped_*.iron    the element leaves the vector under the
#       call (pop(), clear(), a pop followed by a push, through a lambda,
#       a function value, a `drop` block, in an array of vectors; an
#       element that is an object, a String, a number): the program stops
#       after printing "before", without a memory error, in the default
#       build, the release build and with --borrow-check=strict (where the
#       checker may reject the call with E0377 instead). Built by the
#       compiler before the fix these read freed memory or the bytes of no
#       element.
#   bounded_pin/stopped_moved_*.iron   the element is still in the vector,
#       in another slot: the callee read the one that took its place.
#   bounded_pin/kept_*.iron       what goes on running: the element stays
#       in the vector, with its value or with another one. The expected
#       output, no memory error and no leak, in the default and the
#       release build.
#   bounded_pin/cost.iron         a function named quiet_* has no pin in
#       the generated C (its callee shortens no vector, or the vector is a
#       local nothing else reaches), a function named pinned_* has one.
# Usage: bounded_pin_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "bounded_pin_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
MESSAGE='an element left its bounded vector while a call that uses it is running'
MOVED_MESSAGE='an element moved in its bounded vector while a call that uses it is running'
dir="${TESTS}/integration/bounded_pin"

stopped=0
rejected=0
for f in "${dir}"/stopped_*.iron; do
    name="$(basename "${f}" .iron)"
    want="${MESSAGE}"
    case "${name}" in stopped_moved_*) want="${MOVED_MESSAGE}" ;; esac
    for flag in "" "--release" "--borrow-check=strict"; do
        if ! (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1); then
            # Where the borrow checker runs it may see the change and
            # reject the call (E0377, E0380 for a task): that is the
            # better answer.
            if [ "${flag}" = "--borrow-check=strict" ] &&
               grep -qE 'error\[E03(77|80)\]' "${work}/${name}.log"; then
                rejected=$((rejected + 1))
                continue
            fi
            cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"
        fi
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 134 ] && grep -q "${want}" "${work}/${name}.vg" &&
          ! grep -qE '^==[0-9]+== ' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin of the element (${flag:-default}, exit ${rc}): ${f}"; }
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    stopped=$((stopped + 1))
done
[ "${stopped}" -ge 21 ] || fail "only ${stopped} stopped fixtures found"

kept=0
for f in "${dir}"/kept_*.iron; do
    name="$(basename "${f}" .iron)"
    for flag in "" "--release"; do
        (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite,indirect \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg" ||
            { cat "${work}/${name}.vg"; fail "memory error, leak or stop (${flag:-default}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs (${flag:-default}): ${f}"; }
    done
    kept=$((kept + 1))
done
[ "${kept}" -ge 1 ] || fail "no kept fixtures found"

cost="${dir}/cost.iron"
(cd "${work}" && cp "${cost}" cost.iron && "${IRONC}" build cost.iron --emit-c > cost.log 2>&1) ||
    { cat "${work}/cost.log"; fail "does not build: ${cost}"; }
body() {   # the C function of the program whose name ends in $1
    awk -v f="$1" '$0 ~ ("^[A-Za-z_][A-Za-z0-9_ *]* Iron_([a-z0-9]+_)?" f "\\(.*\\) \\{$") { on = 1 } on { print } on && /^}/ { exit }' \
        "${work}/.iron-build/cost.c"
}
quiet=0
for fn in $(grep -oE 'func quiet_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    if grep -q 'iron_bvec_pin(' <<< "${b}"; then echo "${b}"; fail "${fn} pins an element that nothing can take out of its vector"; fi
    quiet=$((quiet + 1))
done
pinned=0
for fn in $(grep -oE 'func pinned_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    grep -q 'iron_bvec_pin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not pin the element"; }
    grep -q 'iron_opt_unpin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not end the pin"; }
    pinned=$((pinned + 1))
done
[ "${quiet}" -ge 7 ] && [ "${pinned}" -ge 4 ] || fail "cost.iron: ${quiet} quiet and ${pinned} pinned functions"

echo "bounded_pin_memcheck OK (${stopped} stopped, ${rejected} of them rejected with the checker on, ${kept} kept, ${quiet} quiet, ${pinned} pinned)"
