# Values, copies and owners

<!-- doctest-flags: --borrow-check=on -->

Who owns a value, when it is copied, moved, shared and destroyed. Read this when the compiler says `E0328`, `E0286` or `E0337`, or when two parts of a program must see the same object.

## What an assignment does

| Value | `val b = a` |
|---|---|
| number, `Bool`, `String`, enum, object of these | copies: changing one never changes the other |
| list, map, set, interface value, an object that holds one | error `E0328`: write `a.copy()` or `a.take()` |
| `nocopy object`, `Mutex`, `Channel` | error `E0286`: it has one owner |
| `shared T` | another handle to the same object |

There is no garbage collector and nothing to free: a value is destroyed at the end of its block, in reverse order of declaration.

```iron
object Point {
    var x: Int
    init(x: Int) { self.x = x }
}

func main() {
    var a = Point(1)
    var b = a
    b.x = 9
    println("{a.x} {b.x}")
}
```

```output
1 9
```

## Copy or move, always written

- `x.copy()` makes a second, independent value. `x.take()` moves it: a list, map or set is left empty; any other local cannot be used until it is assigned again (`E0337`).
- A fresh value (a literal, a constructor, the result of a call) moves by itself: `self.items = [1, 2]`, `return make()`.
- `return xs` of a local moves it out. Anywhere else the move is written, also inside a returned value: `return Result.Ok(xs.take())`, `Holder(xs.take())`, `rows.push(xs.take())`. `take()` needs a `var`.
- Returning a parameter needs `xs.copy()`.

```iron
object Basket {
    var items: [String]
    init(items: [String]) {
        self.items = items.copy()
    }
}

func numbers() -> [Int] {
    var out: [Int] = []
    for i in range(3) { out.push(i) }
    return out
}

func main() {
    var names = ["pear", "fig"]
    val kept = Basket(names)
    val moved = names.take()
    println("{kept.items.len()} {moved.len()} {names.len()} {numbers().len()}")
}
```

```output
2 2 0 3
```

## A parameter is lent

- Passing a value to a function never copies it. The function reads it, and may change it only through a `var` parameter.
- A function that keeps an argument writes the copy (`self.items = items.copy()`). The compiler removes that copy when the caller does not use the value again.
- To change an element of a list, change it in place: `xs[i].n += 1`. `val e = xs[i]` is a copy of an object.

## `shared`: several owners of one object

- `shared T(...)` makes a counted handle. Copies of the handle reach the same object; it is destroyed with the last one. Fields can be written through any handle, a `val` one too.
- The parameter and field type is `shared T`. A handle is never null; `shared T?` may be.
- `weak T` does not keep the object alive. `h.weak()` makes one; `w.shared()` gives a `shared T?`. Use it for a link back to a parent: two `shared` objects that point at each other are never destroyed.
- `shared [T]` is a list that several places share.

```iron
object Node {
    val name: String
    var parent: weak Node
    var children: [shared Node]
    init(name: String) {
        self.name = name
        self.parent = weak null
        self.children = []
    }
}

func attach(parent: shared Node, child: shared Node) {
    child.parent = parent.weak()
    parent.children.push(child)
}

func main() {
    val root = shared Node("root")
    val leaf = shared Node("leaf")
    attach(root, leaf)
    val up = leaf.parent.shared()
    if up != null { println("{leaf.name} is under {up.name}, {root.children.len()} child") }
}
```

```output
leaf is under root, 1 child
```

## `drop`, and a value that is never copied

- A `drop { ... }` block runs once, when the value is destroyed. Give it to an object that must release something, and declare that object `nocopy`, so that it runs for one owner only.
- A `nocopy` value is lent to calls. To keep one in two places, make it `shared` from the start: `shared Session(1)`.

```iron
nocopy object Session {
    val id: Int
    drop { println("close {self.id}") }
}

func use(s: Session) { println("use {s.id}") }

func main() {
    val first = Session(1)
    {
        val second = Session(2)
        use(second)
    }
    use(first)
}
```

```output
use 2
close 2
use 1
close 1
```

## `heap`

`heap T(...)` puts one value on the heap and you release it: `defer free p` right after it. It cannot leave its function (`E0207`). You rarely need it: lists, strings and maps already keep their contents on the heap, and `shared` is what outlives a function.

## A pointer is a short loan

- `*T` is a checked, read-only pointer. There is no `&`: where a `*T` is expected, a variable gives its address by itself.
- Use one only as a parameter. To let a function change something, use `var p: T`; to keep a reference, use `shared T`.

## The three most common mistakes

A list assigned to a second name: write `a.copy()`.

<!-- doctest-expect-error: E0328 -->
```iron
func main() {
    val a = [1, 2]
    val b = a
    println("{b.len()}")
}
```

A `nocopy` value given a second owner: move it (`first.take()`), lend it, or make it `shared`.

<!-- doctest-expect-error: E0286 -->
```iron
nocopy object Session {
    val id: Int
}

func main() {
    val first = Session(1)
    val second = first
    println("{second.id}")
}
```

A value used after it moved: use the new owner, or copy instead.

<!-- doctest-expect-error: E0337 -->
```iron
nocopy object Session {
    val id: Int
}

func main() {
    val first = Session(1)
    val second = first.take()
    println("{second.id} {first.id}")
}
```

## More

[Borrow checking](borrow-checking.md) for changes made while something is lent, [concurrency](concurrency.md) for sharing between tasks. In the [manual](../language_definition.md): 6.1 to 6.4, 6.7 and 6.8.
