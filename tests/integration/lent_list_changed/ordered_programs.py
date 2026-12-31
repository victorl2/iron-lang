"""Programs of the `order_` group of matrix.py (#3098) that are one shape of
call or of value each beside its products: name -> (program, what it prints)."""
import sys

PROGRAMS = {}
PROGRAMS["order_calls"] = ("""// What a call is given by value is copied where the call takes a lock before
// it reads (#3098): another task writes the value and sets a number under the
// lock, and the call reads the value as it was when it was called. The shapes
// of call here are beside the matrix in lent_list_changed: the same value
// given twice, a value handed on, a call that ends early, one in a condition,
// a receiver, an element, a value of a map.
object Held {
    var r: Int
    var xs: [Int]
    var names: [String]
    init(r: Int) {
        self.r = r
        self.xs = [r]
        self.names = ["name {r}, long enough to lie on the heap"]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
    readonly func locked_total() -> Int {
        start.send(1)
        done.recv()
        return self.total() + m.lock().get() * 0
    }
}

val m = Mutex[Int](0)
val start = Channel[Int](1)
val done = Channel[Int](1)
var xs = [3, 4]
var h = Held(3)
var sh = shared Held(3)
var hs: [Held] = [Held(1), Held(3)]
var ms = Map[Int, Held]()

func write_all() {
    xs[0] = 70
    h.xs[0] = 70
    h.xs.push(4)
    h.names[0] = "another name that lies on the heap {h.r}"
    h.r = 70
    sh.xs[0] = 70
    hs[1].xs[0] = 70
    hs[1] = Held(70)
    ms.put(0, Held(70))
}

func run() {
    spawn("writer") {
        write_all()
        m.lock().set(1)
        done.send(1)
    }
}

func written() {
    run()
    val k = done.recv()
    m.lock().set(k)
}

func reset() {
    xs = [3, 4]
    h = Held(3)
    sh = shared Held(3)
    hs = [Held(1), Held(3)]
    ms.put(0, Held(3))
}

func twice_held(a: Held, b: Held) -> Int {
    written()
    return a.total() * 100 + b.total()
}

func inner(a: Held) -> Int {
    written()
    return a.total() * 100 + a.names[0].len()
}

func outer(a: Held) -> Int {
    val k = inner(a)
    return k - a.total() * 100 - a.names[0].len()
}

func may_fail(a: Held, n: Int) -> Result[Int, String] {
    written()
    if n == 1 { return Result.Err("failed at {a.total()}") }
    return Result.Ok(a.total())
}

func chain(n: Int) -> Result[Int, String] {
    val a = try may_fail(h, 0)
    h = Held(4)
    val b = try may_fail(h, n)
    return Result.Ok(a * 100 + b)
}

func is_33(a: Held) -> Bool {
    written()
    return a.total() == 33
}

func name_of(a: Held) -> String {
    written()
    return a.names[0]
}

// A list given on its own is lent (manual 6.4): the callee sees the write.
func first_of(a: [Int]) -> Int {
    written()
    return a[0]
}

func through_var(var a: Held) -> Int {
    val k = inner(a)
    a.r += 1
    return k
}

func shown(r: Result[Int, String]) {
    match r {
        Result.Ok(v) -> { println("ok {v}") }
        Result.Err(e) -> { println("err {e}") }
    }
}

func main() {
    reset()
    println("twice_held {twice_held(h, h)}")
    reset()
    println("outer {outer(h)}")
    reset()
    shown(chain(0))
    reset()
    shown(chain(1))
    reset()
    if is_33(h) and not is_33(h) { println("condition") }
    reset()
    println(name_of(h))
    reset()
    spawn("later") {
        start.recv()
        write_all()
        m.lock().set(1)
        done.send(1)
    }
    println("receiver {sh.locked_total()}")
    reset()
    println("list on its own {first_of(xs)}")
    reset()
    println("var {through_var(h)}")
    reset()
    println("element {inner(hs[1])}")
    reset()
    println("map value {inner(ms.get(0))}")
}
""", """twice_held 3333
outer 0
ok 3344
err failed at 44
condition
name 3, long enough to lie on the heap
receiver 33
list on its own 70
var 3338
element 3338
map value 3338
""")
PROGRAMS["order_parts"] = ("""// A value that holds an object with a `drop` block, or one declared `nocopy`,
// given by value to a call that takes a lock (#3098): what such an object
// owns only its own code knows, so a list and a `Box` of them stay shared and
// one in the value itself is guarded. The rest of the value is copied, and
// the call reads it as it was when it was called.
object Part {
    var n: Int
    init(n: Int) { self.n = n }
    drop { drops += 1 }
}

object Held {
    var ds: [Part]
    var b: Box[Part]
    var ks: [Int]
    init(r: Int) {
        self.ds = [Part(r)]
        self.b = Box[Part](Part(r + 1))
        self.ks = [r]
    }
    readonly func total() -> Int { return self.ds[0].n * 100 + self.b.unwrap().n * 10 + self.ks[0] }
}

interface Shape {
    readonly func total() -> Int
    func change()
}

object Large impl Shape {
    var p1: Int
    var p2: Int
    var p3: Int
    var p4: Int
    var p5: Int
    var p6: Int
    var p7: Int
    var p8: Int
    var xs: [Int]
    var d: Part
    init(r: Int) {
        self.p1 = r
        self.p2 = 0
        self.p3 = 0
        self.p4 = 0
        self.p5 = 0
        self.p6 = 0
        self.p7 = 0
        self.p8 = 0
        self.xs = [r]
        self.d = Part(r)
    }
    readonly func total() -> Int { return self.xs[0] * 100 + self.d.n * 10 + self.p1 }
    func change() {
        self.xs[0] = 70
        self.p1 = 70
    }
}

object Small impl Shape {
    var xs: [Int]
    var d: Part
    init(r: Int) {
        self.xs = [r]
        self.d = Part(r)
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.d.n }
    func change() { self.xs[0] = 70 }
}

nocopy object Single impl Shape {
    var xs: [Int]
    init(n: Int) { self.xs = [n] }
    readonly func total() -> Int { return self.xs[0] }
    func change() { self.xs[0] = 70 }
}

var drops = 0
val m = Mutex[Int](0)
val done = Channel[Int](1)
var h = Held(3)
var s: Shape = Large(4)
var t: Shape = Small(5)
var ss: [Shape] = [Small(1), Large(5), Single(6), Small(7)]
var o: Shape? = Large(7)

func change_all() {
    h.ks[0] = 70
    s.change()
    t.change()
    for i in range(ss.len()) { ss[i].change() }
}

func written() {
    spawn("writer") {
        change_all()
        m.lock().set(1)
        done.send(1)
    }
    val k = done.recv()
    m.lock().set(k)
}

func reset() {
    h.ks[0] = 3
    s = Large(4)
    t = Small(5)
    ss[1] = Large(5)
    ss[2] = Single(6)
    ss[3] = Small(7)
    o = Large(7)
}

func held(v: Held) -> Int {
    written()
    return v.total()
}

func shape(v: Shape) -> Int {
    written()
    return v.total()
}

func maybe(v: Shape?) -> Int {
    written()
    if v != null { return v.total() }
    return 0
}

func number() -> Int {
    written()
    return 1
}

func two(v: Shape, k: Int) -> Int { return v.total() * k }

func narrowed(v: Shape?) -> Int {
    if v != null { return two(v, number()) }
    return 0
}

func through_var(var v: Shape) -> Int {
    val k = shape(v)
    v.change()
    return k
}

func main() {
    println("held {held(h)}")
    reset()
    println("large {shape(s)} small {shape(t)}")
    reset()
    println("large element {shape(ss[1])}")
    reset()
    println("nocopy element {shape(ss[2])}")
    reset()
    println("small element {shape(ss[3])}")
    reset()
    println("optional {maybe(o)} {narrowed(o)}")
    reset()
    println("var {through_var(s)}")
    reset()
    println("var element {through_var(ss[1])}")
    reset()
    println("later operand {two(s, number())}")
    reset()
    println("later operand, element {two(ss[1], number())}")
    println("dropped {drops}")
}
""", """held 343
large 444 small 705
large element 555
nocopy element 6
small element 77
optional 777 777
var 444
var element 555
later operand 444
later operand, element 555
dropped 45
""")
PROGRAMS["order_locks"] = ("""// A value that holds a lock or a channel, given by value to a call that takes
// another lock (#3098): the copy counts both, so the task that replaces the
// value releases nothing the call reads, and nothing stops.
interface Shape { readonly func total() -> Int }

object Held {
    var n: Int
    var xs: [Int]
    var k: Mutex[Int]
    var c: Channel[Int]
    init(n: Int) {
        self.n = n
        self.xs = [n]
        self.k = Mutex[Int](n)
        self.c = Channel[Int](1)
    }
    readonly func total() -> Int { return self.n * 100 + self.xs[0] * 10 + self.k.lock().get() }
}

object Small impl Shape {
    var n: Int
    var xs: [Int]
    var k: Mutex[Int]
    init(n: Int) {
        self.n = n
        self.xs = [n]
        self.k = Mutex[Int](n)
    }
    readonly func total() -> Int { return self.n * 100 + self.xs[0] * 10 + self.k.lock().get() }
}

object Large impl Shape {
    var n: Int
    var p1: Int
    var p2: Int
    var p3: Int
    var p4: Int
    var p5: Int
    var p6: Int
    var p7: Int
    var p8: Int
    var xs: [Int]
    var k: RWLock[Int]
    init(n: Int) {
        self.n = n
        self.p1 = 0
        self.p2 = 0
        self.p3 = 0
        self.p4 = 0
        self.p5 = 0
        self.p6 = 0
        self.p7 = 0
        self.p8 = 0
        self.xs = [n]
        self.k = RWLock[Int](n)
    }
    readonly func total() -> Int { return self.n * 100 + self.xs[0] * 10 + self.k.read().get() }
}

val m = Mutex[Int](0)
val done = Channel[Int](1)
var h = Held(3)
var hs: [Held] = [Held(1), Held(3)]
var small: Shape = Small(3)
var large: Shape = Large(3)
var ss: [Shape] = [Small(3), Large(3)]

func set_all(n: Int) {
    h = Held(n)
    hs[1] = Held(n)
    small = Small(n)
    large = Large(n)
    ss[0] = Small(n)
    ss[1] = Large(n)
}

func written() {
    spawn("writer") {
        set_all(70)
        m.lock().set(1)
        done.send(1)
    }
    val k = done.recv()
    m.lock().set(k)
}

func held(v: Held) -> Int {
    written()
    return v.total()
}

func shape(v: Shape) -> Int {
    written()
    return v.total()
}

func main() {
    println("variable {held(h)}")
    set_all(3)
    println("element {held(hs[1])}")
    set_all(3)
    println("small {shape(small)}")
    set_all(3)
    println("large {shape(large)}")
    set_all(3)
    println("small element {shape(ss[0])}")
    set_all(3)
    println("large element {shape(ss[1])}")
}
""", """variable 333
element 333
small 333
large 333
small element 333
large element 333
""")
PROGRAMS["order_read_out"] = ("""// What a call is given by value was read out of a map (#3098), or is an
// object that is converted to an interface at the call: the copy the call
// reads answers for it, so neither the pin of the map the getter lent it out
// of nor the record of the converted object stops the task that writes there.
import atomic

interface Shape { readonly func total() -> Int }
interface Closer { readonly func total() -> Int }

object Small impl Shape {
    var xs: [Int]
    init(n: Int) { self.xs = [n] }
    readonly func total() -> Int { return self.xs[0] }
    func put(n: Int) { self.xs[0] = n }
}

object Number impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
}

object Closing {
    var n: Int
    init(n: Int) { self.n = n }
    drop { sink(closed.add(1)) }
}

object Mixed impl Closer {
    var xs: [Int]
    var c: Closing
    init(n: Int) {
        self.xs = [n]
        self.c = Closing(n)
    }
    readonly func total() -> Int { return self.xs[0] }
    func put(n: Int) { self.xs[0] = n }
}

object Holder {
    var k: Shape
    init(n: Int) { self.k = Small(n) }
}

func sink(n: Int) {}

val closed = AtomicInt.new(0)
val m = Mutex[Int](0)
val done = Channel[Int](1)
var held = Map[Int, Holder]()
var shapes = Map[Int, Shape]()
var lists = Map[Int, [Shape]]()
var small = Small(3)
var smalls: [Small] = [Small(1), Small(3)]
var columns: [Small, layout: soa] = [Small(1), Small(3)]
var mixed = Mixed(3)
var mixeds: [Mixed] = [Mixed(1), Mixed(3)]

func set_all(n: Int) {
    held.put(0, Holder(n))
    held.put(n, Holder(n))
    shapes.put(0, Small(n))
    shapes.put(n, Number(n))
    lists.put(0, [Small(n)])
    small.put(n)
    smalls[1].put(n)
    smalls.push(Small(n))
    columns[1].put(n)
    mixed.put(n)
    mixeds[1].put(n)
}

func written() {
    spawn("writer") {
        set_all(70)
        m.lock().set(1)
        done.send(1)
    }
    val k = done.recv()
    m.lock().set(k)
}

func holder(v: Holder) -> Int {
    written()
    return v.k.total()
}

func shape(v: Shape) -> Int {
    written()
    return v.total()
}

func closer(v: Closer) -> Int {
    written()
    return v.total()
}

func main() {
    set_all(3)
    println("holder in a map {holder(held.get(0))}")
    set_all(3)
    println("shape in a map {shape(shapes.get(0))}")
    set_all(3)
    println("element of a list in a map {shape(lists.get(0)[0])}")
    set_all(3)
    println("converted variable {shape(small)}")
    set_all(3)
    println("converted element {shape(smalls[1])}")
    set_all(3)
    println("converted element in columns {shape(columns[1])}")
    set_all(3)
    println("converted with a drop block {closer(mixed)}")
    set_all(3)
    println("converted element with a drop block {closer(mixeds[1])}")
    println("now {small.total()} {columns[1].total()} {mixed.total()} {closed.get()}")
}
""", """holder in a map 3
shape in a map 3
element of a list in a map 3
converted variable 3
converted element 3
converted element in columns 3
converted with a drop block 3
converted element with a drop block 3
now 70 70 70 0
""")
PROGRAMS["order_stop_request"] = ("""// A task that notices that it was asked to stop comes after what was written
// before the request (manual 7.6), and nothing waits for it: the request is an
// atomic like another (#3098). The call reads the value as it was, whichever
// wait or question notices the request.
import time
object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
}
var w = Wide(3)
val ready = Channel[Int](1)
val never = Channel[Int](1)
func write() {
    w.xs[0] = 70
    w.r = 70
}
func asked(v: Wide) -> Int {
    ready.send(1)
    while not Tasks.cancelled() {}
    return v.total()
}
func received(v: Wide) -> Int {
    ready.send(1)
    val x = never.recv_or_stop()
    if x == null { return v.total() }
    return 0
}
func slept(v: Wide) -> Int {
    ready.send(1)
    Time.sleep(600000)
    return v.total()
}
func way(k: Int) -> Int {
    w = Wide(3)
    val g = TaskGroup()
    val t = spawn("reader", g) {
        if k == 0 { return asked(w) }
        if k == 1 { return received(w) }
        return slept(w)
    }
    ready.recv()
    write()
    g.cancel()
    return await t
}
func main() {
    for k in range(3) { println("way {k}: {way(k)}") }
    println("now {w.total()}")
}
""", """way 0: 33
way 1: 33
way 2: 33
now 770
""")
PROGRAMS["order_shapes"] = ("""// What the copy a call is given (#3098) walks: thirty objects in one another,
// an object that owns the next of its type through a `Box`, a list in columns,
// an enum without a tag; and a callee whose name the C library has.
object D0 {
    var n: D1
    init(n: D1) { self.n = n.copy() }
}
object D1 {
    var n: D2
    init(n: D2) { self.n = n.copy() }
}
object D2 {
    var n: D3
    init(n: D3) { self.n = n.copy() }
}
object D3 {
    var n: D4
    init(n: D4) { self.n = n.copy() }
}
object D4 {
    var n: D5
    init(n: D5) { self.n = n.copy() }
}
object D5 {
    var n: D6
    init(n: D6) { self.n = n.copy() }
}
object D6 {
    var n: D7
    init(n: D7) { self.n = n.copy() }
}
object D7 {
    var n: D8
    init(n: D8) { self.n = n.copy() }
}
object D8 {
    var n: D9
    init(n: D9) { self.n = n.copy() }
}
object D9 {
    var n: D10
    init(n: D10) { self.n = n.copy() }
}
object D10 {
    var n: D11
    init(n: D11) { self.n = n.copy() }
}
object D11 {
    var n: D12
    init(n: D12) { self.n = n.copy() }
}
object D12 {
    var n: D13
    init(n: D13) { self.n = n.copy() }
}
object D13 {
    var n: D14
    init(n: D14) { self.n = n.copy() }
}
object D14 {
    var n: D15
    init(n: D15) { self.n = n.copy() }
}
object D15 {
    var n: D16
    init(n: D16) { self.n = n.copy() }
}
object D16 {
    var n: D17
    init(n: D17) { self.n = n.copy() }
}
object D17 {
    var n: D18
    init(n: D18) { self.n = n.copy() }
}
object D18 {
    var n: D19
    init(n: D19) { self.n = n.copy() }
}
object D19 {
    var n: D20
    init(n: D20) { self.n = n.copy() }
}
object D20 {
    var n: D21
    init(n: D21) { self.n = n.copy() }
}
object D21 {
    var n: D22
    init(n: D22) { self.n = n.copy() }
}
object D22 {
    var n: D23
    init(n: D23) { self.n = n.copy() }
}
object D23 {
    var n: D24
    init(n: D24) { self.n = n.copy() }
}
object D24 {
    var n: D25
    init(n: D25) { self.n = n.copy() }
}
object D25 {
    var n: D26
    init(n: D26) { self.n = n.copy() }
}
object D26 {
    var n: D27
    init(n: D27) { self.n = n.copy() }
}
object D27 {
    var n: D28
    init(n: D28) { self.n = n.copy() }
}
object D28 {
    var n: D29
    init(n: D29) { self.n = n.copy() }
}
object D29 {
    var n: D30
    init(n: D30) { self.n = n.copy() }
}
object D30 {
    var xs: [Int]
    init(a: Int) { self.xs = [a] }
}
object Link {
    var v: [Int]
    var next: Box[Link]
    init(n: Int) {
        self.v = [n]
        self.next = Box.null()
    }
}
object Row {
    var a: Int
    var s: String
    init(a: Int) {
        self.a = a
        self.s = "row {a}, long enough to lie on the heap"
    }
}
object Table {
    var rows: [Row, layout: soa]
    init() { self.rows = [Row(3), Row(4)] }
}
enum Tree { Empty, Node(Tree, [Int], Tree) }
object Wood {
    var r: Int
    var t: Tree
    init(r: Int) {
        self.r = r
        self.t = Tree.Node(leaf(1), [2], leaf(3))
    }
}
func leaf(n: Int) -> Tree { return Tree.Node(Tree.Empty, [n], Tree.Empty) }
func sum(t: Tree) -> Int {
    match t {
        Tree.Empty -> { return 0 }
        Tree.Node(l, xs, r) -> { return sum(l) * 10 + xs[0] + sum(r) * 100 }
    }
}
func chain(n: Int) -> Link {
    var l = Link(3)
    for i in range(n) {
        var h = Link(3)
        h.next = Box(l.take())
        l = h.take()
    }
    return l.take()
}
val m = Mutex[Int](0)
var d = D0(D1(D2(D3(D4(D5(D6(D7(D8(D9(D10(D11(D12(D13(D14(D15(D16(D17(D18(D19(D20(D21(D22(D23(D24(D25(D26(D27(D28(D29(D30(3)))))))))))))))))))))))))))))))
var c = chain(LINKS)
var t = Table()
var w = Wood(3)
func write() {
    d.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.xs[0] = 70
    c.v[0] = 70
    c.next.unwrap().v[0] = 70
    t.rows[0] = Row(70)
    t.rows[1].s = "another"
    t.rows.push(Row(5))
    w.r = 70
    w.t = leaf(7)
}
func printf() {
    m.lock().set(0)
    spawn("writer") {
        write()
        m.lock().set(1)
    }
    while m.lock().get() == 0 {}
}
func deep(v: D0) -> Int {
    printf()
    return v.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.xs[0]
}
func linked(v: Link) -> Int {
    printf()
    return v.v[0] * 10 + v.next.unwrap().v[0]
}
func table(v: Table) -> String {
    printf()
    return "{v.rows.len()} {v.rows[0].a} {v.rows[0].s} {v.rows[1].s}"
}
func wood(v: Wood) -> Int {
    printf()
    return sum(v.t) * 10 + v.r
}
func main() {
    println("deep {deep(d)}")
    c = chain(LINKS)
    println("linked {linked(c)}")
    t = Table()
    println(table(t))
    w = Wood(3)
    println("wood {wood(w)}")
    println("now {d.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.n.xs[0]} {c.v[0]} {t.rows.len()} {w.r}")
}
""", """deep 3
linked 33
2 3 row 3, long enough to lie on the heap row 4, long enough to lie on the heap
wood 3123
now 70 70 4 70
""")
# A chain of boxes ends by recursion, and the main stack of Windows is 1 MB.
PROGRAMS["order_shapes"] = (PROGRAMS["order_shapes"][0].replace("LINKS", "2000" if sys.platform == "win32" else "20000"),
                            PROGRAMS["order_shapes"][1])
