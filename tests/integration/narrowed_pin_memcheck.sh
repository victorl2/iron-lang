#!/usr/bin/env bash
# An interface value replaced under a call that uses its implementor where
# it is (#2849). A place of interface type keeps its implementor in its own
# bytes. Where an `is` test narrowed the place, a method that changes its
# receiver, a `var` parameter and a pointer parameter are given an address
# in the implementor. Code the call runs may reach the place under another
# name and replace the value. The call pins the interface value and what
# replaces it stops the program (iron_runtime.h, iron_narrow_pin).
#
#   narrowed_pin/stopped_*.iron   the place is given another implementor
#       (or null, or the same implementor again) under the call: the forms
#       of the issue. The program stops after printing "before", without a
#       memory error, in the unchecked build and the release build, and is
#       refused with --borrow-check=strict (#3447). Built by the compiler
#       before the fix of #2849 these read the bytes of the other
#       implementor as their own type.
#   narrowed_pin/kept_*.iron      what goes on running: the callee changes
#       the implementor where it is, or another place, and the place is
#       replaced once the call has returned. The expected output, no
#       memory error and no leak, in the default and the release build.
#   narrowed_pin/cost.iron        a function named quiet_* has no pin in
#       the generated C (its callee replaces no interface value and
#       releases nothing, or the place is a local nothing else reaches), a
#       function named pinned_* has one.
# Usage: narrowed_pin_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "narrowed_pin_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
MESSAGE='an interface value was replaced while a call that uses its implementor is running'
dir="${TESTS}/integration/narrowed_pin"

stopped=0
rejected=0
for f in "${dir}"/stopped_*.iron; do
    name="$(basename "${f}" .iron)"
    want="${MESSAGE}"
    for flag in "" "--release" "--borrow-check=strict"; do
        if ! (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1); then
            # Strict sees the change and rejects the call (E0377), or says
            # that nothing shows it cannot happen (E0381, #3447).
            if [ "${flag}" = "--borrow-check=strict" ] &&
               grep -qE 'error\[E03(77|81)\]' "${work}/${name}.log"; then
                rejected=$((rejected + 1))
                continue
            fi
            cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"
        fi
        [ "${flag}" != "--borrow-check=strict" ] || fail "strict accepts a program that stops: ${f}"
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 134 ] && grep -q "${want}" "${work}/${name}.vg" &&
          ! grep -qE '^==[0-9]+== ' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin of the interface value (${flag:-default}, exit ${rc}): ${f}"; }
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    stopped=$((stopped + 1))
done
[ "${stopped}" -ge 10 ] || fail "only ${stopped} stopped fixtures found"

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
[ "${kept}" -ge 2 ] || fail "no kept fixtures found"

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
    if grep -q 'iron_narrow_pin(' <<< "${b}"; then echo "${b}"; fail "${fn} pins an interface value that nothing can replace"; fi
    quiet=$((quiet + 1))
done
pinned=0
for fn in $(grep -oE 'func pinned_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    grep -q 'iron_narrow_pin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not pin the interface value"; }
    grep -q 'iron_narrow_unpin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not end the pin"; }
    pinned=$((pinned + 1))
done
[ "${quiet}" -ge 6 ] && [ "${pinned}" -ge 3 ] || fail "cost.iron: ${quiet} quiet and ${pinned} pinned functions"

echo "narrowed_pin_memcheck OK (${stopped} stopped, ${rejected} of them rejected under strict, ${kept} kept, ${quiet} quiet, ${pinned} pinned)"
