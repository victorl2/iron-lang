#!/usr/bin/env bash
# The ordering rules of manual 7.5, tested (#1162).
#
#   run_ordering.sh IRONC [IRONC_ELIDE_MEASURE]
#     Every order_*.iron and litmus_*.iron here is built with the default
#     pipeline, --release, --no-optimize and --debug, and, given the
#     measurement compiler, as a release build with --elide-checks under
#     IRON_ELIDE_FORCE=rules and =all (run-time checks dropped). Each build
#     is run and its output (standard output and standard error together)
#     and exit status must equal the fixture's .expected file: within a
#     thread the program does what program order says, whatever the
#     optimizer and the check elision do; across threads the litmus tests
#     find what the happens-before edges promise, many times over.
#     calls_*.iron: the generated C of `main`, default and release, must
#     make the observable calls in the order the fixture's `@calls:` line
#     lists: the optimizer moves no call with a capability, and no
#     synchronizing operation, past another.
#
#   run_ordering.sh --tsan IRONC
#     The litmus tests built with the thread sanitizer (the program and the
#     runtime compiled into it) and run: a report fails, so does a wrong
#     output. Skipped, saying so, where the C compiler cannot build or run a
#     thread-sanitized program.
#
# Prints `ordering OK` (or `ordering SKIP`) last.
set -uo pipefail

TSAN=0
if [ "${1:-}" = "--tsan" ]; then
    TSAN=1
    shift
fi
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../../support/borrow_mode.sh"
build_unchecked
MEASURE=""
if [ -n "${2:-}" ]; then
    MEASURE="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
fi
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCALE=${IRON_TEST_TIMEOUT_SCALE:-1}
# Ends a program that hangs. litmus_atomic takes 0.4 s alone and 85 s with
# ten busy loops on its processors (each hand-over waits for a time slice).
TIMEOUT=$((1200 * SCALE))
WATCHDOG=$(command -v timeout || command -v gtimeout || true)
work="$(mktemp -d "${TMPDIR:-/tmp}/iron_ordering.XXXXXX")"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0 2>/dev/null || true
failures=0
fail() {
    echo "FAIL: $*"
    failures=$((failures + 1))
}

# Run `bin` in `dir`; its output and `exit: N` go to `out`. The program's
# own streams go to `out`; what a shell or the watchdog says about a program
# that aborts does not.
run_one() {
    local dir=$1 bin=$2 out=$3 rc
    local watch=()
    [ -n "${WATCHDOG}" ] && watch=("${WATCHDOG}" -k 2 "${TIMEOUT}")
    (
        cd "${dir}" || exit 1
        ${watch[@]+"${watch[@]}"} sh -c 'exec "$0" > "$1" 2>&1' "${bin}" "${out}" 2>/dev/null
        echo $? > "${out}.rc"
    ) 2>/dev/null
    rc=$(cat "${out}.rc" 2>/dev/null || echo unknown)
    [ "${rc}" = 124 ] && echo "timeout after ${TIMEOUT}s" >> "${out}"
    echo "exit: ${rc}" >> "${out}"
}

# Build `src` with `compiler` and the extra arguments, run it, compare.
check_build() {
    local src=$1 tag=$2 compiler=$3
    shift 3
    local name dir
    name="$(basename "${src}" .iron)"
    dir="${work}/${name}.${tag}"
    mkdir -p "${dir}"
    cp "${src}" "${dir}/"
    if ! (cd "${dir}" && "${compiler}" build "$@" "${name}.iron" -o "${name}" > build.log 2>&1); then
        sed -n '1,20p' "${dir}/build.log"
        fail "${name} (${tag}): does not build"
        return
    fi
    run_one "${dir}" "${dir}/${name}" "${dir}/out"
    if ! cmp -s "${dir}/out" "${HERE}/${name}.expected"; then
        fail "${name} (${tag}): the output differs from ${name}.expected"
        diff "${HERE}/${name}.expected" "${dir}/out" | head -20 | sed 's/^/    /'
        return
    fi
    if [ "${TSAN}" = 1 ] && grep -q 'WARNING: ThreadSanitizer' "${dir}/out"; then
        grep -A30 'WARNING: ThreadSanitizer' "${dir}/out" | head -60
        fail "${name} (${tag}): the thread sanitizer reports a race"
    fi
}

