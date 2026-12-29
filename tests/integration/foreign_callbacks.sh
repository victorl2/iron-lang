#!/usr/bin/env bash
# Functions handed to foreign code (#1452, #1981, #2001, manual 5.8).
#
# 1. Reject: every tests/compile_fail/foreign_func_*.iron marks the lines
#    that must be diagnosed with `// E0841` (a function type or an
#    interface type that is not `threadsafe`, written in an `extern func`
#    parameter or held in a field or an enum payload of what the parameter
#    hands over) or `// E0840` (a handler whose captures, or an object
#    behind a `threadsafe` interface whose fields, are not safe on several
#    threads). Each fixture
#    must produce exactly those diagnostics and no other, in the default
#    mode, with --borrow-check=on and with --borrow-check=strict: the rule
#    belongs to the type checker and holds in every mode.
# 2. Accept: foreign_callbacks/accept_stream.iron passes `check` in the
#    three modes, is linked with foreign_callbacks/adapter.c (a stand-in
#    library with threads of its own) and run: callbacks on four foreign
#    threads, a call back into the library from inside a callback, and
#    callbacks racing teardown, over 25 open and close cycles.
#    foreign_callbacks/accept_hooks.iron does the same for handlers in the
#    `threadsafe` fields of an object, passed by value and behind a
#    pointer to foreign_callbacks/hooks_adapter.c, which calls them on
#    four threads of its own. foreign_callbacks/accept_listener.iron
#    passes a `threadsafe interface` value and an object whose field
#    promises one to foreign_callbacks/listener_adapter.c, which hands
#    them back to the program on four threads of its own.
# 3. The same programs and adapters built with the thread sanitizer must
#    run without a report. Skipped, and said so, where a thread-sanitized
#    program cannot be built or the sanitizer misses a known race.
# Usage: foreign_callbacks.sh IRONC_BIN SOURCE_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
HERE="${ROOT}/tests/integration/foreign_callbacks"
fail() { echo "FAIL: $*"; exit 1; }

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

count=0
for f in "${ROOT}"/tests/compile_fail/foreign_func_*.iron; do
    want=$(grep -noE '// E08(40|41)$' "${f}" | sed -E 's|^([0-9]+):// (E[0-9]+)$|\2@\1|' | paste -sd' ' -)
    [ -n "${want}" ] || fail "no marked line in ${f}"
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        # shellcheck disable=SC2086
        got=$("${IRONC}" check ${mode} "${f}" 2>&1 | grep -A1 '^error' \
              | grep -oE '^error\[E[0-9]+\]|iron:[0-9]+:' | paste -sd' ' - \
              | sed 's/error\[\(E[0-9]*\)\] iron:\([0-9]*\):/\1@\2/g' \
              | tr ' ' '\n' | sort -t@ -k2n | paste -sd' ' -)
        [ "${got}" = "${want}" ] ||
            fail "$(basename "${f}") ${mode:-default}: got [${got}], want [${want}]"
    done
    count=$((count + 1))
done
[ "${count}" -ge 9 ] || fail "reject fixtures missing"

tc="$("${IRONC}" toolchain path)/bin"
[ -x "${tc}/clang" ] || fail "no toolchain clang at ${tc}"
src="${HERE}/accept_stream.iron"
hooks="${HERE}/accept_hooks.iron"
listener="${HERE}/accept_listener.iron"
for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
    # shellcheck disable=SC2086
    out="$("${IRONC}" check ${mode} "${src}" 2>&1)" || { echo "${out}"; fail "accept_stream rejected ${mode}"; }
    # shellcheck disable=SC2086
    out="$("${IRONC}" check ${mode} "${hooks}" 2>&1)" || { echo "${out}"; fail "accept_hooks rejected ${mode}"; }
    # shellcheck disable=SC2086
    out="$("${IRONC}" check ${mode} "${listener}" 2>&1)" || { echo "${out}"; fail "accept_listener rejected ${mode}"; }
done

# build_adapter DIR C_FLAGS...: the adapter into DIR.
build_adapter() {
    local dir="$1"; shift
    mkdir -p "${dir}"
    "${tc}/clang" -std=gnu17 "$@" -I "${ROOT}/src" -c "${HERE}/adapter.c" -o "${dir}/adapter.o" &&
        "${tc}/llvm-ar" rcs "${dir}/libfcadapter.a" "${dir}/adapter.o" &&
        "${tc}/clang" -std=gnu17 "$@" -I "${ROOT}/src" -c "${HERE}/hooks_adapter.c" -o "${dir}/hooks_adapter.o" &&
        "${tc}/llvm-ar" rcs "${dir}/libfhadapter.a" "${dir}/hooks_adapter.o" &&
        "${tc}/clang" -std=gnu17 "$@" -I "${ROOT}/src" -c "${HERE}/listener_adapter.c" -o "${dir}/listener_adapter.o" &&
        "${tc}/llvm-ar" rcs "${dir}/libfladapter.a" "${dir}/listener_adapter.o"
}
expected="cycles 25 complete true"
expected_hooks="rounds 25 complete true"

