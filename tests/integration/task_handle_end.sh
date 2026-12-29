#!/usr/bin/env bash
# The end of a `Task` handle's life waits for the task (#3296, manual 7.1
# "The end of a handle").
#
# 1. The two shapes the manual says wait for ever do: a handle that ends
#    while a guard declared before it holds the lock the task wants, and a
#    function that returns before the send its task waits for. Each is run
#    for a few seconds only. A run that is stopped has printed the line
#    before the end of the handle and not the line after it, so a program
#    that did not get that far in time is started again with more time.
#    The line goes to stderr, which is not buffered.
# 2. A panic and OS.exit end the program at once, with a task running under
#    a live handle.
#    A task that changed a value a running call reads stops the program
#    where the handle ends, as it does at an `await`.
# 3. The programs of v4/regressions/task_handle_* and the ones that leave a
#    handle in a global run clean under valgrind and, built with it, under
#    the thread sanitizer, where this machine has them.
# Usage: task_handle_end.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
TESTS="$(cd "$2" && pwd)"
RUN_LIMIT="${IRON_TASK_RUN_LIMIT:-240}"
fail() { echo "FAIL: $*"; exit 1; }
command -v timeout > /dev/null 2>&1 || { echo "task_handle_end SKIP (no timeout command)"; exit 0; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
ulimit -c 0

build() {  # build SOURCE NAME [MODE]
    (cd "${work}" && "${IRONC}" build ${3:-} "$1" -o "$2" > "$2.log" 2>&1) ||
        { cat "${work}/$2.log"; fail "does not build: $1"; }
}

cat > "${work}/guard.iron" <<'IRON'
import io

func total(m: Mutex[Int]) -> Int {
    val g = m.lock()
    val t = spawn("add") {
        val h = m.lock()
        h.set(h.get() + 1)
    }
    val _ = IO.write_stderr("before\n")
    return g.get()
}

func main() {
    val m = Mutex(1)
    println("after {total(m)}")
}
IRON
cat > "${work}/send.iron" <<'IRON'
import io

func ask(ok: Bool) -> Int {
    val replies = Channel[Int](1)
    val t = spawn("answer") { return replies.recv() * 2 }
    val _ = IO.write_stderr("before\n")
    if not ok { return -1 }
    replies.send(21)
    return await t
}

func main() {
    println("after {ask(false)}")
}
IRON
for name in guard send; do
    build "${work}/${name}.iron" "${name}"
    for limit in 3 30 "${RUN_LIMIT}"; do
        timeout -k 5 "${limit}" "${work}/${name}" > "${work}/${name}.out" 2>&1
        rc=$?
        grep -q '^before$' "${work}/${name}.out" && break
    done
    { [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; } && [ "$(cat "${work}/${name}.out")" = "before" ] ||
        { cat "${work}/${name}.out"; fail "${name}: the handle did not wait for its task (exit ${rc})"; }
done

cat > "${work}/panic.iron" <<'IRON'
import atomic

val turns = AtomicInt.new(0)

func pick(xs: [Int], i: Int) -> Int { return xs[i] }

func main() {
    val t = spawn("forever") { while true { turns.add(1) } }
    while turns.get() == 0 {
    }
    println("{pick([1, 2], 2)}")
}
IRON
cat > "${work}/leave.iron" <<'IRON'
import atomic
import os

val turns = AtomicInt.new(0)

func main() {
    val t = spawn("forever") { while true { turns.add(1) } }
    while turns.get() == 0 {
    }
    OS.exit(3)
}
IRON
build "${work}/panic.iron" panic
timeout -k 5 "${RUN_LIMIT}" "${work}/panic" > "${work}/panic.out" 2>&1
rc=$?
[ "${rc}" -ne 0 ] && [ "${rc}" -ne 124 ] && [ "${rc}" -ne 137 ] && grep -q 'index out of bounds' "${work}/panic.out" ||
    { cat "${work}/panic.out"; fail "a panic with a live handle (exit ${rc})"; }
build "${work}/leave.iron" leave
timeout -k 5 "${RUN_LIMIT}" "${work}/leave" > "${work}/leave.out" 2>&1
rc=$?
[ "${rc}" -eq 3 ] || { cat "${work}/leave.out"; fail "OS.exit with a live handle (exit ${rc}, not 3)"; }

cat > "${work}/lent.iron" <<'IRON'
object Book {
    var xs: [Int]
    var r: Int
    init() {
        self.xs = [1, 2]
        self.r = 3
    }
}

var book = Book()

func poke() { book.xs[0] = 70 }

func through(b: Book) -> Int {
    val t = spawn("poke") { poke() }
    return b.r
}

func main() {
    println("{through(book)}")
}
IRON
# (The checker refuses the program: E0380.)
build "${work}/lent.iron" lent --borrow-check=off
timeout -k 5 "${RUN_LIMIT}" "${work}/lent" > "${work}/lent.out" 2>&1
rc=$?
[ "${rc}" -ne 0 ] && [ "${rc}" -ne 124 ] && [ "${rc}" -ne 137 ] &&
    grep -q 'a value that is in use was changed' "${work}/lent.out" ||
    { cat "${work}/lent.out"; fail "a value changed under a call by a task whose handle ends in it (exit ${rc})"; }

programs="task_handle_end_waits task_handle_end_once task_handle_in_global_at_exit globals_wait_for_global_pool"

memcheck="no valgrind"
if command -v valgrind > /dev/null 2>&1; then
    for name in ${programs}; do
        f="${TESTS}/integration/v4/regressions/${name}.iron"
        build "${f}" "${name}"
        timeout -k 5 "${RUN_LIMIT}" valgrind -q --fair-sched=yes --error-exitcode=77 \
            "${work}/${name}" > "${work}/${name}.out" 2> "${work}/${name}.vg"
        rc=$?
        { [ "${rc}" -eq 0 ] && ! grep -qE '^==[0-9]+== ' "${work}/${name}.vg"; } ||
            { cat "${work}/${name}.vg"; fail "under valgrind (exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs under valgrind: ${f}"; }
    done
    memcheck="valgrind clean"
fi

printf 'func main() { println("ok") }\n' > "${work}/probe.iron"
tsan="no thread sanitizer"
if (cd "${work}" && IRON_CFLAGS="-fsanitize=thread -g -O1" "${IRONC}" build probe.iron -o probe) > /dev/null 2>&1 &&
    [ "$(timeout "${RUN_LIMIT}" "${work}/probe" 2> /dev/null)" = "ok" ]; then
    export IRON_CFLAGS="-fsanitize=thread -g -O1"
    for name in ${programs}; do
        f="${TESTS}/integration/v4/regressions/${name}.iron"
        build "${f}" "${name}.tsan"
        timeout -k 5 "${RUN_LIMIT}" "${work}/${name}.tsan" > "${work}/${name}.out" 2> "${work}/${name}.err"
        rc=$?
        { [ "${rc}" -eq 0 ] && ! grep -q 'WARNING: ThreadSanitizer' "${work}/${name}.err"; } ||
            { head -80 "${work}/${name}.err"; fail "under the thread sanitizer (exit ${rc}): ${f}"; }
        cmp -s "${work}/${name}.out" "${f%.iron}.expected" ||
            { diff "${work}/${name}.out" "${f%.iron}.expected"; fail "output differs under the thread sanitizer: ${f}"; }
    done
    tsan="thread sanitizer clean"
fi
echo "task_handle_end OK (2 hangs, 3 stops, 4 programs: ${memcheck}, ${tsan})"
