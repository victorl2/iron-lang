#!/usr/bin/env bash
# Edits that change what a function's check reads without touching the
# function, its callees' bodies or any type it names: a warm cache must
# report what a run without the cache reports.
# Usage: borrow_cache_stale.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
export PATH="$(dirname "${IRON}"):${PATH}"
# These programs are smaller than the size below which no table is kept
# (IRON_BORROW_CACHE_MIN_FUNCS): without this nothing here is cached, and
# every "warm" run is a run without the cache.
export IRON_BORROW_CACHE_MIN_FUNCS=0
WORK="$(mktemp -d -t iron-borrow-stale-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/pkg/src"
cd "${WORK}/pkg"
printf '[package]\nname = "stale"\nversion = "0.1.0"\nborrow_check = "on"\n' > iron.toml

# ── A function value shows another function (#2582) ────────────────────────
# `walk` loops over a list while it runs what it is given. `main` gives it a
# global `val`, what `pick` returns, or what a function value returns: what
# changes the list is named in another unit, which alone is edited.
valued_with() {   # $1: the initializer of `hook`; $2: what `pick` returns; $3: the argument in main
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
func grow() { xs.push(name(3)) }
func nop() {}
val hook: func() -> Void = $1
func pick() -> func() -> Void { return $2 }
func walk(f: func() -> Void) -> Int {
    var n = 0
    for x in xs {
        f()
        n += x.len()
    }
    return n
}
func main() { println("{walk($3)}") }
IRON
}
# (`check` keeps its results in a table of its own, check_reuse.c: `build`, which
# asks the one of the borrow checker, is run too.)
valued() {   # $1: the harmless function; $2: the one that changes the list; $3: global or returned; $4: check or build
    local arg=hook
    [ "$3" = returned ] && arg='pick()'
    local from=$3
    put() { if [ "${from}" = returned ]; then valued_with nop "$1" "${arg}"; else valued_with "$1" nop "${arg}"; fi; }
    put "$1"
    "${IRON}" "$4" > cold.txt 2>&1 || { cat cold.txt; fail "valued ($*): the first program was rejected"; }
    put "$2"
    "${IRON}" "$4" --no-borrow-cache > plain.txt 2>&1 && fail "valued ($*): uncached, accepted"
    grep -q 'E0377' plain.txt || { cat plain.txt; fail "valued ($*): uncached, no E0377"; }
    "${IRON}" "$4" > warm.txt 2>&1 && fail "valued ($*): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "valued ($*): warm and uncached differ"; }
    put "$1"
    "${IRON}" "$4" > back.txt 2>&1 || { cat back.txt; fail "valued ($*): a warm cache rejected the first program"; }
}
for where in global returned; do
    for how in check build; do
        valued nop grow "${where}" "${how}"
        valued 'func() { nop() }' 'func() { grow() }' "${where}" "${how}"
    done
done

# ── A type starts implementing an interface ───────────────────────────────
# `use` calls `get` through the interface. `Keep.get` hands its argument
# back; while `Keep` is not a `Src`, the call cannot reach it.
source_with() {   # $1: what follows `object Keep `
    cat > src/main.iron <<IRON
object P {
    var hp: Int
    init(hp: Int) {
        self.hp = hp
    }
}
interface Src {
    func get(p: *P) -> *P
}

object Fresh impl Src {
    val own: P
    func get(p: *P) -> *P {
        return self.own
    }
}

object Keep $1{
    val own: P
    func get(p: *P) -> *P {
        return p
    }
}

func use(var s: Src) -> Int {
    val base = P(1)
    var q: *P = base
    if base.hp > 0 {
        val t = P(5)
        q = s.get(t)
    }
    return q.hp
}

func main() {
    var f = Fresh(P(2))
    println("{use(f)}")
}
IRON
}
source_with ""
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "the first program was rejected"; }
source_with "impl Src "
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "uncached: the second program was accepted"
grep -q 'E0376' plain.txt || { cat plain.txt; fail "uncached: no E0376"; }
"${IRON}" check > warm.txt 2>&1 && fail "a warm cache accepted a call that reaches Keep.get"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "warm and uncached differ"; }

