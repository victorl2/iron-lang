#!/usr/bin/env bash
# The end of a generated main while a task is still running (#1929): the
# globals and the runtime are not released, the process ends at once, and
# the runtime's leak reports (--debug-build, IRON_LEAK_CHECK=1) call what
# is left "still reachable", not "leaked". With every task over, the
# globals are released as before and the reports stay silent. The main of
# a test binary (--test) follows the same rule.
#
# Usage: exit_running_task_smoke.sh IRONC_BIN
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
fail() { echo "FAIL: $*"; exit 1; }

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
cd "${work}"

# A global that owns a heap block (never freed: the reports name it at
# every exit) and one that owns an rc block, a global with a `drop` block,
# and a task: awaited when the program is given an argument, left running
# forever otherwise.
cat > prog.iron <<'IRON'
import atomic
import os

object Node {
    val n: Int
}

object Res {
    val name: String

    drop {
        println("dropped {self.name}")
    }
}

val started = AtomicInt.new(0)
val stop = AtomicInt.new(0)
val node = heap Node(7)
val book = shared Node(8)
val res = Res("res")

func main(args: [String]) {
    val wait = args.len() > 0
    val h = spawn("worker") {
        started.set(1)
        while stop.get() == 0 {
        }
        return node.n + book.n
    }
    while started.get() == 0 {
    }
    if wait {
        stop.set(1)
        println("worker {await h}")
    }
    println("main ends")
}
IRON

# 1. The generated main releases only behind the runtime's answer.
"${IRONC}" build --emit-c prog.iron > emit.log 2>&1 || { cat emit.log; fail "emit-c"; }
c="$(ls .iron-build/*.c | head -1)"
grep -A4 'if (iron_runtime_release_at_exit()) {' "${c}" > guard.txt || fail "main does not ask iron_runtime_release_at_exit"
grep -q '__iron_module_deinit();' guard.txt || fail "the globals are not released behind the guard"
grep -q 'iron_runtime_shutdown();' guard.txt || fail "the runtime is not shut down behind the guard"
[ "$(grep -c '__iron_module_deinit();' "${c}")" = 1 ] || fail "the globals are released somewhere else too"
[ "$(grep -c 'iron_runtime_shutdown();' "${c}")" = 1 ] || fail "the runtime is shut down somewhere else too"

run() {   # run NAME EXPECTED_STATUS ARGS...: output in NAME.out and NAME.err
    local name=$1 want=$2; shift 2
    timeout 60 "$@" > "${name}.out" 2> "${name}.err"
    local rc=$?
    [ "${rc}" = "${want}" ] || { cat "${name}.out" "${name}.err"; fail "${name}: exit status ${rc}, expected ${want}"; }
}

# 2. A plain build. Task running: ends at once, no global dropped.
"${IRONC}" build prog.iron -o prog > build.log 2>&1 || { cat build.log; fail "build"; }
run running 0 ./prog
[ "$(cat running.out)" = "main ends" ] || { cat running.out; fail "task running: a global was dropped, or main did not end"; }
[ ! -s running.err ] || { cat running.err; fail "task running: unexpected error output"; }
# Task awaited: the globals are dropped.
run awaited 0 ./prog wait
[ "$(cat awaited.out)" = "$(printf 'worker 15\nmain ends\ndropped res')" ] || { cat awaited.out; fail "task awaited: the globals were not dropped"; }
[ ! -s awaited.err ] || { cat awaited.err; fail "task awaited: unexpected error output"; }

# 3. IRON_LEAK_CHECK=1: with the task running the heap block is reachable;
# with the task over it is the leak it always was.
IRON_LEAK_CHECK=1 run lc_running 0 ./prog
grep -q 'heap allocation(s) still reachable at exit \[IRON_LEAK_CHECK\]: 1 task(s) still running' lc_running.err ||
    { cat lc_running.err; fail "IRON_LEAK_CHECK, task running: no 'still reachable' report"; }
grep -q 'leaked' lc_running.err && { cat lc_running.err; fail "IRON_LEAK_CHECK, task running: reported as a leak"; }
IRON_LEAK_CHECK=1 run lc_awaited 0 ./prog wait
grep -q '1 heap allocation(s) leaked at exit \[IRON_LEAK_CHECK\]' lc_awaited.err ||
    { cat lc_awaited.err; fail "IRON_LEAK_CHECK, task awaited: the leak is not reported"; }

# 4. The debug allocator: the heap and the rc reports.
if "${IRONC}" build --debug-build prog.iron -o prog_dbg > build_dbg.log 2>&1; then
    run dbg_running 0 ./prog_dbg
    [ "$(cat dbg_running.out)" = "main ends" ] || { cat dbg_running.out; fail "debug build, task running: output"; }
    grep -q 'heap allocation(s) still reachable at exit: 1 task(s) still running' dbg_running.err ||
        { cat dbg_running.err; fail "debug build, task running: no 'still reachable' heap report"; }
    grep -q 'rc allocation(s) still reachable at exit: 1 task(s) still running' dbg_running.err ||
        { cat dbg_running.err; fail "debug build, task running: no 'still reachable' rc report"; }
    grep -q 'leaked' dbg_running.err && { cat dbg_running.err; fail "debug build, task running: reported as a leak"; }
    run dbg_awaited 0 ./prog_dbg wait
    grep -q '1 heap allocation(s) leaked at exit' dbg_awaited.err ||
        { cat dbg_awaited.err; fail "debug build, task awaited: the heap leak is not reported"; }
    grep -q 'rc allocation' dbg_awaited.err && { cat dbg_awaited.err; fail "debug build, task awaited: an rc block reported"; }
    grep -q 'still reachable' dbg_awaited.err && { cat dbg_awaited.err; fail "debug build, task awaited: reported as reachable"; }
else
    cat build_dbg.log; fail "debug build"
fi

# 5. The main of a test binary.
cat > tests.iron <<'IRON'
import atomic

object Res {
    val name: String

    drop {
        println("dropped {self.name}")
    }
}

val started = AtomicInt.new(0)
val stop = AtomicInt.new(0)
val res = Res("res")

test "finishes its task" {
    val h = spawn("short") {
        return 2
    }
    assert_eq(await h, 2)
}

test "leaves a task running" {
    val h = spawn("forever") {
        started.set(1)
        while stop.get() == 0 {
        }
        return 1
    }
    while started.get() == 0 {
    }
}
IRON
"${IRONC}" build --test tests.iron -o tests_bin > build_test.log 2>&1 || { cat build_test.log; fail "build --test"; }
run t_first 0 ./tests_bin --iron-test 0
grep -q '^dropped res$' t_first.out || { cat t_first.out; fail "test binary, tasks over: the globals were not dropped"; }
run t_second 0 ./tests_bin --iron-test 1
grep -q 'dropped' t_second.out && { cat t_second.out; fail "test binary, task running: a global was dropped"; }

echo "exit_running_task_smoke OK"
