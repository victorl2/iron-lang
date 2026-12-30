#!/usr/bin/env bash
# A library function that leaves a task running with an object the caller
# holds (#2555, #2557): the caller learns it from the stub (`task-reads(T)`,
# `task-writes(T)`, `result-reads(T)`). Every consumer is checked against the
# stub and against the same program with the library's source in it, in the
# three modes, and gets one answer.
# Usage: stub_task_objects.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
IRONC="$(dirname "${IRON}")/ironc"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-stub-task-objects-XXXXXX)"
trap '[ -n "${KEEP:-}" ] || rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"

cat > iron.toml <<'TOML'
[package]
name = "feeds"
version = "0.1.0"
type = "lib"
TOML
cat > src/lib.iron <<'IRON'
pub object Cell {
    pub var v: Int
    pub init(v: Int) { self.v = v }
    pub func bump() { self.v += 1 }
}
pub interface Runs {
    func start()
}
pub object Own impl Runs {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    pub func start() {
        val c = self.c
        spawn("own") {
            c.bump()
            return 0
        }
    }
}
pub object Feed {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    pub func watch() {
        val c = self.c
        spawn("watch") { return c.v }
    }
    pub func fill() {
        val c = self.c
        spawn("fill") {
            c.bump()
            return 0
        }
    }
    pub func start() -> Task[Int] {
        val c = self.c
        val t = spawn("start") { return c.v }
        return t.take()
    }
    pub func now() -> Int {
        val c = self.c
        val t = spawn("now") { return c.v }
        return await t
    }
}
-- Values whose blocks run where the caller's value ends or is copied (#3684).
pub object Tail {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    drop {
        val c = self.c
        spawn("tail") { println("{c.v}") }
    }
}
pub object Mark {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    drop { self.c.v += 1 }
}
pub object Twin {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    copy { self.c.v += 1 }
}
-- A function value may put in a lock what it is given (#3890).
pub func give(f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    f(c)
    c.v += 1
}
pub func give_read(f: func(shared Cell) -> Void) -> Int {
    val c = shared Cell(0)
    f(c)
    return c.v
}
pub func relay(f: func(shared Cell) -> Void) { give(f) }
pub func give_last(f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    c.v += 1
    f(c)
}
-- A block that writes a global, of a type no consumer uses.
pub val LAST = shared Cell(0)
pub object Note {
    pub val n: Int
    pub init(n: Int) { self.n = n }
    drop { LAST.v = self.n }
}
pub object Quiet {
    pub val c: shared Cell
    pub init(c: shared Cell) { self.c = c }
    drop { println("quiet") }
}
pub func pass(c: shared Cell) {
    val m = Mark(c)
    println("pass")
}
pub object Tag[T] {
    pub val c: shared Cell
    pub val x: T
    pub init(c: shared Cell, x: T) {
        self.c = c
        self.x = x
    }
    drop {
        val c = self.c
        spawn("tag") { println("{c.v}") }
    }
}
pub object Sum[T] {
    pub val c: shared Cell
    pub val x: T
    pub init(c: shared Cell, x: T) {
        self.c = c
        self.x = x
    }
    drop { self.c.v += 1 }
}
-- An interface, and functions held by globals.
pub interface Tally {
    func up()
    readonly func now() -> Int
}
pub object Num impl Tally {
    var n: Int
    pub init() { self.n = 0 }
    pub func up() { self.n += 1 }
    pub readonly func now() -> Int { return self.n }
}
-- An implementor no consumer sees, with a block.
object Hidden impl Tally {
    val c: shared Cell
    init(c: shared Cell) { self.c = c }
    func up() { println("up") }
    readonly func now() -> Int { return 1 }
    drop {
        val c = self.c
        spawn("hidden") { println("{c.v}") }
    }
}
pub func hidden(c: shared Cell) -> Tally { return Hidden(c) }
-- A function an object keeps, called by a method.
pub object Hook {
    val f: func(shared Cell) -> Void
    pub init(f: func(shared Cell) -> Void) { self.f = f }
    pub readonly func call(c: shared Cell) {
        val f = self.f
        f(c)
    }
}
pub func tally() -> shared Tally {
    val x: Tally = Num()
    return shared x.copy()
}
func begin(c: shared Cell) { spawn("begin") { println("{c.v}") } }
pub val BEGIN: func(shared Cell) -> Void = begin
pub func run(c: shared Cell) { BEGIN(c) }
-- What these do with the result of a function they are given (#3699).
pub func hit(k: func() -> shared Cell) { k().v += 1 }
pub func relay_result(f: func(shared Cell) -> Void, k: func() -> shared Cell) { f(k()) }
pub func fetch(k: func() -> shared Cell) -> shared Cell { return k() }
pub func peek(k: func() -> shared Cell) -> Int { return k().v }
pub func watcher() -> func(shared Cell) -> Void {
    return func(c: shared Cell) {
        spawn("watcher") { return c.v }
    }
}
IRON
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB="${WORK}/lib/target/feeds.iron-stub"
[ -f "${STUB}" ] || fail "no stub written"
for item in 'task-reads(Cell)' 'task-writes(Cell)' 'result-reads(Cell)' 'writes-shared(k)' 'hands-part(k>f)' 'hands(k>result)' 'reads-within(k.*Cell)'; do
    grep -q "^ *//iron:summary .*${item}" "${STUB}" || { cat "${STUB}"; fail "the stub does not state ${item}"; }
done
cd "${WORK}"

COUNT=0
# $1: name, $2: ok, E0379 or over (correct, accepted with the source and
# refused with E0379 against the stub: name the issue), $3: what stands before `main`; the body of the marked `main` on stdin.
# The library without the declarations WITHOUT names, its lines kept. A task
# that captures an interface value may run any block of the program (E0380).
without() {
    awk -v names="${WITHOUT:-}" 'BEGIN { n = split(names, a, " ") }
        !gone { for (i = 1; i <= n; i++)
                    if ($0 ~ "^(pub )?(object|func) " a[i] "[ (]") gone = 1 }
        { print gone ? "" : $0 }
        gone && /}$/ && !/^ / { gone = 0 }' "$1"
}
both() {
    { printf '%s' "${3:-}"; printf '//iron:borrow\nfunc main() {\n    val cell = shared Cell(0)\n    var f = Feed(cell)\n'; cat; printf '}\n'; } > "$1.iron"
    {
        printf '%s\n' "-- @file: \"feeds.iron-stub\" @line: 1 @lines: $(wc -l < "${STUB}" | tr -d ' ')"
        without "${STUB}"
        printf '%s\n' '-- @file: "app.iron" @line: 1'
        cat "$1.iron"
    } > "$1-stub.iron"
    { without lib/src/lib.iron; cat "$1.iron"; } > "$1-source.iron"
    local side mode out rc want
    for side in stub source; do
        want="$2"
        [ "$2" != over ] || { [ "${side}" = source ] && want=ok || want=E0379; }
        for mode in "" --borrow-check=on --borrow-check=strict; do
            local packed=()
            [ "${side}" = source ] || packed=(--packed-source)
            out="$("${IRONC}" check ${mode:+"${mode}"} ${packed[@]+"${packed[@]}"} "$1-${side}.iron" 2>&1)"
            rc=$?
            if [ "${want}" = ok ]; then
                [ "${rc}" = 0 ] || { echo "${out}"; fail "$1, ${side} ${mode}: refused"; }
            else
                [ "${rc}" != 0 ] || fail "$1, ${side} ${mode}: accepted"
                [ "$(grep -oE '^error\[E[0-9]+\]' <<< "${out}" | sort -u)" = "error[${want}]" ] \
                    || { echo "${out}"; fail "$1, ${side} ${mode}: another error"; }
            fi
            COUNT=$((COUNT + 1))
        done
    done
}
both watch_write E0379 <<< '    f.watch()
    cell.bump()'
both fill_read E0379 <<< '    f.fill()
    println("{cell.v}")'
both start_late E0379 <<< '    val t = f.start()
    cell.bump()
    println("{await t}")'
both watcher_write E0379 <<< '    val w = watcher()
    w(cell)
    cell.bump()'
# The library's interface: its signature states what every type that
# implements it does (a consumer cannot add one, E0339).
# (#3914: against the stub a `Runs` may be a `Hidden`, which is a `Tally`.)
both runs_two over <<< '    var a: Runs = Own(shared Cell(1))
    var b: Runs = Own(shared Cell(2))
    a.start()
    b.start()'
both runs_twice E0379 <<< '    var a: Runs = Own(shared Cell(1))
    a.start()
    a.start()'
both watch_read ok <<< '    f.watch()
    println("{cell.v}")'
both write_first ok <<< '    cell.bump()
    f.watch()'
both start_awaited ok <<< '    val t = f.start()
    println("{await t}")
    cell.bump()'
both now ok <<< '    println("{f.now()}")
    cell.bump()'
both other_object ok <<< '    val mine = shared Cell(3)
    f.fill()
    mine.bump()
    println("{mine.v}")'
# What runs without its name being written.
both drop_starts E0379 <<< '    if true { val x = Tail(cell) println("in") }
    cell.bump()'
both drop_writes E0379 <<< '    val c = cell
    val x = Mark(c)
    val t = spawn("t") { println("{c.v}") return 0 }
    if true { val y = x println("in") }
    await t'
both copy_writes E0379 <<< '    val c = cell
    val x = Twin(c)
    val t = spawn("t") { println("{c.v}") return 0 }
    val y = x
    await t'
both callee_drops E0379 <<< '    val c = cell
    val t = spawn("t") { println("{c.v}") return 0 }
    pass(cell)
    await t'
both generic_starts E0379 <<< '    if true { val x = Tag(cell, 1) println("{x.x}") }
    cell.bump()'
both generic_writes E0379 <<< '    val c = cell
    val x = Sum(c, 1)
    val t = spawn("t") { println("{c.v}") return 0 }
    if true { val y = x println("{y.x}") }
    await t'
WITHOUT=Note both tally_up E0379 <<< '    val h = tally()
    val d = h
    val t = spawn("t") { println("{d.now()}") return 0 }
    h.up()
    await t'
both global_starts E0379 <<< '    BEGIN(cell)
    cell.bump()'
both global_in_callee E0379 <<< '    run(cell)
    cell.bump()'
both hidden_implementor E0379 <<< '    if true { val x = hidden(cell) println("{x.now()}") }
    cell.bump()'
both hook_starts E0379 'func go(c: shared Cell) { spawn("go") { println("{c.v}") } }
' <<< '    val q = Hook(go)
    q.call(cell)
    cell.bump()'
# The library uses what a function of the consumer returns.
GET='val G = shared Cell(0)
func get() -> shared Cell { return G }
func poke(c: shared Cell) { c.v += 1 }
func other() -> shared Cell { return shared Cell(1) }
func change() { fetch(get).v += 1 }
'
TASK='    val a = G
    val t = spawn("t") { println("{a.v}") return 0 }'
both result_written E0379 "${GET}" <<< "${TASK}
    hit(get)
    await t"
both result_given E0379 "${GET}" <<< "${TASK}
    relay_result(poke, get)
    await t"
both result_returned E0379 "${GET}" <<< "${TASK}
    change()
    await t"
both result_read ok "${GET}" <<< "${TASK}
    println(\"{peek(get)}\")
    await t"
both result_other ok "${GET}" <<< "${TASK}
    hit(other)
    relay_result(poke, other)
    await t"
# ... out of what a lambda captured (#3970), written and read.
BOX='object Tin { val c: shared Cell }
func go(b: shared Tin) { hit(func() -> shared Cell { return b.c }) }
func see(b: shared Tin) { println("{peek(func() -> shared Cell { return b.c })}") }
'
for way in 'go println("{z.v}")' 'see z.v += 1'; do
    both "captured_${way%% *}" E0379 "${BOX}" <<< "    val b = shared Tin(shared Cell(1))
    val z = b.c
    val t = spawn(\"t\") { ${way#* } return 0 }
    ${way%% *}(b)
    await t"
    both "captured_${way%% *}_other" ok "${BOX}" <<< "    val b = shared Tin(shared Cell(1))
    val z = shared Cell(1)
    val t = spawn(\"t\") { ${way#* } return 0 }
    ${way%% *}(b)
    await t"
done
both result_joined ok "${GET}" <<< "${TASK}
    await t
    relay_result(poke, get)"
both drop_joined ok <<< '    val c = cell
    val t = spawn("t") { println("{c.v}") return 0 }
    await t
    if true { val y = Mark(c) println("in") }'
both drop_quiet ok <<< '    val c = cell
    val x = Quiet(c)
    val t = spawn("t") { c.bump() return 0 }
    if true { val y = x println("in") }
    await t'
both block_elsewhere ok 'func total(c: shared Cell) -> Int {
    var a = 0
    for i in range(3) { a += c.v }
    return a
}
' <<< '    println("{total(cell)}")'
# What the library goes on using after the program's function put it in a lock.
SLOT='object Slot { val m: Mutex[shared Cell] }
func put(s: shared Slot) { CALL(func(c: shared Cell) { KEEP }) }
'
slot() {
    local text="${SLOT/CALL/$3}"
    both "$1" "$2" "${text/KEEP/$4}" <<< '    val s = shared Slot(Mutex(shared Cell(0)))
    val t = spawn("t") { for i in range(9) { s.m.lock().get().v += 1 } }
    put(s)
    await t
    println("{f.now()}")'
}
slot give_locks E0379 give 's.m.lock().set(c)'
slot relay_locks E0379 relay 's.m.lock().set(c)'
slot read_locks E0379 'val n = give_read' 's.m.lock().set(c)'
slot give_last_locks ok give_last 's.m.lock().set(c)'
slot give_other ok give 's.m.lock().set(shared Cell(c.v))'
echo "stub_task_objects OK: ${COUNT} checks"