# ── Another function puts an object in two locks (#3700) ──────────────────
# `main` names no lock: its two calls are ordered while every value the
# program puts in a lock is new. `other` is called by nobody `main` calls.
locks_with() {   # $1: what `other` puts in the second lock
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object En {
    val a: Mutex[shared Cell]
    val b: Mutex[shared Cell]
    readonly func hit(k: Int) {
        if k == 0 { self.a.lock().get().v += 1 } else { self.b.lock().get().v += 1 }
    }
}
func other() -> Int {
    val c = shared Cell(0)
    val e = shared En(Mutex(c), Mutex($1))
    e.hit(0)
    return 1
}
func main() {
    val e = shared En(Mutex(shared Cell(0)), Mutex(shared Cell(0)))
    val t = spawn("t") {
        e.hit(0)
        return 1
    }
    e.hit(1)
    println("{await t}")
}
IRON
}
locks_with "shared Cell(1)"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "locks: the first program was rejected"; }
locks_with "c"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "locks, uncached: one object in two locks was accepted"
grep -q 'E0379' plain.txt || { cat plain.txt; fail "locks, uncached: no E0379"; }
"${IRON}" check > warm.txt 2>&1 && fail "locks: a warm cache kept the answer of before"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "locks: warm and uncached differ"; }

# ── A task of a callee gives up the lock of its object (#3702) ────────────
# The caller `main` is not edited, and the fact of `go` stays "a task writes a
# `Cell`", started on the same line: only whether the lock is held changes.
left_with() {   # $1: what the task of `go` does
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Bx {
    val m: Mutex[shared Cell]
    init(v: shared Cell) { self.m = Mutex(v) }
    readonly func put() { self.m.lock().get().v += 1 }
}
func of(b: shared Bx) -> threadsafe func() -> Void {
    return func() { b.put() }
}
func go(b: shared Bx, c: shared Cell) {
    val h = of(b)
    spawn("left") { $1 }
}
func main() {
    val c = shared Cell(0)
    val b = shared Bx(shared Cell(0))
    for i in range(3) { go(b, c) }
}
IRON
}
left_with "h()"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "left: the first program was rejected"; }
left_with "c.v += 1"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "left, uncached: a write under no lock was accepted"
grep -q 'E0379' plain.txt || { cat plain.txt; fail "left, uncached: no E0379"; }
"${IRON}" check > warm.txt 2>&1 && fail "left: a warm cache kept the answer of before"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "left: warm and uncached differ"; }

# ── The task is left by an `init` or a `drop` block (#3702) ───────────────
# No call in `main` names what starts the task, and `deep`, which `main` does
# not call itself, is the one function edited: it puts one object in two locks.
# (With the report, which has the whole library checked: `main` was loaded then.)
filled_with() {   # $1: the second object of `deep`; $2: the type; $3: its use
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object D {
    val c: shared Cell
    val n: Int
}
object Bx {
    val m: Mutex[D]
    init(v: D) { self.m = Mutex(v) }
    readonly func put() { self.m.lock().get().c.v += 1 }
}
func of(b: shared Bx) -> threadsafe func() -> Void {
    return func() { b.put() }
}
func go(b: shared Bx) {
    val h = of(b)
    spawn("left") { h() }
}
func deep(a: shared Bx, b: shared Bx) {
    val c = shared Cell(0)
    a.m.lock().set(D(c, 1))
    b.m.lock().set(D($1, 1))
}
func setup(a: shared Bx, b: shared Bx) { deep(a, b) }
$2
func main() {
    val b1 = shared Bx(D(shared Cell(0), 1))
    val b2 = shared Bx(D(shared Cell(0), 1))
    setup(b1, b2)
    val bs = [b1, b2]
    $3
    bs[1].put()
}
IRON
}
for by in init drop; do
    if [ "${by}" = init ]; then
        type='object Wk {
    val n: Int
    init(b: shared Bx) {
        self.n = 1
        go(b)
    }
}'
        use='println("{Wk(bs[0]).n}")'
    else
        type='object Wk {
    val b: shared Bx
    drop { go(self.b) }
}'
        use='if true { val x = Wk(bs[0]) }'
    fi
    filled_with "shared Cell(1)" "${type}" "${use}"
    "${IRON}" check --report-borrow=json > cold.txt 2>&1 || { cat cold.txt; fail "${by}: the first program was rejected"; }
    filled_with "c" "${type}" "${use}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "${by}, uncached: one object in two locks was accepted"
    grep -q 'E0379' plain.txt || { cat plain.txt; fail "${by}, uncached: no E0379"; }
    "${IRON}" check --report-borrow=json > warm.txt 2>&1 && fail "${by}: a warm cache kept the answer of before"
    grep -q 'E0379' warm.txt || { cat warm.txt; fail "${by}: no E0379 with a warm cache"; }
