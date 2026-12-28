# Generics and interfaces

<!-- doctest-flags: --borrow-check=on -->

One function for many types, and one list of different types. A generic is compiled for each type it is used with; an interface value is decided while the program runs.

## Interfaces

- An interface lists methods. A type has it only by saying `impl Name`; the same methods without `impl` are not enough.
- `object Circle impl Shape, Named { ... }`. A method may have a body in the interface: that is the default.
- `readonly func` in the interface asks for `readonly` (or `pure`) in the object.
- `patch object Circle impl Shape { ... }` adds an interface or methods to a type declared elsewhere. It adds no fields.
- There is no inheritance, no `extends` and no abstract object: use interfaces, and an object inside an object.

```iron
interface Shape {
    readonly func area() -> Float
    readonly func label() -> String { return "area {self.area()}" }
}

object Square impl Shape {
    val side: Float
    readonly func area() -> Float { return self.side * self.side }
}

object Strip impl Shape {
    val length: Float
    readonly func area() -> Float { return self.length }
    readonly func label() -> String { return "strip of {self.length}" }
}

func main() {
    val shapes: [Shape] = [Square(2.0), Strip(5.0)]
    for s in shapes { println(s.label()) }
}
```

```output
area 4
strip of 5
```

## Which object is it

- `if s is Square { ... }`: inside, `s` is a `Square`.
- `match s { Square(q) -> ...  else -> ... }` binds it under a new name. Use `match` for a field or a value that something else may change.

```iron
interface Event { readonly func at() -> Int }

object Click impl Event {
    val x: Int
    readonly func at() -> Int { return 1 }
}

object Key impl Event {
    val name: String
    readonly func at() -> Int { return 2 }
}

func show(e: Event) -> String {
    return match e {
        Click(c) -> "click {c.x}"
        Key(k) -> "key {k.name}"
    }
}

func main() {
    println("{show(Click(4))}, {show(Key("esc"))}")
}
```

```output
click 4, key esc
```

## An interface value has one owner

- It is never copied by itself: `val b = a`, storing it, or returning a parameter is `E0328`. Write `a.copy()`.
- A fresh object moves in: `shapes.push(Square(1.0))`. A parameter, a method call and a `for` loop only lend it.
- An `init` that keeps one writes `self.shape = shape.copy()`. To share one, use `shared Shape`.

## Generics

- `func largest[T: Ranked](xs: [T]) -> T`, `object Stack[T]`, `enum Tree[T]`. A parameter takes at most one constraint, an interface.
- Types are found from the arguments (`Pair(1, "a")`) or from the type expected; otherwise write them: `Stack[Int]()`.
- Without a constraint a `T` can be stored, passed and copied, not compared or printed. There is no `where`, no `<T>` and no `::<T>`.
- Generic code that keeps a parameter writes `v.copy()`, which works for every type that has a copy.

```iron
object Stack[T] {
    var items: [T]
    init() { self.items = [] }
    func push(v: T) { self.items.push(v.copy()) }
    func pop() -> T? {
        if self.items.len() == 0 { return null }
        return self.items.pop()
    }
}

func map_all[T, U](xs: [T], f: func(T) -> U) -> [U] {
    var out: [U] = []
    for x in xs { out.push(f(x)) }
    return out
}

func main() {
    var s = Stack[Int]()
    s.push(4)
    s.push(5)
    val top = s.pop()
    if top != null { println("{top} {map_all([1, 2], func(n: Int) -> String { return "<{n}>" }).len()}") }
}
```

```output
5 2
```

## A constraint

`Self` in an interface is the type that implements it. A method that takes `Self`, and a `static func`, are called through a type parameter, not through an interface value (`E0354`).

```iron
interface Ranked {
    readonly func above(other: Self) -> Bool
}

object Score impl Ranked {
    val n: Int
    readonly func above(other: Score) -> Bool { return self.n > other.n }
}

func best[T: Ranked](xs: [T]) -> T {
    var at = 0
    for i in range(xs.len()) {
        if xs[i].above(xs[at]) { at = i }
    }
    return xs[at].copy()
}

func main() {
    println("{best([Score(3), Score(9), Score(4)]).n}")
}
```

```output
9
```

A plain `Int` or `String` does not have your interface, and only `Hashable` is satisfied by the built-in types. For numbers, pass the comparison as a function: `func best[T](xs: [T], above: func(T, T) -> Bool) -> T`.

## Function values

- `func(Int) -> Bool` is a type for a field, a parameter or an element. The name of a function is a value: `xs.map(double)`.
- A lambda sees the names around it. A `var` it uses is shared with it, so a counter works; a list only when the lambda is passed directly to a call. To keep a list in a stored lambda, use `shared [T]`.

```iron
func counter() -> func() -> Int {
    var n = 0
    return func() -> Int {
        n += 1
        return n
    }
}

func main() {
    val next = counter()
    val _ = next()
    println("{next()}")
}
```

```output
2
```

## The three most common mistakes

Methods without `impl`: write `object Dog impl Animal`.

<!-- doctest-expect-error: E0217 -->
```iron
interface Animal { readonly func name() -> String }

object Dog {
    readonly func name() -> String { return "dog" }
}

func show(a: Animal) { println(a.name()) }

func main() { show(Dog()) }
```

An interface value stored without a copy: `self.shape = shape.copy()`.

<!-- doctest-expect-error: E0328 -->
```iron
interface Shape { readonly func area() -> Int }

object Box1 impl Shape {
    readonly func area() -> Int { return 1 }
}

object Frame {
    val shape: Shape
    init(shape: Shape) { self.shape = shape }
}

func main() { println("{Frame(Box1()).shape.area()}") }
```

A missing or differently declared method: the message names it.

<!-- doctest-expect-error: E0205 -->
```iron
interface Animal { readonly func name() -> String }

object Dog impl Animal { }

func main() { println(Dog().name()) }
```

## More

In the [manual](../language_definition.md): 2.8 for generics, 3.7 for closures, 3.9 for `is`, 4.7 for `match`, 5.4 for `patch object`, 5.5 for interfaces.
