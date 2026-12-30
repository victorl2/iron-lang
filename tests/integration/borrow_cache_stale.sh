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
# names, and what a function two calls down does.
printf '[package]\nname = "stale"\nversion = "0.1.0"\nborrow_check = "off"\n' > iron.toml
turns_with() {   # $1: the type of Desk.gate  $2: its value  $3: the body of `side`
    cat > src/main.iron <<IRON
func eat(n: Int) {
}

extern func outside_lock()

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
turns_with "Mutex[Int]" "Mutex(0)" "eat(1)"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "turns and globals: the first program was rejected"; }
for start in field guarded foreign; do
    # each start is accepted for one reason, and the edit takes it away
    case "${start}" in
        field)   turns_with "Mutex[Int]" "Mutex(0)" "eat(1)" ;;
        guarded) turns_with "Int" "0" "val g = GATE.lock()" ;;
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
        field)   turns_with "Mutex[Int]" "Mutex(0)" "eat(1)" ;;
        guarded) turns_with "Int" "0" "val g = GATE.lock()" ;;
        foreign) turns_with "Int" "0" "outside_lock()" ;;
    esac
    "${IRON}" check > again.txt 2>&1 || { cat again.txt; fail "turns and globals (${start}): rejected after the edit was undone"; }
done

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

# ── A callee uses what it put in a lock (#3866) ─────────────────────────────
# `main` is what it was. What its call does beside the lock is said by the
# function two calls away.
kept_with() {   # $1, $2: the last two statements of `put`
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Bx { val m: Mutex[shared Cell] }
func put(b: shared Bx) {
    val c = shared Cell(0)
    $1
    $2
}
func outer(b: shared Bx) { put(b) }
func main() {
    val b = shared Bx(Mutex(shared Cell(0)))
    val t = spawn("t") {
        outer(b)
        return 1
    }
    b.m.lock().get().v += 1
    println("{await t}")
}
IRON
}
kept_with "c.v += 1" "b.m.lock().set(c)"
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "kept: the first program was rejected"; }
kept_with "b.m.lock().set(c)" "c.v += 1"
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "kept: uncached, accepted"
grep -q 'E0379' plain.txt || { cat plain.txt; fail "kept: uncached, no E0379"; }
"${IRON}" check > warm.txt 2>&1 && fail "kept: a warm cache accepted"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "kept: warm and uncached differ"; }
kept_with "c.v += 1" "b.m.lock().set(c)"
"${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "kept: a warm cache rejected the first program"; }

# ── A function given by name to a method of a list (#3897) ─────────────────
# `main` and `work` are what they were: what `work` does with an element is said
# by the function it calls. In the second round a `drop` block makes the call.
staged_with() {   # $1: the body of `deep`, $2: what the task runs
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Ends {
    val l: [shared Cell]
    init(l: [shared Cell]) { self.l = l.copy() }
    drop { self.l.forEach(work) }
}
var cur = shared Cell(0)
func peek() -> Int { return cur.v }
func deep(c: shared Cell) { $1 }
func work(c: shared Cell) { deep(c) }
func main() {
    val c = shared Cell(0)
    $3
    val xs = [c]
    val t = spawn("t") {
        $2
        return 1
    }
    println("{peek()}")
    println("{await t}")
}
IRON
}
for run in 'xs.forEach(work)' 'val e = Ends(xs.copy())'; do
    for way in 'val x = c.v|c.v += 1|cur = c' 'c.v += 1|cur = c|'; do
        IFS='|' read -r fine wrong before <<< "${way}"
        staged_with "${fine}" "${run}" "${before}"
        "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "staged: the first program was rejected"; }
        staged_with "${wrong}" "${run}" "${before}"
        "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "staged: uncached, accepted"
        grep -qE 'E0379|E0380' plain.txt || { cat plain.txt; fail "staged: uncached, no E0379"; }
        "${IRON}" check > warm.txt 2>&1 && fail "staged: a warm cache accepted"
        cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "staged: warm and uncached differ"; }
        staged_with "${fine}" "${run}" "${before}"
        "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "staged: a warm cache rejected the first program"; }
    done