done

# ── A function reached through a `val` changes what it does (#1763) ───────
# `walk` and `main` are not edited. `walk` calls `helper` through a `val`
# in a loop over `items`; `each` runs what it is given through a `val`
# bound to its parameter; a task calls `tick` through a `val`.
values_with() {   # $1: the list `helper` replaces; $2: the body of `each`'s loop; $3: `tick`'s body
    cat > src/main.iron <<IRON
var items: [Int] = [1, 2]
var other: [Int] = [3]
var hits: Int = 0

func helper() {
    $1 = []
}

func helper_at(n: Int) {
    items = []
}

func eat(n: Int) {
}

func each(f: func(Int) -> Void) {
    val g = f
    for it in items {
        $2
    }
    g(0)
}

func tick() {
    $3
}

func walk() {
    val f = helper
    for x in items {
        f()
    }
}

func feed() {
    val f = helper_at
    each(f)
}

func main() {
    walk()
    feed()
    val t = spawn("w") {
        val f = tick
        f()
        return 0
    }
    hits = hits + 1
    await t
}
IRON
}
values_with "other" "eat(it)" "eat(1)"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "function values: the first program was rejected"; }
for edit in walk each task; do
    case "${edit}" in
        walk) values_with "items" "eat(it)" "eat(1)"; code=E0377 ;;
        each) values_with "other" "g(it)" "eat(1)"; code=E0377 ;;
        task) values_with "other" "eat(it)" "hits = hits + 1"; code=E0380 ;;
    esac
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "function values (${edit}): uncached, accepted"
    grep -q "${code}" plain.txt || { cat plain.txt; fail "function values (${edit}): uncached, no ${code}"; }
    "${IRON}" check > warm.txt 2>&1 && fail "function values (${edit}): a warm cache accepted the edit"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "function values (${edit}): warm and uncached differ"; }
    values_with "other" "eat(it)" "eat(1)"
    "${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "function values (${edit}): the first program is rejected after the edit was undone"; }
done

