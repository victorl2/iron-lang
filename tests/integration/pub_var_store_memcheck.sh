#!/usr/bin/env bash
# A `pub var` field given a new value (#2880), under valgrind.
#
# A write of a `pub var` field went through the setter the field is given:
# the setter was lent the value, kept a copy of it, and the caller dropped
# what it passed. A value that cannot be copied (a nocopy object, or one
# with a nocopy part) was dropped right after it was stored and again with
# the field. Such a write is now a store in place, as for a field without
# `pub`: the old value is dropped once and the new one is kept.
#
#   pub_var_store/*.iron          one-file programs: the field replaced from
#       a constructor, a local, a call's result and a parameter, by a method,
#       by the program and by a function; fields that hold a nocopy part; a
#       compound assignment through a receiver with an effect
#   pub_var_store/accessor_*.iron one-file programs that call the getter and
#       the setter of a list field: the getter returns a copy of the list
#   pub_var_store/keeper          a library whose methods replace such a field
#   pub_var_store/keeper_*.iron   programs that link it and replace it too
#   pub_var_store/rejected_keeper.iron  calls of the accessors of the
#       library's nocopy field: E0286 on each marked line and nothing else
#
# Each one-file program is accepted without the checker, and in the default
# and --release builds prints its expected output and runs without a memory
# error or a leak. With `pub` taken off every field it prints the same (the
# accessor_* programs have no such twin: without `pub` there is no
# accessor). Each
# program of the library is built against the library in the default and
# --release builds, prints what the library's source and the program print
# when built as one program, and runs clean.
# With the compiler before the change every program but compound_receiver
# and accessor_list drops a token twice, accessor_list frees a list twice
# and rejected_keeper is accepted.
# Usage: pub_var_store_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "pub_var_store_memcheck SKIPPED (no valgrind)"; exit 0; }
IRON="$(dirname "${IRONC}")/iron"
[ -x "${IRON}" ] || fail "no iron next to ${IRONC}"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
src="${TESTS}/integration/pub_var_store"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

# run NAME BIN: valgrind, expected output in ${work}/NAME.want
run() {
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "$2" > "${work}/$1.out" 2> "${work}/$1.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/$1.vg" ] ||
        { cat "${work}/$1.vg"; fail "memory error or failure at run time (exit ${rc}): $1"; }
    cmp -s "${work}/$1.out" "${work}/$1.want" ||
        { diff "${work}/$1.out" "${work}/$1.want" | head -20; fail "unexpected output: $1"; }
}

single=0
for f in "${src}"/*.iron; do
    name="$(basename "${f}" .iron)"
    case "${name}" in keeper_*|rejected_*) continue ;; esac
    variants="${name} ${name}_private"
    case "${name}" in accessor_*) variants="${name}" ;; esac
    cp "${f}" "${work}/${name}.iron"
    sed 's/^\( *\)pub var /\1var /' "${f}" > "${work}/${name}_private.iron"
    grep -q '^ *pub var' "${work}/${name}_private.iron" && fail "a pub var field is left: ${name}_private"
    cp "${f%.iron}.expected" "${work}/${name}.want"
    cp "${f%.iron}.expected" "${work}/${name}_private.want"
    out="$(cd "${work}" && "${IRONC}" check "${name}.iron" 2>&1)" ||
        { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release"; do
        for v in ${variants}; do
            (cd "${work}" && "${IRONC}" build ${flavor} "${v}.iron" -o "${v}.bin" > "${v}.log" 2>&1) ||
                { cat "${work}/${v}.log"; fail "does not build (${flavor:-default}): ${v}"; }
            run "${v}" "${work}/${v}.bin"
        done
    done
    single=$((single + 1))
done
[ "${single}" -ge 5 ] || fail "only ${single} one-file programs found"

mkdir -p "${work}/keeper"
cp -r "${src}/keeper/iron.toml" "${src}/keeper/src" "${work}/keeper/"
(cd "${work}/keeper" && PATH="$(dirname "${UNCHECKED_IRONC}"):${PATH}" "${IRON}" build > build.log 2>&1) ||
    { cat "${work}/keeper/build.log"; fail "the library does not build"; }
stub="${work}/keeper/target/keeper.iron-stub"
[ -f "${stub}" ] || fail "the library wrote no stub"
linked=0
for f in "${src}"/keeper_*.iron; do
    name="$(basename "${f}" .iron)"
    # One program: the library's source and the program.
    cat "${src}/keeper/src/lib.iron" "${f}" > "${work}/${name}_one.iron"
    (cd "${work}" && "${IRONC}" build "${name}_one.iron" -o "${name}_one.bin" > "${name}_one.log" 2>&1) ||
        { cat "${work}/${name}_one.log"; fail "does not build as one program: ${f}"; }
    "${work}/${name}_one.bin" > "${work}/${name}.want" || fail "fails as one program: ${f}"
    cmp -s "${work}/${name}.want" "${f%.iron}.expected" ||
        { diff "${work}/${name}.want" "${f%.iron}.expected" | head -20; fail "one program prints other than expected: ${f}"; }
    {
        printf '%s\n' "-- @file: \"keeper.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
        cat "${stub}"
        printf '%s\n' "-- @file: \"${name}.iron\" @line: 1"
        cat "${f}"
    } > "${work}/${name}_package.iron"
    out="$(cd "${work}" && "${IRONC}" check --packed-source "${name}_package.iron" 2>&1)" ||
        { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release"; do
        (cd "${work}" && "${IRONC}" build ${flavor} --packed-source "${name}_package.iron" \
            -Lkeeper/target -lkeeper -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        run "${name}" "${work}/${name}.bin"
    done
    linked=$((linked + 1))
done
[ "${linked}" -ge 1 ] || fail "no program of the library found"

# The accessors of the library's nocopy field, called by a program.
f="${src}/rejected_keeper.iron"
{
    printf '%s\n' "-- @file: \"keeper.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
    cat "${stub}"
    printf '%s\n' "-- @file: \"rejected_keeper.iron\" @line: 1"
    cat "${f}"
} > "${work}/rejected_keeper_package.iron"
want="$(grep -n '// E0286' "${f}" | cut -d: -f1 | paste -sd' ' -)"
[ -n "${want}" ] || fail "no marked line was read: ${f}"
for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
    out="$(cd "${work}" && "${IRONC}" check ${mode} --packed-source rejected_keeper_package.iron 2>&1)"
    rc=$?
    [ "${rc}" -eq 1 ] || { echo "${out}"; fail "rejected_keeper ${mode:-default}: exit ${rc}, want 1"; }
    other="$(printf '%s\n' "${out}" | grep '^error' | grep -vc '^error\[E0286\]')"
    got="$(printf '%s\n' "${out}" | grep -A1 '^error\[E0286\]' \
           | sed -n 's/.*rejected_keeper.iron:\([0-9]*\):.*/\1/p' | sort -n | paste -sd' ' -)"
    instub="$(printf '%s\n' "${out}" | grep -A1 '^error\[E0286\]' | grep -c 'keeper.iron-stub:')"
    [ "${other}" -eq 0 ] && [ "${got}" = "${want}" ] && [ "${instub}" -eq 2 ] ||
        { echo "${out}"; fail "rejected_keeper ${mode:-default}: E0286 on lines [${got}], want [${want}], ${instub} on the stub's accessors, want 2, ${other} other errors"; }
done

echo "pub_var_store_memcheck OK (${single} one-file programs with and without pub, ${linked} linked to a library, default and release builds under valgrind; the accessors of the library's nocopy field rejected)"