cd "${work}"
build_adapter "${work}/plain" -O2 || fail "building the adapter"
"${IRONC}" build --borrow-check=strict "-L${work}/plain" -lfcadapter "${src}" -o plain/accept \
    > plain/build.log 2>&1 || { cat plain/build.log; fail "building accept_stream"; }
for run in 1 2 3; do
    out="$(./plain/accept 2>&1)" || { echo "${out}"; fail "accept_stream failed (run ${run})"; }
    [ "${out}" = "${expected}" ] || fail "accept_stream printed [${out}]"
done
"${IRONC}" build --borrow-check=strict "-L${work}/plain" -lfhadapter "${hooks}" -o plain/hooks \
    > plain/hooks.log 2>&1 || { cat plain/hooks.log; fail "building accept_hooks"; }
for run in 1 2 3; do
    out="$(./plain/hooks 2>&1)" || { echo "${out}"; fail "accept_hooks failed (run ${run})"; }
    [ "${out}" = "${expected_hooks}" ] || fail "accept_hooks printed [${out}]"
done
"${IRONC}" build --borrow-check=strict "-L${work}/plain" -lfladapter "${listener}" -o plain/listener \
    > plain/listener.log 2>&1 || { cat plain/listener.log; fail "building accept_listener"; }
for run in 1 2 3; do
    out="$(./plain/listener 2>&1)" || { echo "${out}"; fail "accept_listener failed (run ${run})"; }
    [ "${out}" = "${expected_hooks}" ] || fail "accept_listener printed [${out}]"
done

# The sanitizer, on a race it must find (as borrow_tsan.sh).
cat > probe.iron <<'IRON'
var hits = 0

func main() {
    val t = spawn("writer") {
        for i in range(20000) {
            hits = hits + 1
        }
        return 0
    }
    for i in range(20000) {
        hits = hits + 1
    }
    await t
    println("{hits > 0}")
}
IRON
export IRON_CFLAGS="-fsanitize=thread -g -O1"
export TSAN_OPTIONS="halt_on_error=0 exitcode=0 ${TSAN_OPTIONS:-}"
if ! "${IRONC}" build probe.iron -o probe > probe.build 2>&1; then
    echo "foreign_callbacks OK (${count} reject fixtures, accept run); thread sanitizer SKIP: no sanitized build here"
    exit 0
fi
./probe > probe.out 2>&1
if ! grep -q 'WARNING: ThreadSanitizer: data race' probe.out; then
    echo "foreign_callbacks OK (${count} reject fixtures, accept run); thread sanitizer SKIP: it misses a known race here"
    exit 0
fi
build_adapter "${work}/tsan" -O1 -g -fsanitize=thread || fail "building the sanitized adapter"
"${IRONC}" build "-L${work}/tsan" -lfcadapter "${src}" -o tsan/accept > tsan/build.log 2>&1 ||
    { cat tsan/build.log; fail "sanitized build of accept_stream"; }
for run in 1 2 3; do
    ./tsan/accept > tsan/out 2>&1 || { cat tsan/out; fail "sanitized accept_stream failed (run ${run})"; }
    if grep -q 'WARNING: ThreadSanitizer' tsan/out; then
        grep -A30 'WARNING: ThreadSanitizer' tsan/out | head -80
        fail "the thread sanitizer reports on accept_stream"
    fi
    grep -qx "${expected}" tsan/out || { cat tsan/out; fail "sanitized accept_stream output"; }
done
"${IRONC}" build "-L${work}/tsan" -lfhadapter "${hooks}" -o tsan/hooks > tsan/hooks.log 2>&1 ||
    { cat tsan/hooks.log; fail "sanitized build of accept_hooks"; }
for run in 1 2 3; do
    ./tsan/hooks > tsan/out 2>&1 || { cat tsan/out; fail "sanitized accept_hooks failed (run ${run})"; }
    if grep -q 'WARNING: ThreadSanitizer' tsan/out; then
        grep -A30 'WARNING: ThreadSanitizer' tsan/out | head -80
        fail "the thread sanitizer reports on accept_hooks"
    fi
    grep -qx "${expected_hooks}" tsan/out || { cat tsan/out; fail "sanitized accept_hooks output"; }
done
"${IRONC}" build "-L${work}/tsan" -lfladapter "${listener}" -o tsan/listener > tsan/listener.log 2>&1 ||
    { cat tsan/listener.log; fail "sanitized build of accept_listener"; }
for run in 1 2 3; do
    ./tsan/listener > tsan/out 2>&1 || { cat tsan/out; fail "sanitized accept_listener failed (run ${run})"; }
    if grep -q 'WARNING: ThreadSanitizer' tsan/out; then
        grep -A30 'WARNING: ThreadSanitizer' tsan/out | head -80
        fail "the thread sanitizer reports on accept_listener"
    fi
    grep -qx "${expected_hooks}" tsan/out || { cat tsan/out; fail "sanitized accept_listener output"; }
done
echo "foreign_callbacks OK (${count} reject fixtures in 3 modes, accept run plain and under the thread sanitizer)"
