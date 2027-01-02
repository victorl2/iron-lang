"""More shapes for turn_end_matrix.py (#3879), by what they need beside its
HEAD: what a `drop` block may do, interfaces, generics, enums, `Result`,
`try`, tasks, locks, views, closures, weak handles, maps, compound assignments
and every kind of part read out of every kind of value with no name, and what a
task or a lambda captures.

GROUPS: (declarations, the shapes that are followed, the shapes that are left).
"""

GROUPS = [
    (r'''
object LD { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    func note(a: Int) { self.c.add(self.k + a) }
    drop { self.note(600)
        self.k += 1
        self.note(610) } }
object OD { val c: shared Log
    var d: D
    val e: D
    init(c: shared Log, k: Int) { self.c = c
        self.d = D(c, k + 1)
        self.e = D(c, k + 2) }
    drop { self.c.add(self.d.k + 620) } }
object RD { val c: shared Log
    var d: D
    init(c: shared Log, k: Int) { self.c = c
        self.d = D(c, k + 1) }
    drop { self.c.add(621)
        self.d = D(self.c, 7)
        self.c.add(622) } }
object LoopD { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    drop { for j in range(self.k) { val t = D(self.c, j)
            self.c.add(630) }
        var j = 0
        while j < 2 { j += 1
            if j == 2 { break }
            self.c.add(631) } } }
object CallD { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    drop { val n = see(D(self.c, self.k)) + num(self.c, 3)
        self.c.add(n) } }
object ListD { val c: shared Log
    var ds: [D]
    init(c: shared Log, k: Int) { self.c = c
        self.ds = [D(c, k), D(c, k + 1)] }
    drop { self.c.add(640)
        self.ds.pop()
        self.c.add(641)
        self.ds.push(D(self.c, 8)) } }
object StrD { val c: shared Log
    val s: String
    init(c: shared Log, s: String) { self.c = c
        self.s = s }
    drop { val t = "{self.s}-{self.s.len()}"
        self.c.add(t.len() + 650)
        if t == "ab-2" { self.c.add(651) } } }
object OptD { val c: shared Log
    var o: D?
    init(c: shared Log, k: Int) { self.c = c
        self.o = D(c, k) }
    drop { if self.o != null { self.c.add(660) }
        self.o = null
        self.c.add(661) } }
object ShD { val c: shared Log
    val h: shared D
    init(c: shared Log, h: shared D) { self.c = c
        self.h = h }
    drop { self.c.add(self.h.k + 670)
        self.h.n() } }
object CP { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.c.add(self.k + 680) }
    drop { self.c.add(self.k + 690) } }
object CPV { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.k += 1
        self.c.add(self.k + 680) }
    drop { self.c.add(self.k + 690) } }
object InitT { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = see(D(c, k)) + num(c, 1)
        D(c, 4)
        c.add(695) }
    drop { self.c.add(self.k + 696) } }
object InitH { val c: shared Log
    var d: D
    init(c: shared Log, k: Int) { self.c = c
        val t = D(c, k)
        self.d = D(c, k + 1)
        self.d = t
        c.add(697) }
    drop { self.c.add(698) } }
object Nest { val a: OD
    val b: RD }
func seecp(d: CP) -> Int { d.c.add(d.k + 310)
    return d.k }
func keepcp(d: CP) -> CP { return d }
func repl(c: shared Log, var d: OD) { d = OD(c, 20)
    c.add(504) }
func replf(c: shared Log, var d: OD) { d.d = D(c, 30)
    c.add(505) }
func clr(c: shared Log, var ds: [D]) { ds.clear()
    c.add(506) }
func popv(c: shared Log, var ds: [D]) -> D { return ds.pop() }
func setn(c: shared Log, var o: D?) { o = null
    c.add(507) }
func seth(c: shared Log, var h: shared D) { h = shared D(c, 40)
    c.add(508) }
func cond(c: shared Log, k: Int) -> D { val a = D(c, 1)
    if k > 2 { return D(c, k) }
    val b = D(c, 2)
    for i in range(3) { val e = D(c, i + 10)
        if i == 1 and k == 1 { return a }
        if i == 1 { return e } }
    return b }
func dfr(c: shared Log, k: Int) -> Int { val a = D(c, k)
    defer c.add(a.k + 509)
    if k > 2 { val b = D(c, 3)
        defer { val z = D(c, 9)
            c.add(z.k + b.k) }
        return see(b) }
    defer see(a)
    return a.k }
func mayfail(c: shared Log, k: Int) -> Result[D, Int] { if k > 2 { return Result.Err(k) }
    return Result.Ok(D(c, k)) }
func tr(c: shared Log, k: Int) -> Result[Int, Int] { val a = D(c, 5)
    defer c.add(511)
    val d = try mayfail(c, k)
    c.add(510)
    val e = try mayfail(c, k + 1)
    return Result.Ok(d.k + e.k) }
func tr2(c: shared Log, k: Int) -> Result[Int, Int] { return Result.Ok((try mayfail(c, k)).k + see(try mayfail(c, k + 1)) + num(c, 1)) }
func tr3(c: shared Log, k: Int) -> Result[D, Int] { return Result.Ok(try mayfail(c, k)) }
''',
     r'''
val x = LD(c, 1)|c.add(715)
LD(c, 1)|c.add(715)
val x = [LD(c, 1), LD(c, 2)]|c.add(715)
val x = shared LD(c, 1)|val y = x|x.k = 5|c.add(715)
var x = LD(c, 1)|x = LD(c, 2)|c.add(715)
val x = LD(c, 1)|val y = x|c.add(715)
var x = LD(c, 1)|val y = x|x.k = 9|c.add(715)
val x = OD(c, 1)|c.add(715)
var x = OD(c, 1)|x = OD(c, 10)|c.add(715)
var x = OD(c, 1)|x.d = D(c, 9)|c.add(715)
val x = shared OD(c, 1)|x.d = D(c, 9)|c.add(715)
val n = OD(c, 1).d.k + num(c, 3)|c.add(n)
val n = see(OD(c, 1).e) + num(c, 3)|c.add(n)
val x = OD(c, 1).d|c.add(715)
val x = OD(c, 1)|val y = x|c.add(715)
val x = [OD(c, 1), OD(c, 5)]|val y = x[0]|c.add(715)
val x = RD(c, 1)|c.add(715)
var x = RD(c, 1)|x = RD(c, 5)|c.add(715)
RD(c, 1)|c.add(715)
val x = [RD(c, 1)]|c.add(715)
val x: RD? = RD(c, 1)|c.add(715)
val x = shared RD(c, 1)|c.add(715)
val x = LoopD(c, 3)|c.add(715)
LoopD(c, 2)|c.add(715)
val x = [LoopD(c, 1), LoopD(c, 2)]|c.add(715)
val x = CallD(c, 3)|c.add(715)
CallD(c, 3)|c.add(715)
val n = CallD(c, 3).k + num(c, 5)|c.add(715)
val x = shared CallD(c, 3)|val y = [x, x]|c.add(715)
val x = ListD(c, 1)|c.add(715)
var x = ListD(c, 1)|x.ds.clear()|x.ds.push(D(c, 4))|c.add(715)
val x = shared ListD(c, 1)|x.ds.remove(0)|c.add(715)
val n = ListD(c, 1).ds[1].k + num(c, 3)|c.add(715)
val n = ListD(c, 1).ds.len() + num(c, 3)|c.add(715)
val x = StrD(c, "ab")|c.add(715)
val x = StrD(c, "a" + "b")|c.add(715)
var x = StrD(c, "ab")|x = StrD(c, "{D(c, 1).k}b")|c.add(715)
val x = [StrD(c, "ab"), StrD(c, "xyz")]|c.add(715)
val x = OptD(c, 1)|c.add(715)
var x = OptD(c, 1)|x.o = null|c.add(715)
var x = OptD(c, 1)|x.o = D(c, 2)|c.add(715)
val x = [OptD(c, 1), OptD(c, 2)]|c.add(715)
val h = shared D(c, 1)|val x = ShD(c, h)|c.add(715)
val x = InitT(c, 1)|c.add(715)
InitT(c, 1)|c.add(715)
val x = InitH(c, 1)|c.add(715)
val n = InitH(c, 1).d.k + num(c, 3)|c.add(715)
val x = Nest(OD(c, 1), RD(c, 5))|c.add(715)
Nest(OD(c, 1), RD(c, 5))|c.add(715)
var x = Nest(OD(c, 1), RD(c, 5))|x.b.d = D(c, 20)|c.add(715)
val n = Nest(OD(c, 1), RD(c, 5)).a.d.k + num(c, 3)|c.add(715)
val x = Nest(OD(c, 1), RD(c, 5))|val y = x.b|c.add(715)
var m: Map[Int, OD] = Map()|m.put(1, OD(c, 1))|m.put(1, OD(c, 5))|c.add(715)|m.remove(1)|c.add(716)
var m: Map[Int, LD] = Map()|m.put(1, LD(c, 1))|c.add(715)
var x = OD(c, 1)|repl(c, x)|c.add(715)
var x = OD(c, 1)|replf(c, x)|c.add(715)
var x = shared OD(c, 1)|x.d = D(c, 3)|val y = x.d|c.add(715)
var ds = [D(c, 1), D(c, 2)]|clr(c, ds)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val x = popv(c, ds)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|popv(c, ds)|c.add(715)
var o: D? = D(c, 1)|setn(c, o)|c.add(715)
var h = shared D(c, 1)|val g = h|seth(c, h)|c.add(h.k + g.k)
var h = shared D(c, 1)|seth(c, h)|c.add(h.k)
var x = [OD(c, 1), OD(c, 5)]|repl(c, x[0])|c.add(715)
var q = Q()|q.o = D(c, 1)|setn(c, q.o)|c.add(715)
val x = cond(c, 5)|c.add(715)
val x = cond(c, 1)|c.add(715)
val x = cond(c, 2)|c.add(715)
cond(c, 2)|c.add(715)
val n = dfr(c, 1)|c.add(n)
val n = dfr(c, 5) + dfr(c, 2)|c.add(n)
for i in range(3) { val a = D(c, i)|if i == 0 { continue }|val b = D(c, i + 5)|if i == 1 { continue }|c.add(700)|break }|c.add(715)
for i in range(2) { defer c.add(i)|val a = D(c, i)|if i == 0 { continue }|c.add(700) }|c.add(715)
var i = 0|while i < 3 { i += 1|val a = [D(c, i)]|for j in range(2) { val b = D(c, j + 20)|if j == 1 { break } }|if i == 2 { break } }|c.add(715)
val x = CP(c, 1)|val n = seecp(x)|c.add(715)
val x = [CP(c, 1), CP(c, 2)]|for d in x { c.add(d.k + 714) }|c.add(715)
val x = CP(c, 1)|val y = x|c.add(715)
val x = CP(c, 1)|val y = x.copy()|c.add(715)
val x = CP(c, 1)|val y = keepcp(x)|c.add(715)
val y = keepcp(CP(c, 1))|c.add(715)
val x = CP(c, 1)|val y = [x, x]|c.add(715)
val x = [CP(c, 1), CP(c, 2)]|val y = x.copy()|c.add(715)
val x = [CP(c, 1), CP(c, 2)]|val y = x[0..1]|c.add(715)
val x = [CP(c, 1), CP(c, 2)]|val y = x[1]|c.add(715)
val x = [CP(c, 1), CP(c, 2)]|val y = x.filter(func(d: CP) -> Bool { return d.k > 1 })|c.add(715)
val x = (CP(c, 1), 2)|val (a, b) = x|c.add(715)
val x = (CP(c, 1), 2)|val y = x|c.add(715)
val x = CP(c, 1)|val f = func() -> Int { return x.k }|c.add(715 + f())
val x = CP(c, 1)|val y = shared x|c.add(715)
val x = CP(c, 1)|val y: CP? = x|c.add(715)
val x: CP? = CP(c, 1)|val y = x|c.add(715)
val x = CP(c, 1)|var y = CP(c, 2)|y = x|c.add(715)
var x = CP(c, 1)|x = x|c.add(715)
var x = [CP(c, 1)]|x[0] = x[0]|c.add(715)
var x = [CP(c, 1)]|x.push(x[0])|c.add(715)
val x = CP(c, 1)|val h = spawn("t") { return x.k }|val n = await h|c.add(715)
val x = CP(c, 1)|val h = spawn("t") { return x }|val n = await h|c.add(715)
var m: Map[Int, CP] = Map()|val x = CP(c, 1)|m.put(1, x)|c.add(715)
var m: Map[Int, CP] = Map()|m.put(1, CP(c, 1))|val y = m.get(1)|c.add(715)
var m: Map[Int, CP] = Map()|m.put(1, CP(c, 1))|val y = m.find(1)|c.add(715)
var m: Map[Int, CP] = Map()|m.put(1, CP(c, 1))|val y = m.copy()|c.add(715)
val x = CPV(c, 1)|val y = x|val z = y|c.add(z.k + 715)
val x = [CPV(c, 1)]|val y = x.copy()|c.add(y[0].k + 715)
val m = Mutex(CPV(c, 1))|val n = m.lock().get().k|c.add(715 + n)
val x = CPV(c, 1)|val f = func() -> Int { return x.k }|c.add(715 + f())
val x = ShD(c, shared D(c, 1))|val y = ShD(c, x.h)|c.add(715)
ShD(c, shared D(c, 1))|c.add(715)
val x = [ShD(c, shared D(c, 1)), ShD(c, shared D(c, 2))]|c.add(715)
''',
     r'''
var m: Map[Int, CP] = Map()|m.put(1, CP(c, 1))|val y = m.get_or(1, CP(c, 2))|c.add(715)
var m: Map[Int, CP] = Map()|m.put(1, CP(c, 1))|val y = m.get_or(3, CP(c, 2))|c.add(715)
val x = tr(c, 1)|c.add(715)
val x = tr(c, 2)|c.add(715)
val x = tr(c, 4)|c.add(715)
tr(c, 1)|c.add(715)
match tr(c, 1) {| Result.Ok(n) -> { c.add(n) }| Result.Err(n) -> { c.add(n + 50) }|}|c.add(715)
match tr(c, 2) {| Result.Ok(n) -> { c.add(n) }| Result.Err(n) -> { c.add(n + 50) }|}|c.add(715)
val x = tr2(c, 1)|c.add(715)
val x = tr2(c, 2)|c.add(715)
val x = tr2(c, 4)|c.add(715)
val x = tr3(c, 1)|c.add(715)
val x = tr3(c, 4)|c.add(715)
match tr3(c, 1) {| Result.Ok(d) -> { c.add(d.k) }| Result.Err(n) -> { c.add(n + 50) }|}|c.add(715)
val d = match mayfail(c, 1) {| Result.Ok(d) -> d| Result.Err(n) -> D(c, n)|}|c.add(715)
val d = match mayfail(c, 4) {| Result.Ok(d) -> d| Result.Err(n) -> D(c, n)|}|c.add(715)
'''),
    (r'''
object WN { val c: shared Log
    val k: Int
    var up: weak WN
    var kids: [shared WN]
    init(c: shared Log, k: Int) { self.c = c
        self.k = k
        self.up = weak null
        self.kids = [] }
    func add(o: shared WN) { self.kids.push(o) }
    drop { self.c.add(self.k + 800)
        val p = self.up.shared()
        if p != null { self.c.add(p.k + 820) } else { self.c.add(821) } } }
object CH { val c: shared Log
    val k: Int
    var next: shared CH?
    init(c: shared Log, k: Int, next: shared CH?) { self.c = c
        self.k = k
        self.next = next }
    drop { self.c.add(self.k + 830)
        if self.next != null { self.c.add(self.next.k + 840) } } }
object S2 impl Sh { val c: shared Log
    val d: D
    init(c: shared Log, k: Int) { self.c = c
        self.d = D(c, k) }
    readonly func id() -> Int { return self.d.k * 2 }
    drop { self.c.add(850) } }
object S3 impl Sh { val k: Int
    readonly func id() -> Int { return self.k } }
object Hold { var s: Sh
    var o: Sh?
    val c: shared Log
    init(c: shared Log, k: Int) { self.c = c
        self.s = S1(c, k)
        self.o = null }
    drop { self.c.add(self.s.id() + 860) } }
object G[T] { val v: T
    val c: shared Log
    init(v: T, c: shared Log) { self.v = v
        self.c = c }
    drop { self.c.add(870) } }
object GP[A, B] { var a: A
    var b: B
    init(a: A, b: B) { self.a = a
        self.b = b } }
enum Tree { Leaf(Int), Node(shared TN) }
object TN { val l: Tree
    val r: Tree
    val c: shared Log
    drop { self.c.add(880) } }
enum Mb[T] { Just(T), Nothing }
enum Deep { L([D]), T((D, D)), O(D?), E(En), S(shared D), N }
func mks(c: shared Log, k: Int) -> Sh { if k > 2 { return S2(c, k) }
    return S1(c, k) }
func idg[T](v: T) -> Int { return 1 }
func firstg[T](xs: [T]) -> T? { if xs.len() == 0 { return null }
    return xs[0] }
func wrapg[T](v: T, c: shared Log) -> G[T] { return G(v, c) }
func what(s: Sh, c: shared Log) -> Int { match s {
        S1(x) -> { c.add(x.k) }
        S2(x) -> { c.add(x.d.k + 50) }
        else -> { c.add(99) }
    }
    if s is S2 { return s.d.k }
    return s.id() }
func setsh(c: shared Log, var s: Sh) { s = S2(c, 6)
    c.add(521) }
func en_(e: En, c: shared Log) -> Int { match e {
        En.Has(d) -> { return see(d) }
        En.Two(a, b) -> { return dd(a, b) }
        En.No -> { return num(c, 0) }
    }
    return 0 }
func mken(c: shared Log, k: Int) -> En { if k == 0 { return En.No }
    if k == 1 { return En.Has(D(c, 1)) }
    return En.Two(D(c, k), D(c, k + 1)) }
''',
     r'''
var o: shared D? = shared D(c, 1)|val w = shared D(c, 2)|o = null|c.add(715)
val x = shared CH(c, 1, null)|c.add(715)
var x = shared CH(c, 1, null)|for i in range(3) { x = shared CH(c, i + 2, x) }|c.add(715)
val a = shared CH(c, 1, null)|val b = shared CH(c, 2, a)|val d = shared CH(c, 3, a)|c.add(715)
var a = shared CH(c, 1, null)|val b = CH(c, 2, a)|val d = b|a = shared CH(c, 4, b.next)|c.add(715)
val a = shared CH(c, 1, null)|val b = shared CH(c, 2, a)|a.next = b|c.add(715)|a.next = null|c.add(716)
val s = mks(c, 1)|c.add(what(s, c))
val s = mks(c, 3)|c.add(what(s, c))
c.add(what(mks(c, 3), c))
val n = what(mks(c, 1), c) + what(mks(c, 4), c) + num(c, 1)|c.add(n)
var s = mks(c, 1)|s = mks(c, 3)|c.add(715)
var s = mks(c, 1)|setsh(c, s)|c.add(what(s, c))
var s: Sh = S2(c, 1)|s = S1(c, 1)|c.add(715)|s = S3(4)|c.add(716)
var xs: [Sh] = [S1(c, 1), S2(c, 2), S3(3)]|val x = xs.pop()|val y = xs.pop()|c.add(x.id() + y.id())
val a: Sh = S2(c, 1)|val b = a.copy()|c.add(715)
val a: Sh = S2(c, 1)|val b = [a.take()]|c.add(715)
val a: Sh = S2(c, 1)|if a.id() > 1 { val b = a.take()|c.add(700) }|c.add(715)
val a: Sh = S2(c, 1)|if a is S2 { c.add(a.d.k + 5) } else { c.add(6) }|c.add(715)
val h = Hold(c, 1)|c.add(715)
var h = Hold(c, 1)|h.s = S2(c, 4)|c.add(715)
var h = Hold(c, 1)|h.o = S2(c, 4)|h.o = null|h.o = S1(c, 3)|c.add(715)
val h = shared Hold(c, 1)|h.s = S3(4)|c.add(715)
val a: Sh? = S1(c, 1)|if a != null { c.add(a.id()) }|c.add(715)
var a: Sh? = S1(c, 1)|a = null|c.add(715)
val n = match mks(c, 3) {| S1(x) -> x.k| S2(x) -> x.d.k + num(c, 7)| else -> 0|}|c.add(n)
match mks(c, 3) {| S2(x) -> { c.add(x.d.k) }| else -> { c.add(1) }|}|c.add(715)
val b = mks(c, 1) is S1|c.add(715)
if mks(c, 1) is S2 { c.add(1) } else { c.add(2) }|c.add(715)
val x = G(D(c, 1), c)|c.add(715)
val x = G(1, c)|c.add(715)
val x = wrapg(D(c, 1), c)|c.add(715)
wrapg(D(c, 1), c)|c.add(715)
val n = wrapg(D(c, 1), c).v.k + num(c, 3)|c.add(n)
val n = idg(D(c, 1)) + idg(shared D(c, 2)) + num(c, 3)|c.add(n)
val x = firstg([D(c, 1), D(c, 2)])|c.add(715)
val x = firstg([D(c, 1), D(c, 2)])|if x != null { c.add(x.k) }|c.add(715)
val x = Mb.Just(D(c, 1))|c.add(715)
val x: Mb[D] = Mb.Just(D(c, 1))|match x {| Mb.Just(d) -> { c.add(d.k) }| Mb.Nothing -> {}|}|c.add(715)
val x = G(G(D(c, 1), c), c)|c.add(715)
val x = shared G(D(c, 1), c)|val y = x.v|c.add(715)
val t = Tree.Node(shared TN(Tree.Leaf(1), Tree.Leaf(2), c))|c.add(715)
val t = Tree.Node(shared TN(Tree.Node(shared TN(Tree.Leaf(1), Tree.Leaf(2), c)), Tree.Leaf(2), c))|c.add(715)
var t = Tree.Node(shared TN(Tree.Leaf(1), Tree.Leaf(2), c))|t = Tree.Leaf(3)|c.add(715)
val es = [En.Has(D(c, 1)), En.No, En.Two(D(c, 2), D(c, 3))]|c.add(715)
var es = [En.Has(D(c, 1)), En.No, En.Two(D(c, 2), D(c, 3))]|es[1] = En.Has(D(c, 4))|es[0] = En.No|c.add(715)
val es = [En.Has(D(c, 1)), En.No, En.Two(D(c, 2), D(c, 3))]|for e in es { c.add(en_(e, c)) }|c.add(715)
val es = [En.Has(D(c, 1)), En.No]|val e = es[0]|c.add(715)
val t = (En.Has(D(c, 1)), D(c, 2))|c.add(715)
val o: En? = En.Has(D(c, 1))|c.add(715)
var o: En? = En.Has(D(c, 1))|o = En.No|c.add(715)
val x = Deep.L([D(c, 1), D(c, 2)])|c.add(715)
val x = Deep.T((D(c, 1), D(c, 2)))|c.add(715)
val x = Deep.O(D(c, 1))|c.add(715)
val x = Deep.O(null)|c.add(715)
val x = Deep.E(En.Has(D(c, 1)))|c.add(715)
val x = Deep.S(shared D(c, 1))|c.add(715)
val x = Deep.S(shared D(c, 1))|val y = x|c.add(715)
var x = Deep.S(shared D(c, 1))|x = Deep.N|c.add(715)
val x = Deep.S(shared D(c, 1))|match x {| Deep.S(h) -> { val g = h|c.add(g.k) }| else -> {}|}|c.add(715)
match Deep.E(En.Has(D(c, 1))) {| Deep.E(e) -> { c.add(en_(e, c)) }| else -> {}|}|c.add(715)
val x = mken(c, 1)|val y = mken(c, 2)|c.add(en_(x, c) + en_(y, c))
c.add(en_(mken(c, 1), c) + en_(mken(c, 2), c) * en_(mken(c, 0), c))
val n = match mken(c, 2) {| En.Has(d) -> d.k| En.Two(a, b) -> a.k + see(b)| En.No -> 0|}|c.add(n)
var d = D(c, 1)|d = match num(c, 2) {| 1 -> D(c, 4)| else -> { val t = D(c, 5)| c.add(77)| D(c, t.k + 1) }|}|c.add(d.k)
var xs: [Sh] = [S1(c, 1), S2(c, 2), S3(3)]|for x in xs { c.add(what(x, c)) }|c.add(715)
var a = shared D(c, 1)|val w = a.weak()|var s = w.shared()|a = shared D(c, 2)|c.add(714)|s = null|c.add(715)
val x = shared CH(c, 1, shared CH(c, 2, shared CH(c, 3, null)))|c.add(715)
var x = shared CH(c, 1, shared CH(c, 2, null))|val y = x.next|x = shared CH(c, 5, null)|c.add(715)
var x = shared CH(c, 1, shared CH(c, 2, null))|val n = x.next|if n != null { x = n }|c.add(715)
var x = shared CH(c, 1, shared CH(c, 2, shared CH(c, 3, null)))|x.next = null|c.add(715)
var x: shared CH? = shared CH(c, 1, shared CH(c, 2, null))|while x != null { c.add(x.k)|x = x.next }|c.add(715)
var x: shared CH? = shared CH(c, 1, shared CH(c, 2, null))|var n = 0|while x != null { n += x.k|val t = x.next|x = null|c.add(701)|x = t }|c.add(715 + n)
var p = GP(D(c, 1), shared D(c, 2))|c.add(715)
''',
     r'''
val a = shared WN(c, 1)|c.add(715)
val a = shared WN(c, 1)|val b = shared WN(c, 2)|a.add(b)|b.up = a.weak()|c.add(715)
val a = shared WN(c, 1)|if true { val b = shared WN(c, 2)|a.add(b)|b.up = a.weak() }|c.add(715)
var a = shared WN(c, 1)|a.add(shared WN(c, 2))|a.kids[0].up = a.weak()|a = shared WN(c, 3)|c.add(715)
var w: weak D = weak null|if true { val a = shared D(c, 1)|w = a.weak() }|val s = w.shared()|if s == null { c.add(701) } else { c.add(702) }
val a = shared D(c, 1)|val w = a.weak()|val s = w.shared()|if s != null { c.add(s.k + 701) }|c.add(715)
val a = shared D(c, 1)|val w = a.weak()|if w.shared() != null { c.add(701) }|c.add(715)
var a = shared D(c, 1)|val w = a.weak()|a = shared D(c, 2)|if w.shared() == null { c.add(701) }|c.add(715)
val w = (shared D(c, 1)).weak()|if w.shared() == null { c.add(701) }|c.add(715)
var xs = [shared D(c, 1)]|val w = xs[0].weak()|xs.clear()|if w.shared() == null { c.add(701) }|c.add(715)
var xs = [shared D(c, 1)]|val w = xs[0].weak()|val k = xs[0]|xs.clear()|if w.shared() == null { c.add(701) }|c.add(715)
val a = shared CH(c, 1, null)|a.next = a|c.add(715)
var xs: [Sh] = [S1(c, 1), S2(c, 2), S3(3)]|val x = xs.remove(1)|c.add(x.id())
var xs: [Sh] = [S1(c, 1), S2(c, 2)]|xs[0] = mks(c, 5)|c.add(715)
var a: Sh = S2(c, 1)|val b = a.take()|a = S1(c, 4)|c.add(715)
var m: Map[Int, Sh] = Map()|m.put(1, S1(c, 1))|m.put(1, S2(c, 2))|c.add(m.get(1).id())
var p = GP(D(c, 1), shared [D(c, 2)])|p.b.push(D(c, 3))|p.a = D(c, 4)|c.add(715)
val x = Deep.L([D(c, 1), D(c, 2)])|match x {| Deep.L(ds) -> { for d in ds { c.add(d.k) } }| else -> {}|}|c.add(715)
val d = match mken(c, 1) {| En.Has(d) -> d| else -> D(c, 8)|}|c.add(d.k)
val d = match mken(c, 2) {| En.Two(a, b) -> b| else -> D(c, 8)|}|c.add(d.k)
val d = match num(c, 1) {| 1 -> D(c, 4)| else -> D(c, 5)|}|c.add(d.k)
val n = see(match num(c, 1) {| 1 -> D(c, 4)| else -> D(c, 5)|}) + num(c, 3)|c.add(n)
val xs = [match num(c, 1) {| 1 -> D(c, 4)| else -> D(c, 5)|}, D(c, 6)]|c.add(715)
'''),
    (r'''
object CL { val c: shared Log
    var f: func() -> Int
    init(c: shared Log, f: func() -> Int) { self.c = c
        self.f = f }
    drop { self.c.add(self.f() + 900) } }
object SB { val c: shared Log
    var n: Int
    init(c: shared Log) { self.c = c
        self.n = 0 }
    func add(k: Int) -> SB { self.n += k
        self.c.add(k + 910)
        return self }
    func inc(k: Int) { self.n += k
        self.c.add(k + 911) }
    readonly func plus(d: D) -> SB { val r = SB(self.c)
        self.c.add(d.k)
        return r }
    drop { self.c.add(self.n + 920) } }
object TW { val a: D
    var fs: [func() -> Int]
    init(c: shared Log) { self.a = D(c, 1)
        self.fs = [] }
    func reg(d: D) { self.fs.push(func() -> Int { return d.k }) } }
func call2(f: func() -> Int) -> Int { return f() + f() }
func mkf(c: shared Log, k: Int) -> func(D) -> Int { val u = shared D(c, k)
    return func(d: D) -> Int { val t = D(c, d.k + u.k)
        return t.k } }
func comp(f: func() -> Int, g: func() -> Int) -> func() -> Int { return func() -> Int { return f() * 10 + g() } }
func cnt(c: shared Log) -> func() -> Int { var n = 0
    val d = D(c, 6)
    return func() -> Int { n += 1
        c.add(n + d.k)
        return n } }
func bl(d: D, b: Bool) -> Bool { d.c.add(d.k + 930)
    return b }
func nl(c: shared Log, k: Int) -> D? { if k > 3 { return null }
    return D(c, k) }
func shn(c: shared Log, k: Int) -> shared D? { if k > 3 { return null }
    return shared D(c, k) }
func su(xs: View[D]) -> Int { var n = 0
    for x in xs { n += x.k }
    return n }
func tk(c: shared Log, k: Int) -> Int { val t = shared D(c, k)
    val h = spawn("t") { val z = D(c, 4)
        return z.k + t.k }
    c.add(941)
    return await h }

func seth2(c: shared Log, var h: shared D) -> Int { h = shared D(c, 40)
    c.add(508)
    return 3 }
''',
     r'''
val d = D(c, 1)|val n = call2(func() -> Int { return see(d) }) + num(c, 3)|c.add(n)
val n = call2(adder(D(c, 1))) + num(c, 3)|c.add(n)
val f = cnt(c)|val n = f() + f() * 2|c.add(n)
val f = cnt(c)|val g = f|val n = f() + g() * 2|c.add(n)
val fs = [cnt(c), cnt(c)]|val n = fs[0]() + fs[1]() * 2 + fs[0]()|c.add(n)
var fs = [adder(D(c, 1)), adder(D(c, 2))]|fs[0] = fs[1]|c.add(715)|fs[1] = adder(D(c, 3))|c.add(716)
var fs = [adder(D(c, 1)), adder(D(c, 2))]|val f = fs.remove(0)|c.add(f())
var x = 1|val f = func() -> Int { x += 1| val d = D(c, x)| return d.k }|val n = f() + f()|c.add(n + x)
val f = func(k: Int) -> D { return D(c, k) }|val n = f(1).k + see(f(2)) + num(c, 3)|c.add(n)
val f = func(k: Int) -> [D] { return [D(c, k)] }|val n = f(1)[0].k + num(c, 3)|c.add(n)
val s = shared D(c, 1)|val f = func() { s.n() }|f()|f()|c.add(715)
val o: D? = D(c, 1)|val f = func() -> Int { if o != null { return o.k }| return 0 }|c.add(f())
val t = (adder(D(c, 1)), D(c, 2))|c.add(715)
var m: Map[Int, func() -> Int] = Map()|m.put(1, adder(D(c, 1)))|m.put(1, adder(D(c, 2)))|c.add(715)|m.remove(1)|c.add(716)
val xs = [1, 2, 3].map(func(k: Int) -> Int { return see(D(c, k)) })|c.add(xs[2])
val ks = [D(c, 2), D(c, 1)].map(func(d: D) -> D { return d })|c.add(ks[0].k)
val x = [3, 1, 2].map(func(k: Int) -> shared D { return shared D(c, k) })|c.add(x[0].k)
val x = [1, 2, 3, 4].filter(func(k: Int) -> Bool { return bl(D(c, k), k > 2) })|c.add(x.len())
val n = SB(c).add(1).add(2).n + num(c, 3)|c.add(n)
val x = SB(c).add(1).add(2)|c.add(715)
val n = SB(c).plus(D(c, 1)).plus(D(c, 2)).n + num(c, 3)|c.add(n)
var x = SB(c)|x.inc(4)|x = x.add(3)|c.add(x.n)
var x = SB(c)|val y = x.add(3)|x.inc(5)|c.add(y.n * 10 + x.n)
val b = bl(D(c, 1), true) or bl(D(c, 2), true)|c.add(715)
val b = bl(D(c, 1), false) or bl(D(c, 2), true)|c.add(715)
val b = bl(D(c, 1), false) and bl(D(c, 2), true) or bl(D(c, 3), false)|c.add(715)
val b = not bl(D(c, 1), false) and (bl(D(c, 2), true) or bl(D(c, 3), false)) and num(c, 4) == 4|c.add(715)
if bl(D(c, 1), true) and D(c, 2).k > 1 or bl(D(c, 3), true) { c.add(701) } else { c.add(702) }|c.add(715)
if D(c, 1).k == 2 { c.add(701) } elif D(c, 3).k == 3 { c.add(702) } else { c.add(703) }|c.add(715)
if see(D(c, 1)) == 2 { c.add(701) } elif see(D(c, 4)) == 3 { c.add(702) } else { c.add(703) }|c.add(715)
var i = 0|while bl(D(c, i), true) and D(c, i).k < 2 { i += 1|val z = D(c, 10)| if i == 5 { break } }|c.add(715)
var i = 0|while i < 2 and see(D(c, i)) < 5 { i += 1|if i == 1 { continue }|c.add(701) }|c.add(715)
var i = 0|while D(c, i).k + see(D(c, i + 1)) < 4 { i += 1 }|c.add(715)
var i = 0|while nl(c, i) != null { i += 1 }|c.add(715)
var i = 0|while true { val d = nl(c, i)|if d == null { break }|c.add(d.k)|i += 2 }|c.add(715)
var n = 1|n += see(D(c, 2)) * D(c, 3).k|c.add(n)
var n = 7|n -= idn(D(c, 2).k)|c.add(n)
var xs = [1, 2]|xs[see(D(c, 1))] += D(c, 2).k + num(c, 3)|c.add(xs[1])
val q = shared Q()|q.n += see(D(c, 1)) + num(c, 4)|c.add(q.n)
var h = shared D(c, 1)|val n = h.k + seth2(c, h) + h.k|c.add(n)
val s = "a" + "{D(c, 1).k}" + "{see(D(c, 2))}"|c.add(s.len())
val n = ("a" + "{see(D(c, 2))}").len() + num(c, 1)|c.add(n)
val b = "{D(c, 1).k}" == "{D(c, 2).k}"|c.add(715)
val b = D(c, 1).k == D(c, 1).k and see(D(c, 2)) != see(D(c, 3))|c.add(715)
val b = D(c, num(c, 1)).k < see(D(c, num(c, 2)))|c.add(715)
val b = nl(c, 1) != null and nl(c, 5) == null|c.add(715)
if nl(c, 5) == null or nl(c, 1) != null { c.add(701) }|c.add(715)
val o = nl(c, 1)|if o != null and see(o) > 0 { c.add(701) }|c.add(715)
val o = shn(c, 1)|val p = o|if p != null { c.add(p.k) }|c.add(715)
if shn(c, 1) != null and num(c, 1) > 0 { c.add(701) }|c.add(715)
val h = spawn("t") { val d = D(c, 1)|return see(d) }|c.add(await h)
val d = shared D(c, 1)|val h = spawn("t") { return d }|val e = await h|c.add(e.k)
val h = spawn("t") { return D(c, 1) }|val g = spawn("t") { return D(c, 2) }|val x = [await h, await g]|c.add(715)
val h = spawn("t") { return En.Has(D(c, 1)) }|match await h {| En.Has(d) -> { c.add(d.k) }| else -> {}|}|c.add(715)
val h = spawn("t") { return nl(c, 1) }|val d = await h|if d != null { c.add(d.k) }|c.add(715)
val h = spawn("t") { return nl(c, 1) }|if (await h) != null { c.add(701) }|c.add(715)
val h = spawn("t") { return adder(D(c, 1)) }|val f = await h|c.add(f())
val h = spawn("t") { return adder(D(c, 1)) }|c.add((await h)() + num(c, 2))
val h = spawn("t") { defer c.add(1)|val d = D(c, 1)|return d }|val x = await h|c.add(715)
val h = spawn("t") { val g = spawn("u") { return D(c, 3) }|val z = await g|return z.k }|c.add(await h)
val d = D(c, 1)|val h = spawn("t") { return d }|val x = await h|c.add(715)
if num(c, 1) > 0 { val d = shared D(c, 1)|val h = spawn("t") { c.add(d.k) }|await h|c.add(701) }|c.add(715)
val h = spawn("t") { return (D(c, 1), D(c, 2)) }|val (a, b) = await h|c.add(715)
val h = spawn("t") { return U(c, 1) }|val u = await h|c.add(715)
val m = Mutex(D(c, 1))|c.add(m.lock().get().k + num(c, 2))
val m = Mutex(D(c, 1))|val n = see(m.lock().get()) + num(c, 2)|c.add(n)
val m = Mutex([D(c, 1)])|if true { val g = m.lock()|var xs = g.get()|xs.push(D(c, 2))|g.set(xs.take()) }|c.add(715)
val m = Mutex(shared D(c, 1))|val d = m.lock().get()|m.lock().set(shared D(c, 2))|c.add(d.k)
val m = shared Mutex(D(c, 1))|val k = m|k.lock().set(D(c, 5))|c.add(715)
val l = RWLock(D(c, 1))|val n = l.read().get().k + num(c, 3)|c.add(n)
val l = RWLock(D(c, 1))|if true { val g = l.write()|g.set(D(c, 2))|c.add(g.get().k) }|c.add(715)
val m = Mutex(1)|val d = D(c, 1)|m.lock().set(see(D(c, 2)))|c.add(m.lock().get())
val m = Mutex(D(c, 1))|m.lock()|c.add(715)
val ds = [D(c, 1), D(c, 2), D(c, 3)]|val v = ds.view()|c.add(su(v))
val ds = [D(c, 1), D(c, 2), D(c, 3)]|val e = ds[1..3]|c.add(e[0].k)
val ds = [D(c, 1), D(c, 2), D(c, 3)]|val n = ds[1..3].len() + num(c, 1)|c.add(n)
val ds = [D(c, 1), D(c, 2), D(c, 3)]|for d in ds[0..2] { c.add(d.k) }|c.add(715)
val ds = [D(c, 1), D(c, 2), D(c, 3)]|val n = see(ds[1..3][0]) + num(c, 1)|c.add(n)
var ds = [D(c, 1), D(c, 2), D(c, 3)]|val e = ds.take()|ds.push(D(c, 4))|c.add(e.len() + ds.len())
var ds = [D(c, 1), D(c, 2)]|ds = ds[1..2]|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds[0] = ds[1]|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val t = ds[0]|ds[0] = ds[1]|ds[1] = t|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds = ds.filter(func(d: D) -> Bool { return d.k == 2 })|c.add(715)
var ds: [D?] = [D(c, 1), null, D(c, 3)]|ds[0] = null|ds[1] = D(c, 4)|c.add(715)
val x = [D(c, 1)]|val h = spawn("t") { return x[0].k }|c.add(await h)
val f = mkf(c, 2)|val n = f(D(c, 1)) + num(c, 3)|c.add(n)
val n = mkf(c, 2)(D(c, 1)) + num(c, 3)|c.add(n)
var t = TW(c)|val d = D(c, 2)|t.reg(d)|t.reg(D(c, 3))|c.add(715)
var t = TW(c)|t.reg(D(c, 3))|c.add(t.fs[0]())
val f = adder(D(c, 1))|val h = spawn("t") { return f() }|c.add(await h)
val f = CL(c, adder(D(c, 1)))|c.add(715)
var f = CL(c, adder(D(c, 1)))|f.f = adder(D(c, 2))|c.add(715)
var f = CL(c, adder(D(c, 1)))|f = CL(c, f.f)|c.add(715)
var fs = [adder(D(c, 1)), adder(D(c, 2))]|for f in fs { c.add(f()) }|c.add(715)
''',
     r'''
val f = comp(adder(D(c, 1)), adder(D(c, 2)))|c.add(f())
val n = comp(adder(D(c, 1)), adder(D(c, 2)))() + num(c, 3)|c.add(n)
val n = [D(c, 1), D(c, 2)].reduce(0, func(a: Int, d: D) -> Int { return a + d.k }) + num(c, 3)|c.add(n)
var xs = [1, 2]|xs[D(c, 1).k] *= see(D(c, 3))|c.add(xs[1])
val n = su(mkl(c, 1).view()) + num(c, 3)|c.add(n)
'''),
    (r'''
object VQ { var d: D
    var n: Int
    var xs: [D]
    var o: D?
    var h: shared D
    var t: (D, Int)
    var e: En
    init(c: shared Log) { self.d = D(c, 1)
        self.n = see(D(c, 2))
        self.xs = [D(c, 3)]
        self.o = D(c, 4)
        self.h = shared D(c, 5)
        self.t = (D(c, 6), 1)
        self.e = En.Has(D(c, 7)) }
    readonly func first() -> D { return self.xs[0] }
    func swap(c: shared Log) { val t = self.d
        self.d = self.xs[0]
        self.xs[0] = t
        c.add(950) }
    func reset(c: shared Log) { self.xs.clear()
        self.o = null
        self.e = En.No
        c.add(951) }
    func takeall() -> [D] { return self.xs.take() }
    static func make(c: shared Log) -> VQ { val v = VQ(c)
        c.add(952)
        return v } }
func r1(c: shared Log) -> Int { val a = D(c, 5)
    return two(c, D(c, 1).k, 3) }
func r2(c: shared Log) -> Int { val a = D(c, 5)
    return see(D(c, 1)) + a.k }
func r3(c: shared Log) -> Int { val a = D(c, 5)
    val b = [D(c, 6), D(c, 7)]
    return b[1].k + a.k }
func r4(c: shared Log) -> D { val a = D(c, 5)
    val b = [D(c, 6), D(c, 7)]
    return b[1] }
func r5(c: shared Log) -> D { val a = H(D(c, 5), D(c, 6))
    return a.e }
func r6(c: shared Log) -> D? { val a = D(c, 5)
    return a }
func r7(c: shared Log) -> D? { var a: D? = D(c, 5)
    if a != null { return a }
    return null }
func r8(c: shared Log) -> [D] { var a = [D(c, 5)]
    defer { a.push(D(c, 8))
        c.add(a.len()) }
    return a }
func r9(c: shared Log) -> D { var a = D(c, 5)
    defer { c.add(a.k + 960) }
    return a }
func r10(c: shared Log) -> D { var a = D(c, 5)
    defer { a = D(c, 9)
        c.add(a.k + 960) }
    return a }
func r11(c: shared Log) -> (D, Int) { val a = D(c, 5)
    return (a, a.k + 1) }
func r12(c: shared Log, d: D) -> D { return d }
func r13(c: shared Log, d: shared D) -> shared D { val e = d
    return e }
func r14(c: shared Log) -> En { val d = D(c, 1)
    return En.Has(d) }
func r15(c: shared Log) -> Int { for d in [D(c, 1), D(c, 2)] { if d.k == 1 { return see(d) } }
    return 0 }
func r16(c: shared Log) -> Int { match En.Has(D(c, 1)) {
        En.Has(d) -> { val z = D(c, 3)
            return d.k + z.k }
        else -> { return 1 }
    }
    return 0 }
func r17(c: shared Log) -> D { match En.Has(D(c, 1)) {
        En.Has(d) -> { return d }
        else -> { return D(c, 2) }
    }
    return D(c, 3) }
func r18(c: shared Log) -> D { { val a = D(c, 1)
        { val b = D(c, 2)
            if b.k == 2 { return a } } }
    return D(c, 3) }
func r19(c: shared Log, k: Int) -> D { if k == 0 { return D(c, 0) }
    val a = r19(c, k - 1)
    return D(c, a.k + 1) }
func r21(c: shared Log) -> shared D { val xs = [shared D(c, 1), shared D(c, 2)]
    return xs[1] }
func ow(o: D?, c: shared Log) -> Int { if o == null { return num(c, 0) }
    val e = o
    return e.k }
func big(a: D, b: D, e: D) -> D { val x = a
    var y = b
    y = e
    return y }
''',
     r'''
val v = VQ(c)|c.add(715)
var v = VQ(c)|v.d = D(c, 9)|v.o = null|c.add(715)
var v = VQ(c)|v.swap(c)|c.add(715)
var v = VQ(c)|v.reset(c)|c.add(715)
var v = VQ(c)|val x = v.takeall()|c.add(715)
var v = VQ(c)|v.takeall()|c.add(715)
val v = VQ.make(c)|c.add(715)
val n = VQ.make(c).first().k + num(c, 3)|c.add(n)
val n = VQ(c).d.k + num(c, 3)|c.add(n)
var v = VQ(c)|v.t = (D(c, 8), 2)|v.e = En.No|v.h = shared D(c, 9)|c.add(715)
var v = VQ(c)|v.xs[0] = v.d|v.d = v.h.me()|c.add(715)
var v = VQ(c)|v.o = v.d|v.d = v.first()|c.add(715)
val v = shared VQ(c)|val h = v.h|v.h = shared D(c, 9)|c.add(h.k)
val v = shared VQ(c)|v.xs.push(v.d)|v.reset(c)|c.add(715)
val x = VQ(c).h|c.add(x.k)
val x = VQ(c).o|c.add(715)
val x = VQ(c).xs.copy()|c.add(715)
var v = VQ(c)|v.n += see(D(c, 1))|v.n *= D(c, 2).k|c.add(v.n)
val n = r1(c) + num(c, 1)|c.add(n)
val n = r2(c) + r3(c)|c.add(n)
val x = r4(c)|c.add(x.k)
val x = r5(c)|c.add(x.k)
r5(c)|c.add(715)
val x = r6(c)|c.add(715)
val x = r7(c)|c.add(715)
r7(c)|c.add(715)
val (a, n) = r11(c)|c.add(n)
val d = D(c, 1)|val x = r12(c, d)|c.add(715)
val x = r12(c, D(c, 1))|c.add(715)
r12(c, D(c, 1))|c.add(715)
val x = r12(c, r12(c, D(c, 1)))|c.add(715)
val x = r13(c, shared D(c, 1))|c.add(715)
r13(c, shared D(c, 1))|c.add(715)
val n = r13(c, shared D(c, 1)).k + num(c, 1)|c.add(n)
val x = r14(c)|c.add(715)
r14(c)|c.add(715)
val n = r15(c) + num(c, 1)|c.add(n)
val n = r16(c) + num(c, 1)|c.add(n)
val x = r17(c)|c.add(x.k)
r17(c)|c.add(715)
val x = r18(c)|c.add(x.k)
val x = r19(c, 3)|c.add(x.k)
val n = r19(c, 2).k + r19(c, 1).k|c.add(n)
val x = r21(c)|c.add(x.k)
val n = r21(c).k + num(c, 1)|c.add(n)
val n = ow(D(c, 1), c) + ow(null, c)|c.add(n)
val n = ow(opt(c, 1), c) + num(c, 1)|c.add(n)
val d = D(c, 1)|val n = ow(d, c) + num(c, 1)|c.add(n)
val x = big(D(c, 1), D(c, 2), D(c, 3))|c.add(x.k)
val a = D(c, 1)|val x = big(a, a, D(c, 3))|c.add(x.k)
val x = big(D(c, 1), big(D(c, 4), D(c, 5), D(c, 6)), D(c, 3))|c.add(x.k)
var a = D(c, 1)|a = D(c, two(c, D(c, 2).k, 3))|c.add(715)
var a = D(c, 1)|a = D(c, see(D(c, 2)))|c.add(715)
var a = D(c, 1)|a = mk(c, two(c, D(c, 2).k, D(c, 4).k))|c.add(715)
var a = D(c, 1)|a = r12(c, D(c, 2))|c.add(715)
var a = D(c, 1)|a = r12(c, a)|c.add(715)
var a = D(c, 1)|a = a.me()|c.add(715)
var a = D(c, 1)|a = [a, D(c, 2)][1]|c.add(715)
var a = D(c, 1)|a = H(a, D(c, 2)).e|c.add(715)
var a = D(c, 1)|a = K(D(c, 2)).d|c.add(715)
var a = U(c, 1)|a = U(c, two(c, a.k, U(c, 2).k))|c.add(715)
var a = shared D(c, 1)|a = shared D(c, two(c, a.k, D(c, 2).k))|c.add(715)
var a = shared D(c, 1)|a = mksh(c, seesh(mksh(c, 2)))|c.add(715)
var a = [D(c, 1)]|a = mkl(c, seesh(mksh(c, 2)))|c.add(715)
var a: D? = D(c, 1)|a = opt(c, two(c, D(c, 2).k, 0))|c.add(715)
var a = (D(c, 1), 2)|a = (D(c, 3), two(c, D(c, 2).k, 0))|c.add(715)
var a = En.Has(D(c, 1))|a = En.Two(D(c, 3), D(c, two(c, D(c, 2).k, 0)))|c.add(715)
var v = 0|v = two(c, D(c, 1).k, see(D(c, 2)))|c.add(v)
var v = 0|v = two(c, U(c, 1).k, see(D(c, 2))) + D(c, 3).k|c.add(v)
val v = [two(c, U(c, 1).k, D(c, 3).k), D(c, 2).k, num(c, 5)]|c.add(v[0])
val v = H(D(c, two(c, D(c, 1).k, 0)), D(c, two(c, D(c, 2).k, 1)))|c.add(715)
var xs = [D(c, 1)]|xs[0] = D(c, two(c, D(c, 2).k, xs[0].k))|c.add(715)
var xs = [D(c, 1)]|xs.push(D(c, two(c, D(c, 2).k, xs[0].k)))|c.add(715)
var xs = [D(c, 1)]|xs.push(D(c, two(c, D(c, 2).k, xs.pop().k)))|c.add(715)
var m: Map[Int, D] = Map()|m.put(two(c, D(c, 1).k, 0), D(c, two(c, D(c, 2).k, 4)))|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(1, D(c, two(c, m.get(1).k, D(c, 2).k)))|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(1, m.get(1))|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(2, m.get(1))|m.remove(1)|c.add(715)|m.remove(2)|c.add(716)
val f = func(d: D) -> Int { return d.k }|val n = f(D(c, 1)) + two(c, f(D(c, 2)), D(c, 3).k)|c.add(n)
val a = D(c, 1)|defer see(a)|val b = D(c, 2)|c.add(715)
defer see(D(c, 1))|val b = D(c, 2)|c.add(715)
defer { val x = [D(c, 1), D(c, 3)]| c.add(x.len()) }|defer D(c, 5)|val b = D(c, 2)|c.add(715)
var a = D(c, 1)|defer { a = D(c, 4) }|c.add(715)
var h = shared D(c, 1)|defer { h = shared D(c, 4) }|h = shared D(c, 3)|c.add(715)
for k in range(3) { val a = D(c, k)|defer see(a)|if k == 1 { break } }|c.add(715)
if true { val a = D(c, 1)|defer { val b = a|c.add(b.k) }|c.add(700) }|c.add(715)
var xs = [D(c, 1)]|defer xs.clear()|xs.push(D(c, 2))|c.add(715)
var o: D? = null|defer { if o != null { c.add(o.k) } }|o = D(c, 3)|c.add(715)
''',
     r'''
val x = r8(c)|c.add(x.len())
val x = r9(c)|c.add(x.k)
r9(c)|c.add(715)
val x = r10(c)|c.add(x.k)
'''),
    (r'''
object CQ { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.k += 1 }
    drop { self.c.add(self.k + 690) } }
func f1(c: shared Log) -> D { for d in [D(c, 1), D(c, 2)] { if d.k == 2 { return d } }
    return D(c, 0) }
func f2(c: shared Log, xs: [D]) -> D { for d in xs { if d.k == 2 { return d } }
    return D(c, 0) }
func f3(c: shared Log, xs: [D]) -> D? { for d in xs { val e = d
        if e.k == 2 { return e } }
    return null }
func f4(c: shared Log, m: Map[Int, D]) -> D { for (k, v) in m { return v }
    return D(c, 0) }
func f5(c: shared Log, xs: [shared D]) -> shared D { for d in xs { if d.k == 2 { return d } }
    return shared D(c, 0) }
func f6(c: shared Log, m: Map[Int, D], k: Int) -> D { return m.get(k) }
func f7(c: shared Log, m: Map[Int, D], k: Int) -> D? { return m.find(k) }
func f8(c: shared Log, o: D?) -> D { if o == null { return D(c, 0) }
    return o }
func f9(c: shared Log) -> D { val (a, b) = (D(c, 1), D(c, 2))
    return b }
func f10(c: shared Log) -> D { val q = VR(c)
    return q.d }
func f11(c: shared Log, q: VR) -> D { return q.d }
func f12(c: shared Log, var d: D) -> D { d = D(c, 7)
    return d }
func f13(c: shared Log, s: Sh) -> D { if s is T2 { return s.d }
    return D(c, 0) }
func f14(c: shared Log, s: Sh) -> D { match s { 
        T2(x) -> { return x.d }
        else -> { return D(c, 0) } }
    return D(c, 0) }
func f15(c: shared Log) -> D { val h = shared D(c, 1)
    return h.me() }
func f16(c: shared Log) -> D { val g = shared VR(c)
    return g.d }
func f17(c: shared Log) -> D { val f = func() -> D { return D(c, 3) }
    return f() }
func f18(c: shared Log) -> D { val d = D(c, 1)
    val f = func() -> D { return d }
    return f() }
func f19(c: shared Log) -> D { val h = spawn("t") { return D(c, 4) }
    val z = D(c, 5)
    return await h }
func f20(c: shared Log) -> D { val m = Mutex(D(c, 1))
    return m.lock().get() }
func f21(c: shared Log) -> func() -> D { val d = D(c, 1)
    return func() -> D { return d } }
object VR { val d: D
    init(c: shared Log) { self.d = D(c, 1) }
    readonly func g() -> D { return self.d }
    drop { self.d.c.add(970) } }
object T2 impl Sh { val d: D
    readonly func id() -> Int { return self.d.k } }
object ST[T] { var xs: [T]
    init() { self.xs = [] }
    func push(v: T) { self.xs.push(v) }
    func pop() -> T { return self.xs.pop() }
    readonly func top() -> T { return self.xs[self.xs.len() - 1] }
    readonly func size() -> Int { return self.xs.len() } }
object KY impl Hashable { val c: shared Log
    val k: Int
    pure func hash() -> Int { return self.k }
    pure func equals(o: Hashable) -> Bool { if o is KY { return o.k == self.k }
        return false }
    drop { self.c.add(self.k + 980) } }
object MO { var m: Map[Int, D]
    init() { self.m = Map() }
    func set(k: Int, d: D) { self.m.put(k, d) }
    func del(k: Int) -> Bool { return self.m.remove(k) } }
object PT { val c: shared Log
    val k: Int }
patch object PT { drop { self.c.add(self.k + 990) }
    readonly func twin() -> PT { return PT(self.c, self.k * 2) } }
''',
     r'''
val x = CQ(c, 1)|c.add(715)
val x = f1(c)|c.add(x.k)
val x = f2(c, [D(c, 1), D(c, 2)])|c.add(x.k)
val xs = [D(c, 1), D(c, 2)]|val x = f2(c, xs)|c.add(x.k)
val x = f3(c, [D(c, 1), D(c, 2)])|c.add(715)
f3(c, [D(c, 1), D(c, 3)])|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = f4(c, m)|c.add(x.k)
val x = f5(c, [shared D(c, 1), shared D(c, 2)])|c.add(x.k)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = f6(c, m, 1)|c.add(x.k)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = f7(c, m, 1)|val y = f7(c, m, 2)|c.add(715)
val x = f8(c, D(c, 1))|c.add(x.k)
val x = f8(c, opt(c, 1))|c.add(x.k)
val x = f8(c, null)|c.add(x.k)
val x = f9(c)|c.add(x.k)
val x = f10(c)|c.add(x.k)
val x = f11(c, VR(c))|c.add(x.k)
val v = VR(c)|val x = f11(c, v)|c.add(x.k)
var d = D(c, 1)|val x = f12(c, d)|c.add(x.k)
val x = f13(c, T2(D(c, 1)))|c.add(x.k)
val x = f14(c, T2(D(c, 1)))|c.add(x.k)
val x = f15(c)|c.add(x.k)
val x = f16(c)|c.add(x.k)
val x = f17(c)|c.add(x.k)
val x = f18(c)|c.add(x.k)
val x = f19(c)|c.add(x.k)
val x = f20(c)|c.add(x.k)
val f = f21(c)|val x = f()|c.add(x.k)
val n = f21(c)().k + num(c, 1)|c.add(n)
val x = VR(c).g()|c.add(x.k)
val n = VR(c).g().k + num(c, 1)|c.add(n)
var s = ST[D]()|s.push(D(c, 1))|s.push(D(c, 2))|c.add(s.top().k)|val x = s.pop()|c.add(s.size())
var s = ST[shared D]()|val h = shared D(c, 1)|s.push(h)|s.push(h)|s.pop()|c.add(s.size())
var s = ST[D]()|val d = D(c, 1)|s.push(d)|c.add(715)
var s = ST[Int]()|s.push(see(D(c, 1)))|s.push(D(c, 2).k)|c.add(s.pop())
var o = MO()|o.set(1, D(c, 1))|o.set(1, D(c, 2))|c.add(715)|o.del(1)|c.add(716)
var o = MO()|val d = D(c, 1)|o.set(1, d)|c.add(715)
var o = MO()|o.set(1, D(c, 1))|val p = o.m.copy()|o.m.clear()|c.add(p.len())
var o = MO()|o.set(1, D(c, 1))|val p = o.m.take()|c.add(p.len() + o.m.len())
val p = PT(c, 1)|c.add(715)
val n = PT(c, 1).twin().k + num(c, 3)|c.add(n)
val x = PT(c, 1).twin().twin()|c.add(x.k)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|for (k, v) in m { c.add(v.k)|break }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|for (k, v) in m { val w = v|c.add(w.k) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|for k in m.keys() { m.put(k, D(c, 4)) }|c.add(715)
var m: Map[Int, shared D] = Map()|m.put(1, shared D(c, 1))|val h = m.get(1)|m.remove(1)|c.add(715)
var m: Map[Int, D?] = Map()|m.put(1, D(c, 1))|m.put(1, null)|c.add(715)
var m: Map[Int, En] = Map()|m.put(1, En.Has(D(c, 1)))|match m.get(1) {| En.Has(d) -> { c.add(d.k) }| else -> {}|}|c.add(715)
var m: Map[String, D] = Map()|m.put("a", D(c, 1))|if m.has("a") { val v = m.get("a")|c.add(v.k) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|if m.find(1) != null { c.add(701) }|if m.find(2) == null { c.add(702) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val o = m.find(1)|if o != null { c.add(o.k) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = m.remove(1)|val k = m.remove(1)|if n and not k { c.add(701) }
var a: Map[Int, Map[Int, D]] = Map()|var b: Map[Int, D] = Map()|b.put(1, D(c, 1))|a.put(1, b.take())|c.add(715)
var a = [Map[Int, D]()]|a[0].put(1, D(c, 1))|a.push(Map())|a[1].put(1, D(c, 2))|c.add(715)
val x: [D; 2] = [D(c, 1), D(c, 2)]|val y = x|c.add(715)
var x: [D; 2] = [D(c, 1), D(c, 2)]|x[1] = D(c, 3)|c.add(715)
var x: [D; 2] = [D(c, 1), D(c, 2)]|x = [D(c, 4), D(c, 5)]|c.add(715)
var x: [D; <= 3] = [D(c, 1)]|x.push(D(c, 2))|c.add(715)
var x: [D; <= 3] = [D(c, 1), D(c, 2)]|x.pop()|c.add(715)
var x: [D, layout: soa] = [D(c, 1), D(c, 2)]|x.push(D(c, 3))|x.remove(0)|c.add(715)
var x: [D?] = [D(c, 1), null]|x[1] = x[0]|x[0] = null|c.add(715)
var x: [func() -> Int] = [adder(D(c, 1))]|val f = x[0]|x.clear()|c.add(f())
var n = 0|val f = func() -> Int { n += see(D(c, n)) + 1| return n }|c.add(f() + f())
var a = [1, 2, 3]|for x in a { val d = D(c, x)|if x == 2 { break } }|c.add(715)
val x: Sh? = null|val y = shared S1(c, 2)|val z: Sh = S1(c, 3)|c.add(715)
val t = (D(c, 1), (D(c, 2), shared D(c, 3)))|val (a, b) = t|c.add(a.k)
val t = ([D(c, 1)], D(c, 2))|c.add(715)
val s = "{D(c, 1).k}".len() * see(D(c, 2)) + "{see(D(c, 3))}".len()|c.add(s)
val n = (D(c, 1).k + D(c, 2).k) * (see(D(c, 3)) - D(c, 4).k)|c.add(n)
{ val d = D(c, 1)|{ val e = D(c, 2) }|c.add(700) }|c.add(715)
val d = D(c, 1)|{ val d2 = d|val f = func() -> Int { return d2.k }|c.add(f()) }|c.add(715)
val x = CQ(c, 1)|val y = x|c.add(y.k)
val x = [CQ(c, 1)]|val y = x[0]|c.add(y.k)
val x = CQ(c, 1)|val y = shared x|c.add(y.k)
val x = [CQ(c, 1), CQ(c, 4)]|for d in x { c.add(d.k) }|c.add(715)
val x = CQ(c, 1)|val f = func() -> Int { return x.k }|c.add(f())
var a = D(c, 1)|val f = func() { a = D(c, 5) }|f()|f()|c.add(a.k)
''',
     r'''
var m: Map[KY, Int] = Map()|m.put(KY(c, 1), 5)|c.add(715)
var m: Map[KY, Int] = Map()|m.put(KY(c, 1), 5)|c.add(m.get(KY(c, 1)))
var m: Map[KY, Int] = Map()|m.put(KY(c, 1), 5)|m.put(KY(c, 1), 6)|c.add(715)
var m: Map[KY, Int] = Map()|m.put(KY(c, 1), 5)|m.remove(KY(c, 1))|c.add(715)
var m: Map[KY, D] = Map()|m.put(KY(c, 1), D(c, 5))|m.clear()|c.add(715)
var m: Map[KY, D] = Map()|m.put(KY(c, 1), D(c, 5))|c.add(715)
var s = Set[KY]()|s.add(KY(c, 1))|s.add(KY(c, 1))|c.add(s.len())
var s = Set[KY]()|s.add(KY(c, 1))|if s.has(KY(c, 1)) { c.add(701) }|s.remove(KY(c, 1))|c.add(715)
var m: Map[Int, [D]] = Map()|m.put(1, [D(c, 1)])|m.put(1, [D(c, 2), D(c, 3)])|c.add(m.get(1).len())
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val v = m.get_or(1, D(c, 2))|c.add(v.k)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val v = m.get_or(2, D(c, 2))|c.add(v.k)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = m.get_or(2, D(c, 2)).k + num(c, 3)|c.add(n)
val x = shared [D(c, 1), D(c, 2)]|val y = x|y.push(D(c, 3))|c.add(x.len())
var x = shared [D(c, 1), D(c, 2)]|x = shared [D(c, 3)]|c.add(x.len())
val x = Box(D(c, 1))|c.add(715)
'''),
    (r'''
enum R2 { Ok(D), Err(Int) }
enum RG[T] { Good(T), Bad(Int) }
func m1(c: shared Log, k: Int) -> Result[D, Int] { if k > 2 { return Result.Err(k) }
    return Result.Ok(D(c, k)) }
func m2(c: shared Log, k: Int) -> R2 { if k > 2 { return R2.Err(k) }
    return R2.Ok(D(c, k)) }
func m3(c: shared Log, k: Int) -> RG[D] { if k > 2 { return RG.Bad(k) }
    return RG.Good(D(c, k)) }
func m4(c: shared Log, k: Int) -> Result[Int, Int] { val d = D(c, k)
    if k > 2 { return Result.Err(see(d)) }
    return Result.Ok(d.k) }
func m5(c: shared Log, k: Int) -> Result[Int, Int] { val a = D(c, 5)
    defer c.add(511)
    val d = try m4(c, k)
    c.add(510)
    val e = try m4(c, k + 1)
    return Result.Ok(d + e) }
func m6(c: shared Log, k: Int) -> Result[Int, Int] { return Result.Ok(try m4(c, k) + try m4(c, k + 1)) }
func m7(c: shared Log, k: Int) -> Result[Int, Int] { for i in range(4) { val z = D(c, i)
        val q = try m4(c, i + k)
        c.add(q) }
    return Result.Ok(1) }
func m8(c: shared Log, k: Int) -> Result[Int, Int] { val n = two(c, D(c, 1).k, try m4(c, k))
    return Result.Ok(n) }
func m9(c: shared Log, k: Int) -> Result[Int, Int] { val n = see(D(c, try m4(c, k)))
    return Result.Ok(n) }
func m10(c: shared Log, k: Int) -> Result[Void, Int] { if k > 1 { return Result.Err(k) }
    c.add(77)
    return Result.Ok() }
func m11(c: shared Log, k: Int) -> Result[Int, Int] { val xs = [D(c, 1), D(c, 2)]
    for d in xs { val u = U(c, 5)
        try m10(c, d.k)
        c.add(d.k) }
    return Result.Ok(1) }
func m12(c: shared Log, k: Int) -> Result[Int, Int] { val f = func(j: Int) -> Result[Int, Int] { val z = D(c, j)
        val q = try m4(c, j)
        return Result.Ok(q + z.k) }
    val a = try f(1)
    return f(k) }
func ok(r: Result[Int, Int]) -> Int { match r {
        Result.Ok(n) -> { return n }
        Result.Err(n) -> { return n * 100 } }
    return 0 }
func val1(c: shared Log, k: Int) -> Int { return match m4(c, k) {
        Result.Ok(n) -> n + num(c, 1)
        Result.Err(n) -> { val z = D(c, 8)
            z.k * n }
    } }
func val2(c: shared Log, k: Int) -> Int { val x = match k {
        1 -> see(D(c, 1))
        2 -> D(c, 2).k
        3 -> return see(D(c, 9))
        else -> two(c, D(c, 3).k, D(c, 4).k)
    }
    c.add(88)
    return x }
func val3(c: shared Log) -> Int { var t = 0
    for i in range(5) { val a = D(c, i)
        t += match i {
            1 -> continue
            3 -> break
            else -> see(D(c, i + 10))
        }
        c.add(89) }
    return t }
''',
     r'''
val x = m1(c, 1)|c.add(715)
val x = m1(c, 4)|c.add(715)
val x: Result[D, Int] = Result.Ok(D(c, 1))|c.add(715)
val x = m2(c, 1)|c.add(715)
val x = m2(c, 4)|c.add(715)
val x = m3(c, 1)|c.add(715)
val x = m3(c, 4)|c.add(715)
match m2(c, 1) {| R2.Ok(d) -> { c.add(d.k) }| R2.Err(n) -> { c.add(n) }|}|c.add(715)
match m3(c, 1) {| RG.Good(d) -> { c.add(d.k) }| RG.Bad(n) -> { c.add(n) }|}|c.add(715)
c.add(ok(m4(c, 1)))
c.add(ok(m4(c, 4)))
c.add(ok(m5(c, 1)))
c.add(ok(m5(c, 2)))
c.add(ok(m5(c, 4)))
c.add(ok(m7(c, 1)))
c.add(ok(m9(c, 1)))
c.add(ok(m9(c, 4)))
c.add(ok(m11(c, 1)))
c.add(ok(m12(c, 1)))
c.add(ok(m12(c, 4)))
val h = spawn("t") { return m5(c, 2) }|c.add(ok(await h))
c.add(val1(c, 1) + val1(c, 5))
c.add(val2(c, 1))
c.add(val2(c, 2))
c.add(val2(c, 3))
c.add(val2(c, 5))
c.add(val3(c))
val n = match D(c, 2).k {| 1 -> 4| 2 -> see(D(c, 5))| else -> 0|} + num(c, 3)|c.add(n)
val n = two(c, match num(c, 2) {| 1 -> 4| else -> D(c, 5).k|}, num(c, 3))|c.add(n)
var n = 1|n += match see(D(c, 1)) {| 1 -> D(c, 4).k| else -> 0|}|c.add(n)
if (match see(D(c, 1)) {| 1 -> D(c, 4).k| else -> 0|}) > 3 { c.add(701) }|c.add(715)
val x = [match num(c, 2) {| 2 -> see(D(c, 1))| else -> 0|}, D(c, 7).k, num(c, 3)]|c.add(x[0])
var d = D(c, 5)|d = match d.k {| 5 -> d| else -> D(c, 1)|}|c.add(d.k)
val n = match num(c, 1) {| 1 -> match num(c, 2) {| 2 -> see(D(c, 6))| else -> 1| }| else -> 2|}|c.add(n)
match num(c, 1) {| 1 -> see(D(c, 1))| else -> num(c, 5)|}|c.add(715)
match see(D(c, 2)) {| 1 -> c.add(5)| 2 -> { val z = D(c, 3) }| else -> c.add(6)|}|c.add(715)
''',
     r'''
val x = match m2(c, 1) {| R2.Ok(d) -> d| R2.Err(n) -> D(c, n)|}|c.add(x.k)
c.add(ok(m6(c, 1)) + ok(m6(c, 2)))
c.add(ok(m6(c, 5)))
c.add(ok(m8(c, 1)))
c.add(ok(m8(c, 4)))
val x = K(match num(c, 2) {| 2 -> D(c, 1)| else -> D(c, 2)|})|c.add(x.d.k)
val o: D? = match num(c, 2) {| 2 -> D(c, 1)| else -> null|}|c.add(715)
val e = D(c, 5)|val d = match e.k {| 5 -> e| else -> D(c, 1)|}|c.add(d.k)
val h = match num(c, 1) {| 1 -> shared D(c, 1)| else -> shared D(c, 2)|}|c.add(h.k)
val f = match num(c, 1) {| 1 -> adder(D(c, 1))| else -> adder(D(c, 2))|}|c.add(f())
val x = match num(c, 1) {| 1 -> mkl(c, 1)| else -> mkl(c, 5)|}|c.add(x.len())
'''),
    (r'''
func tb(c: shared Log, a: Int, b: Bool) -> Int { c.add(500)
    if b { return a }
    return 0 }
func tbb(c: shared Log, a: Bool, b: Bool) -> Int { c.add(501)
    if b and a { return 3 }
    return 0 }
func ts(c: shared Log, a: Int, b: String) -> Int { c.add(500 + b.len())
    return a }
func tf(c: shared Log, a: Int, f: func() -> Int) -> Int { c.add(500)
    return a + f() }
func tl(c: shared Log, a: Int, xs: [Int]) -> Int { c.add(500 + xs.len())
    return a }
func t3(c: shared Log, a: Int, b: Int, e: Int) -> Int { c.add(503)
    return a + b * e }
func dk(d: D, a: Int, e: D) -> Int { d.c.add(504)
    return d.k + a * e.k }
func ob(d: D?, a: Int) -> Int { if d == null { return a }
    d.c.add(505)
    return d.k }
func sg(c: shared Log, s: Sh, a: Int) -> Int { c.add(506)
    return s.id() + a }
object NM { val c: shared Log
    val s: String
    val xs: [Int]
    val d: D
    init(c: shared Log, s: String) { self.c = c
        self.s = s
        self.xs = [1, 2, 3]
        self.d = D(c, 7) }
    readonly func name() -> String { return self.s }
    readonly func has(k: Int) -> Bool { return self.xs.contains(k) }
    readonly func inner() -> D { return self.d }
    readonly func apply(f: func(Int) -> Int) -> Int { return f(self.xs[1]) }
    func bump(k: Int) -> Int { self.c.add(k + 520)
        return k + self.xs.len() }
    drop { self.c.add(self.s.len() + 210) } }
object CC { val c: shared Log
    val a: Int
    val b: Bool
    val s: String
    init(c: shared Log, a: Int, b: Bool, s: String) { self.c = c
        self.a = a
        self.b = b
        self.s = s
        c.add(530) }
    drop { self.c.add(531) } }

func bl2(k: Int) -> Bool { return k > 0 }
func shared_(c: shared Log) -> K { return K(D(c, 44)) }
''',
     r'''
val h = spawn("t") { return 4 }|val n = two(c, D(c, 1).k, await h)|c.add(n)
val n = tb(c, D(c, 1).k, num(c, 1) > 0 and num(c, 2) > 0)|c.add(n)
val n = tb(c, D(c, 1).k, see(D(c, 2)) > 0 or num(c, 2) > 0)|c.add(n)
val n = tb(c, D(c, 1).k, D(c, 2).k > 0 and D(c, 3).k > 0)|c.add(n)
val n = tbb(c, D(c, 1).k > 0 and D(c, 4).k > 0, D(c, 2).k > 0 and D(c, 3).k > 0)|c.add(n)
val n = tbb(c, D(c, 1).k > 0, D(c, 2).k > 0)|c.add(n)
val n = tbb(c, bl2(D(c, 1).k), bl2(D(c, 2).k))|c.add(n)
val n = ts(c, D(c, 1).k, "{D(c, 2).k}{num(c, 1)}")|c.add(n)
val n = ts(c, D(c, 1).k, NM(c, "ab").s)|c.add(n)
val n = ts(c, D(c, 1).k, NM(c, "ab").name())|c.add(n)
val n = ts(c, NM(c, "ab").s.len(), NM(c, "abc").s + "x")|c.add(n)
val n = tf(c, D(c, 1).k, func() -> Int { return num(c, 8) })|c.add(n)
val n = tf(c, D(c, 1).k, adder(D(c, 2)))|c.add(n)
val n = tl(c, D(c, 1).k, [D(c, 2).k, num(c, 3)])|c.add(n)
val n = tl(c, D(c, 1).k, NM(c, "ab").xs)|c.add(n)
val n = tl(c, D(c, 1).k, [1, 2].map(func(k: Int) -> Int { return num(c, k) }))|c.add(n)
val n = t3(c, D(c, 1).k, D(c, 2).k, D(c, 3).k)|c.add(n)
val n = t3(c, D(c, 1).k, see(D(c, 2)), D(c, 3).k)|c.add(n)
val n = t3(c, idn(D(c, 1).k), D(c, 2).k, num(c, 3))|c.add(n)
val n = t3(c, U(c, 1).k, D(c, 2).k, U(c, 3).n())|c.add(n)
val n = dk(D(c, 1), D(c, 2).k, D(c, 3))|c.add(n)
val n = dk(D(c, 1), D(c, 2).k, mk(c, D(c, 3).k))|c.add(n)
val n = dk(H(D(c, 1), D(c, 4)).e, D(c, 2).k, mkl(c, 3)[0])|c.add(n)
val n = dk(mkl(c, 3)[0], num(c, 1), shared_(c).d)|c.add(n)
val n = ob(D(c, 1), D(c, 2).k)|c.add(n)
val n = ob(opt(c, 1), D(c, 2).k)|c.add(n)
val n = ob(null, D(c, 2).k)|c.add(n)
val n = sg(c, S1(c, 1), D(c, 2).k)|c.add(n)
val n = sg(c, S1(c, D(c, 3).k), D(c, 2).k)|c.add(n)
val n = NM(c, "ab").name().len() + num(c, 1)|c.add(n)
val n = NM(c, "ab").s.len() + num(c, 1)|c.add(n)
val n = NM(c, "ab").xs.len() + num(c, 1)|c.add(n)
val n = NM(c, "ab").xs[1] + num(c, 1)|c.add(n)
val n = NM(c, "ab").inner().k + num(c, 1)|c.add(n)
val n = NM(c, "ab").inner().me().k + num(c, 1)|c.add(n)
val n = see(NM(c, "ab").inner()) + num(c, 1)|c.add(n)
val n = NM(c, "ab").d.me().n() + num(c, 1)|c.add(n)
val n = NM(c, "ab").bump(D(c, 1).k) + num(c, 1)|c.add(n)
val n = NM(c, "ab").bump(see(D(c, 1))) + num(c, 1)|c.add(n)
val n = NM(c, "ab").apply(func(k: Int) -> Int { return see(D(c, k)) }) + num(c, 1)|c.add(n)
if NM(c, "ab").has(2) and num(c, 1) > 0 { c.add(701) }|c.add(715)
if NM(c, "ab").s == "ab" { c.add(701) }|c.add(715)
if NM(c, "ab").s == NM(c, "ac").name() { c.add(701) } else { c.add(702) }|c.add(715)
val s = NM(c, "ab").s|c.add(s.len())
val s = NM(c, "ab").name() + "x"|c.add(s.len())
val s = NM(c, "ab").name() + NM(c, "xyz").s|c.add(s.len())
val s = "{NM(c, "ab").name()}-{NM(c, "xyz").s}"|c.add(s.len())
val xs = NM(c, "ab").xs.copy()|c.add(xs.len())
for k in NM(c, "ab").xs.map(func(k: Int) -> Int { return k * 2 }) { c.add(k) }|c.add(715)
for k in range(NM(c, "ab").xs.len()) { c.add(k) }|c.add(715)
val x = NM(c, "ab").inner()|c.add(x.k)
val n = NM(c, "ab").xs.contains(D(c, 1).k)|c.add(715)
val n = min(NM(c, "ab").xs.len(), D(c, 1).k) + num(c, 1)|c.add(n)
val n = NM(c, "ab").xs.sum() + num(c, 1)|c.add(n)
val n = [D(c, 1).k, D(c, 2).k].sum() + num(c, 1)|c.add(n)
val x = CC(c, D(c, 1).k, D(c, 2).k > 0, "a")|c.add(x.a)
val x = CC(c, see(D(c, 1)), num(c, 1) > 0 and see(D(c, 2)) > 0, "a{D(c, 3).k}")|c.add(x.a)
val x = shared CC(c, D(c, 1).k, true, NM(c, "ab").name())|c.add(x.a)
val x = [CC(c, D(c, 1).k, true, "a"), CC(c, D(c, 2).k, false, "b")]|c.add(x[1].a)
CC(c, D(c, 1).k, true, "a")|c.add(715)
val n = CC(c, D(c, 1).k, true, "a").a + num(c, 1)|c.add(n)
val n = CC(c, U(c, 1).k, true, "a").a + num(c, 1)|c.add(n)
val n = two(c, CC(c, D(c, 1).k, true, "a").a, num(c, 1))|c.add(n)
val t = (D(c, 1).k, D(c, 2), see(D(c, 3)))|val (a, b, e) = t|c.add(a + e)
val (a, b) = (D(c, 1).k, D(c, 2))|c.add(a)
val x = H(D(c, D(c, 1).k), D(c, see(D(c, 2))))|c.add(715)
val x = H(D(c, idn(D(c, 1).k)), D(c, idn(D(c, 2).k)))|c.add(715)
val x = En.Two(D(c, idn(D(c, 1).k)), D(c, 2))|c.add(715)
val x = [D(c, idn(D(c, 1).k)), D(c, idn(D(c, 2).k))]|c.add(715)
val x = shared D(c, idn(D(c, 1).k))|c.add(715)
val x: D? = D(c, idn(D(c, 1).k))|c.add(715)
val x: Sh = S1(c, idn(D(c, 1).k))|c.add(715)
val s = NM(c, "ab").name().upper()|c.add(s.len())
''',
     r'''
for k in NM(c, "ab").xs { c.add(k) }|c.add(715)
'''),
    (r'''
object FF { val c: shared Log
    val x: Float
    val s: String
    val f: func(Int) -> Int
    val b: Bool
    val u: UInt8
    val o: Int?
    val os: String?
    val t: (Int, String)
    val h: shared Q
    val xs: [String]
    val e: E2
    val g: [Int; 2]
    init(c: shared Log, k: Int) { self.c = c
        self.x = 1.5
        self.s = "s{k}"
        self.f = func(j: Int) -> Int { return j + 1 }
        self.b = k > 1
        self.u = 7
        self.o = k
        self.os = "abc"
        self.t = (k, "tt")
        self.h = shared Q()
        self.xs = ["p", "qq"]
        self.e = E2.A(k)
        self.g = [k, k]
        c.add(k + 540) }
    readonly func fl() -> Float { return self.x }
    readonly func op() -> Int? { return self.o }
    readonly func hd() -> shared Q { return self.h }
    readonly func en() -> E2 { return self.e }
    readonly func ls() -> [String] { return self.xs.copy() }
    drop { self.c.add(self.xs.len() + 550) } }
func fx(c: shared Log, x: Float) -> Int { c.add(560)
    return Int(x) }
func ox(c: shared Log, o: Int?) -> Int { c.add(561)
    if o != null { return o }
    return 0 }
func osx(c: shared Log, o: String?) -> Int { c.add(562)
    if o != null { return o.len() }
    return 0 }
func hx(c: shared Log, o: shared Q) -> Int { c.add(563)
    return o.n }
func ex(c: shared Log, e: E2) -> Int { c.add(564)
    match e { E2.A(n) -> { return n }
        E2.B -> { return 0 } }
    return 1 }
func lx(c: shared Log, xs: [String]) -> Int { c.add(565)
    return xs.len() }
func gx(c: shared Log, xs: [Int; 2]) -> Int { c.add(566)
    return xs[1] }
func fnx(c: shared Log, f: func(Int) -> Int) -> Int { c.add(567)
    return f(3) }
func bx(c: shared Log, b: Bool) -> Int { c.add(568)
    return 1 }
func tx(c: shared Log, t: (Int, String)) -> Int { c.add(569)
    val (a, b) = t
    return a }
func mkff(c: shared Log, k: Int) -> FF { return FF(c, k) }
func ts(c: shared Log, a: Int, b: String) -> Int { c.add(500 + b.len())
    return a }
''',
     r'''
val n = ox(c, FF(c, 2).o) + num(c, 1)|c.add(n)
val n = ox(c, FF(c, 2).op()) + num(c, 1)|c.add(n)
val n = hx(c, FF(c, 2).h) + num(c, 1)|c.add(n)
val n = hx(c, FF(c, 2).hd()) + num(c, 1)|c.add(n)
val n = ex(c, FF(c, 2).e) + num(c, 1)|c.add(n)
val n = ex(c, FF(c, 2).en()) + num(c, 1)|c.add(n)
val n = lx(c, FF(c, 2).xs) + num(c, 1)|c.add(n)
val n = lx(c, FF(c, 2).ls()) + num(c, 1)|c.add(n)
val n = gx(c, FF(c, 2).g) + num(c, 1)|c.add(n)
val n = fnx(c, FF(c, 2).f) + num(c, 1)|c.add(n)
val n = bx(c, FF(c, 2).b) + num(c, 1)|c.add(n)
val n = bx(c, not FF(c, 2).b) + num(c, 1)|c.add(n)
val n = tx(c, FF(c, 2).t) + num(c, 1)|c.add(n)
val n = two(c, Int(FF(c, 2).u), 1) + num(c, 1)|c.add(n)
val n = two(c, Int(FF(c, 2).u) + 1, 1) + num(c, 1)|c.add(n)
val n = two(c, FF(c, 2).g[1], 1) + num(c, 1)|c.add(n)
val n = two(c, FF(c, 2).xs[1].len(), 1) + num(c, 1)|c.add(n)
val n = two(c, FF(c, 2).h.n, 1) + num(c, 1)|c.add(n)
val n = ts(c, 1, FF(c, 2).xs[1]) + num(c, 1)|c.add(n)
val n = ts(c, 1, FF(c, 2).xs[1] + "x") + num(c, 1)|c.add(n)
val n = ts(c, 1, "{FF(c, 2).s}") + num(c, 1)|c.add(n)
val n = ox(c, mkff(c, 2).o) + num(c, 1)|c.add(n)
val n = ox(c, mkff(c, 2).op()) + num(c, 1)|c.add(n)
val n = hx(c, mkff(c, 2).h) + num(c, 1)|c.add(n)
val n = hx(c, mkff(c, 2).hd()) + num(c, 1)|c.add(n)
val n = ex(c, mkff(c, 2).e) + num(c, 1)|c.add(n)
val n = ex(c, mkff(c, 2).en()) + num(c, 1)|c.add(n)
val n = lx(c, mkff(c, 2).xs) + num(c, 1)|c.add(n)
val n = lx(c, mkff(c, 2).ls()) + num(c, 1)|c.add(n)
val n = gx(c, mkff(c, 2).g) + num(c, 1)|c.add(n)
val n = fnx(c, mkff(c, 2).f) + num(c, 1)|c.add(n)
val n = bx(c, mkff(c, 2).b) + num(c, 1)|c.add(n)
val n = bx(c, not mkff(c, 2).b) + num(c, 1)|c.add(n)
val n = tx(c, mkff(c, 2).t) + num(c, 1)|c.add(n)
val n = two(c, Int(mkff(c, 2).u), 1) + num(c, 1)|c.add(n)
val n = two(c, Int(mkff(c, 2).u) + 1, 1) + num(c, 1)|c.add(n)
val n = two(c, mkff(c, 2).g[1], 1) + num(c, 1)|c.add(n)
val n = two(c, mkff(c, 2).xs[1].len(), 1) + num(c, 1)|c.add(n)
val n = two(c, mkff(c, 2).h.n, 1) + num(c, 1)|c.add(n)
val n = ts(c, 1, mkff(c, 2).xs[1]) + num(c, 1)|c.add(n)
val n = ts(c, 1, mkff(c, 2).xs[1] + "x") + num(c, 1)|c.add(n)
val n = ts(c, 1, "{mkff(c, 2).s}") + num(c, 1)|c.add(n)
val n = ox(c, [FF(c, 2)][0].o) + num(c, 1)|c.add(n)
val n = ox(c, [FF(c, 2)][0].op()) + num(c, 1)|c.add(n)
val n = hx(c, [FF(c, 2)][0].hd()) + num(c, 1)|c.add(n)
val n = ex(c, [FF(c, 2)][0].en()) + num(c, 1)|c.add(n)
val n = lx(c, [FF(c, 2)][0].ls()) + num(c, 1)|c.add(n)
val n = bx(c, [FF(c, 2)][0].b) + num(c, 1)|c.add(n)
val n = bx(c, not [FF(c, 2)][0].b) + num(c, 1)|c.add(n)
val n = two(c, Int([FF(c, 2)][0].u), 1) + num(c, 1)|c.add(n)
val n = two(c, Int([FF(c, 2)][0].u) + 1, 1) + num(c, 1)|c.add(n)
val n = ts(c, 1, "{[FF(c, 2)][0].s}") + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ox(c, x.o) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ox(c, x.op()) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = hx(c, x.h) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = hx(c, x.hd()) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ex(c, x.e) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ex(c, x.en()) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = lx(c, x.xs) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = lx(c, x.ls()) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = gx(c, x.g) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = fnx(c, x.f) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = bx(c, x.b) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = bx(c, not x.b) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = tx(c, x.t) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = two(c, Int(x.u), 1) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = two(c, Int(x.u) + 1, 1) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = two(c, x.g[1], 1) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = two(c, x.xs[1].len(), 1) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = two(c, x.h.n, 1) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ts(c, 1, x.xs[1]) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ts(c, 1, x.xs[1] + "x") + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = ts(c, 1, "{x.s}") + num(c, 1)|c.add(n)
val n = hx(c, [FF(c, 2)][0].h) + num(c, 1)|c.add(n)
val n = ex(c, [FF(c, 2)][0].e) + num(c, 1)|c.add(n)
val n = lx(c, [FF(c, 2)][0].xs) + num(c, 1)|c.add(n)
val n = gx(c, [FF(c, 2)][0].g) + num(c, 1)|c.add(n)
val n = fnx(c, [FF(c, 2)][0].f) + num(c, 1)|c.add(n)
val n = tx(c, [FF(c, 2)][0].t) + num(c, 1)|c.add(n)
val n = two(c, [FF(c, 2)][0].g[1], 1) + num(c, 1)|c.add(n)
val n = fx(c, FF(c, 2).x) + num(c, 1)|c.add(n)
val n = fx(c, FF(c, 2).x + 1.0) + num(c, 1)|c.add(n)
val n = fx(c, FF(c, 2).fl()) + num(c, 1)|c.add(n)
val n = fx(c, FF(c, 2).fl() * 2.0) + num(c, 1)|c.add(n)
val n = fx(c, mkff(c, 2).x) + num(c, 1)|c.add(n)
val n = fx(c, mkff(c, 2).x + 1.0) + num(c, 1)|c.add(n)
val n = fx(c, mkff(c, 2).fl()) + num(c, 1)|c.add(n)
val n = fx(c, mkff(c, 2).fl() * 2.0) + num(c, 1)|c.add(n)
val n = fx(c, [FF(c, 2)][0].x) + num(c, 1)|c.add(n)
val n = fx(c, [FF(c, 2)][0].x + 1.0) + num(c, 1)|c.add(n)
val n = fx(c, [FF(c, 2)][0].fl()) + num(c, 1)|c.add(n)
val n = fx(c, [FF(c, 2)][0].fl() * 2.0) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = fx(c, x.x) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = fx(c, x.x + 1.0) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = fx(c, x.fl()) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = fx(c, x.fl() * 2.0) + num(c, 1)|c.add(n)
val n = FF(c, 2).f(3) + num(c, 1)|c.add(n)
val n = mkff(c, 2).f(3) + num(c, 1)|c.add(n)
val n = [FF(c, 2)][0].f(3) + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = x.f(3) + num(c, 1)|c.add(n)
''',
     r'''
val n = osx(c, FF(c, 2).os) + num(c, 1)|c.add(n)
val n = osx(c, mkff(c, 2).os) + num(c, 1)|c.add(n)
val n = fx(c, (shared FF(c, 2)).x) + num(c, 1)|c.add(n)
val n = fx(c, (shared FF(c, 2)).x + 1.0) + num(c, 1)|c.add(n)
val n = fx(c, (shared FF(c, 2)).fl()) + num(c, 1)|c.add(n)
val n = fx(c, (shared FF(c, 2)).fl() * 2.0) + num(c, 1)|c.add(n)
val n = ox(c, (shared FF(c, 2)).o) + num(c, 1)|c.add(n)
val n = ox(c, (shared FF(c, 2)).op()) + num(c, 1)|c.add(n)
val n = osx(c, (shared FF(c, 2)).os) + num(c, 1)|c.add(n)
val n = hx(c, (shared FF(c, 2)).h) + num(c, 1)|c.add(n)
val n = hx(c, (shared FF(c, 2)).hd()) + num(c, 1)|c.add(n)
val n = ex(c, (shared FF(c, 2)).e) + num(c, 1)|c.add(n)
val n = ex(c, (shared FF(c, 2)).en()) + num(c, 1)|c.add(n)
val n = lx(c, (shared FF(c, 2)).xs) + num(c, 1)|c.add(n)
val n = lx(c, (shared FF(c, 2)).ls()) + num(c, 1)|c.add(n)
val n = gx(c, (shared FF(c, 2)).g) + num(c, 1)|c.add(n)
val n = fnx(c, (shared FF(c, 2)).f) + num(c, 1)|c.add(n)
val n = bx(c, (shared FF(c, 2)).b) + num(c, 1)|c.add(n)
val n = bx(c, not (shared FF(c, 2)).b) + num(c, 1)|c.add(n)
val n = tx(c, (shared FF(c, 2)).t) + num(c, 1)|c.add(n)
val n = (shared FF(c, 2)).f(3) + num(c, 1)|c.add(n)
val n = two(c, Int((shared FF(c, 2)).u), 1) + num(c, 1)|c.add(n)
val n = two(c, Int((shared FF(c, 2)).u) + 1, 1) + num(c, 1)|c.add(n)
val n = two(c, (shared FF(c, 2)).g[1], 1) + num(c, 1)|c.add(n)
val n = two(c, (shared FF(c, 2)).xs[1].len(), 1) + num(c, 1)|c.add(n)
val n = two(c, (shared FF(c, 2)).h.n, 1) + num(c, 1)|c.add(n)
val n = ts(c, 1, (shared FF(c, 2)).xs[1]) + num(c, 1)|c.add(n)
val n = ts(c, 1, (shared FF(c, 2)).xs[1] + "x") + num(c, 1)|c.add(n)
val n = ts(c, 1, "{(shared FF(c, 2)).s}") + num(c, 1)|c.add(n)
val n = osx(c, [FF(c, 2)][0].os) + num(c, 1)|c.add(n)
val n = two(c, [FF(c, 2)][0].xs[1].len(), 1) + num(c, 1)|c.add(n)
val n = two(c, [FF(c, 2)][0].h.n, 1) + num(c, 1)|c.add(n)
val n = ts(c, 1, [FF(c, 2)][0].xs[1]) + num(c, 1)|c.add(n)
val n = ts(c, 1, [FF(c, 2)][0].xs[1] + "x") + num(c, 1)|c.add(n)
val x = FF(c, 2)|val n = osx(c, x.os) + num(c, 1)|c.add(n)
'''),
    (r'''
object PA { val d: D
    val e: D
    val n: Int
    val s: String }
object PB { val p: PA
    val h: shared D
    val xs: [D] 
    val ks: [Int] }
func p1(c: shared Log, k: Int) -> PA { return PA(D(c, k), D(c, k + 1), k, "p") }
func p1s(c: shared Log, k: Int) -> [PA] { return [p1(c, k), p1(c, k + 5)] }
func p2(c: shared Log, k: Int) -> PB { return PB(p1(c, k), shared D(c, k + 10), [D(c, k + 20)], [7, 8]) }
func seep(p: PA) -> Int { p.d.c.add(570)
    return p.n }
func seeo(o: D?) -> Int { if o == null { return 1 }
    o.c.add(571)
    return o.k }
func seet(t: (D, Int)) -> Int { val (d, n) = t
    d.c.add(572)
    return n }
func seel(xs: [D]) -> Int { var n = 0
    for x in xs { n += see(x) }
    return n }
func seef(f: func() -> Int) -> Int { return f() }
func seee(e: En) -> Int { match e { En.Has(d) -> { return see(d) }
        else -> { return 0 } }
    return 0 }
func mkt(c: shared Log, k: Int) -> (D, Int) { return (D(c, k), k) }
func mkto(c: shared Log, k: Int) -> (D, D) { return (D(c, k), D(c, k + 1)) }
func mko(c: shared Log, k: Int) -> PA? { if k == 0 { return null }
    return p1(c, k) }
func mksh2(c: shared Log, k: Int) -> Sh { return S1(c, k) }
func seesm(c: shared Log, a: Int, s: Sh) -> Int { c.add(573)
    return a + s.id() }
func msh(c: shared Log, k: Int) -> shared PA { return shared PA(D(c, k), D(c, k + 1), k, "p") }
''',
     r'''
val n = p1(c, 1).n + num(c, 1)|c.add(n)
val n = two(c, p1(c, 1).n, num(c, 1))|c.add(n)
val n = two(c, p1(c, 1).d.k, num(c, 1))|c.add(n)
val n = p1(c, 1).e.k + num(c, 1)|c.add(n)
val n = see(p1(c, 1).e) + num(c, 1)|c.add(n)
val n = two(c, see(p1(c, 1).d), num(c, 1))|c.add(n)
val n = two(c, p1(c, 1).d.me().k, num(c, 1))|c.add(n)
val n = p1(c, 1).s.len() + num(c, 1)|c.add(n)
val n = two(c, p1(c, 1).s.len(), num(c, 1))|c.add(n)
val n = dd(p1(c, 1).d, p1(c, 1).e) + num(c, 1)|c.add(n)
val n = seeo(p1(c, 1).d) + num(c, 1)|c.add(n)
val n = seep(p1(c, 1)) + num(c, 1)|c.add(n)
val n = K(p1(c, 1).d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn(p1(c, 1).d.k), num(c, 1))|c.add(n)
val n = two(c, idn(p1(c, 1).n), num(c, 1))|c.add(n)
val n = [p1(c, 1).n, num(c, 1)][0]|c.add(n)
val n = [p1(c, 1).d, D(c, 9)].len()|c.add(n)
val n = "{p1(c, 1).n}{num(c, 1)}".len()|c.add(n)
val n = p1s(c, 1)[1].n + num(c, 1)|c.add(n)
val n = two(c, p1s(c, 1)[1].n, num(c, 1))|c.add(n)
val n = seep(p1s(c, 1)[1]) + num(c, 1)|c.add(n)
val n = two(c, idn(p1s(c, 1)[1].n), num(c, 1))|c.add(n)
val n = [p1s(c, 1)[1].n, num(c, 1)][0]|c.add(n)
val n = [p1s(c, 1)[1].d, D(c, 9)].len()|c.add(n)
val n = "{p1s(c, 1)[1].n}{num(c, 1)}".len()|c.add(n)
val n = p2(c, 1).p.n + num(c, 1)|c.add(n)
val n = two(c, p2(c, 1).p.n, num(c, 1))|c.add(n)
val n = two(c, p2(c, 1).p.d.k, num(c, 1))|c.add(n)
val n = p2(c, 1).p.e.k + num(c, 1)|c.add(n)
val n = see(p2(c, 1).p.e) + num(c, 1)|c.add(n)
val n = two(c, see(p2(c, 1).p.d), num(c, 1))|c.add(n)
val n = two(c, p2(c, 1).p.d.me().k, num(c, 1))|c.add(n)
val n = p2(c, 1).p.s.len() + num(c, 1)|c.add(n)
val n = two(c, p2(c, 1).p.s.len(), num(c, 1))|c.add(n)
val n = dd(p2(c, 1).p.d, p2(c, 1).p.e) + num(c, 1)|c.add(n)
val n = seeo(p2(c, 1).p.d) + num(c, 1)|c.add(n)
val n = seep(p2(c, 1).p) + num(c, 1)|c.add(n)
val n = K(p2(c, 1).p.d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn(p2(c, 1).p.d.k), num(c, 1))|c.add(n)
val n = two(c, idn(p2(c, 1).p.n), num(c, 1))|c.add(n)
val n = [p2(c, 1).p.n, num(c, 1)][0]|c.add(n)
val n = [p2(c, 1).p.d, D(c, 9)].len()|c.add(n)
val n = "{p2(c, 1).p.n}{num(c, 1)}".len()|c.add(n)
val n = [p1(c, 1)][0].n + num(c, 1)|c.add(n)
val n = two(c, [p1(c, 1)][0].n, num(c, 1))|c.add(n)
val n = seep([p1(c, 1)][0]) + num(c, 1)|c.add(n)
val n = two(c, idn([p1(c, 1)][0].n), num(c, 1))|c.add(n)
val n = [[p1(c, 1)][0].n, num(c, 1)][0]|c.add(n)
val n = [[p1(c, 1)][0].d, D(c, 9)].len()|c.add(n)
val n = "{[p1(c, 1)][0].n}{num(c, 1)}".len()|c.add(n)
val n = msh(c, 1).n + num(c, 1)|c.add(n)
val n = two(c, msh(c, 1).n, num(c, 1))|c.add(n)
val n = two(c, msh(c, 1).d.k, num(c, 1))|c.add(n)
val n = msh(c, 1).e.k + num(c, 1)|c.add(n)
val n = msh(c, 1).s.len() + num(c, 1)|c.add(n)
val n = two(c, msh(c, 1).s.len(), num(c, 1))|c.add(n)
val n = two(c, idn(msh(c, 1).d.k), num(c, 1))|c.add(n)
val n = two(c, idn(msh(c, 1).n), num(c, 1))|c.add(n)
val n = [msh(c, 1).n, num(c, 1)][0]|c.add(n)
val n = [msh(c, 1).d, D(c, 9)].len()|c.add(n)
val n = "{msh(c, 1).n}{num(c, 1)}".len()|c.add(n)
val n = PA(D(c, 1), D(c, 2), 3, "q").n + num(c, 1)|c.add(n)
val n = two(c, PA(D(c, 1), D(c, 2), 3, "q").n, num(c, 1))|c.add(n)
val n = two(c, PA(D(c, 1), D(c, 2), 3, "q").d.k, num(c, 1))|c.add(n)
val n = PA(D(c, 1), D(c, 2), 3, "q").e.k + num(c, 1)|c.add(n)
val n = see(PA(D(c, 1), D(c, 2), 3, "q").e) + num(c, 1)|c.add(n)
val n = two(c, see(PA(D(c, 1), D(c, 2), 3, "q").d), num(c, 1))|c.add(n)
val n = two(c, PA(D(c, 1), D(c, 2), 3, "q").d.me().k, num(c, 1))|c.add(n)
val n = PA(D(c, 1), D(c, 2), 3, "q").s.len() + num(c, 1)|c.add(n)
val n = two(c, PA(D(c, 1), D(c, 2), 3, "q").s.len(), num(c, 1))|c.add(n)
val n = dd(PA(D(c, 1), D(c, 2), 3, "q").d, PA(D(c, 1), D(c, 2), 3, "q").e) + num(c, 1)|c.add(n)
val n = seeo(PA(D(c, 1), D(c, 2), 3, "q").d) + num(c, 1)|c.add(n)
val n = seep(PA(D(c, 1), D(c, 2), 3, "q")) + num(c, 1)|c.add(n)
val n = K(PA(D(c, 1), D(c, 2), 3, "q").d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn(PA(D(c, 1), D(c, 2), 3, "q").d.k), num(c, 1))|c.add(n)
val n = two(c, idn(PA(D(c, 1), D(c, 2), 3, "q").n), num(c, 1))|c.add(n)
val n = [PA(D(c, 1), D(c, 2), 3, "q").n, num(c, 1)][0]|c.add(n)
val n = [PA(D(c, 1), D(c, 2), 3, "q").d, D(c, 9)].len()|c.add(n)
val n = "{PA(D(c, 1), D(c, 2), 3, "q").n}{num(c, 1)}".len()|c.add(n)
val n = [msh(c, 1)][0].n + num(c, 1)|c.add(n)
val n = two(c, [msh(c, 1)][0].n, num(c, 1))|c.add(n)
val n = two(c, idn([msh(c, 1)][0].n), num(c, 1))|c.add(n)
val n = [[msh(c, 1)][0].n, num(c, 1)][0]|c.add(n)
val n = [[msh(c, 1)][0].d, D(c, 9)].len()|c.add(n)
val n = "{[msh(c, 1)][0].n}{num(c, 1)}".len()|c.add(n)
val n = (shared p2(c, 1)).p.n + num(c, 1)|c.add(n)
val n = two(c, (shared p2(c, 1)).p.n, num(c, 1))|c.add(n)
val n = two(c, (shared p2(c, 1)).p.d.k, num(c, 1))|c.add(n)
val n = (shared p2(c, 1)).p.e.k + num(c, 1)|c.add(n)
val n = (shared p2(c, 1)).p.s.len() + num(c, 1)|c.add(n)
val n = two(c, (shared p2(c, 1)).p.s.len(), num(c, 1))|c.add(n)
val n = two(c, idn((shared p2(c, 1)).p.d.k), num(c, 1))|c.add(n)
val n = two(c, idn((shared p2(c, 1)).p.n), num(c, 1))|c.add(n)
val n = [(shared p2(c, 1)).p.n, num(c, 1)][0]|c.add(n)
val n = [(shared p2(c, 1)).p.d, D(c, 9)].len()|c.add(n)
val n = "{(shared p2(c, 1)).p.n}{num(c, 1)}".len()|c.add(n)
val x = p1(c, 1).d|c.add(715)
val x = p1(c, 1).e|c.add(715)
val x = p1(c, 1).n|c.add(715)
val x = p1(c, 1).s|c.add(715)
val x = p1s(c, 1)[1].d|c.add(715)
val x = p1s(c, 1)[1].e|c.add(715)
val x = p1s(c, 1)[1].n|c.add(715)
val x = p1s(c, 1)[1].s|c.add(715)
val x = p2(c, 1).p.d|c.add(715)
val x = p2(c, 1).p.e|c.add(715)
val x = p2(c, 1).p.n|c.add(715)
val x = p2(c, 1).p.s|c.add(715)
val x = [p1(c, 1)][0].d|c.add(715)
val x = [p1(c, 1)][0].e|c.add(715)
val x = [p1(c, 1)][0].n|c.add(715)
val x = [p1(c, 1)][0].s|c.add(715)
val x = msh(c, 1).d|c.add(715)
val x = msh(c, 1).e|c.add(715)
val x = msh(c, 1).n|c.add(715)
val x = msh(c, 1).s|c.add(715)
val x = PA(D(c, 1), D(c, 2), 3, "q").d|c.add(715)
val x = PA(D(c, 1), D(c, 2), 3, "q").e|c.add(715)
val x = PA(D(c, 1), D(c, 2), 3, "q").n|c.add(715)
val x = PA(D(c, 1), D(c, 2), 3, "q").s|c.add(715)
val x = [msh(c, 1)][0].d|c.add(715)
val x = [msh(c, 1)][0].e|c.add(715)
val x = [msh(c, 1)][0].n|c.add(715)
val x = [msh(c, 1)][0].s|c.add(715)
val x = (shared p2(c, 1)).p.d|c.add(715)
val x = (shared p2(c, 1)).p.e|c.add(715)
val x = (shared p2(c, 1)).p.n|c.add(715)
val x = (shared p2(c, 1)).p.s|c.add(715)
val n = seeo(D(c, 1)) + num(c, 1)|c.add(n)
val n = seeo(opt(c, 1)) + num(c, 1)|c.add(n)
val n = seeo([D(c, 1)][0]) + num(c, 1)|c.add(n)
val n = seet(mkt(c, 1)) + num(c, 1)|c.add(n)
val n = seet((D(c, 1), 3)) + num(c, 1)|c.add(n)
val n = seel(mkl(c, 1)) + num(c, 1)|c.add(n)
val n = seel([D(c, 1), mk(c, 2)]) + num(c, 1)|c.add(n)
val n = seel(XD(c, 1).xs) + num(c, 1)|c.add(n)
val n = two(c, seel(XD(c, 1).xs), num(c, 1))|c.add(n)
val n = seef(adder(D(c, 1))) + num(c, 1)|c.add(n)
val n = seee(En.Has(D(c, 1))) + num(c, 1)|c.add(n)
val n = seee(En.Two(D(c, 1), D(c, 2))) + num(c, 1)|c.add(n)
val n = two(c, seee(En.Has(D(c, 1))), num(c, 1))|c.add(n)
val n = seesm(c, D(c, 1).k, S1(c, 2)) + num(c, 1)|c.add(n)
val n = seesm(c, D(c, 1).k, mksh2(c, 2)) + num(c, 1)|c.add(n)
val n = seesm(c, mksh2(c, 2).id(), mksh2(c, 3)) + num(c, 1)|c.add(n)
val n = mksh2(c, 2).id() + num(c, 1)|c.add(n)
val n = two(c, mksh2(c, 2).id(), num(c, 1))|c.add(n)
val n = [mksh2(c, 2)][0].id() + num(c, 1)|c.add(n)
if mksh2(c, 1) is S1 and num(c, 1) > 0 { c.add(701) }|c.add(715)
val (a, b) = mkto(c, 1)|c.add(a.k + b.k)
val _ = mkto(c, 1)|c.add(715)
val _ = D(c, 1)|c.add(715)
val o = mko(c, 1)|if o != null { c.add(o.d.k) }|c.add(715)
val o = mko(c, 1)|if o != null and o.n > 0 { val e = o.e|c.add(e.k) }|c.add(715)
val b = mko(c, 0) == null and mko(c, 1) != null|c.add(715)
if mko(c, 1) == null { c.add(1) } elif mko(c, 2) != null { c.add(2) }|c.add(715)
for p in p1s(c, 1) { c.add(p.d.k) }|c.add(715)
for p in p1s(c, 1) { if p.n == 1 { continue }|val z = p.d|c.add(z.k) }|c.add(715)
for p in p1s(c, 1).filter(func(p: PA) -> Bool { return p.n > 1 }) { c.add(p.n) }|c.add(715)
for p in [msh(c, 1), msh(c, 2)] { c.add(p.n)|break }|c.add(715)
val ps = p1s(c, 1).map(func(p: PA) -> D { return p.d })|c.add(ps.len())
val n = p1s(c, 1).map(func(p: PA) -> D { return p.d })[0].k + num(c, 1)|c.add(n)
val n = p1s(c, 1).filter(func(p: PA) -> Bool { return p.n > 1 }).len() + num(c, 1)|c.add(n)
val n = p1s(c, 1).filter(func(p: PA) -> Bool { return see(p.d) > 1 }).len() + num(c, 1)|c.add(n)
p1s(c, 1).forEach(func(p: PA) { c.add(p.n) })|c.add(715)
val n = [mksh2(c, 2), mksh2(c, 3)].len() + num(c, 1)|c.add(n)
val n = two(c, p1s(c, 1)[1].d.k, num(c, 1))|c.add(n)
val n = see(p1s(c, 1)[1].e) + num(c, 1)|c.add(n)
val n = two(c, see(p1s(c, 1)[1].d), num(c, 1))|c.add(n)
val n = two(c, p1s(c, 1)[1].d.me().k, num(c, 1))|c.add(n)
val n = dd(p1s(c, 1)[1].d, p1s(c, 1)[1].e) + num(c, 1)|c.add(n)
val n = seeo(p1s(c, 1)[1].d) + num(c, 1)|c.add(n)
val n = K(p1s(c, 1)[1].d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn(p1s(c, 1)[1].d.k), num(c, 1))|c.add(n)
val n = two(c, [p1(c, 1)][0].d.k, num(c, 1))|c.add(n)
val n = see([p1(c, 1)][0].e) + num(c, 1)|c.add(n)
val n = two(c, see([p1(c, 1)][0].d), num(c, 1))|c.add(n)
val n = two(c, [p1(c, 1)][0].d.me().k, num(c, 1))|c.add(n)
val n = dd([p1(c, 1)][0].d, [p1(c, 1)][0].e) + num(c, 1)|c.add(n)
val n = seeo([p1(c, 1)][0].d) + num(c, 1)|c.add(n)
val n = K([p1(c, 1)][0].d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn([p1(c, 1)][0].d.k), num(c, 1))|c.add(n)
val n = two(c, [p2(c, 1)][0].p.n, num(c, 1))|c.add(n)
val n = two(c, [p2(c, 1)][0].p.d.k, num(c, 1))|c.add(n)
val n = see([p2(c, 1)][0].p.e) + num(c, 1)|c.add(n)
val n = two(c, see([p2(c, 1)][0].p.d), num(c, 1))|c.add(n)
val n = two(c, [p2(c, 1)][0].p.d.me().k, num(c, 1))|c.add(n)
val n = dd([p2(c, 1)][0].p.d, [p2(c, 1)][0].p.e) + num(c, 1)|c.add(n)
val n = seeo([p2(c, 1)][0].p.d) + num(c, 1)|c.add(n)
val n = seep([p2(c, 1)][0].p) + num(c, 1)|c.add(n)
val n = K([p2(c, 1)][0].p.d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn([p2(c, 1)][0].p.d.k), num(c, 1))|c.add(n)
val n = two(c, idn([p2(c, 1)][0].p.n), num(c, 1))|c.add(n)
''',
     r'''
val n = p1s(c, 1)[1].e.k + num(c, 1)|c.add(n)
val n = p1s(c, 1)[1].s.len() + num(c, 1)|c.add(n)
val n = two(c, p1s(c, 1)[1].s.len(), num(c, 1))|c.add(n)
val n = [p1(c, 1)][0].e.k + num(c, 1)|c.add(n)
val n = [p1(c, 1)][0].s.len() + num(c, 1)|c.add(n)
val n = two(c, [p1(c, 1)][0].s.len(), num(c, 1))|c.add(n)
val n = see(msh(c, 1).e) + num(c, 1)|c.add(n)
val n = two(c, see(msh(c, 1).d), num(c, 1))|c.add(n)
val n = two(c, msh(c, 1).d.me().k, num(c, 1))|c.add(n)
val n = dd(msh(c, 1).d, msh(c, 1).e) + num(c, 1)|c.add(n)
val n = seeo(msh(c, 1).d) + num(c, 1)|c.add(n)
val n = K(msh(c, 1).d).d.k + num(c, 1)|c.add(n)
val n = two(c, [msh(c, 1)][0].d.k, num(c, 1))|c.add(n)
val n = [msh(c, 1)][0].e.k + num(c, 1)|c.add(n)
val n = see([msh(c, 1)][0].e) + num(c, 1)|c.add(n)
val n = two(c, see([msh(c, 1)][0].d), num(c, 1))|c.add(n)
val n = two(c, [msh(c, 1)][0].d.me().k, num(c, 1))|c.add(n)
val n = [msh(c, 1)][0].s.len() + num(c, 1)|c.add(n)
val n = two(c, [msh(c, 1)][0].s.len(), num(c, 1))|c.add(n)
val n = dd([msh(c, 1)][0].d, [msh(c, 1)][0].e) + num(c, 1)|c.add(n)
val n = seeo([msh(c, 1)][0].d) + num(c, 1)|c.add(n)
val n = K([msh(c, 1)][0].d).d.k + num(c, 1)|c.add(n)
val n = two(c, idn([msh(c, 1)][0].d.k), num(c, 1))|c.add(n)
val n = see((shared p2(c, 1)).p.e) + num(c, 1)|c.add(n)
val n = two(c, see((shared p2(c, 1)).p.d), num(c, 1))|c.add(n)
val n = two(c, (shared p2(c, 1)).p.d.me().k, num(c, 1))|c.add(n)
val n = dd((shared p2(c, 1)).p.d, (shared p2(c, 1)).p.e) + num(c, 1)|c.add(n)
val n = seeo((shared p2(c, 1)).p.d) + num(c, 1)|c.add(n)
val n = seep((shared p2(c, 1)).p) + num(c, 1)|c.add(n)
val n = K((shared p2(c, 1)).p.d).d.k + num(c, 1)|c.add(n)
val n = [p2(c, 1)][0].p.n + num(c, 1)|c.add(n)
val n = [p2(c, 1)][0].p.e.k + num(c, 1)|c.add(n)
val n = [p2(c, 1)][0].p.s.len() + num(c, 1)|c.add(n)
val n = two(c, [p2(c, 1)][0].p.s.len(), num(c, 1))|c.add(n)
val n = [[p2(c, 1)][0].p.n, num(c, 1)][0]|c.add(n)
val n = [[p2(c, 1)][0].p.d, D(c, 9)].len()|c.add(n)
val n = "{[p2(c, 1)][0].p.n}{num(c, 1)}".len()|c.add(n)
val x = [p2(c, 1)][0].p.d|c.add(715)
val x = [p2(c, 1)][0].p.e|c.add(715)
val x = [p2(c, 1)][0].p.n|c.add(715)
val x = [p2(c, 1)][0].p.s|c.add(715)
val n = seel(XD(c, 1).xs[0..1]) + num(c, 1)|c.add(n)
val n = seel(mkl(c, 1)[0..1]) + num(c, 1)|c.add(n)
val (a, _) = mkto(c, 1)|c.add(a.k)
val (_, b) = mkto(c, 1)|c.add(b.k)
val t = mkto(c, 1)|val (a, _) = t|c.add(a.k)
for p in p1s(c, 1)[0..1] { c.add(p.d.k) }|c.add(715)
for p in p2(c, 1).xs { c.add(p.k) }|c.add(715)
for p in p2(c, 1).ks { c.add(p) }|c.add(715)
'''),
    (r'''
object BG { val c: shared Log
    var log: [Int]
    var m: Map[Int, D]
    init(c: shared Log) { self.c = c
        self.log = []
        self.m = Map()
        self.m.put(1, D(c, 1)) }
    func put(k: Int, d: D) { self.m.put(k, d)
        self.log.push(k) }
    drop { for k in self.log { self.c.add(k + 580) }
        self.m.clear()
        self.c.add(581) } }
object RG2 { val c: shared Log
    val reg: shared RegT
    val k: Int
    init(c: shared Log, reg: shared RegT, k: Int) { self.c = c
        self.reg = reg
        self.k = k
        reg.live += 1 }
    drop { self.reg.live -= 1
        self.reg.dead.push(self.k)
        self.c.add(self.reg.live * 10 + self.reg.dead.len()) } }
object RegT { var live: Int
    var dead: [Int]
    init() { self.live = 0
        self.dead = [] } }
object PD { val c: shared Log
    var o: shared PD?
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k
        self.o = null }
    drop { self.c.add(self.k + 590)
        val t = self.o
        self.o = null
        if t != null { t.k += 1
            self.c.add(t.k) } } }
object GD { val c: shared Log
    val m: shared Mutex[Int]
    init(c: shared Log, m: shared Mutex[Int]) { self.c = c
        self.m = m }
    drop { val g = self.m.lock()
        g.set(g.get() * 3 + 1)
        self.c.add(g.get()) } }
object IFD { val c: shared Log
    var s: Sh
    init(c: shared Log, k: Int) { self.c = c
        self.s = S1(c, k) }
    drop { match self.s { S1(x) -> { self.c.add(x.k + 591) } }
        if self.s is S1 { self.c.add(self.s.k + 592) }
        self.s = S1(self.c, 9) } }
object FD { val c: shared Log
    val fs: [func() -> Int]
    init(c: shared Log) { self.c = c
        self.fs = [adder(D(c, 1)), func() -> Int { return 3 }] }
    drop { var t = 0
        for f in self.fs { t += f() }
        self.c.add(t + 593) } }
object DD { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    drop { defer self.c.add(self.k + 594)
        val z = D(self.c, self.k)
        if self.k > 1 { val y = DD(self.c, self.k - 1)
            self.c.add(595) }
        self.c.add(596) } }
func reg3(c: shared Log, r: shared RegT) -> Int { val a = RG2(c, r, 1)
    val b = [RG2(c, r, 2), RG2(c, r, 3)]
    for x in b { val z = x }
    return r.live }
func sumto(c: shared Log, k: Int) -> Int { val d = D(c, k)
    if k == 0 { return 0 }
    return d.k + sumto(c, k - 1) }
func apply3(f: func(Int) -> D) -> Int { var t = 0
    for i in range(3) { t = t * 5 + f(i).k }
    return t }
''',
     r'''
val b = BG(c)|c.add(715)
var b = BG(c)|b.put(1, D(c, 2))|c.add(715)
var b = BG(c)|b.put(1, D(c, 2))|b = BG(c)|c.add(715)
BG(c)|c.add(715)
val r = shared RegT()|val a = RG2(c, r, 1)|c.add(r.live)
val r = shared RegT()|c.add(reg3(c, r))|c.add(r.live + r.dead.len())
val r = shared RegT()|RG2(c, r, 1)|c.add(r.live + r.dead.len() * 10)
val r = shared RegT()|val n = RG2(c, r, 1).k + r.live * 10|c.add(n)
val r = shared RegT()|val n = r.live + RG2(c, r, 1).k + r.live * 10|c.add(n)
val r = shared RegT()|val n = two(c, RG2(c, r, 1).k, r.live)|c.add(n)
val r = shared RegT()|val n = two(c, idn(RG2(c, r, 1).k), r.live)|c.add(n)
val r = shared RegT()|var a = RG2(c, r, 1)|a = RG2(c, r, 2)|c.add(r.dead[0])
val r = shared RegT()|val h = shared RG2(c, r, 1)|val g = h|val f = func() -> Int { return g.k }|c.add(r.live + f())
val r = shared RegT()|if true { val h = shared RG2(c, r, 1)|val f = func() -> Int { return h.k }|c.add(f()) }|c.add(r.live)
val r = shared RegT()|var xs = [RG2(c, r, 1)]|xs.push(RG2(c, r, 2))|xs.remove(0)|c.add(r.dead[0] * 10 + r.live)|xs.clear()|c.add(r.dead[1])
val p = shared PD(c, 1)|c.add(715)
val p = shared PD(c, 1)|p.o = shared PD(c, 5)|c.add(715)
val q = shared PD(c, 5)|val p = shared PD(c, 1)|p.o = q|c.add(715)
if true { val q = shared PD(c, 5)|val p = shared PD(c, 1)|p.o = q|c.add(1) }|c.add(715)
val p = shared PD(c, 1)|val q = shared PD(c, 2)|p.o = q|q.o = p|p.o = null|c.add(715)
val m = shared Mutex(1)|val g = GD(c, m)|c.add(715)
val m = shared Mutex(1)|if true { val g = GD(c, m) }|c.add(m.lock().get())
val m = shared Mutex(1)|val n = two(c, [GD(c, m)].len(), 3) + m.lock().get()|c.add(n)
val x = FD(c)|c.add(715)
FD(c)|c.add(715)
val x = DD(c, 2)|c.add(715)
DD(c, 3)|c.add(715)
c.add(sumto(c, 3))
c.add(sumto(c, 2) * sumto(c, 1))
c.add(apply3(func(i: Int) -> D { return D(c, i) }))
c.add(apply3(func(i: Int) -> D { val a = D(c, i)| return D(c, a.k + 1) }))
c.add(apply3(func(i: Int) -> D { return mkl(c, i)[1] }))
val f = func(i: Int) -> Int { for j in range(3) { val z = D(c, j)| if j == i { return z.k * 7 } }| return 0 }|c.add(f(1) + f(5))
val t: (Sh, D) = (S1(c, 1), D(c, 2))|c.add(715)
var s = "a"|s += D(c, 1).k.to_string()|s += "{see(D(c, 2))}"|c.add(s.len())
val q = shared Q()|q.n += D(c, 1).k|q.n -= see(D(c, 2))|c.add(q.n)
val q = shared Q()|q.n += two(c, D(c, 1).k, D(c, 2).k)|c.add(q.n)
var xs = [[1, 2], [3, 4]]|xs[D(c, 1).k][D(c, 0).k] = num(c, 4)|c.add(xs[1][0])
var xs = [1, 2]|xs[mkl(c, 1).len() - 1] += 4|c.add(715)
var xs: [D] = []|for i in range(20) { xs.push(D(c, i)) }|c.add(715)
var xs: [shared D] = []|val h = shared D(c, 1)|for i in range(20) { xs.push(h) }|c.add(715)
var h: shared D? = null|for i in range(5) { val g = shared D(c, i)|if i % 2 == 0 { h = g } }|c.add(715)
var xs: [D] = []|for i in range(6) { if xs.len() > 2 { xs.remove(0) }|xs.push(D(c, i)) }|c.add(715)
var xs: [D] = []|for i in range(6) { xs.insert(0, D(c, i))|if i % 2 == 1 { xs.pop() } }|while xs.len() > 1 { val z = xs.pop()|c.add(z.k) }|c.add(715)
var xs = [[D(c, 1)], [D(c, 2)]]|val y = xs[1].copy()|xs.remove(1)|c.add(y.len())
var xs = [[D(c, 1)], [D(c, 2)]]|val y = xs.remove(1)|xs[0] = [D(c, 8)]|c.add(y.len())
val xs: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|c.add(715)
var xs: [Sh] = [S1(c, 1), S1(c, 2)]|val ys = xs.copy()|xs.clear()|c.add(ys.len())
var xs: [Sh?] = [S1(c, 1), null]|xs[0] = null|c.add(715)
val xs: [Sh] = [S1(c, 1), S1(c, 2)]|val n = xs.filter(func(s: Sh) -> Bool { return s.id() > 1 }).len()|c.add(n)
var m: Map[Int, [Sh]] = Map()|m.put(1, [S1(c, 1), S1(c, 2)])|m.remove(1)|c.add(715)
val ds = [D(c, 7), D(c, 8), D(c, 9)]|c.add(apply3(func(i: Int) -> D { return ds[i] }))
''',
     r'''
val x = IFD(c, 1)|c.add(715)
var x = IFD(c, 1)|x = IFD(c, 3)|c.add(715)
var xs: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|xs.remove(1)|c.add(715)
var xs: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|xs.insert(1, S1(c, 4))|xs.pop()|c.add(715)
var xs: [Sh] = [S1(c, 1), S1(c, 2)]|xs[0] = S1(c, 5)|xs.reverse()|c.add(715)
var xs = [[1, 2], [3, 4]]|xs[D(c, 1).k][D(c, 0).k] += 4|c.add(xs[1][0])
var xs = [[1, 2], [3, 4]]|xs[idn(D(c, 1).k)][see(D(c, 0))] += 4|c.add(xs[1][0])
if num(c, 1) > 0 { var xs = [1, 2]|xs[D(c, 1).k] += 4|c.add(701) }|c.add(715)
for i in range(2) { var xs = [1, 2]|xs[D(c, i).k] += 4|c.add(701) }|c.add(715)
var xs = [1, 2]|xs[two(c, D(c, 1).k, 0)] += 4|c.add(715)
var xs = [1, 2]|xs[mkl(c, 1)[0].k] += 4|c.add(715)
var xs = [1, 2]|xs[D(c, 1).k + 0] += 4|c.add(715)
var xs = [1, 2]|xs[mksh(c, 1).k] += 4|c.add(715)
'''),
    (r'''object N { val c: shared Log
    val k: Int
    val s: String
    init(c: shared Log, k: Int) { self.c = c
        self.k = k
        self.s = "abcdefgh".substring(0, (k % 4 + 4) % 4 + 1) }
    readonly func name() -> String { return self.s }
    drop { self.c.add(self.k + 200) } }
object P { val n: N
    val h: H
    val at: Int }
func text(c: shared Log, s: String, k: Int) -> Int { c.add(504)
    return s.len() * 10 + k }
func good(c: shared Log, k: Int) -> Result[Int, Int] { c.add(505)
    if k % 4 == 0 { return Result.Err(k) }
    return Result.Ok(k) }
func has(e: En, c: shared Log) -> D { match e { En.Has(d) -> { return d }
        En.Two(a, b) -> { return b }
        En.No -> { return D(c, 6) } }
    return D(c, 7) }
func first(m: Map[Int, D], c: shared Log) -> D { for (k, v) in m { return v }
    return D(c, 8) }
func poly(s: Sh) -> Int { match s { S1(y) -> { return y.k } }
    return 0 }
object L { val xs: [D]
    init(c: shared Log) { self.xs = [D(c, 21), D(c, 22)] } }
func call(f: func() -> Int) -> Int { return f() }
func keep(m: Map[Int, D]) -> func() -> Int { return func() -> Int { return m.len() } }
func tupk(t: (D, Int)) -> Int { val (a, b) = t
    return a.k + b }
func see2(e: En) -> Int { match e { En.Has(d) -> { return d.k }
        else -> { return 1 } }
    return 0 }
''',
     r'''
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|for q in range(1) parallel { val z = v.len() }|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|defer c.add(v.len())|c.add(9)
val v = mm(c)|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
val v = mm(c)|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = mm(c)|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
val v = mm(c)|val f = func() -> Int { return v.len() }|c.add(f())|c.add(9)
val v = mm(c)|if c.n > 0 { val f = func() -> Int { return v.len() }|c.add(f())|}|c.add(9)
val v = mm(c)|c.add(call(func() -> Int { return v.len() }))|c.add(9)
val v = mm(c)|val fs = [func() -> Int { return v.len() }]|c.add(fs[0]())|c.add(9)
val v = mm(c)|for q in range(1) parallel { val z = v.len() }|c.add(9)
val v = mm(c)|defer c.add(v.len())|c.add(9)
val v = [D(c, 1)]|for q in range(1) parallel { val z = v.len() }|c.add(9)
val v = [D(c, 1)]|defer c.add(v.len())|c.add(9)
var v = [D(c, 1), D(c, 2)]|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
var v = [D(c, 1), D(c, 2)]|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
var v = [D(c, 1), D(c, 2)]|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
var v = [D(c, 1), D(c, 2)]|for q in range(1) parallel { val z = v.len() }|c.add(9)
var v = [D(c, 1), D(c, 2)]|defer c.add(v.len())|c.add(9)
val v = (D(c, 1), 2)|val t = spawn("t") { return tupk(v) }|val r = await t|c.add(9)
val v = (D(c, 1), 2)|val t = spawn("t") { c.add(tupk(v))|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = (D(c, 1), 2)|val t = spawn("t") { return tupk(v) }|val r = await t|val t2 = spawn("t") { return 3 + tupk(v) }|val r2 = await t2|c.add(9)
val v = (D(c, 1), 2)|val f = func() -> Int { return tupk(v) }|c.add(f())|c.add(9)
val v = (D(c, 1), 2)|if c.n > 0 { val f = func() -> Int { return tupk(v) }|c.add(f())|}|c.add(9)
val v = (D(c, 1), 2)|c.add(call(func() -> Int { return tupk(v) }))|c.add(9)
val v = (D(c, 1), 2)|val fs = [func() -> Int { return tupk(v) }]|c.add(fs[0]())|c.add(9)
val v = (D(c, 1), 2)|defer c.add(tupk(v))|c.add(9)
val v = En.Has(D(c, 1))|val t = spawn("t") { return see2(v) }|val r = await t|c.add(9)
val v = En.Has(D(c, 1))|val t = spawn("t") { c.add(see2(v))|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = En.Has(D(c, 1))|val t = spawn("t") { return see2(v) }|val r = await t|val t2 = spawn("t") { return 3 + see2(v) }|val r2 = await t2|c.add(9)
val v = En.Has(D(c, 1))|val f = func() -> Int { return see2(v) }|c.add(f())|c.add(9)
val v = En.Has(D(c, 1))|if c.n > 0 { val f = func() -> Int { return see2(v) }|c.add(f())|}|c.add(9)
val v = En.Has(D(c, 1))|c.add(call(func() -> Int { return see2(v) }))|c.add(9)
val v = En.Has(D(c, 1))|val fs = [func() -> Int { return see2(v) }]|c.add(fs[0]())|c.add(9)
val v = En.Has(D(c, 1))|defer c.add(see2(v))|c.add(9)
val v: D? = D(c, 1)|val t = spawn("t") { return if_(v) }|val r = await t|c.add(9)
val v: D? = D(c, 1)|val t = spawn("t") { c.add(if_(v))|c.add(8)|return 1 }|val r = await t|c.add(9)
val v: D? = D(c, 1)|val t = spawn("t") { return if_(v) }|val r = await t|val t2 = spawn("t") { return 3 + if_(v) }|val r2 = await t2|c.add(9)
val v: D? = D(c, 1)|val f = func() -> Int { return if_(v) }|c.add(f())|c.add(9)
val v: D? = D(c, 1)|if c.n > 0 { val f = func() -> Int { return if_(v) }|c.add(f())|}|c.add(9)
val v: D? = D(c, 1)|c.add(call(func() -> Int { return if_(v) }))|c.add(9)
val v: D? = D(c, 1)|val fs = [func() -> Int { return if_(v) }]|c.add(fs[0]())|c.add(9)
val v: D? = D(c, 1)|defer c.add(if_(v))|c.add(9)
val v = H(D(c, 1), D(c, 2))|val t = spawn("t") { return v.d.k }|val r = await t|c.add(9)
val v = H(D(c, 1), D(c, 2))|val t = spawn("t") { c.add(v.d.k)|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = H(D(c, 1), D(c, 2))|val t = spawn("t") { return v.d.k }|val r = await t|val t2 = spawn("t") { return 3 + v.d.k }|val r2 = await t2|c.add(9)
val v = H(D(c, 1), D(c, 2))|val f = func() -> Int { return v.d.k }|c.add(f())|c.add(9)
val v = H(D(c, 1), D(c, 2))|if c.n > 0 { val f = func() -> Int { return v.d.k }|c.add(f())|}|c.add(9)
val v = H(D(c, 1), D(c, 2))|c.add(call(func() -> Int { return v.d.k }))|c.add(9)
val v = H(D(c, 1), D(c, 2))|val fs = [func() -> Int { return v.d.k }]|c.add(fs[0]())|c.add(9)
val v = H(D(c, 1), D(c, 2))|for q in range(1) parallel { val z = v.d.k }|c.add(9)
val v = H(D(c, 1), D(c, 2))|defer c.add(v.d.k)|c.add(9)
val v = L(c)|for q in range(1) parallel { val z = v.xs.len() }|c.add(9)
val v = L(c)|defer c.add(v.xs.len())|c.add(9)
val v = N(c, 1)|val t = spawn("t") { return v.s.len() }|val r = await t|c.add(9)
val v = N(c, 1)|val t = spawn("t") { return v.s.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.s.len() }|val r2 = await t2|c.add(9)
val v = N(c, 1)|for q in range(1) parallel { val z = v.s.len() }|c.add(9)
val v = K(D(c, 1))|val t = spawn("t") { return v.d.k }|val r = await t|c.add(9)
val v = K(D(c, 1))|val t = spawn("t") { c.add(v.d.k)|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = K(D(c, 1))|val t = spawn("t") { return v.d.k }|val r = await t|val t2 = spawn("t") { return 3 + v.d.k }|val r2 = await t2|c.add(9)
val v = K(D(c, 1))|val f = func() -> Int { return v.d.k }|c.add(f())|c.add(9)
val v = K(D(c, 1))|if c.n > 0 { val f = func() -> Int { return v.d.k }|c.add(f())|}|c.add(9)
val v = K(D(c, 1))|c.add(call(func() -> Int { return v.d.k }))|c.add(9)
val v = K(D(c, 1))|val fs = [func() -> Int { return v.d.k }]|c.add(fs[0]())|c.add(9)
val v = K(D(c, 1))|for q in range(1) parallel { val z = v.d.k }|c.add(9)
val v = K(D(c, 1))|defer c.add(v.d.k)|c.add(9)
val v = shared D(c, 1)|val t = spawn("t") { return v.k }|val r = await t|c.add(9)
val v = shared D(c, 1)|val t = spawn("t") { c.add(v.k)|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = shared D(c, 1)|val t = spawn("t") { return v.k }|val r = await t|val t2 = spawn("t") { return 3 + v.k }|val r2 = await t2|c.add(9)
val v = shared D(c, 1)|val f = func() -> Int { return v.k }|c.add(f())|c.add(9)
val v = shared D(c, 1)|if c.n > 0 { val f = func() -> Int { return v.k }|c.add(f())|}|c.add(9)
val v = shared D(c, 1)|c.add(call(func() -> Int { return v.k }))|c.add(9)
val v = shared D(c, 1)|val fs = [func() -> Int { return v.k }]|c.add(fs[0]())|c.add(9)
val v = shared D(c, 1)|for q in range(1) parallel { val z = v.k }|c.add(9)
val v = shared D(c, 1)|defer c.add(v.k)|c.add(9)
val v = shared L(c)|val t = spawn("t") { return v.xs.len() }|val r = await t|c.add(9)
val v = shared L(c)|val t = spawn("t") { c.add(v.xs.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = shared L(c)|val t = spawn("t") { return v.xs.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.xs.len() }|val r2 = await t2|c.add(9)
val v = shared L(c)|val f = func() -> Int { return v.xs.len() }|c.add(f())|c.add(9)
val v = shared L(c)|if c.n > 0 { val f = func() -> Int { return v.xs.len() }|c.add(f())|}|c.add(9)
val v = shared L(c)|c.add(call(func() -> Int { return v.xs.len() }))|c.add(9)
val v = shared L(c)|val fs = [func() -> Int { return v.xs.len() }]|c.add(fs[0]())|c.add(9)
val v = shared L(c)|for q in range(1) parallel { val z = v.xs.len() }|c.add(9)
val v = shared L(c)|defer c.add(v.xs.len())|c.add(9)
val v = [shared D(c, 1)]|for q in range(1) parallel { val z = v.len() }|c.add(9)
val v = [shared D(c, 1)]|defer c.add(v.len())|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|for q in range(1) parallel { val z = v.len() }|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|defer c.add(v.len())|c.add(9)
val v: Sh = S1(c, 1)|val t = spawn("t") { return v.id() }|val r = await t|c.add(9)
val v: Sh = S1(c, 1)|val t = spawn("t") { c.add(v.id())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v: Sh = S1(c, 1)|val t = spawn("t") { return v.id() }|val r = await t|val t2 = spawn("t") { return 3 + v.id() }|val r2 = await t2|c.add(9)
val v: Sh = S1(c, 1)|defer c.add(v.id())|c.add(9)
var v = D(c, 1)|val t = spawn("t") { return v.k }|val r = await t|c.add(9)
var v = D(c, 1)|val t = spawn("t") { c.add(v.k)|c.add(8)|return 1 }|val r = await t|c.add(9)
var v = D(c, 1)|val t = spawn("t") { return v.k }|val r = await t|val t2 = spawn("t") { return 3 + v.k }|val r2 = await t2|c.add(9)
var v = D(c, 1)|for q in range(1) parallel { val z = v.k }|c.add(9)
var v = D(c, 1)|defer c.add(v.k)|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|defer c.add(v())|c.add(9)
val v = W(shared D(c, 1))|val t = spawn("t") { return v.h.k }|val r = await t|c.add(9)
val v = W(shared D(c, 1))|val t = spawn("t") { c.add(v.h.k)|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = W(shared D(c, 1))|val t = spawn("t") { return v.h.k }|val r = await t|val t2 = spawn("t") { return 3 + v.h.k }|val r2 = await t2|c.add(9)
val v = W(shared D(c, 1))|val f = func() -> Int { return v.h.k }|c.add(f())|c.add(9)
val v = W(shared D(c, 1))|if c.n > 0 { val f = func() -> Int { return v.h.k }|c.add(f())|}|c.add(9)
val v = W(shared D(c, 1))|c.add(call(func() -> Int { return v.h.k }))|c.add(9)
val v = W(shared D(c, 1))|val fs = [func() -> Int { return v.h.k }]|c.add(fs[0]())|c.add(9)
val v = W(shared D(c, 1))|for q in range(1) parallel { val z = v.h.k }|c.add(9)
val v = W(shared D(c, 1))|defer c.add(v.h.k)|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|for q in range(1) parallel { val z = v.len() }|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|defer c.add(v.len())|c.add(9)
val v = N(c, 1)|val t = spawn("t") { c.add(v.s.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = N(c, 1)|val f = func() -> Int { return v.s.len() }|c.add(f())|c.add(9)
val v = N(c, 1)|if c.n > 0 { val f = func() -> Int { return v.s.len() }|c.add(f())|}|c.add(9)
val v = N(c, 1)|c.add(call(func() -> Int { return v.s.len() }))|c.add(9)
val v = N(c, 1)|val fs = [func() -> Int { return v.s.len() }]|c.add(fs[0]())|c.add(9)
val v = N(c, 1)|defer c.add(v.s.len())|c.add(9)
val v = [D(c, 1)]|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
val v = [D(c, 1)]|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = [D(c, 1)]|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
val v = [shared D(c, 1)]|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
val v = [shared D(c, 1)]|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = [shared D(c, 1)]|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|val t = spawn("t") { return v.len() }|val r = await t|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|val t = spawn("t") { c.add(v.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|val t = spawn("t") { return v.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.len() }|val r2 = await t2|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|val f = func() -> Int { return v.len() }|c.add(f())|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|if c.n > 0 { val f = func() -> Int { return v.len() }|c.add(f())|}|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|c.add(call(func() -> Int { return v.len() }))|c.add(9)
var v: Map[Int, D] = Map()|v.put(1, D(c, 1))|val fs = [func() -> Int { return v.len() }]|c.add(fs[0]())|c.add(9)
val v = [D(c, 1)]|c.add(call(func() -> Int { return v.len() }))|c.add(9)
var v = [D(c, 1), D(c, 2)]|c.add(call(func() -> Int { return v.len() }))|c.add(9)
val v = [shared D(c, 1)]|c.add(call(func() -> Int { return v.len() }))|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|val f = func() -> Int { return v.len() }|c.add(f())|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|if c.n > 0 { val f = func() -> Int { return v.len() }|c.add(f())|}|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|c.add(call(func() -> Int { return v.len() }))|c.add(9)
var v: Map[Int, shared D] = Map()|v.put(1, shared D(c, 1))|val fs = [func() -> Int { return v.len() }]|c.add(fs[0]())|c.add(9)
val v: Sh = S1(c, 1)|c.add(call(func() -> Int { return v.id() }))|c.add(9)
var v = D(c, 1)|val f = func() -> Int { return v.k }|c.add(f())|c.add(9)
var v = D(c, 1)|if c.n > 0 { val f = func() -> Int { return v.k }|c.add(f())|}|c.add(9)
var v = D(c, 1)|c.add(call(func() -> Int { return v.k }))|c.add(9)
var v = D(c, 1)|val fs = [func() -> Int { return v.k }]|c.add(fs[0]())|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|val t = spawn("t") { return v() }|val r = await t|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|val t = spawn("t") { c.add(v())|c.add(8)|return 1 }|val r = await t|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|val t = spawn("t") { return v() }|val r = await t|val t2 = spawn("t") { return 3 + v() }|val r2 = await t2|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|val f = func() -> Int { return v() }|c.add(f())|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|if c.n > 0 { val f = func() -> Int { return v() }|c.add(f())|}|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|c.add(call(func() -> Int { return v() }))|c.add(9)
val d = D(c, 1)|val v = func() -> Int { return d.k }|val fs = [func() -> Int { return v() }]|c.add(fs[0]())|c.add(9)
val v = [H(D(c, 1), D(c, 2))]|c.add(call(func() -> Int { return v.len() }))|c.add(9)
''',
     r'''
val v = L(c)|val t = spawn("t") { return v.xs.len() }|val r = await t|c.add(9)
val v = L(c)|val t = spawn("t") { c.add(v.xs.len())|c.add(8)|return 1 }|val r = await t|c.add(9)
val v = L(c)|val t = spawn("t") { return v.xs.len() }|val r = await t|val t2 = spawn("t") { return 3 + v.xs.len() }|val r2 = await t2|c.add(9)
val v = L(c)|c.add(call(func() -> Int { return v.xs.len() }))|c.add(9)
'''),
    # Copies of values without a name (#3901).
    (r'''
''', r'''
val v3 = D(c, 1)|c.add(5)|var v4 = [v3, mkl(c, 4)[0].copy()]|c.add(7)
val v3 = D(c, 1)|c.add(5)|var v4 = [v3, mkl(c, 4)[0]]|c.add(7)
val v3 = D(c, 1)|c.add(5)|var v4 = [v3, D(c, 4).copy()]|c.add(7)
val v3 = K(D(c, 2)).d.copy()|c.add(7)
val v3 = K(pass(D(c, 2))).d.copy()|c.add(7)
val v3 = K(pass(H(D(c, 2), D(c, 8)).d)).d.copy()|c.add(7)
val v3 = K(pass(H(D(c, 2), D(c, 8)).d)).d|c.add(7)
val v3 = K(H(D(c, 2), D(c, 8)).d).d.copy()|c.add(7)
val v3 = pass(H(D(c, 2), D(c, 8)).d)|c.add(7)
val n = see(D(c, 1).copy()) + num(c, 3)|c.add(n)
val a = D(c, 1).copy()|c.add(715)
D(c, 1).copy()|c.add(715)
val n = D(c, 1).copy().k + num(c, 3)|c.add(n)
val n = D(c, 1).copy().n() + num(c, 3)|c.add(n)
val n = two(c, D(c, 1).copy().k, num(c, 3))|c.add(n)
val a = mk(c, 1).copy()|c.add(715)
val n = see(mk(c, 1).copy()) + num(c, 3)|c.add(n)
val a = D(c, 1).copy().copy()|c.add(715)
val a = K(D(c, 1)).d.copy()|c.add(715)
val n = see(K(D(c, 1)).d.copy()) + num(c, 3)|c.add(n)
val a = mkl(c, 1).copy()|c.add(715)
val a = mkl(c, 1)[0].copy()|c.add(715)
val a = [D(c, 1), D(c, 2)].copy()|c.add(715)
val a = H(D(c, 1), D(c, 2)).copy()|c.add(715)
val a = H(D(c, 1), D(c, 2)).e.copy()|c.add(715)
val a = mksh(c, 1).copy()|c.add(715)
val a = (shared D(c, 1)).copy()|c.add(715)
val a = mm(c).copy()|c.add(715)
val a = En.Has(D(c, 1)).copy()|c.add(715)
var xs: [D] = []|xs.push(D(c, 1).copy())|c.add(715)
var a = D(c, 1)|a = D(c, 2).copy()|c.add(715)
val xs = [D(c, 1).copy(), D(c, 2)]|c.add(715)
val a = K(D(c, 1).copy())|c.add(715)
if see(D(c, 1).copy()) > 0 { c.add(701) }|c.add(715)
val a = D(c, 1)|val b = a.copy()|c.add(715)
val a = (D(c, 1)).copy()|c.add(715)
val a = shared D(c, 1).copy()|c.add(715)
val o: D? = D(c, 1).copy()|c.add(715)
val a = D(c, 1).me().copy()|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1).copy())|c.add(715)
val h = spawn("t") { return D(c, 1).copy() }|val d = await h|c.add(715)
val n = dd(D(c, 1).copy(), D(c, 2).copy()) + num(c, 3)|c.add(n)
for d in mkl(c, 1).copy() { c.add(714 + d.k) }|c.add(715)
match En.Has(D(c, 1)).copy() {| En.Has(d) -> { c.add(709 + d.k) }| else -> {}|}|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val x = ds.pop().copy()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val x = ds[0].copy()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val x = ds.get(0).copy()|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = m.get(1).copy()|c.add(715)
val x = K(D(c, 1))|val y = x.d.copy()|c.add(715)
val x = shared K(D(c, 1))|val y = x.d.copy()|c.add(715)
val i: Sh = S1(c, 1).copy()|c.add(715)
val x = pass(D(c, 1)).copy()|c.add(715)
val n = see(D(c, see(D(c, 1).copy())).copy()) + num(c, 3)|c.add(n)
val x = K(D(c, 1))|c.add(5)|val y = x.d.copy()|c.add(7)
val x = K(D(c, 1))|c.add(5)|val n = see(x.d.copy())|c.add(7)
val x = K(D(c, 1))|c.add(5)|val n = x.d.copy().k|c.add(7)
val x = shared K(D(c, 1))|c.add(5)|val y = x.d.copy()|c.add(7)
val x = shared K(D(c, 1))|c.add(5)|val n = see(x.d.copy())|c.add(7)
val x = [D(c, 1)]|c.add(5)|val y = x[0].copy()|c.add(7)
val x = K(D(c, 1))|c.add(5)|val y = [x.d.copy()]|c.add(7)
val x = K(D(c, 1))|c.add(5)|var y = D(c, 3)|y = x.d.copy()|c.add(7)
val x = K(D(c, 1))|c.add(5)|val y = K(x.d.copy())|c.add(7)
val x = C3(H(D(c, 1), D(c, 2)), 3)|c.add(5)|val y = x.h.e.copy()|c.add(7)
val x = C3(H(D(c, 1), D(c, 2)), 3)|c.add(5)|val y = see(x.h.e.copy())|c.add(7)
val x = C3(H(D(c, 1), D(c, 2)), 3)|c.add(5)|val y = x.h.copy()|c.add(7)
val x = XD(c, 1)|c.add(5)|val y = x.xs.copy()|c.add(7)
val x = XD(c, 1)|c.add(5)|val y = x.xs.copy().len()|c.add(7)
val x = XD(c, 1)|c.add(5)|val y = x.xs[0].copy()|c.add(7)
val x = XD(c, 1)|c.add(5)|val y = see(x.xs[0].copy())|c.add(7)
var x = Q()|x.o = D(c, 1)|c.add(5)|val y = x.o.copy()|c.add(7)
val x = K(D(c, 1))|c.add(5)|x.d.copy()|c.add(7)
val x = D(c, 1)|c.add(5)|x.copy()|c.add(7)
val x = XD(c, 1)|c.add(5)|x.xs.copy()|c.add(7)
val x = XD(c, 1)|c.add(5)|x.xs[0].copy()|c.add(7)
val x = K(D(c, 1))|val h = spawn("t") { return x.d.copy() }|val d = await h|c.add(7)
val x = K(D(c, 1))|c.add(5)|if see(x.d.copy()) > 0 { c.add(6) }|c.add(7)
val n = see(H(D(c, 1), D(c, 2)).e.copy()) + num(c, 3)|c.add(n)
val n = K(D(c, 1)).d.copy().k + num(c, 3)|c.add(n)
val n = two(c, K(D(c, 1)).d.copy().k, num(c, 3)) + num(c, 4)|c.add(n)
val a = [K(D(c, 1)).d.copy(), D(c, 5)]|c.add(7)
val a = K(K(D(c, 1)).d.copy())|c.add(7)
K(D(c, 1)).d.copy()|c.add(7)
val x = K(D(c, 1))|c.add(5)|val n = see(x.copy().d)|c.add(7)
val x = K(D(c, 1))|c.add(5)|val n = x.copy().d.k + num(c, 3)|c.add(7)
val x = D(c, 1)|c.add(5)|val n = x.copy().k + num(c, 3)|c.add(7)
val ds = [D(c, 1), D(c, 2)]|val n = see(ds.copy()[0]) + num(c, 3)|c.add(7)
''', r'''

'''),
    # Copies: `copy` blocks, parts of values without a name, tasks and lambdas that capture (#3901).
    (r'''
object NX { val u: U
    val d: D }
object C9 { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.k += 10 } }
object CD { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    drop { self.c.add(self.k + 200) }
    copy { self.k += 10 } }
object CC { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    drop { self.c.add(self.k + 200) }
    copy { self.c.add(self.k + 700) } }
func mc9(c: shared Log) -> C9 { return C9(c, 1) }
object HC { val a: CD
    val b: Int }
object NMX { val c: shared Log
    val k: Int
    val s: String
    init(c: shared Log, k: Int) { self.c = c
        self.k = k
        self.s = "ab{k}" }
    drop { self.c.add(self.k + 200) } }
func ts(c: shared Log, k: Int, s: String) -> Int { c.add(s.len() + 800)
    return k }
func gen[T](x: T) -> T { return x.copy() }
''', r'''
val a = CD(c, 1).copy()|c.add(a.k)
val n = CD(c, 1).copy().k + num(c, 3)|c.add(n)
val a = HC(CD(c, 1), 2).copy()|c.add(a.b)
val a = CC(c, 1).copy()|c.add(a.k)
val n = CC(c, 1).copy().k + num(c, 3)|c.add(n)
val n = NX(U(c, 1), D(c, 2)).d.k + num(c, 3)|c.add(n)
val a = gen(D(c, 1))|c.add(7)
val a = gen(D(c, 1)).copy()|c.add(7)
val n = see(gen(D(c, 1))) + num(c, 3)|c.add(7)
val d = D(c, 1)|val a = gen(d)|c.add(7)
val t = (D(c, 1), 2).copy()|c.add(7)
val o = opt(c, 1).copy()|c.add(7)
val i: Sh = S1(c, 1)|c.add(5)|val j = i.copy()|c.add(7)
val a = mk(c, 1).me().copy()|c.add(7)
val a = H(D(c, 1), D(c, 2)).e.copy().copy()|c.add(7)
val a = XD(c, 1).xs.copy()|c.add(7)
val a = XD(c, 1).xs[0].copy()|c.add(7)
val n = see(XD(c, 1).xs[0].copy()) + num(c, 3)|c.add(n)
val n = XD(c, 1).xs.copy().len() + num(c, 3)|c.add(n)
val n = XD(c, 1).ks.copy().len() + num(c, 3)|c.add(n)
val n = two(c, XD(c, 1).ks.copy().len(), num(c, 3)) + num(c, 4)|c.add(n)
val n = C3(H(D(c, 1), D(c, 2)), 3).h.copy().e.k + num(c, 3)|c.add(n)
val n = C3(H(D(c, 1), D(c, 2)), 3).h.e.copy().k + num(c, 3)|c.add(n)
val n = C3(H(D(c, 1), D(c, 2)), 3).z.copy() + num(c, 3)|c.add(n)
val n = two(c, C3(H(D(c, 1), D(c, 2)), 3).z.copy(), num(c, 3)) + num(c, 4)|c.add(n)
val n = two(c, D(c, 1).k.copy(), num(c, 3)) + num(c, 4)|c.add(n)
val n = seesh(W(shared D(c, 1)).h.copy()) + num(c, 3)|c.add(n)
val a = W(shared D(c, 1)).h.copy()|c.add(7)
val n = W(shared D(c, 1)).h.copy().k + num(c, 3)|c.add(n)
val n = mksh(c, 1).copy().k + num(c, 3)|c.add(n)
val n = two(c, mksh(c, 1).copy().k, num(c, 3))|c.add(n)
for k in range(2) { val a = D(c, k).copy()|c.add(k) }|c.add(7)
val h = spawn("t") { return D(c, 1) }|val a = (await h).copy()|c.add(7)
val n = "{D(c, 1).copy().k}{num(c, 3)}".len()|c.add(n)
val f = func() -> D { return D(c, 1).copy() }|val a = f().copy()|c.add(7)
val g = K(D(c, 1).copy()).copy()|c.add(7)
var x = [D(c, 1)]|x[0] = D(c, 2).copy()|c.add(7)
var x = [D(c, 1)]|x[0] = x[0].copy()|c.add(7)
val a = [D(c, 1).copy(), K(D(c, 2)).d.copy()].copy()|c.add(7)
val s = NMX(c, 1).s.copy()|c.add(s.len())
val n = ts(c, 1, NMX(c, 1).s.copy()) + num(c, 3)|c.add(n)
val n = NMX(c, 1).s.copy().len() + num(c, 3)|c.add(n)
val n = ts(c, 1, NMX(c, 1).s.copy() + "x") + num(c, 3)|c.add(n)
val a = mksh(c, 1)|val b = a.copy()|c.add(7)
val a = mksh(c, 1)|a.copy()|c.add(7)
val a = mksh(c, 1)|val xs = [a.copy(), a]|c.add(7)
var a = mksh(c, 1)|a = a.copy()|c.add(7)
val a = mksh(c, 1)|val n = a.copy().n() + num(c, 3)|c.add(n)
val a = mksh(c, 1).copy()|c.add(7)
mksh(c, 1).copy()|c.add(7)
val f = adder(D(c, 1)).copy()|c.add(f())
val d = D(c, 1)|val f = func() -> Int { return d.k }|val g = f.copy()|c.add(g())
val a = D(c, 1)|c.add(a.k.copy())|c.add(7)
val o: shared D? = mksh(c, 1)|val p = o.copy()|c.add(7)
val a = C9(c, 1).copy()|c.add(a.k)
val a = mc9(c).copy()|c.add(a.k)
val n = C9(c, 1).copy().k|c.add(n)
val a = [CD(c, 1)][0].copy()|c.add(a.k)
val a = HC(CD(c, 1), 2)|val b = a.copy()|c.add(a.b)
''', r'''
val a = HC(CD(c, 1), 2).a.copy()|c.add(a.k)
val n = NX(U(c, 1), D(c, 2)).d.copy().k + num(c, 3)|c.add(n)
val a = NX(U(c, 1), D(c, 2)).d.copy()|c.add(7)
val a = K(D(c, 1)).d.me().copy()|c.add(7)
val n = see(K(D(c, 1)).d.me().copy()) + num(c, 3)|c.add(n)
val n = (shared K(D(c, 1))).d.copy().k + num(c, 3)|c.add(n)
val n = two(c, (shared K(D(c, 1))).d.copy().k, num(c, 3)) + num(c, 4)|c.add(n)
val n = see((shared K(D(c, 1))).d.copy()) + num(c, 3)|c.add(n)
val n = [K(D(c, 1))][0].d.copy().k + num(c, 3)|c.add(n)
val n = see([K(D(c, 1))][0].d.copy()) + num(c, 3)|c.add(n)
'''),
    # Lists of an interface (#3901).
    (r'''
object T2 impl Sh { val c: shared Log
    val k: Int
    readonly func id() -> Int { return self.k }
    drop { self.c.add(self.k + 600) } }
object T3 impl Sh { val k: Int
    readonly func id() -> Int { return self.k } }
object LI { val xs: [Sh]
    val d: D }
func sl(c: shared Log) -> [Sh] { return [T2(c, 1), S1(c, 2)] }
func cnt(xs: [Sh]) -> Int { return xs.len() }
''', r'''
val i: [Sh] = [S1(c, 1), S1(c, 2)]|c.add(715)
val i: [Sh] = [S1(c, 1), S1(c, 2)]|for x in i { c.add(714 + x.id()) }|c.add(715)
val i: [Sh] = [T2(c, 1), S1(c, 2)]|c.add(715)
val i: [Sh] = [T2(c, 1), S1(c, 2), T2(c, 3), S1(c, 4), T3(4)]|c.add(715)
var i: [Sh] = []|i.push(T2(c, 1))|i.push(S1(c, 2))|i.push(T2(c, 3))|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.pop()|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.pop()|i.push(S1(c, 5))|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i[0] = S1(c, 5)|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.set(1, S1(c, 5))|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.clear()|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|val j = i.take()|c.add(715)
var i: [Sh] = [S1(c, 1), T2(c, 2), S1(c, 3)]|val j = i.copy()|c.add(715)
val i: [Sh; 2] = [T2(c, 1), S1(c, 2)]|c.add(715)
val i: [Sh; 2] = [T2(c, 1), S1(c, 2)]|for x in i { c.add(714 + x.id()) }|c.add(715)
val i: [Sh?] = [T2(c, 1), null, S1(c, 2)]|c.add(715)
var i: [Sh?] = [T2(c, 1), null, S1(c, 2)]|i[0] = null|c.add(715)
val i: [Sh] = [S1(c, 1), S1(c, 2)]|val n = i.filter(func(s: Sh) -> Bool { return s.id() > 1 }).len()|c.add(n)
val i: [Sh] = [S1(c, 1), T2(c, 2), S1(c, 3)]|val n = i.filter(func(s: Sh) -> Bool { return s.id() > 1 }).len()|c.add(n)
val x = LI([T2(c, 1), S1(c, 2)], D(c, 3))|c.add(715)
val i = sl(c)|c.add(715)
sl(c)|c.add(715)
val n = sl(c).len() + num(c, 3)|c.add(n)
val n = cnt(sl(c)) + num(c, 3)|c.add(n)
val n = cnt([T2(c, 1), S1(c, 2)]) + num(c, 3)|c.add(n)
for x in sl(c) { c.add(x.id()) }|c.add(715)
var m: Map[Int, [Sh]] = Map()|m.put(1, [T2(c, 1), S1(c, 2)])|m.remove(1)|c.add(715)
val i: [[Sh]] = [[T2(c, 1), S1(c, 2)], [S1(c, 3)]]|c.add(715)
val i = shared LI([T2(c, 1), S1(c, 2)], D(c, 3))|c.add(715)
val t: ([Sh], Int) = ([T2(c, 1), S1(c, 2)], 1)|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2)]|i = [S1(c, 3), S1(c, 4)]|c.add(715)
''', r'''
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.remove(0)|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.reverse()|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.insert(0, S1(c, 5))|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i[0] = T2(c, 5)|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.remove(0)|val j = i.copy()|c.add(715)
var i: [Sh] = [S1(c, 1), S1(c, 2), S1(c, 3)]|i.reverse()|val j = i.copy()|i.clear()|c.add(715)
'''),
    # An element of a list with no name that a call is lent (#2201), and one
    # that `get` reads where it is.
    (r'''
func try1(c: shared Log, k: Int) -> Result[Int, String] { c.add(k + 600)
    return Result.Ok(k) }
func mkll(c: shared Log) -> [[D]] { return [[D(c, 1), D(c, 2)], [D(c, 3)]] }
func mkh(c: shared Log) -> [H] { return [H(D(c, 1), D(c, 2)), H(D(c, 3), D(c, 4))] }
func mku(c: shared Log) -> [U] { return [U(c, 1), U(c, 2)] }
func mko(c: shared Log) -> [D?] { return [D(c, 1), null] }
func mki(c: shared Log) -> [Sh] { return [S1(c, 1), S1(c, 2)] }
func mkw(c: shared Log) -> [W] { return [W(shared D(c, 1)), W(shared D(c, 2))] }
func mksl(c: shared Log) -> [shared D] { return [shared D(c, 1), shared D(c, 2)] }
func mkx(c: shared Log) -> [XD] { return [XD(c, 1), XD(c, 5)] }
func mkm(c: shared Log) -> Map[Int, [D]] { var m: Map[Int, [D]] = Map()
    m.put(1, mkl(c, 1))
    return m }
func ln(xs: [D]) -> Int { return xs.len() }
func vw(xs: View[D]) -> Int { return xs.len() }
''',
     r'''
val n = two(c, mkll(c)[0].len(), num(c, 3))|c.add(n)
val n = mkll(c)[0].len() + num(c, 3)|c.add(n)
val n = mkll(c)[0][1].n() + num(c, 3)|c.add(n)
val n = see(mkll(c)[1][0]) + num(c, 3)|c.add(n)
val n = two(c, mkll(c)[1][0].k, num(c, 3))|c.add(n)
val n = ln(mkll(c)[0]) + num(c, 3)|c.add(n)
val n = mkll(c)[0].map(func(d: D) -> Int { return d.k }).len() + num(c, 3)|c.add(n)
val n = mkll(c)[0].filter(func(d: D) -> Bool { return d.k > 1 }).len() + num(c, 3)|c.add(n)
val n = mkll(c)[0].get(1).k + num(c, 3)|c.add(n)
val n = see(mkll(c)[0].get(1)) + num(c, 3)|c.add(n)
val n = mkll(c).copy()[0].len() + num(c, 3)|c.add(n)
val n = two(c, mkl(c, 1)[num(c, 1)].k, num(c, 3))|c.add(n)
val n = see(mkl(c, 1)[idn(D(c, 1).k)]) + num(c, 3)|c.add(n)
val n = see(mkl(c, 1)[D(c, 1).k]) + num(c, 3)|c.add(n)
val n = see(mkl(c, 1)[mkl(c, 0)[1].k]) + num(c, 3)|c.add(n)
val n = dd(mkl(c, 1)[0], mkl(c, 3)[1]) + num(c, 3)|c.add(n)
val n = dd(mkl(c, 1)[0], D(c, 3)) + num(c, 3)|c.add(n)
val n = dd(D(c, 3), mkl(c, 1)[0]) + num(c, 3)|c.add(n)
val n = see(mkl(c, 1)[0]) + see(mkl(c, 3)[1])|c.add(n)
val n = see(mkl(c, 1)[0]) * mkl(c, 3)[1].k + num(c, 3)|c.add(n)
val n = see(mkh(c)[1].e) + num(c, 3)|c.add(n)
val n = mkh(c)[1].e.n() + num(c, 3)|c.add(n)
val n = two(c, mkh(c)[1].e.k, num(c, 3))|c.add(n)
val n = see(mkl(c, 1)[1].copy()) + num(c, 3)|c.add(n)
val n = mkl(c, 1)[1].copy().n() + num(c, 3)|c.add(n)
val n = two(c, mkl(c, 1)[1].copy().k, num(c, 3))|c.add(n)
val n = mkl(c, 1)[1].me().n() + num(c, 3)|c.add(n)
val n = seeu(mku(c)[1]) + num(c, 3)|c.add(n)
val n = mku(c)[0].n() + num(c, 3)|c.add(n)
val n = two(c, mku(c)[0].k, num(c, 3))|c.add(n)
val n = if_(mko(c)[0]) + num(c, 3)|c.add(n)
val n = if_(mkl(c, 1)[1]) + num(c, 3)|c.add(n)
val n = if_(mko(c)[1]) + num(c, 3)|c.add(n)
val n = seei(mki(c)[1]) + num(c, 3)|c.add(n)
val n = mki(c)[1].id() + num(c, 3)|c.add(n)
val n = two(c, mki(c)[1].id(), num(c, 3))|c.add(n)
val n = seesh(mkw(c)[1].h) + num(c, 3)|c.add(n)
val n = mkw(c)[1].h.n() + num(c, 3)|c.add(n)
val n = seesh(mksl(c)[1]) + num(c, 3)|c.add(n)
val n = mksl(c)[1].n() + num(c, 3)|c.add(n)
val n = two(c, mksl(c)[1].k, num(c, 3))|c.add(n)
val n = see(mkx(c)[1].d) + num(c, 3)|c.add(n)
val n = see(mkx(c)[1].xs[0]) + num(c, 3)|c.add(n)
val n = mkx(c)[1].xs.len() + num(c, 3)|c.add(n)
val n = two(c, mkx(c)[1].ks[0], num(c, 3))|c.add(n)
val n = mkx(c)[1].ks.len() + num(c, 3)|c.add(n)
val n = max(mkl(c, 1)[1].k, 1) + num(c, 3)|c.add(n)
val n = "{mkl(c, 1)[1].k}".len() + num(c, 3)|c.add(n)
val n = "{see(mkl(c, 1)[1])}".len() + num(c, 3)|c.add(n)
val n = K(mkl(c, 1)[1]).d.k + num(c, 3)|c.add(n)
val n = [mkl(c, 1)[1]].len() + num(c, 3)|c.add(n)
val n = [see(mkl(c, 1)[1]), num(c, 3)].len()|c.add(n)
val n = pass(mkl(c, 1)[1]).k + num(c, 3)|c.add(n)
val n = see(pass(mkl(c, 1)[1])) + num(c, 3)|c.add(n)
val n = adder(mkl(c, 1)[1])() + num(c, 3)|c.add(n)
val n = g2(mkl(c, 1)[1], mkl(c, 3)[0].k) + num(c, 3)|c.add(n)
val n = idn(idn(mkl(c, 1)[1].k)) + num(c, 3)|c.add(n)
val n = idn(mkl(c, 1)[1].k + 0) + num(c, 3)|c.add(n)
val n = idn(0 - mkl(c, 1)[1].k) + num(c, 3)|c.add(n)
if see(mkl(c, 1)[1]) > 1 { c.add(7) }|c.add(8)
if idn(mkl(c, 1)[1].k) > 1 and num(c, 3) > 0 { c.add(7) }|c.add(8)
var w = 0|while see(mkl(c, 1)[1]) + w < 4 { w += 1|c.add(7) }|c.add(8)
for q in range(idn(mkl(c, 1)[1].k)) { c.add(7) }|c.add(8)
for q in range(mkl(c, 1)[1].n()) { c.add(7) }|c.add(8)
match see(mkl(c, 1)[1]) {| 2 -> { c.add(7) }| else -> { c.add(9) }|}|c.add(8)
see(mkl(c, 1)[1])|c.add(8)
mkl(c, 1)[1].n()|c.add(8)
var ds = [D(c, 5)]|ds.push(mkl(c, 1)[1])|c.add(8)
var ds = [D(c, 5)]|ds[0] = mkl(c, 1)[1]|c.add(8)
var xs = [1]|xs.push(mkl(c, 1)[1].k)|c.add(8)
var xs = [1, 2, 3]|xs[mkl(c, 1)[1].k] = num(c, 3)|c.add(8)
var m: Map[Int, Int] = Map()|m.put(mkl(c, 1)[1].k, num(c, 3))|c.add(8)
var m: Map[Int, D] = Map()|m.put(1, mkl(c, 1)[1])|c.add(8)
val f = func(d: D) -> Int { return see(d) }|val n = f(mkl(c, 1)[1]) + num(c, 3)|c.add(n)
val f = func(k: Int) -> Int { return idn(k) }|val n = f(mkl(c, 1)[1].k) + num(c, 3)|c.add(n)
val d = mkl(c, 1)[1]|c.add(8)
var x = 1|x += see(mkl(c, 1)[1])|c.add(x)
var x = 1|x = idn(mkl(c, 1)[1].k) + num(c, 3)|c.add(x)
val b = see(mkl(c, 1)[1]) > 1 or num(c, 3) > 0|c.add(8)
val b = mkl(c, 1)[1].k > 1 and see(mkl(c, 3)[0]) > 0|c.add(8)
val (a, b) = (see(mkl(c, 1)[1]), num(c, 3))|c.add(8)
defer c.add(see(mkl(c, 1)[1]))|c.add(8)
c.add(mkl(c, 1)[1].k)|c.add(8)
c.add(see(mkl(c, 1)[1]))|c.add(8)
val r = try1(c, mkl(c, 1)[1].k)|c.add(8)
val q: Channel[Int] = Channel[Int](2)|q.send(mkl(c, 1)[1].k)|c.add(8)
val q: Channel[D] = Channel[D](2)|q.send(mkl(c, 1)[1])|c.add(8)
val n = see(XD(c, 1).xs.get(1)) + num(c, 3)|c.add(n)
val n = XD(c, 1).xs.get(1).k + num(c, 3)|c.add(n)
val n = XD(c, 1).xs.get(1).n() + num(c, 3)|c.add(n)
val n = two(c, XD(c, 1).xs.get(1).k, num(c, 3))|c.add(n)
val n = mkx(c)[0].xs.get(1).n() + num(c, 3)|c.add(n)
val n = see(mkx(c)[0].xs.get(1)) + num(c, 3)|c.add(n)
val n = mkx(c)[0].ks.get(0) + num(c, 3)|c.add(n)
val n = two(c, mkx(c)[0].ks.get(0), num(c, 3))|c.add(n)
val n = mkll(c)[0].get(1).n() + num(c, 3)|c.add(n)
val n = two(c, mkll(c)[0].get(1).k, num(c, 3))|c.add(n)
val n = mkx(c)[0].ks.contains(9).to_string().len() + num(c, 3)|c.add(n)
val n = mkx(c)[0].ks.reduce(0, func(a: Int, d: Int) -> Int { return a + d }) + num(c, 3)|c.add(n)
val m = mm(c)|val n = m.get(1).k + num(c, 3)|c.add(n)
val m = mm(c)|val n = see(m.get(1)) + num(c, 3)|c.add(n)
val m = mm(c)|val n = m.get(1).n() + num(c, 3)|c.add(n)
val m = mm(c)|val d = m.get(1)|c.add(8)
val n = mm(c).get(1).k + num(c, 3)|c.add(n)
val n = see(mm(c).get(1)) + num(c, 3)|c.add(n)
val ds = mkl(c, 1)|val d = ds.get(1)|c.add(8)
val ds = mkl(c, 1)|if ds.get(1) != null { c.add(7) }|c.add(8)
val ds = mkl(c, 1)|val n = if_(ds.get(1)) + num(c, 3)|c.add(n)
val ds = mkl(c, 1)|var es = [D(c, 7)]|es.push(ds.get(1))|c.add(8)
val ds = mkl(c, 1)|val k = K(ds.get(1))|c.add(8)
val ds = mkl(c, 1)|val n = see(ds.get(1).copy()) + num(c, 3)|c.add(n)
val ds = mkl(c, 1)|ds.get(1)|c.add(8)
val ds = mkl(c, 1)|val n = [ds.get(1).k, num(c, 3)].len()|c.add(n)
val ds = mkl(c, 1)|var d = D(c, 7)|d = ds.get(1)|c.add(8)
val ds = mkl(c, 1)|val n = pass(ds.get(1)).k + num(c, 3)|c.add(n)
val ds = [mksh(c, 1), mksh(c, 2)]|val n = ds.get(1).k + num(c, 3)|c.add(n)
val ds = [mksh(c, 1), mksh(c, 2)]|val n = seesh(ds.get(1)) + num(c, 3)|c.add(n)
val ds = [H(D(c, 1), D(c, 2))]|val n = ds.get(0).e.k + num(c, 3)|c.add(n)
val ds = [H(D(c, 1), D(c, 2))]|val n = see(ds.get(0).e) + num(c, 3)|c.add(n)
val ds = [H(D(c, 1), D(c, 2))]|val d = ds.get(0).e|c.add(8)
val d = XD(c, 1).xs.get(1)|c.add(8)
val x = XD(c, 1)|val n = see(x.xs.get(1)) + num(c, 3)|c.add(n)
val x = XD(c, 1)|val d = x.xs.get(0)|c.add(8)
val x = shared XD(c, 1)|val n = see(x.xs.get(1)) + num(c, 3)|c.add(n)
val x = shared XD(c, 1)|val d = x.xs.get(1)|c.add(8)
val ds = mkl(c, 1)|val n = dd(ds.get(0), ds.get(1)) + num(c, 3)|c.add(n)
val ds = mkl(c, 1)|val es = [ds.get(0), ds.get(1)]|c.add(8)
val ds = mkl(c, 1)|val h = H(ds.get(0), ds[1])|c.add(8)
val ds = mkl(c, 1)|val h = shared K(ds.get(0))|c.add(8)
var ds = mkl(c, 1)|ds[0] = ds.get(1)|c.add(8)
var ds = mkl(c, 1)|ds.push(ds.get(0))|c.add(8)
val ds = mkl(c, 1)|var o: D? = null|o = ds.get(1)|c.add(8)
val ds = mkl(c, 1)|for d in ds { c.add(ds.get(0).k + d.k) }|c.add(8)
val ds = mkl(c, 1)|val f = adder(ds.get(1))|c.add(8 + f())
var m: Map[Int, D] = Map()|val ds = mkl(c, 1)|m.put(1, ds.get(1))|c.add(8)
val ds = mkl(c, 1)|val e = ds.get(0).me()|c.add(8)
val ds = mkl(c, 1)|val n = see(ds.get(0)) + see(ds.get(1)) * ds.get(0).k|c.add(n)
val ds = mkl(c, 1)|val q: Channel[D] = Channel[D](2)|q.send(ds.get(1))|c.add(8)
val n = K(D(c, idn(H(D(c, 8), D(c, 9)).e.k))).d.copy().k + num(c, 3)|c.add(n)
K(D(c, idn(H(D(c, 8), D(c, 9)).e.k))).d.copy()|c.add(8)
val n = K(D(c, H(D(c, 8), D(c, 9)).e.n())).d.copy().k + num(c, 3)|c.add(n)
val n = K(H(D(c, 8), D(c, 9)).e).d.copy().k + num(c, 3)|c.add(n)
K(H(D(c, 8), D(c, 9)).e).d.copy()|c.add(8)
val n = K(D(c, idn(D(c, 8).k))).d.copy().k + num(c, 3)|c.add(n)
val n = see(K(H(D(c, 8), D(c, 9)).e).d.copy()) + num(c, 3)|c.add(n)
val n = see(K(mkl(c, 8)[0]).d.copy()) + num(c, 3)|c.add(n)
val n = H(mkl(c, 8)[0], mkl(c, 6)[1]).e.copy().k + num(c, 3)|c.add(n)
H(mkl(c, 8)[0], mkl(c, 6)[1]).e.copy()|c.add(8)
K(pass(mkl(c, 8)[0])).d.copy()|c.add(8)
val d = K(K(mkl(c, 8)[0]).d.copy()).d.copy()|c.add(8)
K(K(mkl(c, 8)[0]).d.copy()).d.copy()|c.add(8)
K(mkl(c, 8)[0]).d.copy()|c.add(8)
val d = K(mkl(c, 8)[0]).d.copy()|c.add(8)
val n = K(mkl(c, 8)[0]).d.copy().k + num(c, 3)|c.add(n)
val n = K(mkl(c, 8)[0]).d.k + num(c, 3)|c.add(n)
val n = see(K(mkl(c, 8)[0]).d) + num(c, 3)|c.add(n)
val d = K(mkl(c, 8)[0])|c.add(8)
val d = H(mkl(c, 8)[0], mkl(c, 6)[1]).e.copy()|c.add(8)
val d = K(D(c, idn(mkl(c, 8)[0].k))).d.copy()|c.add(8)
val d = K(D(c, idn(D(c, 8).k))).d.copy()|c.add(8)
val d = K(D(c, idn(H(D(c, 8), D(c, 9)).e.k))).d.copy()|c.add(8)
val d = K(D(c, H(D(c, 8), D(c, 9)).e.n())).d.copy()|c.add(8)
val d = K(H(D(c, 8), D(c, 9)).e).d.copy()|c.add(8)
val n = XD(c, 1).xs[0].copy().k + num(c, 3)|c.add(n)
val n = C3(H(D(c, 1), D(c, idn(D(c, 5).k))), 4).h.e.copy().k + num(c, 3)|c.add(n)
val n = K(D(c, see(D(c, 5)))).d.copy().k + num(c, 3)|c.add(n)
val n = dd(K(D(c, idn(D(c, 5).k))).d.copy(), K(mkl(c, 7)[1]).d.copy()) + num(c, 3)|c.add(n)
''',
     r'''
val n = mkll(c)[1][0].k + num(c, 3)|c.add(n)
val n = vw(mkll(c)[0]) + num(c, 3)|c.add(n)
val n = mkll(c)[0].copy().len() + num(c, 3)|c.add(n)
val n = mkll(c)[0][0..1].len() + num(c, 3)|c.add(n)
val n = mkl(c, 1)[0..1][0].n() + num(c, 3)|c.add(n)
val n = see(mkl(c, 1)[0..2][1]) + num(c, 3)|c.add(n)
val n = see(mkh(c)[1].e.copy()) + num(c, 3)|c.add(n)
val n = two(c, mkw(c)[1].h.k, num(c, 3))|c.add(n)
val n = see(mkm(c).get(1)[1]) + num(c, 3)|c.add(n)
val n = abs(mkl(c, 1)[1].k) + num(c, 3)|c.add(n)
val n = mkl(c, 1)[1..2].len() + num(c, 3)|c.add(n)
val g = M1.lock()|g.set(mkl(c, 1)[1].k)|c.add(8)
val n = mkll(c)[0].get_unchecked(1).k + num(c, 3)|c.add(n)
val n = mkll(c).get(0).len() + num(c, 3)|c.add(n)
val n = mkll(c).get(0)[1].k + num(c, 3)|c.add(n)
val n = mkl(c, 1).get(1).n() + num(c, 3)|c.add(n)
val n = mkll(c)[0].reduce(0, func(a: Int, d: D) -> Int { return a + d.k }) + num(c, 3)|c.add(n)
val ds = [mkl(c, 1), mkl(c, 3)]|val n = ds.get(1).len() + num(c, 3)|c.add(n)
val ds = [mkl(c, 1), mkl(c, 3)]|val n = ds.get(1)[0].k + num(c, 3)|c.add(n)
val ds = [mkl(c, 1), mkl(c, 3)]|val n = see(ds.get(1)[0]) + num(c, 3)|c.add(n)
val ds: [Sh] = [S1(c, 1), S1(c, 2)]|val n = ds.get(1).id() + num(c, 3)|c.add(n)
val n = pass(mkl(c, 8)[0]).copy().k + num(c, 3)|c.add(n)
val d = pass(mkl(c, 8)[0]).copy()|c.add(8)
val d = mkl(c, 8)[0].me().copy()|c.add(8)
val n = XD(c, 1).xs[idn(D(c, 1).k)].copy().k + num(c, 3)|c.add(n)
XD(c, 1).xs[idn(D(c, 1).k)].copy()|c.add(8)
'''),
]
