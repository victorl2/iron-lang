# Calling C

<!-- doctest-flags: --borrow-check=on -->

Using a C function or library from Iron. Iron compiles to C, so a call costs nothing; the types are your promise, and nobody checks them for you.

## Declare, wrap, call

- `extern func name(params) -> R` declares a C function. It has no body.
- Call it only from a function marked `//iron:noborrow`. Keep that function small: what it does with memory is yours to answer for. The rest of the program calls it like any other.
- A name without `_` is the C name. A name with `_` becomes `PascalCase`: `init_window` is `InitWindow`.

```iron
extern func llabs(x: Int) -> Int
extern func strcmp(a: String, b: String) -> Int32

//iron:noborrow
func magnitude(x: Int) -> Int { return llabs(x) }

//iron:noborrow
func before(a: String, b: String) -> Bool { return strcmp(a, b) < 0 }

func main() {
    println("{magnitude(-5)} {before("a", "b")}")
}
```

```output
5 true
```

## Types

| C | Iron |
|---|---|
| `int`, `int32_t` | `Int32` |
| `unsigned int`, `uint32_t` | `UInt32` |
| `long long`, `int64_t` | `Int` |
| `size_t` (64 bits) | `UInt` |
| `double`, `float` | `Float`, `Float32` |
| `bool` | `Bool` |
| `const char *` | `String` (a result is copied; `String?` when it may be null) |
| `void *`, a handle | `*unchecked Void`, `?*unchecked Void` when it may be null |
| `T *` | `*unchecked T` |

- An `int` is `Int32`, not `Int`. The compiler cannot see a wrong width: `iron check --extern-header=api.h` writes prototypes that the C side can include, so that the C compiler compares them.
- A string given to C ends at its first zero byte; one that holds a zero byte stops the program. Give binary data as a pointer and a length.
- Memory that C allocated and you must free: take the result as a pointer, not as `String`.

## Memory for C

`Ptr.of(x)` is the address of a variable, a field or an element, as `*unchecked T`; `Ptr.cast[U](p)` changes its type. The address is good only while the variable lives and the list does not grow.

```iron
extern func memcpy(to: *unchecked Void, from: *unchecked Void, n: UInt) -> *unchecked Void

//iron:noborrow
func copy_ints(xs: [Int]) -> [Int] {
    var out = fill(xs.len(), 0)
    if xs.len() == 0 { return out }
    var source = xs.copy()
    val _ = memcpy(Ptr.cast[Void](Ptr.of(out[0])), Ptr.cast[Void](Ptr.of(source[0])), UInt(xs.len() * 8))
    return out
}

func main() {
    println("{copy_ints([4, 5, 6]).sum()}")
}
```

```output
15
```

## A handle with an owner

Wrap what must be closed in a `nocopy object` with a `drop` block: it is closed once, at the end of its owner. The mark above the object holds for its methods and its `drop`.

```iron
extern func opendir(path: String) -> ?*unchecked Void
extern func closedir(dir: *unchecked Void) -> Int32

//iron:noborrow
nocopy object Directory {
    val handle: *unchecked Void
    drop {
        val _ = closedir(self.handle)
        println("closed")
    }
}

//iron:noborrow
func open_directory(path: String) -> Result[Directory, String] {
    val dir = opendir(path)
    if dir == null { return Result.Err("cannot open {path}") }
    return Result.Ok(Directory(dir))
}

func look(path: String) -> Result[Void, String] {
    val dir = match open_directory(path) {
        Result.Ok(d) -> d
        Result.Err(e) -> return Result.Err(e)
    }
    println("open")
    return Result.Ok()
}

func main() {
    println("{look("/").is_ok()}")
    println("{look("/no/such").is_ok()}")
}
```

```output
open
closed
true
false
```

`try` does not take a `Result` that can hold a pointer (`E0376`): use `match`, as `look` does.

## Linking

- In a package: `iron build -Lbuild -ladapter`. For one file: `ironc build -Lbuild -ladapter main.iron`. One switch per directory and per library, without a space.
- C source is not compiled by `iron build`: compile it to a library first.

## Functions that C calls back

A function type in an `extern func` is `threadsafe` (`E0841`), because C may call it from any thread. It captures nothing that changes: send what arrives through a `Channel`. A library that calls back on threads of its own needs a small C adapter: the [foreign libraries guide](../foreign-libraries.md) has one.

## The three most common mistakes

A direct call from checked code: put it in a `//iron:noborrow` function.

<!-- doctest-expect-error: E0374 -->
```iron
extern func llabs(x: Int) -> Int

func main() { println("{llabs(-5)}") }
```

An `Int` given where C takes an `int`: `Int32(n)`, or `n.to_int32()` for a value that may not fit.

<!-- doctest-expect-error: E0217 -->
```iron
extern func abs32(x: Int32) -> Int32

//iron:noborrow
func magnitude(n: Int) -> Int { return Int(abs32(n)) }

func main() { println("{magnitude(-5)}") }
```

A plain function type in a callback: `threadsafe func(Int32) -> Void`.

<!-- doctest-expect-error: E0841 -->
```iron
extern func on_event(f: func(Int32) -> Void)

func main() { println("x") }
```

## More

In the [manual](../language_definition.md): 5.8 for `extern func`, 6.5 for unchecked pointers, 6.9.3 for `//iron:noborrow`.