done

# ── What is on the channels that functions take from (#3707) ───────────────
# `main` and what it calls by name are not edited: `on` still calls `go`. Then
# `go` takes a job and uses it; or it sends one that is not new to a pool; or
# nothing it does changes and a global channel is declared, whose items a
# function that takes from some global channel may use.
items_with() {   # $1: the body of `go`; $2: a declaration
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Job {
    val m: Mutex[shared Cell]
    init(c: shared Cell) { self.m = Mutex(c) }
    readonly func run() { self.m.lock().get().v += 1 }
}
object Other {
    val m: Mutex[[Int]]
    val n: shared Mutex[shared Far]
}
object Far {
    var v: Int
    init(v: Int) { self.v = v }
}
val kept = shared Job(shared Cell(1))
val others = Channel[shared Other](4)
$2
func rd(c: shared Cell) -> Int { return c.v }
func go(q: Channel[shared Job]) { $1 }
func on(q: Channel[shared Job]) { go(q) }
func other() { println("{others.recv().n.lock().get().v}") }
func work(q: Channel[shared Job]) {
    val x = q.recv()
    x.run()
}
func beside() {
    val c = shared Cell(0)
    val q = Channel[shared Job](4)
    q.send(shared Job(c))
    val t = spawn("t") { return rd(c) }
    on(q)
    val never = 1
    if never > 2 { other() }
    println("{await t}")
}
func workers() {
    val q = Channel[shared Job](4)
    for i in range(2) { spawn("w") { work(q) } }
    on(q)
    on(q)
}
func main() {
    beside()
    workers()
}
IRON
}
first="q.send(shared Job(shared Cell(1)))"
for edit in "q.recv().run()|" "q.send(kept)|" "${first}|val more = Channel[shared Job](4)"; do
    items_with "${first}" ""
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "items (${edit}): the first program was rejected"; }
    items_with "${edit%|*}" "${edit#*|}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "items (${edit}): uncached, accepted"
    grep -q 'E0379' plain.txt || { cat plain.txt; fail "items (${edit}): uncached, no E0379"; }
    "${IRON}" check > warm.txt 2>&1 && fail "items (${edit}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "items (${edit}): warm and uncached differ"; }
    items_with "${first}" ""
    "${IRON}" check > back.txt 2>&1 || { cat back.txt; fail "items (${edit}): a warm cache rejected the first program"; }
done

# `main` runs a function out of a list and does not name it. One function of that
# type takes a job from a global channel, or only prints.
hooks_with() {   # $1: the body of `go`
    cat > src/main.iron <<IRON
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Job {
    val m: Mutex[shared Cell]
    init(c: shared Cell) { self.m = Mutex(c) }
    readonly func run() { self.m.lock().get().v += 1 }
}
val jobs = Channel[shared Job](4)
func rd(c: shared Cell) -> Int { return c.v }
func go() { $1 }
func hooks() -> [threadsafe func() -> Void] { return [go] }
func fire(fs: [threadsafe func() -> Void]) {
    for f in fs { f() }
}
func beside(fs: [threadsafe func() -> Void]) {
    val c = shared Cell(0)
    jobs.send(shared Job(c))
    val t = spawn("t") { return rd(c) }
    fire(fs)
    println("{await t}")
}
func main() { beside(hooks()) }
IRON
}
hooks_with 'println("go")'
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "hooks: the first program was rejected"; }
hooks_with 'jobs.recv().run()'
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "hooks: uncached, accepted"
grep -q 'E0379' plain.txt || { cat plain.txt; fail "hooks: uncached, no E0379"; }
"${IRON}" check > warm.txt 2>&1 && fail "hooks: a warm cache accepted"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "hooks: warm and uncached differ"; }

# ── Only the command line changes ─────────────────────────────────────────
# The program is accepted with the checker off, and has an error with it on.
ended_with "impl Step "
moded() {   # $1: the flag
    "$(dirname "${IRON}")/ironc" check "$1" "--borrow-cache-dir=${WORK}/moded" src/main.iron
}
moded --no-borrow-check > cold.txt 2>&1 || { cat cold.txt; fail "mode: rejected with the checker off"; }
moded --borrow-check=on > warm.txt 2>&1 && fail "mode: a table filled with the checker off hid an error"
grep -q 'E0377' warm.txt || { cat warm.txt; fail "mode: no E0377"; }

