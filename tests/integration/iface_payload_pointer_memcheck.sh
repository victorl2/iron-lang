#!/usr/bin/env bash
# A pointer a method makes into the payload of an interface value (#2105),
# under valgrind. tests/integration/iface_payload_pointer/*.iron:
#   stops_*     the pointer is read after the place it was made into took
#       another value (by a direct assignment, a closure, a function handed
#       the place as `var`, a function that assigns the global, the
#       assignment of the object or the reversal of the array the value is
#       in, a concrete object written into the place, take()), or after the
#       storage of the place ended (its block, the free of its heap
#       object). The program prints its .expected lines, stops at the read
#       with the message in its .stops file and reads no invalid memory.
#       Before, the read gave the new value as the old type: three integers
#       as a list header, a field of another object.
#   runs_*      the pointer is good where it is read: nothing replaced the
#       place, or another place was written, or the pointer was made again.
#       The program prints its .expected lines, runs clean and leaks nothing.
#   receiver_*  a method is running on an interface value when a function
#       it calls replaces the value by a write the receiver check did not
#       see (a concrete object written into the place, the object or the
#       array the value is in replaced or reversed): the program stops at
#       the write with the message in its .stops file. Before, the method
#       went on and read the new value as its own type.
#   *_row_*     the value is an element of a list of interface values whose
#       first field keeps an interface value (#2316). The element is known
#       by its slot in its implementor's array, where that field is too: a
#       method that replaces the field, or the object it is in, runs, and a
#       pointer made into the element stays good; the element assigned
#       another object stops the method that runs on it and the read of the
#       pointer. Before, the write of the field stopped the program.
# Each in the unchecked build and with --release, --debug and --no-optimize.
# Usage: iface_payload_pointer_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "iface_payload_pointer_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

stops=0
runs=0
for f in "${TESTS}"/integration/iface_payload_pointer/*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        if [ -f "${f%.iron}.stops" ]; then
            (valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
             echo $? > "${work}/${name}.rc") 2> /dev/null
            rc="$(cat "${work}/${name}.rc")"
            [ "${rc}" -eq 134 ] ||
                { cat "${work}/${name}.out" "${work}/${name}.vg"; fail "not stopped (${flavor:-default}, exit ${rc}): ${f}"; }
            grep -qF "$(cat "${f%.iron}.stops")" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "not the message of ${name}.stops (${flavor:-default}): ${f}"; }
            grep -qE 'Invalid (read|write)|uninitialised' "${work}/${name}.vg" &&
                { cat "${work}/${name}.vg"; fail "invalid access at run time (${flavor:-default}): ${f}"; }
        else
            valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
                "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
            rc=$?
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
        fi
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
    done
    if [ -f "${f%.iron}.stops" ]; then stops=$((stops + 1)); else runs=$((runs + 1)); fi
done
[ "${stops}" -ge 27 ] || fail "only ${stops} programs that stop found"
[ "${runs}" -ge 14 ] || fail "only ${runs} programs that run found"

# The generated code asks the runtime for the payload generation where a
# method is dispatched on a place of interface type, and tells it where a
# value that is or holds an interface value is written.
(cd "${work}" && cp "${TESTS}/integration/iface_payload_pointer/stops_field_of_local.iron" shape.iron &&
    "${IRONC}" build --emit-c shape.iron > shape.log 2>&1) ||
    { cat "${work}/shape.log"; fail "does not build: stops_field_of_local.iron"; }
grep -q 'iron_payload_gen(' "${work}/.iron-build/shape.c" ||
    fail "the dispatched call takes no payload generation"
grep -q 'IRON_PAYLOAD_REPLACED(' "${work}/.iron-build/shape.c" ||
    fail "the write of an object that holds an interface value ends no payload generation"
# An element lent by position is pinned, and known to the pointers made
# into it, as a row (#2316).
(cd "${work}" && cp "${TESTS}/integration/iface_payload_pointer/runs_row_pointer_kept.iron" row.iron &&
    "${IRONC}" build --emit-c row.iron > row.log 2>&1) ||
    { cat "${work}/row.log"; fail "does not build: runs_row_pointer_kept.iron"; }
grep -q 'iron_recv_pin_at(' "${work}/.iron-build/row.c" ||
    fail "the receiver pin of a call on an element lent by position is not of the kind of a row"
grep -q 'iron_payload_gen_at(' "${work}/.iron-build/row.c" ||
    fail "the payload generation of an element lent by position is not of the kind of a row"

echo "iface_payload_pointer_memcheck OK (${stops} programs stop at the read or the write, ${runs} run clean, each in four builds)"
