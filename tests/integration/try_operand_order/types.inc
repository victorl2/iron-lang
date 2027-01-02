interface Shape {
    readonly func plus(n: Int) -> Int
    readonly func with_list(l: [Int], n: Int) -> Int
    func more(n: Int) -> Int
    func write()
}
object Circle impl Shape {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [0, r, r]
    }
    readonly func plus(n: Int) -> Int { return self.r * 1000 + self.xs[1] + n }
    readonly func with_list(l: [Int], n: Int) -> Int { return self.xs[1] + l.len() + n }
    readonly func two(n: Int, m: Int) -> Int { return self.xs[1] * m + n }
    readonly func both(b: Bool) -> Bool { return b and self.xs[1] == 3 }
    func more(n: Int) -> Int {
        for i in range(40) { self.xs.push(i) }
        return self.xs.len() + n
    }
    func pushed(n: Int) -> Int {
        self.xs.push(n)
        return self.xs.len()
    }
    func write() {
        self.r = 9
        self.xs[1] = 70
    }
}
object Dot impl Shape {
    readonly func plus(n: Int) -> Int { return n }
    readonly func with_list(l: [Int], n: Int) -> Int { return n }
    func more(n: Int) -> Int { return n }
    func write() {}
}
object Dropped {
    var t: String
    init(r: Int) { self.t = text(r) }
    readonly func plus(n: Int) -> Int { return self.t.len() + n }
    drop { dropped += 1 }
}
nocopy object Once {
    var t: String
    init(r: Int) { self.t = text(r) }
    readonly func plus(n: Int) -> Int { return self.t.len() + n }
    drop { dropped += 1 }
}
object Inner {
    var s: Circle
    init(r: Int) { self.s = Circle(r) }
}
object Hold {
    var k: Int
    var s: Circle
    var i: Shape
    var o: Circle?
    var d: Dropped
    var n: Once
    var h: shared Circle
    var hh: shared Inner
    var name: String
    var names: [String]
    var cs: [Circle]
    var ss: [Shape]
    var fx: [Circle; 2]
    var m: Map[Int, Int]
    var f: func(Int) -> Int
    init(r: Int) {
        self.k = r
        self.s = Circle(r)
        self.i = Circle(r)
        self.o = Circle(r)
        self.d = Dropped(r)
        self.n = Once(r)
        self.h = shared Circle(r)
        self.hh = shared Inner(r)
        self.name = text(r)
        self.names = [text(r), text(r + 1)]
        self.cs = [Circle(r)]
        self.ss = [Circle(r)]
        self.fx = [Circle(r), Circle(r + 1)]
        self.m = Map[Int, Int]()
        self.m.put(1, r)
        self.f = adder(r)
    }
    readonly func plus(n: Int) -> Int { return self.s.plus(n) + self.name.len() }
    func at() -> *Circle { return self.s }
    readonly func opt_plus(n: Int) -> Int {
        if self.o != null { return self.o.plus(n) }
        return n
    }
    readonly func arg(c: Circle, n: Int) -> Int { return self.s.plus(n) + c.plus(n) }
    func add(n: Int) -> Int {
        self.k += n + 1
        self.s.xs.push(n)
        return self.k + self.s.xs.len()
    }
    func grow() {
        for i in range(40) {
            self.s.xs.push(i)
            self.names.push(text(i))
            self.cs.push(Circle(i))
            self.ss.push(Circle(i))
            self.m.put(i + 10, i)
        }
        self.i.more(1)
        self.h.more(1)
        self.cs[0].more(1)
    }
    func write() {
        self.k = 9
        self.s.write()
        self.i.write()
        self.h = shared Circle(9)
        self.hh = shared Inner(9)
        self.o = null
        self.name = text(99)
        self.names[0] = text(98)
        self.f = adder(100)
        self.d = Dropped(1000)
        self.cs[0].write()
    }
}
object Pair {
    val a: String
    val n: Int
    readonly func show() -> String { return "{self.a} {self.n}" }
}
object Keeper {
    readonly func arg(c: Circle, n: Int) -> Int { return c.plus(n) }
}
var dropped = 0
val K = Keeper()
func text(n: Int) -> String { return "a text that is long enough {n}" }
func adder(n: Int) -> func(Int) -> Int {
    val t = text(n)
    return func(m: Int) -> Int { return m + n + t.len() }
}
func one() -> Int { return 1 }
func zero() -> Int { return 0 }
func now(n: Int) -> Int { return n }
func add(a: Int, b: Int) -> Int { return a * 10 + b }
func arg_c(c: Circle, n: Int) -> Int { return c.plus(n) }
func arg_cc(c: Circle, d: Circle, n: Int) -> Int { return c.plus(n) + d.plus(n) }
func arg_cn(c: Circle, n: Int, m: Int) -> Int { return c.plus(n) + m }
func arg_nc(m: Int, c: Circle, n: Int) -> Int { return c.plus(n) + m }
func arg_i(c: Shape, n: Int) -> Int { return c.plus(n) }
func arg_n(c: Once, n: Int) -> Int { return c.plus(n) }
func arg_d(c: Dropped, n: Int) -> Int { return c.plus(n) }
func arg_h(c: shared Circle, n: Int) -> Int { return c.plus(n) }
func arg_l(xs: [Int], n: Int) -> Int { return xs.len() * 10 + n }
func arg_s(s: String, n: Int) -> String { return "{s} {n}" }
//iron:noborrow
func arg_p(p: *unchecked Hold, n: Int) -> Int { return p.k + p.s.xs[1] + n }
func arg_f(f: func(Int) -> Int, n: Int) -> Int { return f(n) }
func bump(var k: Int, n: Int) -> Int {
    k += n + 1
    return k
}
func grown(var xs: [Int], n: Int) -> Int {
    xs.push(n)
    return xs.len()
}
val fv = arg_c
func show(r: Result[String, String]) {
    match r {
        Result.Ok(v) -> println("Ok {v}")
        Result.Err(e) -> println("Err {e}")
    }
}