# ── What a `threadsafe func` does changes (#2175) ─────────────────────────
# `main` is not edited, and starts no task. It makes a `threadsafe func` of
# `reader`, which reads `seen`, and of the global `val`s `held` and
# `held_lambda`; it gives `noisy` to `plain_run` and stores it in `Hooks`.
# `late` is called by nothing.
promise_with() {   # $1: `late`'s body; $2: what `held` is; $3: what the lambda of
                   # `held_lambda` calls; $4: before `func` in `plain_run`'s parameter;
                   # $5: the same in the field of `Hooks`
    cat > src/main.iron <<IRON
var hits: Int = 0
var seen: Int = 0

func eat(n: Int) {
}

func quiet() {
    eat(1)
}

func noisy() {
    hits = hits + 1
}

func reader() {
    eat(seen)
}

func late() {
    $1
}

val held = $2
val held_lambda = func() { $3() }

object Hooks {
    val f: $5func() -> Void
}

func run(f: threadsafe func() -> Void) {
    f()
}

func plain_run(f: $4func() -> Void) {
    f()
}

func main() {
    run(reader)
    run(held)
    run(held_lambda)
    plain_run(noisy)
    val h = Hooks(noisy)
    h.f()
}
IRON
}
promise_with "eat(1)" "quiet" "quiet" "" ""
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "threadsafe func: the first program was rejected"; }
for edit in written global lambda parameter field; do
    case "${edit}" in
        written)   promise_with "seen = seen + 1" "quiet" "quiet" "" "" ;;
        global)    promise_with "eat(1)" "noisy" "quiet" "" "" ;;
        lambda)    promise_with "eat(1)" "quiet" "noisy" "" "" ;;
        parameter) promise_with "eat(1)" "quiet" "quiet" "threadsafe " "" ;;
        field)     promise_with "eat(1)" "quiet" "quiet" "" "threadsafe " ;;
    esac
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "threadsafe func (${edit}): uncached, accepted"
    grep -q 'E0380' plain.txt || { cat plain.txt; fail "threadsafe func (${edit}): uncached, no E0380"; }
    "${IRON}" check > warm.txt 2>&1 && fail "threadsafe func (${edit}): a warm cache accepted the edit"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "threadsafe func (${edit}): warm and uncached differ"; }
    promise_with "eat(1)" "quiet" "quiet" "" ""
    "${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "threadsafe func (${edit}): the first program is rejected after the edit was undone"; }
done

# ── What the turns of a parallel `for` do to globals (#2325) ───────────────
# A build with no marker and `borrow_check = "off"`: `main` runs `bump` in the
# turns of a parallel `for`, and `bump` writes a global. The loop is an
# error (E0380) unless a lock could order the turns, and whether one could
# is read from outside `main` and `bump`: the type of a global that `bump`
# names, and what a function two calls down does. A lock orders them where it
# may be held (#3811): an atomic from its first use on, and a `Mutex` that a
# loop asks. The call of an interface ends what is known of a turn (#3818), so
# that the locks alone decide.
printf '[package]\nname = "stale"\nversion = "0.1.0"\nborrow_check = "off"\n' > iron.toml
turns_with() {   # $1: the type of Desk.gate  $2: its value  $3: the body of `side`
    cat > src/main.iron <<IRON
import atomic

func eat(n: Int) {
}

extern func outside_lock()

interface Eater {
    readonly func eats()
}
object Mouth impl Eater {
    val n: Int
    readonly func eats() { eat(self.n) }
}
func feed(e: Eater) {
    e.eats()
}

var hits = 0

object Desk {
    val gate: $1
    val k: Int
}

val DESK = shared Desk($2, 1)
val GATE = Mutex(0)

func side() {
    $3
}

func middle() {
    side()
}

func bump() {
    eat(DESK.k)
    feed(Mouth(1))
    middle()
    hits = hits + 1
}

func main() {
    for i in range(8) parallel {
        bump()
    }
    println("{hits}")
}
IRON
}
seize_flag='while not DESK.gate.compare_and_set(false, true) {}'
seize_gate='while true {
        val g = GATE.lock()
        if g.get() == 0 {
            g.set(1)
            return
        }
    }'
turns_with "AtomicBool" "AtomicBool.new(false)" "${seize_flag}"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "turns and globals: the first program was rejected"; }
for start in field guarded foreign; do
    # each start is accepted for one reason, and the edit takes it away
    case "${start}" in
        field)   turns_with "AtomicBool" "AtomicBool.new(false)" "${seize_flag}" ;;
        guarded) turns_with "Int" "0" "${seize_gate}" ;;
        foreign) turns_with "Int" "0" "outside_lock()" ;;
    esac
    "${IRON}" check > first.txt 2>&1 || { cat first.txt; fail "turns and globals (${start}): the first program was rejected"; }
    turns_with "Int" "0" "eat(1)"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "turns and globals (${start}): uncached, accepted"
    grep -q 'E0380' plain.txt || { cat plain.txt; fail "turns and globals (${start}): uncached, no E0380"; }
    "${IRON}" check > warm.txt 2>&1 && fail "turns and globals (${start}): a warm cache accepted the edit"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "turns and globals (${start}): warm and uncached differ"; }
    # and back: a warm cache must not keep the rejection
    case "${start}" in
        field)   turns_with "AtomicBool" "AtomicBool.new(false)" "${seize_flag}" ;;
        guarded) turns_with "Int" "0" "${seize_gate}" ;;
        foreign) turns_with "Int" "0" "outside_lock()" ;;
    esac
    "${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "turns and globals (${start}): rejected after the edit was undone"; }
