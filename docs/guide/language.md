# The language on one page

<!-- doctest-flags: --borrow-check=on -->

Syntax, types and statements of Iron: enough to read any program and to write a small one. Read this card first.

## A program

- A file ends in `.iron`. Run one with `iron run hello.iron`. A program has one `func main()`; `func main(args: [String])` receives the command line.
- There are no semicolons, and a line break ends nothing: a line that begins with an operator, `(`, `[` or `.` continues the one above it. Lists and calls may run over several lines. Braces are required.
- A `return` without a value is the last statement of its block. As a match arm it is written `{ return }`: the arm below would be read as its value.
- Comments start with `//`. There are no block comments.
- `println` and `print` take exactly one `String`. Put values in with `"{expression}"`; write a literal brace as `\{`.

```iron
func greet(name: String, times: Int) -> String {
    return "hello {name}, {times * 2} times"
}

func main() {
    println(greet("Ana", 2))
    println("a literal brace: \{ and a quote inside: {greet("Bo", 1)}")
}
```

```output
hello Ana, 4 times
a literal brace: { and a quote inside: hello Bo, 2 times
```

## Bindings and types

- `val` cannot change; `var` can. The type is inferred, or written after the name: `val x: Float = 2.5`.
- A `val` object is constant all the way: writing one of its fields, or calling a method that changes it, needs `var`.
- Types: `Int` (64 bits), `Int8` to `Int64`, `UInt`, `UInt8` to `UInt64`, `Float` (64 bits), `Float32`, `Bool`, `String`.
- Nothing converts by itself. Convert by name: `Float(n)`, `Int(x)` (truncates), `n.to_string()`. An integer that may not fit a narrower type: `n.to_int32()` is a `Result`, `n.to_int32_or(0)` has a fallback.
- Integer arithmetic wraps<!-- unreleased --> (a build with `--debug` or `--check-overflow` stops the program there; `a.wrapping_mul(b)` always wraps)<!-- /unreleased -->, `/` on integers truncates, and an integer division by zero stops the program.
- Logic is `and`, `or`, `not`. Bits are `& | ^ ~ << >>`.
- `x += 1` exists; `x++` does not.

```iron
func main() {
    val total = 7
    val count = 2
    var mean = Float(total) / Float(count)
    mean += 1.0
    println("{total / count} {mean} {total > 3 and not (count == 3)}")
    println("{300.to_uint8_or(255)} {0xFF & 0b1010}")
}
```

```output
3 4.5 true
255 10
```

## Functions

- `func name(a: T, b: U) -> R`. Without `->` it returns nothing. Every path must return a value when there is a `->`.
- Arguments are positional. There are no default arguments, no named arguments and no overloading.
- A parameter cannot be changed. `var p: T` lets the function change the caller's variable, which must be a `var`; the call looks the same.
- Return several values as a tuple and take them apart with `val (a, b) = f()`. A tuple has no `.0`.
- A lambda is `func(x: Int) -> Int { return x * 2 }`. A function type always states its result: `func(Int) -> Int`, `func() -> Void`.

```iron
func divide(a: Int, b: Int) -> (Int, Int) {
    return (a / b, a % b)
}

func add_all(var into: [Int], more: [Int]) {
    for x in more { into.push(x) }
}

func apply(f: func(Int) -> Int, x: Int) -> Int {
    return f(x)
}

func main() {
    val (q, r) = divide(17, 5)
    var xs = [1]
    add_all(xs, [2, 3])
    println("{q} {r} {xs.len()} {apply(func(x) { return x * 2 }, 21)}")
}
```

```output
3 2 3 42
```

## Control flow

- `if` / `elif` / `else`, `while`, `for`, `break`, `continue`. A condition is a `Bool`; no parentheses are needed.
- `for x in xs` over a list, a string or a set; `for (k, v) in m` over a map; `for i in range(n)` for `0` to `n - 1`. `range` takes one argument.
- `match` takes an enum, an integer or an interface value (not a `String`). Arms are `pattern -> statement` or `pattern -> { ... }`; every case must be covered, or there is an `else` arm.
- `match` gives a value where a value is expected. `if` does not: there is no ternary form.
- `defer statement` runs when the block ends.

```iron
func size(n: Int) -> String {
    return match n {
        0 -> "none"
        1 -> "one"
        else -> "many"
    }
}

func main() {
    var sum = 0
    for i in range(5) {
        if i == 3 { continue }
        sum += i
    }
    var sign = "+"
    if sum < 0 { sign = "-" }
    println("{sign}{sum} {size(0)} {size(sum)}")
}
```

```output
+7 none many
```

## Objects

- `object` has fields (`val` or `var`, always with a type, never with a default) and methods. A method uses `self.field`; the bare name of a field is not in scope.
- With only `val` fields the constructor takes them in order: `Point(1, 2)`. With a `var` field you write an `init`, which assigns every field; an object with only `val` fields may have one too.
- `init name(...)` is a second constructor, `Type.name(...)`. `static func` belongs to the type.
- `func` may change `self` and needs a `var` receiver. `readonly func` may not change it and does no I/O. `pure func` also reads no global `var`.
- An object prints in a string when it has `readonly func to_string() -> String`. Objects have no `==`.

```iron
object Account {
    val owner: String
    var cents: Int

    init(owner: String) {
        self.owner = owner
        self.cents = 0
    }

    func deposit(cents: Int) {
        self.cents += cents
    }

    readonly func to_string() -> String {
        return "{self.owner}: {self.cents}"
    }
}

func main() {
    var a = Account("Ana")
    a.deposit(250)
    println("{a}")
}
```

```output
Ana: 250
```

## Enums, absence and lists

- A variant may carry values: `Rect(Float, Float)`. Build and match it with the name of the enum: `Shape.Rect(2.0, 3.0)`.
- `T?` is a `T` or `null`. Test it before use: inside `if x != null { ... }`, `x` is a `T`.
- `[T]` is a list: `[1, 2]`, `xs[i]`, `xs.push(v)`, `xs.len()`. An empty one needs a type: `var xs: [Int] = []`.

```iron
enum Shape {
    Dot,
    Rect(Float, Float),
}

func area(s: Shape) -> Float? {
    match s {
        Shape.Dot -> return null
        Shape.Rect(w, h) -> return w * h
    }
}

func main() {
    val a = area(Shape.Rect(2.0, 3.0))
    if a != null { println("area {a + 1.0}") }
    if area(Shape.Dot) == null { println("a dot has no area") }
}
```

```output
area 7
a dot has no area
```

## The three most common mistakes

Changing a `val`: declare it `var`.

<!-- doctest-expect-error: E0203 -->
```iron
func main() {
    val n = 1
    n = 2
    println("{n}")
}
```

Mixing number types: write `Float(n) * 1.5`.

<!-- doctest-expect-error: E0222 -->
```iron
func main() {
    val n = 3
    println("{n * 1.5}")
}
```

Printing something that is not a string: write `println("{n}")`.

<!-- doctest-expect-error: E0217 -->
```iron
func main() {
    val n = 3
    println(n)
}
```

## More

Next: [values and copies](values-and-copies.md), [failure](failure.md), [collections](collections.md), [traps](traps.md). In the [manual](../language_definition.md): sections 1 to 5, and the grammar in section 13.
