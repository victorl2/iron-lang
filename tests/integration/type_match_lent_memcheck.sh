#!/usr/bin/env bash
# A type match whose subject is read from a place and cannot be copied
# (one implementor of the interface is or holds a nocopy object), under
# valgrind (#2397):
#   type_match_lent/*.iron          the subject is a field of a local, of
#       the receiver, of a global, of a `var` parameter, of a variable a
#       closure writes, of a `heap` object, of an object behind a handle or
#       a pointer, of an element of a list or of a bounded vector, of the
#       variable of a `for` loop, of the payload of an enum arm or of what a
#       map lends; an element of a list of interface values (indexed or
#       read with `get`) or of an array of fixed size; a global; an optional
#       field. The arms read the value they matched, and most replace the
#       subject first (an assignment, a method, a function, a closure) or
#       leave by `return`, `break` or `continue`. Every mode accepts each.
#       Built without the checker, with --release, --debug and
#       --no-optimize, each prints its expected output, in which no drop
#       block runs twice, and runs without a memory error or a leak. The
#       binding of the match was a second owner of the bytes in the place:
#       the compiler before the change drops a token twice in every one of
#       them, and reads freed memory in list_get.iron. mutex_*.iron hold a
#       Mutex instead (#2399): the lock was freed when the match ended.
#       (No drop line twice: the tokens number themselves as they are
#       made.) fields_only.iron did not compile once the hold of an arm
#       that only reads fields was removed; get_unchecked.iron and
#       narrowed_optional.iron are places written in a way that had to be
#       read as the place it is before it could be held; nested_lent.iron
#       is a match on a part of the binding of a match that is lent.
#       enum_private.iron and type_view_local.iron are matches on a part
#       of the binding of an arm around them, kept by a hold of the subject
#       of that arm.
#       param_object.iron, param_lambda.iron, enum_temporary.iron,
#       enum_forvar.iron, enum_index.iron and enum_type_view.iron are the
#       subjects #2397 left as a copy that was dropped (#2433): a part of
#       a parameter of object type that the caller keeps, of a named
#       function and of a lambda; a part of the binding of an arm of an
#       enum match on a temporary, on the variable of a loop, on an
#       element at a computed index, and on a field of a local read as one
#       of its implementors.
#       param_lambda_kinds.iron, for_temporary.iron, for_defer.iron,
#       for_built_value.iron and kept_in_list.iron are what #2433 listed
#       after that: a part of a parameter of a lambda that is an interface
#       value, a list or a nocopy object; a loop over a list or an array in
#       a temporary, behind a handle a call returns, in a value built where
#       the loop is written, or that is an array a call returns or a
#       literal (also #2664 and the handle of #2579); a match in a `defer`
#       block of a round; a match on a value one of whose implementors
#       keeps the nocopy object in a list or a map of its own.
#       view_element.iron is a match on an element of a view of an array
#       and on a part of one (#3172), which was a copy that was dropped.
#   type_match_lent/default_*.iron  accepted without the checker only (the
#       borrow checker rejects the call, E0377): a part of an enum
#       parameter whose place the caller holds for the call (#2431). What
#       the callee replaces there is parked until the call returns, the
#       match is lent the value, and each token is dropped once (the
#       compiler before #2431 kept nothing for such a parameter, matched
#       a copy and dropped the token twice, or stopped).
#   type_match_lent/stops_*.iron    the arm removes the element its subject
#       is, or clears the list an element of which holds its subject, after
#       growing the list, or calls a function that replaces in place the
#       part of a shared local it matched: the checker says E0377 (#2411),
#       and built without it the program stops, in every build, without a
#       memory error. (An arm that only grows the list,
#       or inserts or removes other elements, runs: #2310,
#       split_list_changes.iron and elem_list_changes.iron.)
#   type_match_lent_quiet.iron      arms that release nothing: every mode
#       accepts the file, its generated code holds nothing, and it prints
#       its output with one drop for each token (the compiler before the
#       change dropped a token on every round of its loop).
# Usage: type_match_lent_memcheck.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
command -v valgrind > /dev/null 2>&1 || { echo "type_match_lent_memcheck SKIPPED (no valgrind)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

lent=0
stops=0
for f in "${TESTS}"/integration/type_match_lent/*.iron; do
    name="$(basename "${f}" .iron)"
    modes=("--borrow-check=off" "--borrow-check=on" "--borrow-check=strict")
    case "${name}" in default_*) modes=("") ;; esac
    for mode in "${modes[@]}"; do
        # What stops is refused where the checker is on, and accepted
        # without it (#2411).
        case "${name}${mode}" in
        stops_*=on | stops_*=strict)
            out="$("${IRONC}" check "${f}" ${mode} 2>&1)" && fail "accepted (${mode}): ${f}"
            grep -q 'error\[E0377\]' <<< "${out}" || { echo "${out}"; fail "not E0377 (${mode}): ${f}"; }
            continue
            ;;
        esac
        out="$("${IRONC}" check "${f}" ${mode} 2>&1)" ||
            { echo "${out}"; fail "rejected (${mode:-default}): ${f}"; }
    done
    for flavor in "" "--release" "--debug" "--no-optimize"; do
        (cd "${work}" && "${IRONC}" build ${flavor} "${f}" -o "${name}.bin" > "${name}.log" 2>&1) ||
            { cat "${work}/${name}.log"; fail "does not build (${flavor:-default}): ${f}"; }
        valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
            "${work}/${name}.bin" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        case "${name}" in
        stops_*)
            [ "${rc}" -ne 0 ] && [ "${rc}" -ne 77 ] ||
                { cat "${work}/${name}.vg"; fail "does not stop (${flavor:-default}, exit ${rc}): ${f}"; }
            case "${name}" in
            stops_element_removed) text='^iron: remove\(\) of an element that is in use' ;;
            stops_list_cleared) text='^iron: list changed while one of its elements is lent by value' ;;
            *) text='^iron: list changed while a pointer to one of its elements is in use' ;;
            esac
            grep -qE "${text}" "${work}/${name}.vg" ||
                { cat "${work}/${name}.vg"; fail "does not stop at the pin of the list (${flavor:-default}): ${f}"; }
            # (The program is aborted, so what it had allocated is not
            # freed: only a read or a write of memory counts here.)
            grep -qE 'Invalid (read|write|free)|uninitialised' "${work}/${name}.vg" &&
                { cat "${work}/${name}.vg"; fail "memory error before the stop (${flavor:-default}): ${f}"; }
            grep -q 'not reached' "${work}/${name}.out" &&
                fail "the arm went on after the change (${flavor:-default}): ${f}"
            ;;
        *)
            [ "${rc}" -eq 0 ] && [ ! -s "${work}/${name}.vg" ] ||
                { cat "${work}/${name}.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${f}"; }
            twice="$(grep '^drop ' "${work}/${name}.out" | sort | uniq -d)"
            [ -z "${twice}" ] || { echo "${twice}"; fail "a drop block ran twice (${flavor:-default}): ${f}"; }
            cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
                { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "unexpected output (${flavor:-default}): ${f}"; }
            ;;
        esac
    done
    case "${name}" in
    stops_*) stops=$((stops + 1)) ;;
    *) lent=$((lent + 1)) ;;
    esac
done
[ "${lent}" -ge 46 ] || fail "only ${lent} fixtures found"
[ "${stops}" -ge 2 ] || fail "no fixture that stops found"

quiet="${TESTS}/integration/type_match_lent_quiet.iron"
for mode in "--borrow-check=off" "--borrow-check=on" "--borrow-check=strict"; do
    out="$("${IRONC}" check "${quiet}" ${mode} 2>&1)" || { echo "${out}"; fail "rejected (${mode:-default}): ${quiet}"; }
done
(cd "${work}" && cp "${quiet}" quiet.iron && "${IRONC}" build --emit-c quiet.iron > quiet.log 2>&1) ||
    { cat "${work}/quiet.log"; fail "does not build: ${quiet}"; }
grep -qE 'iron_match_hold(_view)?\(' "${work}/.iron-build/quiet.c" &&
    fail "a match whose arms release nothing holds its subject: ${quiet}"
for flavor in "" "--release" "--debug" "--no-optimize"; do
    (cd "${work}" && "${IRONC}" build ${flavor} quiet.iron -o quiet.bin > quiet.log 2>&1) ||
        { cat "${work}/quiet.log"; fail "does not build (${flavor:-default}): ${quiet}"; }
    valgrind -q --error-exitcode=77 --leak-check=full --errors-for-leak-kinds=definite \
        "${work}/quiet.bin" > "${work}/quiet.out" 2> "${work}/quiet.vg"
    rc=$?
    [ "${rc}" -eq 0 ] && [ ! -s "${work}/quiet.vg" ] ||
        { cat "${work}/quiet.vg"; fail "memory error or failure at run time (${flavor:-default}, exit ${rc}): ${quiet}"; }
    printf '50000 7000\n8 15\ndrop 4\ndrop 50\n' | cmp -s - "${work}/quiet.out" ||
        { cat "${work}/quiet.out"; fail "unexpected output (${flavor:-default}): ${quiet}"; }
done

echo "type_match_lent_memcheck OK (${lent} type matches on a place that cannot be copied drop each object once and run clean in four builds, ${stops} stops at the pin of its list, the arms that release nothing hold nothing)"