done

# ── Two turns that come to one object (#3818) ──────────────────────────────
# Which element a turn writes is read from bodies two calls down, and from the
# value of a global.
choosing_with() {   # $1: what `chosen` gives  $2: the number of turns
    cat > src/main.iron <<IRON
object Page {
    var n: Int
    init() { self.n = 0 }
}

val PAGES: [shared Page] = [shared Page(), shared Page(), shared Page(), shared Page()]
val TURNS = $2

func chosen(k: Int) -> Int {
    return $1
}

func touch(i: Int) {
    val h = PAGES[chosen(i)]
    h.n += 1
}

func main() {
    for i in range(TURNS) parallel {
        touch(i)
    }
    println("{PAGES[0].n}")
}
IRON
}
for start in callee count; do
    choosing_with "k % 4" "4"
    "${IRON}" check > first.txt 2>&1 || { cat first.txt; fail "two turns (${start}): the first program was rejected"; }
    case "${start}" in
        callee) choosing_with "k % 2" "4" ;;
        count)  choosing_with "k % 4" "8" ;;
    esac
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "two turns (${start}): uncached, accepted"
    grep -q 'E0380' plain.txt || { cat plain.txt; fail "two turns (${start}): uncached, no E0380"; }
    "${IRON}" check > warm.txt 2>&1 && fail "two turns (${start}): a warm cache accepted the edit"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "two turns (${start}): warm and uncached differ"; }
    choosing_with "k % 4" "4"
    "${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "two turns (${start}): rejected after the edit was undone"; }
done

# ── Which lock a function takes (#3829) ────────────────────────────────────
# The odd turns take their lock two calls down: the one of the even turns, or
# another one.
locking_with() {   # $1: the lock `odd` takes
    cat > src/main.iron <<IRON
import mutex

var hits = 0
val LEFT = Mutex(0)
val RIGHT = Mutex(0)

func bump() { hits += 1 }

func even() {
    val g = LEFT.lock()
    bump()
}

func odd() {
    val g = $1.lock()
    bump()
}

func turn(i: Int) {
    if i % 2 == 0 { even() } else { odd() }
}

func main() {
    for i in range(8) parallel {
        turn(i)
    }
    println("{hits}")
}
IRON
}
locking_with "LEFT"
"${IRON}" check > first.txt 2>&1 || { cat first.txt; fail "two locks: the first program was rejected"; }
locking_with "RIGHT"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "two locks: uncached, accepted"
grep -q 'E0380' plain.txt || { cat plain.txt; fail "two locks: uncached, no E0380"; }
"${IRON}" check > warm.txt 2>&1 && fail "two locks: a warm cache accepted the edit"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "two locks: warm and uncached differ"; }
locking_with "LEFT"
"${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "two locks: rejected after the edit was undone"; }

# ── A global list gets another name (#3284) ────────────────────────────────
# `refill` has a parallel `for` whose turns write their own elements of `G`,
# which is right as long as no task can have the list under another name.
# Neither `refill` nor what it calls is edited: `other`, which it never
# meets, begins to lend the list to a function that runs `refill` beside a
# task.
owned_with() {   # $1: what `other` does
    cat > src/main.iron <<IRON
var G: [Int] = [0, 0, 0, 0]

//iron:borrow
func refill() {
    for i in range(4) parallel {
        G[i] = i
    }
}

func show(xs: [Int]) {
    println("{xs[0]}")
}

func beside(xs: [Int]) {
    val t = spawn("reader") {
        println("{xs[0]}")
        return 0
    }
    refill()
    await t
}

func other() {
    $1
}

func main() {
    refill()
    other()
}
IRON
}
owned_with "show(G)"
"${IRON}" check > first.txt 2>&1 || { cat first.txt; fail "own element of a global: the first program was rejected"; }
owned_with "beside(G)"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "own element of a global: uncached, accepted"
grep -q 'E0380' plain.txt || { cat plain.txt; fail "own element of a global: uncached, no E0380"; }
"${IRON}" check > warm.txt 2>&1 && fail "own element of a global: a warm cache accepted the edit"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "own element of a global: warm and uncached differ"; }
owned_with "show(G)"
"${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "own element of a global: rejected after the edit was undone"; }