PROGRAMS["order_array_loops"] = ("""// The variable of a loop over an array of fixed size or a bounded vector is
// read out of a copy the loop owns, which has the buffers of the array: a call
// that is given the variable, or a part of it, copies it as it copies an
// element of a list (#3098).
object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
    readonly func locked_total() -> Int {
        sync()
        return self.total()
    }
}
object Outer {
    var n: Int
    var w: Wide
    init(r: Int) {
        self.n = r
        self.w = Wide(r)
    }
}
val m = Mutex[Int](0)
var arr: [Wide; 2] = [Wide(3), Wide(4)]
var vec: [Wide; <=4] = [Wide(3), Wide(4)]
var parts: [Outer; 2] = [Outer(3), Outer(4)]
var nested: [[Wide; 2]; 1] = [[Wide(3), Wide(4)]]
func write() {
    arr[0].r = 70
    arr[0].xs[0] = 70
    vec[0].r = 70
    vec[0].xs[0] = 70
    parts[0].w.r = 70
    parts[0].w.xs[0] = 70
    nested[0][0].r = 70
    nested[0][0].xs[0] = 70
}
func reset() {
    arr[0] = Wide(3)
    vec[0] = Wide(3)
    parts[0] = Outer(3)
    nested[0][0] = Wide(3)
}
func sync() {
    m.lock().set(0)
    spawn("writer") {
        write()
        m.lock().set(1)
    }
    while m.lock().get() == 0 {}
}
func go(v: Wide) -> Int {
    sync()
    return v.total()
}
func main() {
    for w in arr { println("array {go(w)}") }
    reset()
    for w in arr { println("receiver {w.locked_total()}") }
    reset()
    for w in vec { println("vector {go(w)}") }
    reset()
    for p in parts { println("part {go(p.w)}") }
    reset()
    for row in nested {
        for w in row { println("nested {go(w)}") }
    }
    println("now {arr[0].total()} {vec[0].total()} {parts[0].w.total()} {nested[0][0].total()}")
}
""", """array 33
array 44
receiver 33
receiver 44
vector 33
vector 44
part 33
part 44
nested 33
nested 44
now 770 770 770 770
""")
PROGRAMS["order_releases"] = ("""// A release runs the `drop` block of what a `Box`, a lock or a list of
// interface values held, `set` of a guard that of what it replaces, and `get`
// a `copy` block: one that waits for a flag orders the write of another task as
// the callee itself would (#3098).
import atomic
object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
}
val ready = AtomicInt.new(0)
val done = AtomicInt.new(0)
var w = Wide(3)
func wait() {
    ready.set(1)
    while done.get() == 0 {}
}
func write() {
    w.r = 70
    w.xs[0] = 70
}
func start() {
    w = Wide(3)
    ready.set(0)
    done.set(0)
    spawn("writer") {
        while ready.get() == 0 {}
        write()
        done.set(1)
    }
}
object Last {
    var n: Int
    init(n: Int) { self.n = n }
    drop { if self.n > 0 { wait() } }
}
object Copied {
    var n: Int
    init(n: Int) { self.n = n }
    copy { if self.n > 0 { wait() } }
}
interface Shape { readonly func n() -> Int }
object Dot impl Shape {
    var l: Last
    init(n: Int) { self.l = Last(n) }
    readonly func n() -> Int { return self.l.n }
}
object Own {
    var b: Box[Last]
    init() { self.b = Box[Last](Last(1)) }
}
var own = Own()
var shapes: [Shape] = [Dot(1)]
val last = Mutex[Last](Last(1))
val copied = Mutex[Copied](Copied(1))
func box_ends() { val b = Box[Last](Last(1)) }
func mutex_ends() { val k = Mutex[Last](Last(1)) }
func rwlock_ends() { val k = RWLock[Last](Last(1)) }
func box_end(v: Wide) -> Int {
    box_ends()
    return v.total()
}
func mutex_end(v: Wide) -> Int {
    mutex_ends()
    return v.total()
}
func rwlock_end(v: Wide) -> Int {
    rwlock_ends()
    return v.total()
}
func box_replaced(v: Wide) -> Int {
    own.b = Box[Last](Last(0))
    return v.total()
}
func element_replaced(v: Wide) -> Int {
    shapes[0] = Dot(0)
    return v.total()
}
func guard_set(v: Wide, g: MutexGuard[Last]) -> Int {
    g.set(Last(0))
    return v.total()
}
func guard_get(v: Wide, g: MutexGuard[Copied]) -> Int {
    val c = g.get()
    return v.total() + c.n * 0
}
func main() {
    start()
    println("box {box_end(w)}")
    start()
    println("mutex {mutex_end(w)}")
    start()
    println("rwlock {rwlock_end(w)}")
    start()
    println("field {box_replaced(w)}")
    start()
    println("element {element_replaced(w)}")
    val g = last.lock()
    start()
    println("set {guard_set(w, g)}")
    val h = copied.lock()
    start()
    println("get {guard_get(w, h)}")
    println("now {w.total()}")
}
""", """box 33
mutex 33
rwlock 33
field 33
element 33
set 33
get 33
now 770
""")
PROGRAMS["order_loop_variables"] = ("""// The variable of a loop over an array whose elements are interface values, or
// arrays themselves, and a value of a map that holds an interface value beside
// a `Box` or a lock: each is given to a call as a copy (#3098).
interface Shape {
    readonly func total() -> Int
    func put()
}
object Dot impl Shape {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
    func put() {
        self.r = 70
        self.xs[0] = 70
    }
}
object Boxed {
    var s: Shape
    var b: Box[Dot]
    init(n: Int) {
        self.s = Dot(n)
        self.b = Box[Dot](Dot(n))
    }
}
object Locked {
    var s: Shape
    var k: Mutex[Int]
    init(n: Int) {
        self.s = Dot(n)
        self.k = Mutex[Int](n)
    }
}
val m = Mutex[Int](0)
var arr: [Shape; 2] = [Dot(3), Dot(4)]
var vec: [Shape; <=3] = [Dot(3), Dot(4)]
var rows: [[Dot; 2]; 1] = [[Dot(3), Dot(4)]]
var boxed = Map[Int, Boxed]()
var locked = Map[Int, Locked]()
func write() {
    arr[0].put()
    vec[0].put()
    rows[0][0].put()
    boxed.get(1).b.unwrap().put()
    locked.put(1, Locked(70))
}
func reset() {
    arr[0] = Dot(3)
    vec[0] = Dot(3)
    rows[0] = [Dot(3), Dot(4)]
    boxed.put(1, Boxed(3))
    locked.put(1, Locked(3))
}
func sync() {
    m.lock().set(0)
    spawn("writer") {
        write()
        m.lock().set(1)
    }
    while m.lock().get() == 0 {}
}
func shape(v: Shape) -> Int {
    sync()
    return v.total()
}
func row(v: [Dot; 2]) -> Int {
    sync()
    return v[0].total() + v[1].total() * 1000
}
func box(v: Boxed) -> Int {
    sync()
    return v.b.unwrap().total() + v.s.total() * 1000
}
func lock(v: Locked) -> Int {
    sync()
    return v.k.lock().get() + v.s.total() * 1000
}
func main() {
    reset()
    for s in arr { println("array {shape(s)}") }
    reset()
    for s in vec { println("vector {shape(s)}") }
    reset()
    for r in rows { println("row {row(r)}") }
    reset()
    println("box {box(boxed.get(1))}")
    reset()
    println("lock {lock(locked.get(1))}")
}
""", """array 33
array 44
vector 33
vector 44
row 44033
box 33033
lock 33003
""")
PROGRAMS["order_written_inside"] = ("""// A callee that writes inside what it was lent, through the pointer `unwrap()`
// or `Ptr.of` gives, or keeps such a pointer, writes and keeps what the caller
// has: the value is lent and not copied, lock or no lock (#3098).
object Account {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func seen() -> Int { return self.n }
}
object Desk {
    var bs: [Box[Account]]
    init() { self.bs = [Box[Account](Account(3))] }
}
object Entry {
    var p: *unchecked Account
    init(p: *unchecked Account) { self.p = p }
}
object Plain {
    var a: Int
    init(a: Int) { self.a = a }
}
object Row {
    var cells: [Plain]
    init() { self.cells = [Plain(3)] }
}
val m = Mutex[Int](0)
var b = Box[Account](Account(3))
var d = Desk()
var r = Row()
var index: [Entry] = []
func deposit(v: Box[Account]) {
    m.lock().set(1)
    v.unwrap().n += 1
}
func enter(v: Desk) {
    m.lock().set(1)
    index.push(Entry(v.bs[0].unwrap()))
}
func shared_entry(v: Desk) -> shared Entry {
    m.lock().set(1)
    return shared Entry(v.bs[0].unwrap())
}
func cell(v: Row) -> *unchecked Plain {
    m.lock().set(1)
    return Ptr.of(v.cells[0])
}
func main() {
    val t = spawn("other") { m.lock().set(2) }
    await t
    deposit(b)
    println("box {b.unwrap().n}")
    enter(d)
    index[0].p.n = 5
    println("kept {d.bs[0].unwrap().n}")
    val e = shared_entry(d)
    e.p.n = 6
    println("handle {d.bs[0].unwrap().n} {index[0].p.seen()}")
    cell(r).a += 1
    println("address {r.cells[0].a}")
}
""", """box 4
kept 5
handle 6 6
address 4
""")
PROGRAMS["order_written_elsewhere"] = ("""// A function that writes a `Box` it was lent, and a pointer that is only read,
// say nothing of a call that runs neither: the value is copied (#3098).
object Count {
    var n: Int
    init(n: Int) { self.n = n }
}
object Part {
    var k: Box[Count]
    var n: Int
    init(n: Int) {
        self.n = n
        self.k = Box[Count](Count(n))
    }
    readonly func get() -> Int { return inner(self) }
}
object Cell {
    var n: Int
    init(n: Int) { self.n = n }
}
interface Shape {
    readonly func total() -> Int
    func put()
}
object Dot impl Shape {
    var r: Int
    var xs: [Cell]
    init(r: Int) {
        self.r = r
        self.xs = [Cell(r)]
    }
    readonly func total() -> Int { return self.xs[0].n * 10 + self.r }
    func put() {
        self.r = 70
        self.xs[0].n = 70
    }
}
object Desk {
    var r: Int
    var b: Box[Part]
    init(n: Int) {
        self.r = n
        self.b = Box[Part](Part(n))
    }
}
func inner(p: Part) -> Int { return p.k.unwrap().n }
func bump(c: Box[Count]) { c.unwrap().n += 1 }
func peek(p: *unchecked Cell) -> Int { return p.n }
func first(cs: [Cell]) -> Int { return peek(Ptr.of(cs[0])) }
val m = Mutex[Int](0)
var desk = Desk(3)
var shape: Shape = Dot(3)
var dot = Dot(3)
func write() {
    desk.r = 70
    desk.b.unwrap().k.unwrap().n = 70
    shape.put()
    dot.put()
}
func sync() {
    m.lock().set(0)
    spawn("writer") {
        write()
        m.lock().set(1)
    }
    while m.lock().get() == 0 {}
}
func desk_of(v: Desk) -> Int {
    sync()
    return v.b.unwrap().get() * 10 + v.r
}
func shape_of(v: Shape) -> Int {
    sync()
    return v.total()
}
func dot_of(v: Dot) -> Int {
    sync()
    return first(v.xs) * 10 + v.r
}
func main() {
    val c = Box[Count](Count(1))
    bump(c)
    println("count {c.unwrap().n}")
    println("desk {desk_of(desk)}")
    shape = Dot(3)
    println("shape {shape_of(shape)}")
    dot = Dot(3)
    println("dot {dot_of(dot)}")
}
""", """count 2
desk 33
shape 33
dot 33
""")
PROGRAMS["order_receivers"] = ("""// A method an interface declares as changing its receiver changes the caller's
// value whatever lock it takes; an implementor that declares it `readonly` reads
// the receiver as it was at the call (#3098).
interface Taker {
    func take(f: func() -> Void) -> Int
    func grow(i: Int)
}
object Many impl Taker {
    var items: [Int]
    init(k: Int) { self.items = [k, k + 1] }
    readonly func take(f: func() -> Void) -> Int {
        f()
        return self.items[0]
    }
    func grow(i: Int) { self.items.push(i) }
}
object Two impl Taker {
    var k: Int
    var xs: [Int]
    init(k: Int) { self.k = k
        self.xs = [k] }
    func take(f: func() -> Void) -> Int {
        f()
        self.k += 1
        self.xs[0] += 1
        self.xs.push(5)
        return self.k
    }
    func grow(i: Int) { self.k += i }
}
val m = Mutex[Int](0)
var ts: [Taker] = [Many(1), Two(2)]
var one: Taker = Two(2)
var arr: [Taker; 2] = [Many(1), Two(2)]
object H { var t: Taker
    init() { self.t = Two(2) } }
var h = H()
func locks() { m.lock().set(3) }
func grow_all() { m.lock().set(1)
    for i in range(64) { ts[0].grow(i) } }
func show(t: Taker) -> Int { if t is Two { return t.k * 1000 + t.xs[0] * 10 + t.xs.len() }
    return 0 }
func via(var t: Taker) { t.take(locks) }
func main() { spawn("o") { m.lock().set(2) }
    ts[1].take(locks)
    one.take(locks)
    arr[1].take(locks)
    h.t.take(locks)
    via(one)
    println("{show(ts[1])} {show(one)} {show(arr[1])} {show(h.t)}")
    println("{ts[0].take(grow_all)}") }
""", """3032 4043 3032 3032
1
""")
