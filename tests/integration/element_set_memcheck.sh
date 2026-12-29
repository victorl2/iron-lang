#!/usr/bin/env bash
# `set(i, v)` and `set_unchecked(i, v)` on an array of fixed size and a
# bounded vector replace the element as `xs[i] = v` does (#2373), and the
# pins that stop `xs[i] = v` stop them too.
#
#   element_set/stopped_receiver_*.iron   the element replaced is an
#       interface value whose method is running: the receiver pin stops
#       the program after "before".
#   element_set/stopped_optional_*.iron   the element left null is the
#       value a `var` argument of a running call lies in: the pin of the
#       optional stops the program after "before".
#   Each in the unchecked build, the release build and with
#   --borrow-check=strict (where the checker may reject the change with
#   E0377 instead), without a memory error.
#   element_set/kept_*.iron   what goes on running: the expected output,
#       no memory error and no leak, in the default and the release build.
#
# Usage: element_set_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "element_set_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
RECEIVER='an interface value was replaced while one of its methods is running'
OPTIONAL='a value was set to null while a call that changes it is running'
dir="${TESTS}/integration/element_set"

stopped=0
rejected=0
for f in "${dir}"/stopped_*.iron; do
    name="$(basename "${f}" .iron)"
    want="${RECEIVER}"
    case "${name}" in stopped_optional_*) want="${OPTIONAL}" ;; esac
    for flag in "" "--release" "--borrow-check=strict"; do
        if ! (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1); then
            if [ "${flag}" = "--borrow-check=strict" ] &&
               grep -qE 'error\[E0377\]' "${work}/${name}.log"; then
                rejected=$((rejected + 1))
                continue
            fi
            cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"
        fi
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 134 ] && grep -q "${want}" "${work}/${name}.vg" &&
          ! grep -qE '^==[0-9]+== (Invalid|Conditional|Use of|Mismatched)' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin (${flag:-default}, exit ${rc}): ${f}"; }
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    stopped=$((stopped + 1))
done
[ "${stopped}" -ge 8 ] || fail "only ${stopped} stopped fixtures found"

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
[ "${kept}" -ge 4 ] || fail "only ${kept} kept fixtures found"

echo "element_set_memcheck OK (${stopped} stopped, ${rejected} of them rejected with the checker on, ${kept} kept)"