if [ "${TSAN}" = 1 ]; then
    # The sanitizer must find a known race, or the run proves nothing.
    export IRON_CFLAGS="-fsanitize=thread -g -O1"
    export TSAN_OPTIONS="halt_on_error=0 exitcode=0 ${TSAN_OPTIONS:-}"
    cat > "${work}/probe.iron" <<'IRON'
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
    if ! (cd "${work}" && "${IRONC}" build probe.iron -o probe > probe.build 2>&1); then
        echo "ordering SKIP: no thread-sanitized build here"
        sed -n '1,5p' "${work}/probe.build"
        exit 0
    fi
    (cd "${work}" && ./probe > probe.out 2>&1)
    if ! grep -q 'WARNING: ThreadSanitizer: data race' "${work}/probe.out"; then
        echo "ordering SKIP: the sanitizer does not report a known race here"
        sed -n '1,5p' "${work}/probe.out"
        exit 0
    fi
    # Its report goes to standard error with the program's output: keep it
    # out of the comparison by reading it from the log the sanitizer writes.
    count=0
    for f in "${HERE}"/litmus_*.iron; do
        name="$(basename "${f}" .iron)"
        export TSAN_OPTIONS="halt_on_error=0 exitcode=0 log_path=${work}/${name}.tsan"
        check_build "${f}" tsan "${IRONC}"
        if cat "${work}/${name}".tsan* 2>/dev/null | grep -q 'WARNING: ThreadSanitizer'; then
            cat "${work}/${name}".tsan* | head -80
            fail "${name}: the thread sanitizer reports a race"
        fi
        count=$((count + 1))
    done
    if [ "${failures}" -gt 0 ]; then
        echo "ordering FAILED (${failures})"
        exit 1
    fi
    echo "ordering OK (${count} litmus tests clean under the thread sanitizer)"
    exit 0
fi

runs=0
for f in "${HERE}"/order_*.iron "${HERE}"/litmus_*.iron; do
    check_build "${f}" default "${IRONC}"
    check_build "${f}" release "${IRONC}" --release
    check_build "${f}" no-optimize "${IRONC}" --no-optimize
    check_build "${f}" debug "${IRONC}" --debug
    runs=$((runs + 4))
    if [ -n "${MEASURE}" ]; then
        IRON_ELIDE_FORCE=rules check_build "${f}" elide-rules "${MEASURE}" --release --elide-checks
        IRON_ELIDE_FORCE=all check_build "${f}" elide-all "${MEASURE}" --release --elide-checks
        runs=$((runs + 2))
    fi
done

# The observable calls of `main`, in the order the generated C makes them.
calls_of() {
    local c=$1
    awk '/^[A-Za-z].*Iron_main\(void\) *\{/,/^}/' "${c}" | grep -v '^ *//' | grep -oE \
        'Iron_println\(|Iron_time_now_ms\(|Iron_math_random\(|llabs\(|Iron_note\(|_send\(|_recv\(|_lock\(|Iron_atomicint_set\(|iron_handle_create[a-z_]*\(|iron_task_await\(|iron_assert[a-z_]*\(|Iron_assert[a-z_]*\(' |
        sed -E 's/Iron_println\(/println/; s/Iron_time_now_ms\(/time/; s/Iron_math_random\(/random/;
                s/llabs\(/ffi/; s/Iron_note\(/note/; s/.*_send\(/send/; s/.*_recv\(/recv/;
                s/.*_lock\(/lock/; s/Iron_atomicint_set\(/atomic/; s/iron_handle_create.*/spawn/;
                s/iron_task_await\(/await/; s/.*assert.*/assert/' | tr '\n' ' ' | sed 's/ $//'
}
for f in "${HERE}"/calls_*.iron; do
    name="$(basename "${f}" .iron)"
    want="$(sed -nE 's/^\/\/ @calls: (.*)$/\1/p' "${f}")"
    for mode in default release; do
        dir="${work}/${name}.${mode}"
        mkdir -p "${dir}"
        cp "${f}" "${dir}/"
        args=()
        [ "${mode}" = release ] && args=(--release)
        if ! (cd "${dir}" && "${IRONC}" build ${args[@]+"${args[@]}"} --emit-c "${name}.iron" > build.log 2>&1); then
            sed -n '1,20p' "${dir}/build.log"
            fail "${name} (${mode}): does not build"
            continue
        fi
        got="$(calls_of "${dir}/.iron-build/${name}.c")"
        if [ "${got}" != "${want}" ]; then
            fail "${name} (${mode}): the generated C calls in another order"
            echo "    want: ${want}"
            echo "    got:  ${got}"
        fi
        runs=$((runs + 1))
    done
done

if [ "${failures}" -gt 0 ]; then
    echo "ordering FAILED (${failures} of ${runs})"
    exit 1
fi
echo "ordering OK (${runs} builds)"
