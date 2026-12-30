#!/usr/bin/env bash
# An optional place left null under a call that uses its value where it is
# (#2336). A method that changes its receiver and a `var` parameter are
# given the address of the value: for a place of type `T?` that a null
# check narrowed, an address inside the optional. Code the call runs may
# reach the place under another name and leave it null. The call pins the
# place and the write that leaves it null stops the program
# (iron_runtime.h, IRON_OPT_PIN_CHECK).
#
#   optional_pin/stopped_*.iron   the place is left null under the call (an
#       assignment of null, of the object it is a field of, take(), an
#       element replaced or reversed, an optional it lies in, a write
#       through a handle held in a local, a local the call is given
#       twice or that a pointer names, a task the callee waits for): the
#       program
#       stops after printing "before", without a memory error, in the
#       unchecked build, the release build and with --borrow-check=strict
#       (where the checker may reject the call with E0377 instead).
#       Built by the compiler before the fix these read the bytes of no
#       value (a wrong number, a null handle, a null function value).
#   optional_pin/kept_*.iron      what goes on running: the place given
#       another value, another place left null, a call under a call on the
#       same place, a local of the function's own, a method called on a
#       handle read from the place (kept_handle_receiver). The expected output,
#       no memory error and no leak, in the default and the release build.
#   optional_pin/cost.iron        a function named quiet_* has no pin in
#       the generated C (its callee leaves no place null, or the place is
#       a local nothing else reaches), a function named pinned_* has one.
#   optional_pin/nothing_pinned.iron  in a program without pins the check
#       after a write is nothing, and it is there in cost.iron, which has
#       pins; a native of the library is handed no generations.
# Usage: optional_pin_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "optional_pin_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0
MESSAGE='a value was set to null while a call that changes it is running'
dir="${TESTS}/integration/optional_pin"

stopped=0
rejected=0
for f in "${dir}"/stopped_*.iron; do
    name="$(basename "${f}" .iron)"
    want="${MESSAGE}"
    # The list the object is an element of asks first whether a call has one
    # of its elements where it is (#3153).
    [ "${name}" = "stopped_element_reversed" ] &&
        want='list changed while a pointer to one of its elements is in use'
    for flag in "" "--release" "--borrow-check=strict"; do
        if ! (cd "${work}" && "${IRONC}" build "${f}" ${flag} -o "${name}.bin" > "${name}.log" 2>&1); then
            # Where the borrow checker runs it may see the change and
            # reject the call (E0377), the write a task makes (E0380) or
            # the unchecked pointer (E0374): that is the better answer.
            if [ -n "${flag}" ] && [ "${flag}" != "--release" ] &&
               grep -qE 'error\[(E0374|E0377|E0380)\]' "${work}/${name}.log"; then
                rejected=$((rejected + 1))
                continue
            fi
            cat "${work}/${name}.log"; fail "does not build (${flag:-default}): ${f}"
        fi
        valgrind -q --error-exitcode=77 "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 134 ] && grep -q "${want}" "${work}/${name}.vg" &&
          ! grep -qE '^==[0-9]+== ' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "not stopped by the pin of the place (${flag:-default}, exit ${rc}): ${f}"; }
        [ "$(tail -n 1 "${work}/${name}.out")" = "before" ] ||
            { cat "${work}/${name}.out"; fail "stopped somewhere else (${flag:-default}): ${f}"; }
    done
    stopped=$((stopped + 1))
done
[ "${stopped}" -ge 18 ] || fail "only ${stopped} stopped fixtures found"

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
    if grep -q 'iron_opt_pin(' <<< "${b}"; then echo "${b}"; fail "${fn} pins a place that nothing can leave null"; fi
    quiet=$((quiet + 1))
done
pinned=0
for fn in $(grep -oE 'func pinned_[a-z0-9_]+' "${cost}" | cut -d' ' -f2); do
    b="$(body "${fn}")"
    [ -n "${b}" ] || fail "no C function for ${fn}"
    grep -q 'iron_opt_pin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not pin the place"; }
    grep -q 'iron_opt_unpin(' <<< "${b}" || { echo "${b}"; fail "${fn} does not end the pin"; }
    pinned=$((pinned + 1))
done
[ "${quiet}" -ge 6 ] && [ "${pinned}" -ge 3 ] || fail "cost.iron: ${quiet} quiet and ${pinned} pinned functions"

none='#define IRON_OPT_PIN_CHECK() ((void)0)'
grep -qF "${none}" "${work}/.iron-build/cost.c" && fail "cost.iron pins places and asks no pins"
# The result of an inlined call is private, even when the program pins
# other places. Check both exits of a Result and an optional (#3405).
for fn in total_of total_even; do
    b="$(body "${fn}")"
    [ "$(grep -c 'goto inline_merge' <<< "${b}")" -ge 2 ] || fail "${fn} did not inline both returns"
    if grep -qF 'IRON_OPT_PIN_CHECK();' <<< "${b}"; then
        echo "${b}"
        fail "${fn} checks the pins after returning a value"
    fi
