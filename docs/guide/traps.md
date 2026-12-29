# Traps

<!-- doctest-flags: --borrow-check=on -->

What people and language models write from habit, what Iron wants instead, and what compiles but does something else than expected. Read it after `language`, before writing a first program.

## Write this, not that

The first three rows are the mistakes of the last evaluation of these cards; the others are habits from other languages.

| You may write | Write this in Iron | The diagnostic you get |
|---|---|---|
| `return Result.Ok(xs)` with a local list | `return Result.Ok(xs.take())` | `E0328` |
| `guard.set(counts)`, `rows.push(row)`, `Holder(xs)` | `guard.set(counts.take())`, or `.copy()` to keep yours | `E0328` |
| `Result.Ok(_) -> return` above another arm | `Result.Ok(_) -> { return }` | `E0102` |
| `let x = 1`, `const MAX = 3` | `val x = 1`, `var x = 1` | `E0200`, `E0101` |
| `fn`, `struct`, `class`, `impl P { }` | `func`, `object P { ... }` with the methods inside | `E0200`, `E0101` |
| `a && b`, `!a` | `a and b`, `not a` | `E0002` |
| `x++` | `x += 1` | `E0102` |
| `val n = if a { 1 } else { 2 }`, `a ? 1 : 2` | `var n = 2`, then `if a { n = 1 }` | `E0102` |
| `else if` | `elif` | `E0101` |
| `range(1, 10)`, `0..10` | `for i in range(9) { val k = i + 1 }` | `E0216`, `E0101` |
| `for i, x in xs` | `for i in range(xs.len())` | `E0101` |
| `xs.append(x)`, `xs.is_empty()`, `xs.length` | `xs.push(x)`, `xs.len() == 0` | `E0220`, `E0219` |
| `"n: " + n`, `String(n)`, `"{x:.2f}"` | `"n: {n}"`, `"{x.to_fixed(2)}"` | `E0202`, `E0218`, `E0101` |
| `println("a", n)` | `println("a {n}")` | `E0216` |
| `Int("3")` | `"3".to_int()`, a `Result` | `E0310` |
| `x as Int` | `Int(x)` | `E0101` |
| `f()?`, `r.unwrap()`, `throw e` | `try f()`, `r.expect("why")`, `return Result.Err(e)` | `E0102`, `E0220`, `E0200` |
| `x ?? 0`, `x?.name`, `None`, `nil` | `if x != null { ... }`, `null` | `E0102`, `E0200` |
| `match text { "a" -> ... }`, `match flag { true -> ... }` | `if` and `elif` | `E0323` |
| `{"a": 1}` as a map | `var m = Map[String, Int]()`, then `m.put("a", 1)` | `E0102` |
| `P { x: 1 }`, `new P(1)`, `P(x: 1)` | `P(1)` | `E0102`, `E0200`, `E0101` |
| `a == b` on objects | compare the fields | `E0202` |
| `this.x`, or a bare `x` in a method | `self.x` | `E0200` |
| `var n: Int = 0` in an object | `var n: Int` and `init() { self.n = 0 }` | `E0262` |
| `(x) => x + 1` | `func(x) -> Int { return x + 1 }` | `E0104` |
| `List<Int>` | `[Int]`; type arguments stand in `[ ]` | `E0104` |
| `&x` | `x`: a parameter is lent; `var p: T` when the function changes it | `E0102` |
| `'a'`, `1_000`, `1e3` | `"a"`, `1000`, `1000.0` | `E0002`, `E0003` |

## The right forms in one program

```iron
import math

enum Order { Buy(Int), Cancel }

object Totals {
    var bought: Int
    init() { self.bought = 0 }
    func add(n: Int) { self.bought += n }
}

func evens(limit: Int) -> Result[[Int], String] {
    if limit < 0 { return Result.Err("negative limit") }
    var out: [Int] = []
    for i in range(limit) {
        if i % 2 == 0 and i != 0 { out.push(i) }
    }
    return Result.Ok(out.take())
}

func apply(order: Order, var totals: Totals) {
    match order {
        Order.Cancel -> { return }
        Order.Buy(n) -> totals.add(n)
    }
}

func run() -> Result[Void, String] {
    var totals = Totals()
    val sizes = try evens(7)
    for n in sizes { apply(Order.Buy(n), totals) }
    apply(Order.Cancel, totals)

    var word = "small"
    if totals.bought > 10 { word = "large" }
    println("{totals.bought} is {word}, pi is {Math.PI.to_fixed(2)}")
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> println("done")
        Result.Err(e) -> println(e)
    }
}
```

```output
12 is large, pi is 3.14
done
```

## What compiles and surprises

- A line that begins with `-`, `(` or `[` continues the line above it.
- `/` on integers truncates toward zero, and `%` takes the sign of the left side.
- Integer arithmetic wraps around at the end of the range, without a stop.
- A `Float` with a whole value prints without a point: `"{2.0}"` is `2`.
- `s.len()` counts characters; `s.byte_len()` counts bytes, and C sees bytes.
- `xs[i]` out of range, `pop` of an empty list and `m.get(k)` of an absent key stop the program. A negative index is out of range.
- `xs[a..b]` is a new list, not a window into the old one.

```iron
func main() {
    val a = 5
    val b = a
    - 3
    println("{b} {-7 / 2} {-7 % 3} {2.0} {"née".len()} {"née".byte_len()}")
}
```

```output
2 -3 -1 2 3 4
```

## The three most common mistakes

These are the ones the evaluation found. A local list inside a returned value:

<!-- doctest-expect-error: E0328 -->
```iron
func load() -> Result[[Int], String] {
    var xs = [1, 2]
    return Result.Ok(xs)
}

func main() { println("{load().is_ok()}") }
```

A map given back to its `Mutex`:

<!-- doctest-expect-error: E0328 -->
```iron
func count(m: Mutex[Map[String, Int]], key: String) {
    val g = m.lock()
    var counts = g.get()
    counts.put(key, counts.get_or(key, 0) + 1)
    g.set(counts)
}

func main() { count(Mutex(Map[String, Int]()), "a") }
```

A bare `return` above another arm:

<!-- doctest-expect-error: E0102 -->
```iron
func report(r: Result[Int, String]) {
    match r {
        Result.Ok(_) -> return
        Result.Err(e) -> println(e)
    }
}

func main() { report(Result.Err("no")) }
```

## More

Every diagnostic has a page with its meaning, a program and the fix, `docs/diagnostics/<CODE>.md` in the repository. The [manual](../language_definition.md) has the rules: 1.6 for line breaks, 3 for operators, 6.7 for copies and moves.
