# Borrow checking

<!-- doctest-flags: --borrow-check=on -->

What the compiler refuses because memory would be read after it is gone or changed under a reader, and what stops at run time instead. Read this for `E0370` and `E0374` to `E0381`.

## The modes

- <!-- unreleased -->The checker is on.<!-- /unreleased --><!-- released: The checker is off until you ask for it: `--borrow-check` turns it on for one build, `borrow_check = "on"` under `[package]` in `iron.toml` for a package. Turn it on. --> It adds no syntax and no annotations, and it does not change what a program does.
<!-- unreleased -->
- `--borrow-check=off` turns it off for one build; `borrow_check = "off"` under `[package]` in `iron.toml` for a package.
<!-- /unreleased -->
- `--borrow-check=strict` also refuses a call from checked code to Iron code that was not checked (`E0381`).
- With the checker off a program is still safe: the same mistakes stop it at run time with a message. The checker reports them earlier.

## What it holds

1. A freed value is not used again (`E0375`).
2. A pointer does not outlive what it points to (`E0376`).
3. A list, a map or a value is not changed while something reads a part of it: a `for` loop, a call that was given an element, a `match` arm, a view (`E0377`, `E0370`).
4. Tasks share only what is safe to share (`E0379`, `E0380`): see [concurrency](concurrency.md).

Rule 3 is the one you meet. Three ways to write around it follow.

**Collect first, change after.**

```iron
func main() {
    var stock = Map[String, Int]()
    stock.put("fig", 0)
    stock.put("pear", 4)
    var gone: [String] = []
    for (name, n) in stock {
        if n == 0 { gone.push(name) }
    }
    for name in gone { stock.remove(name) }
    println("{stock.len()}")
}
```

```output
1
```

**Loop over positions** when the body changes the list it reads. The variable of `for x in xs` is the element where it lies, not a copy.

```iron
object Order {
    var note: String
    init(note: String) { self.note = note }
}

func main() {
    var orders = [Order("new"), Order("new")]
    for i in range(orders.len()) {
        orders[i].note = "filled {i}"
    }
    for o in orders { println(o.note) }
}
```

```output
filled 0
filled 1
```

**Take what you need out before the change.** An argument that names a variable is read where it lies, so compute the part that changes it first.

```iron
func join(a: String, b: String) -> String { return "{a}/{b}" }

func next(var queue: [String]) -> String { return queue.remove(0) }

func main() {
    var queue = ["a", "b", "c"]
    val first = next(queue)
    val second = next(queue)
    println("{join(first, second)} {queue.len()}")
}
```

```output
a/b 1
```

## Views

- `xs.view()`, `xs.view_mut()` and `s.bytes()` are windows on a list or a string, without a copy. A function may take one as a parameter and return one made from its only list, string or view parameter.
- A view is not kept: not in a field, a list, a closure or a task (`E0369`). While it is in use its source does not change (`E0370`).

```iron
func largest(xs: View[Int]) -> Int {
    var best = xs[0]
    for x in xs { if x > best { best = x } }
    return best
}

func main() {
    val xs = [3, 9, 4, 1]
    println("{largest(xs)} {largest(xs.view().slice(2, 4))}")
}
```

```output
9 4
```

## C code

A checked function does not call an `extern func` (`E0374`). Put the call in a small function marked `//iron:noborrow`; checked code calls that. See [ffi](ffi.md).

## What stops at run time

The checker does not see everything: a change made through a second `shared` handle, or by a function it cannot follow. So does a function marked `//iron:noborrow`, and a build with the checker off. Such a program stops, on every build, with a message and the line. It never goes on with freed memory.

| Message | Meaning |
|---|---|
| `list changed while a pointer to one of its elements is in use` | a loop or a call was reading the list |
| `stale pointer dereference` | a pointer or a `heap` value was used after `free` or a change |
| `dangling stack pointer to frame` | a pointer to a local whose block has ended |
| `Mutex lock already held by this thread` | a lock taken twice |

<!-- doctest-expect-stop: list changed while a pointer to one of its elements is in use -->
```iron
object Bag {
    var xs: [Int]
    init() { self.xs = [1, 2, 3] }
}

func each(xs: [Int], f: func(Int) -> Void) {
    for x in xs { f(x) }
}

//iron:noborrow
func main() {
    val bag = shared Bag()
    each(bag.xs, func(x) { bag.xs.clear() })
}
```

## The three most common mistakes

Adding to a list inside a loop over it: loop over `xs.copy()`, or collect and add after.

<!-- doctest-expect-error: E0346 -->
```iron
func main() {
    var xs = [1, 2, 3]
    for x in xs {
        if x == 2 { xs.push(x) }
    }
    println("{xs.len()}")
}
```

An operand changed by a later operand of the same call: bind the second call to a `val` first.

<!-- doctest-expect-error: E0377 -->
```iron
func width(name: String, n: Int) -> Int { return name.len() + n }

func drain(var xs: [String]) -> Int {
    xs.clear()
    return 0
}

func main() {
    var xs = ["first", "second"]
    println("{width(xs[0], drain(xs))}")
}
```

A value used after `free`: write `defer free buf` where it is made.

<!-- doctest-expect-error: E0375 -->
```iron
object Buffer { val id: Int }

func main() {
    val buf = heap Buffer(7)
    free buf
    println("{buf.id}")
}
```

## When a correct program is refused

Read both places the message names: the use, and the change. Then, in this order: shorten the use, change after it, or copy (`.copy()`). `iron check --why=main.iron:12` lists what is lent on that line and why. `//iron:noborrow` above one function turns the checker off for its body; the run-time stops stay.

## More

The [borrow checking guide](../borrow-checking.md) for adopting it in a package, and section 6.9 of the [manual](../language_definition.md) for every rule.
