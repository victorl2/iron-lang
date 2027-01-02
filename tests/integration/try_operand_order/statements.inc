-- A `try` in an operation through a pointer, in every kind of statement, with
-- an Ok and with an Err (matrix.py puts types.inc before this).
var g = Box[Hold](Hold(3))
var bad = false
func t(n: Int) -> Result[Int, String] {
    if bad { return Result.Err(text(7)) }
    return Result.Ok(n)
}
func let_() -> Result[String, String] {
    val a = g.unwrap().s.plus(try t(1))
    val b = g.unwrap().names[try t(0)]
    val c = g.unwrap().h
    val d = g.unwrap().s.xs[try t(0)..2]
    return Result.Ok("{a} {b} {c.r} {d.len()}")
}
func if_() -> Result[String, String] {
    if g.unwrap().s.plus(try t(1)) > 5 { return Result.Ok("big {g.unwrap().names[try t(1)]}") }
    return Result.Ok("small")
}
func while_() -> Result[String, String] {
    var i = 0
    while i < 3 {
        defer g.unwrap().s.xs.push(i)
        i += g.unwrap().s.xs[try t(0)] + 1
        g.unwrap().names.push(text(try t(i)))
    }
    return Result.Ok("{i} {g.unwrap().names.len()}")
}
func match_() -> Result[String, String] {
    match g.unwrap().ss[try t(0)] {
        Circle(c) -> return Result.Ok("circle")
        else -> return Result.Ok("other")
    }
}
func for_() -> Result[String, String] {
    var n = 0
    for x in g.unwrap().cs[try t(0)].xs { n += x }
    for c in g.unwrap().s.xs[try t(1)..3] { n += c }
    return Result.Ok("{n}")
}
func table() -> Result[String, String] {
    var m = Map[String, Int]()
    m.put(text(1), g.unwrap().s.plus(try t(1)))
    m.put(text(2), g.unwrap().s.xs[try t(1)])
    var l = [text(1)]
    l.push(g.unwrap().names[try t(1)])
    l.insert(0, g.unwrap().name.repeat(try t(1)))
    val xs = [text(3), g.unwrap().names[try t(0)], g.unwrap().names[try t(1)]]
    return Result.Ok("{m.get(text(1))} {m.get(text(2))} {l.len()} {l[2]} {xs[2]}")
}
func assign() -> Result[String, String] {
    var v = text(0)
    v = g.unwrap().names[try t(1)]
    var k = 1
    k += g.unwrap().s.plus(try t(1))
    return Result.Ok("{v} {k}")
}
func lam() -> Result[String, String] {
    val f = func(k: Int) -> Result[Int, String] { return Result.Ok(g.unwrap().s.plus(try t(k))) }
    return Result.Ok("{try f(try t(2))}")
}
func longs() -> Result[String, String] {
    var s = text(5)
    val a = arg_s(g.unwrap().names[zero()], arg_c(g.unwrap().cs[zero()], try t(g.unwrap().s.plus(try t(1)))))
    s = arg_s(s, try t(3))
    return Result.Ok("{a} {s} {g.unwrap().names[try t(0)].len() + g.unwrap().names[try t(1)].len()}")
}
object Lists {
    val ls: [[Int]]
    val cs: [Circle]
    val os: [[Int]?]
    init() {
        self.ls = [[1, 2], [3]]
        self.cs = [Circle(1), Circle(2)]
        self.os = [[1], null]
    }
}
func same(c: Circle) -> Circle { return Circle(c.r) }
func opt(a: [Int]?) -> Int {
    if a != null { return a.len() }
    return 0
}
-- A call that is done before the next `try` runs reads its place as it is.
func done(h: Lists) -> Result[String, String] {
    val a = len(h.ls[try t(0)]) * arg_l(h.ls[try t(1)], 0)
    val b = same(h.cs[try t(0)]).xs[try t(1)]
    val c = arg_c(same(h.cs[try t(1)]), try t(1))
    val d = [arg_c(h.cs[try t(0)], 1), arg_c(h.cs[try t(1)], 1)]
    val e = opt(h.os[try t(0)]) + (try t(1))
    val f = (h.os[try t(1)] == null) == ((try t(1)) == 1)
    return Result.Ok("{a} {b} {c} {d[0]} {d[1]} {e} {f} {arg_c(h.cs[try t(0)], 2)} {try t(4)}")
}
func none() -> Result[Void, String] {
    g.unwrap().s.xs.push(try t(1))
    arg_c(g.unwrap().s, try t(1))
    g.unwrap().cs[try t(0)].write()
    g.unwrap().s.xs.set(try t(0), try t(5))
    g.unwrap().s.xs[0] = zero()
    return Result.Ok()
}
func all() {
    show(let_())
    show(if_())
    show(while_())
    show(match_())
    show(for_())
    show(table())
    show(assign())
    show(lam())
    show(longs())
    show(done(Lists()))
    println("{none().is_ok()}")
}
func main() {
    all()
    bad = true
    all()
    g.unwrap().grow()
    g = Box[Hold](Hold(4))
    println("{g.unwrap().k}")
}