done
(cd "${work}" && cp "${dir}/nothing_pinned.iron" . && "${IRONC}" build nothing_pinned.iron --emit-c > none.log 2>&1) ||
    { cat "${work}/none.log"; fail "does not build: nothing_pinned.iron"; }
grep -qF "${none}" "${work}/.iron-build/nothing_pinned.c" || fail "nothing_pinned.iron has pins, or asks for them"
# The same for the bytes a lent value was read from (#3517): the questions
# are gone where nothing records any, and only there.
guards='#define IRON_LENT_GUARDS() 0'
writes='#define IRON_LENT_WRITE_CHECK(addr) ((void)sizeof(addr))'
for text in "${guards}" "${writes}"; do
    grep -qF "${text}" "${work}/.iron-build/nothing_pinned.c" || fail "nothing_pinned.iron guards nothing and asks: ${text}"
done
(cd "${work}" && cp "${dir}/something_guarded.iron" . && "${IRONC}" build something_guarded.iron --emit-c > some.log 2>&1) ||
    { cat "${work}/some.log"; fail "does not build: something_guarded.iron"; }
for text in "${guards}" "${writes}"; do
    if grep -qF "${text}" "${work}/.iron-build/something_guarded.c"; then
        fail "something_guarded.iron records lent bytes and does not ask: ${text}"
    fi
done
# And for the generations a call hands to `var` parameters.
grep -qF '#define IRON_TAKE_VAR_GENS() ((const uint64_t *)NULL)' "${work}/.iron-build/nothing_pinned.c" ||
    fail "nothing_pinned.iron hands no generations and takes them"
# And for the pointers into a payload, an element of a bounded vector or the
# value of an optional, which a write may end: the question takes the address
# of what is written.
written='#define IRON_PLACE_WRITTEN(p, size) ((void)sizeof(p), (void)sizeof(size))'
grep -qF "${written}" "${work}/.iron-build/nothing_pinned.c" ||
    fail "nothing_pinned.iron points into no value and asks at every write"
for file in "${dir}/element_pointed.iron" "${dir}/optional_pointed.iron" "${dir}/../iface_payload_pointer/runs_global.iron"; do
    name="$(basename "${file}" .iron)"
    (cd "${work}" && cp "${file}" . && "${IRONC}" build "${name}.iron" --emit-c > into.log 2>&1) ||
        { cat "${work}/into.log"; fail "does not build: ${name}.iron"; }
    if grep -qF "${written}" "${work}/.iron-build/${name}.c"; then
        fail "${name}.iron has a pointer into a value and a write does not ask"
    fi
done
# The compiler decides that by the names of the functions that record (the
# lists of emit_pin_questions). Each function the runtime declares is one of
# them, or one that only reads or moves what is recorded.
runtime="${dir}/../../../src/runtime/iron_runtime.h"
emitter="${dir}/../../../src/lir/emit_c.c"
for name in $(grep -oE '^(IRON_[A-Z_]+ |static inline )*void +(iron_lent_(copy_)?guard[a-z_]*|iron_lent_range_pin|iron_opt_pin|iron_bvec_pin)\(' "${runtime}" | grep -oE '[a-z_]+\($' | sort -u); do
    case "${name}" in
        iron_lent_guard_cells_next\(|iron_lent_guard_span_next\(|iron_lent_guard_moved_slow\(|iron_lent_guarded_panic\() continue ;;
    esac
    grep -qF "\"${name}\"" "${emitter}" || fail "emit_pin_questions does not know ${name})"
    known=$((${known:-0} + 1))
done
for name in $(grep -oE '^uint64_t +iron_(payload_gen[a-z_]*|bvec_elem_gen|opt_value_gen)\(' "${runtime}" | grep -oE '[a-z_]+\($' | sort -u); do
    grep -qF "\"${name}\"" "${emitter}" || fail "emit_pin_questions does not know ${name})"
    pointed=$((${pointed:-0} + 1))
done
[ "${pointed:-0}" -eq 4 ] || fail "found ${pointed:-0} functions that record a pointer into a value, not 4"
[ "${known:-0}" -ge 14 ] || fail "found only ${known:-0} functions that record"
native="$(grep -B14 '^ *\(.* = \)\{0,1\}Iron_jsonnative_prepare_members(' "${work}/.iron-build/nothing_pinned.c")" ||
    fail "nothing_pinned.iron does not call the native"
grep -q 'var_gens = _vgen' <<< "${native}" && { echo "${native}"; fail "a native is handed generations"; }

echo "optional_pin_memcheck OK (${stopped} stopped, ${rejected} of them rejected with the checker on, ${kept} kept, ${quiet} quiet, ${pinned} pinned)"