# ── What a call runs or keeps without a name for it (#3934) ───────────────
# `main` is not edited, and its task makes the calls beside a write of the object.
# First the hash of a key starts to read it; then `pour` starts to keep it in the
# channel of the task, whose end runs a block that reads it.
unnamed_with() {   # $1: what `hash` returns; $2: what `pour` sends
    cat > src/main.iron <<IRON
object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
object Key impl Hashable {
    val n: Int
    init(n: Int) { self.n = n }
    pure func hash() -> Int { return $1 }
    pure func equals(other: Hashable) -> Bool { return false }
}
object Has {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    drop { if self.a.v == -1 { println("x") } }
}
val cur = shared Acc(1)
object W {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    func pour(c: shared Channel[Has]) { c.send(Has($2)) }
}
func bump() { cur.v += 1 }
func main() {
    val w = shared W(cur)
    val t = spawn("t") {
        var s = Set[Key]()
        s.add(Key(1))
        val c = shared Channel[Has](1)
        w.pour(c)
        return 1
    }
    bump()
    println("{await t}")
}
IRON
}
for edit in "cur.v|shared Acc(2)" "1|self.a"; do
    unnamed_with 1 "shared Acc(2)"
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "unnamed (${edit}): the first program was rejected"; }
    unnamed_with "${edit%|*}" "${edit#*|}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "unnamed (${edit}): uncached, accepted"
    grep -q 'E0379' plain.txt || { cat plain.txt; fail "unnamed (${edit}): uncached, no E0379"; }
    "${IRON}" check > warm.txt 2>&1 && fail "unnamed (${edit}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "unnamed (${edit}): warm and uncached differ"; }
done

# ── Which function a field holds (#4022) ──────────────────────────────────
# `main` is not edited: `h.g(o)`, which may send `o` to the task. First a function
# that nobody calls starts to put another one in a field `g`, which `h` may be
# the object of; then the `init` of `Hook` starts to call a method that does.
held_with() {   # $1: how `main` makes the object; $2: in `set`; $3: in `init`; $4: a method
    cat > src/main.iron <<IRON
object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
val hub = shared Channel[shared Acc](4)
func nop(a: shared Acc) { }
func out(a: shared Acc) { hub.send(a) }
func bump(a: shared Acc) { a.v += 1 }
func work(c: shared Channel[shared Acc]) {
    val a: shared Acc = c.recv()
    bump(a)
}
val other = [out]
object Hook {
    var g: func(shared Acc) -> Void
    var n: Int
    init(g: func(shared Acc) -> Void) {
        self.g = g
        self.n = 0
        $3
    }
    $4
}
func set(var h: Hook) { $2 }
func main() {
    val h = $1Hook(nop)
    val o = shared Acc(0)
    h.g(o)
    hub.send(shared Acc(1))
    val t = spawn("t") {
        work(hub)
        return 1
    }
    bump(o)
    println("{await t} {other.len()}")
}
IRON
}
for edit in "shared |h.n += 1||h.g = out||" "|h.n += 1|self.n += 1|h.n += 1|self.arm()|func arm() { self.g = out }"; do
    IFS='|' read -r made set1 init1 set2 init2 method <<< "${edit}"
    held_with "${made}" "${set1}" "${init1}" "${method}"
    "${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "held (${edit}): the first program was rejected"; }
    held_with "${made}" "${set2}" "${init2}" "${method}"
    "${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "held (${edit}): uncached, accepted"
    grep -q 'E0379' plain.txt || { cat plain.txt; fail "held (${edit}): uncached, no E0379"; }
    "${IRON}" check > warm.txt 2>&1 && fail "held (${edit}): a warm cache accepted"
    cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "held (${edit}): warm and uncached differ"; }
done

echo "borrow_cache_stale OK"
