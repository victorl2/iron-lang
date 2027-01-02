-- What each operand prints when it is evaluated, around a `try`: in the order
-- it is written, and nothing after the `try` that fails.
var bad = 0
var trace = ""
func t(n: Int, v: Int) -> Result[Int, String] {
    trace += "{n} "
    if n == bad { return Result.Err("e{n}") }
    return Result.Ok(v)
}
func p(n: Int, v: Int) -> Int {
    trace += "{n} "
    return v
}
func cat(a: String, n: Int) -> String { return "{a}/{n}" }
func cat3(m: Int, a: String, n: Int) -> String { return "{m}/{a}/{n}" }
object N {
    var names: [String]
    var rows: [[Int]]
    init() {
        self.names = ["a", "b"]
        self.rows = [[1, 2], [3, 4]]
    }
}
var h = N()
var g = Box[N](N())
func rename(n: Int) -> Int {
    h.names = ["c", "d"]
    return p(n, 1)
}
func c1() -> Result[String, String] { return Result.Ok(cat(cat(h.names[try t(1, 0)], p(2, 1)), try t(3, 1))) }
func c2() -> Result[String, String] { return Result.Ok(cat(cat3(try t(1, 0), h.names[p(2, 0)], p(3, 7)), try t(4, 1))) }
func c3() -> Result[String, String] { return Result.Ok("{cat(h.names[try t(1, 0)], p(2, 1))} {try t(3, 1)}") }
func c4() -> Result[String, String] {
    val l = [cat(h.names[try t(1, 0)], p(2, 1)), cat(h.names[try t(3, 1)], p(4, 1))]
    return Result.Ok("{l[0]} {l[1]}")
}
func c5() -> Result[String, String] { return Result.Ok(cat(cat(g.unwrap().names[try t(1, 0)], p(2, 1)), try t(3, 1))) }
func c6() -> Result[String, String] {
    g.unwrap().rows[try t(1, 0)].set(try t(2, 0), 5)
    return Result.Ok("{g.unwrap().rows[0][0]}")
}
func c7() -> Result[String, String] {
    g.unwrap().rows[try t(1, 1)].set(p(2, 0), p(3, 6))
    return Result.Ok("{g.unwrap().rows[1][0]}")
}
func c8() -> Result[String, String] {
    g.unwrap().rows[p(1, 1)].set(p(2, 1), try t(3, 7))
    return Result.Ok("{g.unwrap().rows[1][1]}")
}
func c9() -> Result[String, String] { return Result.Ok(cat(cat(h.names[try t(1, 0)], rename(2)), try t(3, 1))) }
func c10() -> Result[String, String] { return Result.Ok(cat(g.unwrap().names[p(1, 1)], (try t(2, 1)) + p(3, 1))) }
func line(name: String, r: Result[String, String]) {
    match r {
        Result.Ok(v) -> println("{name} {bad}: {trace}Ok {v}")
        Result.Err(e) -> println("{name} {bad}: {trace}Err {e}")
    }
    trace = ""
    h = N()
}
func main() {
    for i in range(5) {
        bad = i
        line("c1", c1())
        line("c2", c2())
        line("c3", c3())
        line("c4", c4())
        line("c5", c5())
        line("c6", c6())
        line("c7", c7())
        line("c8", c8())
        line("c10", c10())
    }
    bad = 1
    line("c9", c9())
}
