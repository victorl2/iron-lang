#!/usr/bin/env bash
# The guard on a lent value whose release is asked for by another thread
# (#3558). A thread keeps its guards to itself until somebody asks, so each
# program of lent_guard_threads/ is run in every kind of build, with the
# borrow checker off and on: a stopped_* one ends with the panic in its
# .expected after "before", with nothing released under the call, and a
# kept_* one prints its .expected. Those of REFUSED are E0377 with the
# checker on (#2581). Then with the checker off under valgrind, and built
# with the address and with the thread sanitizer (the runtime as well).
# Usage: lent_guard_threads.sh IRONC TESTS_DIR
set -u
ulimit -c 0
IRONC=$1
cases="$2/integration/lent_guard_threads"
work=$(mktemp -d) || exit 2
trap 'rm -rf "${work}"' EXIT
cd "${work}" || exit 2
runs=0
skipped=""

fail() { echo "lent_guard_threads FAIL: $1"; sed -n '1,40p' out err 2>/dev/null; exit 1; }

# check NAME WHAT: the program `prog` as the name says, under "${under[@]}".
check() {
    local rc
    { timeout 240 ${under[@]+"${under[@]}"} ./prog > out 2> err; } 2> /dev/null
    rc=$?
    runs=$((runs + 1))
    case "$1" in
        kept_*)
            [ "${rc}" -eq 0 ] || fail "$1 ($2): exit ${rc}"
            cmp -s out "${cases}/$1.expected" || fail "$1 ($2): another output" ;;
        *)
            [ "${rc}" -eq 134 ] || fail "$1 ($2): exit ${rc}, not a stop"
            grep -qF "$(cat "${cases}/$1.expected")" err || fail "$1 ($2): stopped by something else"
            [ "$(cat out)" = before ] || fail "$1 ($2): it went on under the call" ;;
    esac
    ! grep -qE 'Invalid (read|write)|uninitialised|ERROR: AddressSanitizer|WARNING: ThreadSanitizer' err ||
        fail "$1 ($2): a memory error or a race"
}
build() {
    rm -f prog
    "${IRONC}" build "$@" -o prog > out 2> err || fail "build $*"
}

REFUSED=" stopped_after_release stopped_task "

under=()
for f in "${cases}"/*.iron; do
    name=$(basename "${f}" .iron)
    for mode in --borrow-check=off --borrow-check=on; do
        if [ "${mode}" = --borrow-check=on ] && [ "${REFUSED#* "${name}" }" != "${REFUSED}" ]; then
            "${IRONC}" check "${mode}" "${f}" > out 2> err && fail "${name}: accepted with the checker on"
            grep -hq 'error\[E0377\]' out err || fail "${name}: refused for another reason"
            continue
        fi
        for kind in "" --no-optimize --debug --release "--release --elide-checks"; do
            # shellcheck disable=SC2086
            build ${mode} ${kind} "${f}"
            check "${name}" "${mode} ${kind}"
        done
    done
    build --borrow-check=off "${f}"
    if command -v valgrind > /dev/null; then
        under=(valgrind -q --error-exitcode=99)
        check "${name}" valgrind
        under=()
    else
        skipped="${skipped} valgrind"
    fi
done

# The sanitizers, where a program can be built and run with them.
echo 'func main() { println("up") }' > up.iron
for san in address thread; do
    export IRON_CFLAGS="-fsanitize=${san} -g -O1"
    if ! "${IRONC}" build up.iron -o up > /dev/null 2>&1 || [ "$(./up 2>/dev/null)" != up ]; then
        skipped="${skipped} ${san}"
        continue
    fi
    for f in "${cases}"/*.iron; do
        name=$(basename "${f}" .iron)
        build --borrow-check=off "${f}"
        for _ in 1 2 3; do check "${name}" "${san} sanitizer"; done
    done
done
echo "lent_guard_threads OK (${runs} runs${skipped:+, without:${skipped}})"
