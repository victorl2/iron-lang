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
pub func relay(f: func(shared Cell) -> Void, k: func() -> shared Cell) { f(k()) }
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
for item in 'task-reads(Cell)' 'task-writes(Cell)' 'result-reads(Cell)' 'writes-shared(k)' 'hands-part(k>f)' 'hands(k>result)'; do
    grep -q "^ *//iron:summary .*${item}" "${STUB}" || { cat "${STUB}"; fail "the stub does not state ${item}"; }
done
cd "${WORK}"

COUNT=0
# $1: name, $2: ok, E0379 or E0379+E0380, $3: what stands before `main`; the body of the marked `main` on stdin.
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
    local side mode out rc
    for side in stub source; do
        # SOURCE: what the source gives where it knows more than the stub.
        local want="$2"
        [ "${side}" = stub ] || want="${SOURCE:-$2}"
        for mode in "" --borrow-check=on --borrow-check=strict; do
            local packed=()
            [ "${side}" = source ] || packed=(--packed-source)
            out="$("${IRONC}" check ${mode:+"${mode}"} ${packed[@]+"${packed[@]}"} "$1-${side}.iron" 2>&1)"
            rc=$?
            if [ "${want}" = ok ]; then
                [ "${rc}" = 0 ] || { echo "${out}"; fail "$1, ${side} ${mode}: refused"; }
            else
                [ "${rc}" != 0 ] || fail "$1, ${side} ${mode}: accepted"
                [ "$(grep -oE '^error\[E[0-9]+\]' <<< "${out}" | grep -oE 'E[0-9]+' | sort -u | paste -sd+ -)" = "${want}" ] \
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
both runs_two ok <<< '    var a: Runs = Own(shared Cell(1))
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
# A local of an interface type ends the object it was declared with only when
# that is written there and nothing can replace it (held_type, borrow_runs.c).
# Num has no block. Hidden's reads the cell in a task, beside the write below.
REPLACES='func make(c: shared Cell) -> Tally { return hidden(c) }
func put(var t: Tally, c: shared Cell) { t = hidden(c) }
func pass_on(var t: Tally, c: shared Cell) { put(t, c) }
func aim(p: *Tally) { println("{p.now()}") }
'
both held_kept ok "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        x.up()
        println("{x.now()}")
    }
    cell.bump()'
both held_assigned E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        x = hidden(cell)
        println("{x.now()}")
    }
    cell.bump()'
both held_assigned_in_a_loop E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        for i in range(2) {
            println("{x.now()}")
            x = hidden(cell)
        }
    }
    cell.bump()'
both held_given_as_var E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        put(x, cell)
        println("{x.now()}")
    }
    cell.bump()'
both held_given_on_as_var E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        pass_on(x, cell)
        println("{x.now()}")
    }
    cell.bump()'
both held_set_by_a_closure E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val g = func() { x = hidden(cell) }
        g()
        println("{x.now()}")
    }
    cell.bump()'
both held_given_by_a_closure E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val g = func() { put(x, cell) }
        g()
    }
    cell.bump()'
both held_made_by_a_call E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = make(cell)
        println("{x.now()}")
    }
    cell.bump()'
both held_of_a_match E0379 "${REPLACES}" <<< '    if true {
        val x: Tally = match cell.v {
            0 -> Num()
            else -> hidden(cell)
        }
        println("{x.now()}")
    }
    cell.bump()'
both held_of_an_if E0379 "${REPLACES}" <<< '    if true {
        var x: Tally
        if cell.v == 0 { x = Num() } else { x = hidden(cell) }
        println("{x.now()}")
    }
    cell.bump()'
both held_addressed E0374+E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val p = Ptr.of(x)
    }
    cell.bump()'
both held_by_a_pointer E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val p: *Tally = x
        println("{p.now()}")
    }
    cell.bump()'
# (A checked pointer is read-only: `aim` cannot replace what it is given.)
both held_given_to_a_pointer ok "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        aim(x)
    }
    cell.bump()'
both held_hidden_given_to_a_pointer E0379 "${REPLACES}" <<< '    if true {
        var x: Tally = hidden(cell)
        aim(x)
    }
    cell.bump()'
both held_set_by_a_task E0379+E0380 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val t = spawn("t") {
            x = hidden(cell)
            return 1
        }
        println("{await t}")
    }
    cell.bump()'
both held_by_a_task E0379+E0380 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        val t = spawn("t") { return x.now() }
        println("{await t}")
    }
    cell.bump()'
both held_by_turns E0379+E0380 "${REPLACES}" <<< '    if true {
        var x: Tally = Num()
        for i in range(2) parallel { println("{x.now()}") }
    }
    cell.bump()'
# The same where no implementor's block does harm: the source shows it, the
# stub states that some hidden type may have one.
OTHERS='func other(c: shared Cell) -> Runs { return Own(c) }
func swap_in(var r: Runs) { r = Own(shared Cell(3)) }
func swap_on(var r: Runs) { swap_in(r) }
'
both runs_kept ok "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    a.start()'
SOURCE=ok both runs_assigned E0379 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    a = other(shared Cell(2))
    a.start()'
SOURCE=ok both runs_given_as_var E0379 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    swap_in(a)
    a.start()'
SOURCE=ok both runs_given_on_as_var E0379 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    swap_on(a)
    a.start()'
SOURCE=ok both runs_set_by_a_closure E0379 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    val g = func() { a = other(shared Cell(2)) }
    g()
    a.start()'
SOURCE=ok both runs_called_by_a_closure E0379 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    val g = func() { a.start() }
    g()'
SOURCE=ok both runs_made_by_a_call E0379 "${OTHERS}" <<< '    var a: Runs = other(shared Cell(1))
    a.start()'
SOURCE=ok both runs_of_a_match E0379 "${OTHERS}" <<< '    var a: Runs = match cell.v {
        0 -> Own(shared Cell(1))
        else -> other(shared Cell(2))
    }
    a.start()'
SOURCE=ok both runs_of_an_if E0379 "${OTHERS}" <<< '    var a: Runs
    if cell.v == 0 { a = Own(shared Cell(1)) } else { a = other(shared Cell(2)) }
    a.start()'
SOURCE=E0374 both runs_addressed E0374+E0379 <<< '    var a: Runs = Own(shared Cell(1))
    val p = Ptr.of(a)
    a.start()'
SOURCE=ok both runs_given_to_a_pointer E0379 'func aim(p: *Runs) { println("p") }
' <<< '    var a: Runs = Own(shared Cell(1))
    aim(a)
    a.start()'
SOURCE=E0380 both runs_in_a_task E0379+E0380 "${OTHERS}" <<< '    var a: Runs = Own(shared Cell(1))
    val t = spawn("t") {
        a.start()
        return 1
    }
    println("{await t}")'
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
    relay(poke, get)
    await t"
both result_returned E0379 "${GET}" <<< "${TASK}
    change()
    await t"
both result_read ok "${GET}" <<< "${TASK}
    println(\"{peek(get)}\")
    await t"
both result_other ok "${GET}" <<< "${TASK}
    hit(other)
    relay(poke, other)
    await t"
both result_joined ok "${GET}" <<< "${TASK}
    await t
    relay(poke, get)"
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
echo "stub_task_objects OK: ${COUNT} checks"
