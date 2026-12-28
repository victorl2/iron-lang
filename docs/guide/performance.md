# Performance

<!-- doctest-flags: --borrow-check=on -->

What costs time in Iron and what does not, and how to measure. Write the plain loop first: it is usually the fast form.

## Build for speed

- `iron build --release`. The default build is for the edit loop.
- Measure the release build, with work the compiler cannot remove: use the result, or give it to `Hint.black_box` (`import hint`, takes an `Int`).

```iron
import time

func work(n: Int) -> Int {
    var sum = 0
    for i in range(n) { sum += i % 7 }
    return sum
}

func main() {
    val start = Time.now_ns()
    val sum = work(100000)
    val spent = Time.now_ns() - start
    println("{sum} {spent > 0}")
}
```

```output
299995 true
```

## What is free, what is not

| Costs nothing | Costs |
|---|---|
| passing a list, a map or an object to a function | `copy()` of a list or a map: every element |
| `take()`, `return` of a local | a slice `xs[a..b]`: a new list |
| a method call on a known type, a generic | a call through an interface value or a function value |
| copying a small object or a `String` | `shared`: a count changed for each new handle |
| `for x in xs` | `xs[i]`: a bounds check, often removed in a loop |

## Rules of thumb

- **Do not copy to be safe.** Parameters are lent. Write `.copy()` where the compiler asks for it, and `take()` when the old name is not needed again.
- **Read a part without a slice.** Pass a `View[T]`: `sum(xs.view().slice(a, b))` copies nothing.
- **Build text with `StringBuilder`,** not with `s = s + part` in a loop, which copies the text every time.
- **Allocate once.** `xs.clear()` keeps the storage: reuse one list inside a loop. `fill(n, 0)` makes a list of the final size.
- **Keep numbers in lists of numbers.** A list of objects is stored in one block, without pointers; a list of `shared` objects or of interface values is not.

```iron
func total(xs: View[Float]) -> Float {
    var sum = 0.0
    for x in xs { sum += x }
    return sum
}

func main() {
    val prices = fill(1000, 0.5)
    var line = StringBuilder.with_capacity(64)
    for start in range(3) {
        line.clear()
        line.push_str("window ")
        line.push_int(start)
        println("{total(prices.view().slice(start * 10, start * 10 + 4))}")
    }
    println(line.finish())
}
```

```output
2
2
2
window 2
```

## Columns

A loop that reads one or two fields of many objects runs faster over columns. The type says so, and nothing else in the program changes.

```iron
object Tick {
    val price: Float
    val size: Int
    val venue: Int
}

func main() {
    var ticks: [Tick, layout: soa] = []
    for i in range(1000) { ticks.push(Tick(Float(i), i, 1)) }
    var sum = 0.0
    for i in range(ticks.len()) { sum += ticks[i].price }
    println("{sum}")
}
```

```output
499500
```

## Chains

`xs.map(f).filter(g).sum()` becomes one loop without lists in between when the functions only compute (no printing, no strings, no list access). `iron build --warn-fusion-break` says which rule stopped a chain.

## Several processors

`for i in range(n) parallel { out[i] = ... }` for equal, independent pieces; `spawn` for a few long ones. See [concurrency](concurrency.md). Give each iteration enough work: a lock taken in every one undoes the gain.

## Vectors

`Simd[T, N]` works on `N` numbers at once, without an import. The [SIMD guide](../simd.md) has the operations.

```iron
func count_byte(input: Bytes, wanted: UInt8) -> Int {
    val same = Simd[UInt8, 32].splat(wanted)
    var count = 0
    var i = 0
    while i < input.len() {
        val block = Simd[UInt8, 32].load_or(input, i, 0)
        count += (block == same).count()
        i += 32
    }
    return count
}

func main() { println("{count_byte("a,b,c,d", 44)}") }
```

```output
3
```

## Finding out

| Command | Shows |
|---|---|
| `iron build --report-bounds-checks` | the checks left in the program, by line |
| `iron build --warn-fusion-break` | chains that stay several loops |
| `iron build --emit-c` | the C code, in `.iron-build/` |

`//iron:inline` and `//iron:cold` above a function are hints for the C compiler. Use them after a measurement, not before.

## The three most common mistakes

A view kept in an object: keep positions, or a copy.

<!-- doctest-expect-error: E0369 -->
```iron
object Window { val part: View[Int] }

func main() { println("x") }
```

A list changed while a view of it is in use: take the view again after the change.

<!-- doctest-expect-error: E0370 -->
```iron
func main() {
    var xs = [1, 2, 3]
    val v = xs.view()
    xs.push(4)
    println("{v.len()}")
}
```

A sum shared by the iterations of a parallel loop: write one element per iteration and add them after.

<!-- doctest-expect-error: E0208 -->
```iron
func main() {
    var sum = 0
    for i in range(100) parallel { sum += i }
    println("{sum}")
}
```

## More

In the [manual](../language_definition.md): 2.3 for `layout: soa` and views, 9.3.2 for chains, 7.4 for parallel loops, 10.4 for the flags.
