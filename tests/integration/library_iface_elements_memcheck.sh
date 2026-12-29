#!/usr/bin/env bash
# An element of a list of interface values read on one side of a library
# boundary while the other side changes or replaces it (#2546), under
# valgrind.
#
# A library and the program that links it are two builds, and each used to
# keep the copy and the hold of a round of a `for` loop, the parking text
# of an assignment and the refresh after a method that changed an element
# where it is only for what its own code did with such a list. A library
# that changed or replaced an element under the program's loop left the
# loop variable and the binding of an arm of a type match on freed memory,
# or on the bytes of another implementor; so did a function of the program
# run by a library's loop. Both builds now treat an interface both know as
# if the other side did all of it.
#
#   library_iface_elements/wares     a library that only changes elements
#   library_iface_elements/walks     a library that only reads them, and
#                                    runs a function of the program
#   library_iface_elements/<library>_*.iron    the programs: kinds of list
#       by readers by changes, written by generate.py, which says what the
#       matrix is. The expected output of each is what the library's source
#       and the program print when built as one program.
#
# Each program is accepted without the checker, and built against the
# library without the checker, with --release, --debug and --no-optimize it
# prints its expected output and runs without a memory error or a leak.
# With the compiler before the change 13 of the 16 that run to the end
# fail: 11 read freed memory, one prints the numbers the round started with
# after a method changed them, and one is stopped where the one-source
# build runs.
#
# Four programs stop, as they do within one build: wares_stops_pop.iron by
# the pin of the loop, and the three *_stops_lent_list*.iron because a
# method writes inside the list of a value that a call on the other side
# of the boundary reads by value (#2384).
# Usage: library_iface_elements_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "library_iface_elements_memcheck SKIPPED (no valgrind)"; exit 0; }
IRON="$(dirname "${IRONC}")/iron"
[ -x "${IRON}" ] || fail "no iron next to ${IRONC}"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
src="${TESTS}/integration/library_iface_elements"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

for lib in wares walks; do
    mkdir -p "${work}/${lib}"
    cp -r "${src}/${lib}/iron.toml" "${src}/${lib}/src" "${work}/${lib}/"
    (cd "${work}/${lib}" && PATH="$(dirname "${UNCHECKED_IRONC}"):${PATH}" "${IRON}" build > build.log 2>&1) ||
        { cat "${work}/${lib}/build.log"; fail "the library does not build: ${lib}"; }
    [ -f "${work}/${lib}/target/${lib}.iron-stub" ] || fail "the library wrote no stub: ${lib}"
done
# Neither library does in its own code what the other side does.
grep -qE '^ *(for|match) ' "${src}/wares/src/lib.iron" && fail "wares reads an element itself"
grep -qE '\] = |\.grow\(|\.pop\(' "${src}/walks/src/lib.iron" && fail "walks changes an element itself"

ran=0
stopped_runs=0
for f in "${src}"/*.iron; do
    name="$(basename "${f}" .iron)"
    lib="${name%%_*}"
    stub="${work}/${lib}/target/${lib}.iron-stub"
    {
        printf '%s\n' "-- @file: \"${lib}.iron-stub\" @line: 1 @lines: $(wc -l < "${stub}" | tr -d ' ')"
        cat "${stub}"
        printf '%s\n' "-- @file: \"${name}.iron\" @line: 1"
        cat "${f}"
    } > "${work}/${name}_package.iron"
    out="$(cd "${work}" && "${IRONC}" check --packed-source "${name}_package.iron" 2>&1)" ||
        { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} --packed-source "${name}_package.iron" \
            -L"${lib}/target" -l"${lib}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        case "${name}" in
        *_stops_*)
            case "${name}" in
            wares_stops_pop)
                stop='list changed while a pointer to one of its elements is in use'
                before='L:name number 1 long enough for the heap\n' ;;
            wares_stops_lent_list)
                stop='a value that is in use was changed'
                before='L:name number 1 long enough for the heap\nL:name number 1 long enough for the heap\nM:name number 2 long enough for the heap 10 3\n' ;;
            walks_stops_lent_list)
                stop='a value that is in use was changed'
                before='L:name number 1 long enough for the heap\n' ;;
            walks_stops_lent_list_by_the_library)
                stop='a value that is in use was changed'
                before='' ;;
            *) fail "a program that stops has no expectation here: ${f}" ;;
            esac
            [ "${rc}" -ne 0 ] && [ "${rc}" -ne 77 ] ||
                { cat "${work}/${name}.vg"; fail "not stopped (${flavor:-default}, exit ${rc}): ${f}"; }
            grep -q "${stop}" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "not stopped with '${stop}' (${flavor:-default}): ${f}"; }
            grep -qE 'Invalid (read|write)' "${work}/${name}.vg" &&
                { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
            printf "${before}" | cmp -s - "${work}/${name}.out" ||
                { cat "${work}/${name}.out"; fail "unexpected output before the stop (${flavor:-default}): ${f}"; }
            stopped_runs=$((stopped_runs + 1))
            continue ;;
        esac
        [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
            { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected" | head -20; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    ran=$((ran + 1))
done
[ "${ran}" -ge 20 ] || fail "only ${ran} programs found"
[ "${stopped_runs}" -eq 16 ] || fail "${stopped_runs} runs of the four programs that stop, 16 expected"

echo "library_iface_elements_memcheck OK (${ran} programs that read an element on one side of a library boundary while the other side changes it: 16 run clean in four builds, 4 stop as within one build)"