# ── A function that is only given changes what it does (#2666) ────────────
# `main`, the function that calls its parameter and the method that holds
# the view are not edited: `touch` is, and it is given as a value, to a
# function parameter that is called with the handle, by itself or by a
# function that is given in turn.
printf '[package]\nname = "stale"\nversion = "0.1.0"\nborrow_check = "on"\n' > iron.toml
places_with() {   # $1: what `touch` does to its handle; $2: the call in main
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Book {
    var items: [String]
    init() { self.items = [name(30), name(31)] }
    func more() {
        for i in range(100) { self.items.push(name(i)) }
    }
    func peek() { println("{self.items.len()}") }
    func both(o: shared Book) {
        val v = self.items.view()
        touch(o)
        println(v[0].upper())
    }
    func hc(q: func(shared Book) -> Void, o: shared Book) {
        val v = self.items.view()
        q(o)
        println(v[0].upper())
    }
    func hw(o: shared Book) {
        val v = self.items.view()
        ap1(touch, o)
        println(v[0].upper())
    }
}
func touch(o: shared Book) { $1 }
func w2(x: shared Book, y: shared Book) { x.both(y) }
func ap(q: func(shared Book, shared Book) -> Void, x: shared Book) { q(x, x) }
func ap1(q: func(shared Book) -> Void, x: shared Book) { q(x) }
func gi(o: shared Book) { ap1(touch, o) }
func z1(q: func(shared Book) -> Void, x: shared Book) { x.hc(q, x) }
func top(r: func(func(shared Book) -> Void, shared Book) -> Void, q: func(shared Book) -> Void, x: shared Book) { r(q, x) }
func z(q: func(shared Book) -> Void) {
    val n = shared Book()
    n.hc(q, n)
}
func main() {
    val b = shared Book()
    $2
}
IRON
}
for call in 'ap(w2, b)' 'b.hc(touch, b)' 'b.hc(gi, b)' 'top(z1, touch, b)' 'z(touch)' 'b.hw(b)'; do
    places_with "o.peek()" "${call}"
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "places (${call}): the first program was rejected"; }
    places_with "o.more()" "${call}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "places (${call}): uncached, accepted"
    grep -q 'E0377' plain.txt || { cat plain.txt; fail "places (${call}): uncached, no E0377"; }
    "${IRON}" check > warm.txt 2>&1 && fail "places (${call}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "places (${call}): warm and uncached differ"; }
    # and back
    places_with "o.peek()" "${call}"
    "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "places (${call}): a warm cache rejected the first program"; }
done

# ── A function named only by the one that runs it with another (#2991) ────
# `main` gives `ap` to `relay`, which gives it `inner`: `main` names neither
# `inner` nor the list, and `inner` alone is edited.
relayed_with() {   # $1: the body of `inner`
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Row {
    var tag: String
    init(s: String) { self.tag = s }
}
func put_under(r: Row, m: ViewMut[Row]) -> Int {
    m[0] = Row(name(6))
    return r.tag.upper().len()
}
func inner(v: View[Row], m: ViewMut[Row]) -> Int {
    $1
}
func relay(a: func(func(View[Row], ViewMut[Row]) -> Int) -> Int) -> Int { return a(inner) }
func ap(g: func(View[Row], ViewMut[Row]) -> Int) -> Int {
    var rows = [Row(name(1)), Row(name(2))]
    return g(rows.view(), rows.view_mut())
}
func main() { println("{relay(ap)}") }
IRON
}
quiet_inner='return v[0].tag.len() + m.len()'
relayed_with "${quiet_inner}"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "relayed: the first program was rejected"; }
relayed_with "return put_under(v[0], m)"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "relayed: uncached, accepted"
grep -q 'E0377' plain.txt || { cat plain.txt; fail "relayed: uncached, no E0377"; }
"${IRON}" check > warm.txt 2>&1 && fail "relayed: a warm cache accepted"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "relayed: warm and uncached differ"; }
relayed_with "${quiet_inner}"
"${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "relayed: a warm cache rejected the first program"; }

