# Upgrading

<!-- doctest-flags: --borrow-check=on -->

What changed between the last releases that makes a program stop compiling, or behave differently, and what to write instead. Iron is in alpha: a release may break programs, and there are no compatibility spellings.

## How to upgrade

1. Set <!-- unreleased -->`iron = ">= 10.0.0-alpha"`<!-- /unreleased --><!-- released: `iron = ">= 9.0.0-alpha"` --> in `iron.toml`.
2. Run `iron check` and fix what it reports, from the top. The message says what to write.
3. Run `iron test`, then the program: some changes show only at run time.

<!-- unreleased -->
To separate the two kinds of report, run `iron check --borrow-check=off` first: what is left is required on every build.

## To version 10

| You had | Write |
|---|---|
| programs checked only when asked | the borrow checker is on by default: fix the report, or `borrow_check = "off"` in `iron.toml` while you do |
| `doc.get("a")` on a `Json` | `doc.find("a")` |
| a view (`View[T]`, `Bytes`) as the payload of an enum | keep positions or a copy (`E0369`) |
| a closure returned from a method that uses `self` | capture what it needs: `val n = self.n` (`E0271`) |
| `val row = rows.get(i)` on a list of lists | `rows.get(i).copy()` (`E0328`) |
| `xs.view()` of a list of interface values | loop over the list (`E0220`) |

At run time: writing a `NaN` or an infinity as JSON stops the program; test `x.is_finite()`.

```iron
object Counter {
    var n: Int
    init(n: Int) { self.n = n }
    func reader() -> func() -> Int {
        val n = self.n
        return func() -> Int { return n }
    }
}

func main() {
    var c = Counter(4)
    val read = c.reader()
    println("{read()}")
}
```

```output
4
```
<!-- /unreleased -->

## To version 9

| You had | Write |
|---|---|
| `net`, `http`, `websocket`, `json` results with an error field | `match` on a `Result` |
| `s.index_of(t) == -1` | `s.index_of(t) == null` |
| a name `try` | another name: it is a keyword |
| a function with a `var` parameter used as a value | call it by name, or in a lambda (`E0395`) |
| `val x = await t` for a task that returns nothing | `await t` on its own line (`E0388`) |
| a plain `func` type given to an `extern func` | `threadsafe func` (`E0841`) |
| replacing `xs[i]` inside `for x in xs` | `for i in range(xs.len())` (`E0377`) |
| using a field after `if self.f != null` and a call | bind it first: `val f = self.f` (`E0204`) |

New in 9: `try`, and `match` that gives a value.

## The three most common mistakes

<!-- unreleased -->
`get` on a JSON document:

<!-- doctest-expect-error: E0220 -->
```iron
import json

func name(doc: Json) -> Json? { return doc.get("name") }

func main() { println("x") }
```

`self` kept by a closure that outlives the call:

<!-- doctest-expect-error: E0271 -->
```iron
object Counter {
    var n: Int
    init(n: Int) { self.n = n }
    func reader() -> func() -> Int { return func() -> Int { return self.n } }
}

func main() {
    var c = Counter(4)
    println("{c.reader()()}")
}
```

<!-- /unreleased -->
A function with a `var` parameter as a value:

<!-- doctest-expect-error: E0395 -->
```iron
func grow(var xs: [Int]) { xs.push(1) }

func main() {
    val f = grow
    println("x")
}
```

## More

The notes of each release, with every change: `docs/release/` in the repository, or the releases page on GitHub. [Borrow checking](borrow-checking.md) for the reports of the checker.