# ── A callee starts to give back the function it is given (#2148) ─────────
# `run` lends a list while it runs what `pick` gives back, or what the
# `init` of `Job` keeps: `main` names neither, and one of them is edited.
kept_with() {   # $1: what `pick` returns; $2: what `Job` keeps
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func nop() {}
func after(xs: [String], f: func() -> Void) -> Int {
    f()
    return xs[0].upper().len()
}
object Bag {
    var items: [String]
    init() { self.items = [name(1)] }
}
object Job {
    val cb: func() -> Void
    init(f: func() -> Void) { self.cb = $2 }
}
func pick(f: func() -> Void) -> func() -> Void { return $1 }
func run(b: shared Bag, f: func() -> Void) -> Int {
    val j = Job(f)
    return after(b.items, pick(f)) + after(b.items, j.cb)
}
func main() {
    val h = shared Bag()
    println("{run(h, func() { h.items = [name(7)] })}")
}
IRON
}
for kept in "f nop" "nop f"; do
    kept_with nop nop
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "kept (${kept}): the first program was rejected"; }
    # shellcheck disable=SC2086
    kept_with ${kept}
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "kept (${kept}): uncached, accepted"
    grep -q 'E0377' plain.txt || { cat plain.txt; fail "kept (${kept}): uncached, no E0377"; }
    "${IRON}" check > warm.txt 2>&1 && fail "kept (${kept}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "kept (${kept}): warm and uncached differ"; }
    kept_with nop nop
    "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "kept (${kept}): a warm cache rejected the first program"; }
done

# ── An object starts implementing the interface of a replaced value (#2614) ─
# `swap` ends the value of an interface place under a view. The `drop` block
# of `D` counts once `D` is a `Step`, or once a `Step` holds one.
swapped_with() {   # $1: what follows `object D `; $2: a field of `Other`
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
func grow() { for i in range(100) { xs.push(name(i)) } }
interface Step { func run() -> Int }
object D $1{
    val n: Int
    init() { self.n = 0 }
    func run() -> Int { return self.n }
    drop { grow() }
}
object Quiet impl Step {
    val n: Int
    init() { self.n = 0 }
    func run() -> Int { return self.n }
}
object Other impl Step {
    val part: $2
    init(part: $2) { self.part = part }
    func run() -> Int { return 1 }
}
func swap(var s: Step) {
    val v = xs.view()
    s = Quiet()
    println(v[0].upper())
}
func main() {
    var s: Step = Quiet()
    swap(s)
}
IRON
}
for edit in "impl Step |Int" "|D"; do
    swapped_with "" "Int"
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "swapped (${edit}): the first program was rejected"; }
    swapped_with "${edit%|*}" "${edit#*|}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "swapped (${edit}): uncached, accepted"
    grep -q 'E0377' plain.txt || { cat plain.txt; fail "swapped (${edit}): uncached, no E0377"; }
    "${IRON}" check > warm.txt 2>&1 && fail "swapped (${edit}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "swapped (${edit}): warm and uncached differ"; }
    swapped_with "" "Int"
    "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "swapped (${edit}): a warm cache rejected the first program"; }
done

# ── An object starts implementing the interface of a local that ends (#3130) ─
ended_with() {   # $1: what follows `object D `
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
func grow() { for i in range(100) { xs.push(name(i)) } }
interface Step { func run() -> Int }
object D $1{
    val n: Int
    init() { self.n = 0 }
    func run() -> Int { return self.n }
    drop { grow() }
}
object Quiet impl Step {
    val n: Int
    init() { self.n = 0 }
    func run() -> Int { return self.n }
}
func make() -> Step { return Quiet() }
func inner() {
    var v = xs.view()
    if xs.len() > 1 {
        val s: Step = make()
        v = xs.view()
    }
    println(v[0].upper())
}
func main() { inner() }
IRON
}
ended_with ""
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "ended: the first program was rejected"; }
ended_with "impl Step "
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "ended: uncached, accepted"
grep -q 'E0377' plain.txt || { cat plain.txt; fail "ended: uncached, no E0377"; }
"${IRON}" check > warm.txt 2>&1 && fail "ended: a warm cache accepted"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "ended: warm and uncached differ"; }

# ── An object that implements an interface gets a function in it (#4122) ───
# `t` gives a lambda to `appi`, whose result is a `Step`. While no `Step` can
# hold the lambda, the result holds what the lambda returns; `D` is not named
# in `t`.
wrapped_with() {   # $1: the type of `D.f`
    cat > src/main.iron <<IRON
interface Step { readonly func run() -> Int }
object D impl Step {
    val f: $1
    readonly func run() -> Int { return 1 }
}
object C impl Step {
    val n: Int
    readonly func run() -> Int { return self.n }
}
object H {
    var n: Int
    init(n: Int) { self.n = n }
}
func direct(p: *H) -> *H { return p }
func appi(f: func() -> Step) -> Step { return f() }
func t() -> Step {
    val l = H(3)
    val r = direct(l)
    return appi(func() -> Step { return C(r.n) })
}
func main() { println("{t().run()}") }
IRON
}
wrapped_with "Int"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "wrapped: the first program was rejected"; }
wrapped_with "func() -> Int"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "wrapped: uncached, accepted"
grep -q 'E0376' plain.txt || { cat plain.txt; fail "wrapped: uncached, no E0376"; }
"${IRON}" check > warm.txt 2>&1 && fail "wrapped: a warm cache accepted"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "wrapped: warm and uncached differ"; }

# ── Only the command line changes ─────────────────────────────────────────
# The program is accepted with the checker off, and has an error with it on.
ended_with "impl Step "
moded() {   # $1: the flag
    "$(dirname "${IRON}")/ironc" check "$1" "--borrow-cache-dir=${WORK}/moded" src/main.iron
}
moded --no-borrow-check > cold.txt 2>&1 || { cat cold.txt; fail "mode: rejected with the checker off"; }
moded --borrow-check=on > warm.txt 2>&1 && fail "mode: a table filled with the checker off hid an error"
grep -q 'E0377' warm.txt || { cat warm.txt; fail "mode: no E0377"; }

# ── The type of a global a `drop` block meets (#2566) ─────────────────────
# The block of `Book` holds a view of its list while `grow` adds to
# `gb.items`. It is an error once `gb` holds a `Book`, itself or in a field.
global_of() {   # $1: the type of `gb`; $2: the type of the field of `Shelf`
    cat > src/main.iron <<IRON
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Book {
    var items: [String]
    init() { self.items = [name(1), name(2)] }
    drop {
        val v = self.items.view()
        grow()
        println(v[0].upper())
    }
}
object Plain {
    var items: [String]
    init() { self.items = [name(1), name(2)] }
}
object Shelf {
    var items: [$2; 1]
    init() { self.items = [$2()] }
}
var gb: $1 = $1()
func grow() { gb = $1() }
func main() { println("end") }
IRON
}
for edit in "Book Plain" "Shelf Book"; do
    global_of ${edit/Book/Plain}
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "global (${edit}): the first program was rejected"; }
    global_of ${edit}
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "global (${edit}): uncached, accepted"
    grep -q 'E0377' plain.txt || { cat plain.txt; fail "global (${edit}): uncached, no E0377"; }
    "${IRON}" check > warm.txt 2>&1 && fail "global (${edit}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "global (${edit}): warm and uncached differ"; }
    global_of ${edit/Book/Plain}
    "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "global (${edit}): a warm cache rejected the first program"; }
done

echo "borrow_cache_stale OK"
