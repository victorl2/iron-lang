# Iron Reference Manual

This manual describes the Iron programming language as implemented by the
`iron` compiler that ships with this repository (version 8.0.0-alpha). It is a
reference, not a tutorial: each section states what the compiler accepts and
what the program does, with a small complete example. Every `iron` code block
in this document is compiled and executed by `scripts/test_doc_examples.sh`,
and blocks that show a compile error are checked to fail with the stated
diagnostic code, so the manual cannot drift from the compiler without the test
failing.

Iron is a general-purpose native programming language. It is statically typed
and compiles to C, then to a native binary. It has no garbage collector, no
exceptions, no operator overloading and no implicit numeric conversions.
Values live on the stack by default; explicit `heap`, `shared` and arena
allocation cover the other cases.

Contents:

1. [Lexical conventions](#1-lexical-conventions)
2. [Types](#2-types)
3. [Expressions](#3-expressions)
4. [Statements](#4-statements)
5. [Declarations](#5-declarations)
6. [Memory](#6-memory)
7. [Concurrency](#7-concurrency)
8. [Compile-time evaluation](#8-compile-time-evaluation)
9. [The standard library](#9-the-standard-library)
10. [Programs, projects and the command line](#10-programs-projects-and-the-command-line)
11. [Diagnostics](#11-diagnostics)
12. [Not yet implemented](#12-not-yet-implemented)
13. [Complete syntax of Iron](#13-complete-syntax-of-iron)

---

## 1. Lexical conventions

### 1.1 Source text

Iron source files use the `.iron` extension and are UTF-8 text. Spaces,
tabs and carriage returns separate tokens. Newlines are tokens for the
lexer, but the parser skips them wherever they appear, so a newline never
ends a statement by itself: statements are delimited by the grammar (section
1.6). Semicolons are not statement terminators; `;` appears only inside list
types and list literals (`[Int; 4]`).

### 1.2 Comments

Iron has one comment form: `//` starts a comment that runs to the end of
the line. There are no block comments, and `#` is not a comment. A `//`
inside a string literal is string text (`"http://example.com"`).

**Documentation.** A run of `//` comment lines directly above a
declaration, an object field, an enum variant or an interface method, with
no blank line between the lines or before the declaration, is its
documentation. The language server shows it on hover, in completion and in
signature help, with one leading space removed from each line. A blank line
breaks the association, and a comment at the end of a line of code is never
documentation. The compiler otherwise ignores comments.

A comment never changes what a program means. One comment has a meaning to
the compiler's own tests: a comment whose text starts with `@file:` (a
*file marker*) tells the test harness's multi-file mode that the source
after it belongs to another file. Only that mode
(`IRON_MULTI_FILE_TEST=1`) honors it; in any other compile it is an
ordinary comment, and diagnostics after it still name the file it is
written in.

```iron
// Doubles its argument.
// Attached to `twice` because no blank line separates them.
func twice(x: Int) -> Int {
    return x * 2   // a comment at the end of a line
}

// A comment followed by a blank line documents nothing.

func main() {
    println("{twice(21)}")
}
```

```output
42
```

**Directives.** A comment written `//key:value`, with no space after `//`,
a key of lowercase letters, digits and `_` starting with a letter, and a
`:` right after the key, is a directive. A directive belongs to the
declaration or field it sits directly above, as part of its comment run. It
may instead trail an object field on that field's line. Directive lines are
not part of the documentation. The value is the rest of the line.
`// json:id`, with a space, is an ordinary comment.

```iron
object Item {
    // The catalog number.
    //db:primary_key
    pub val item_id: Int  //json:id
    pub val name: String  //json:name
}

func main() {
    val it = Item(7, "lamp")
    println("{it.item_id} {it.name}")
}
```

```output
7 lamp
```

The compiler keeps this metadata on each relevant AST node as its
`doc_comment` text and a source-ordered `directives` list. Each directive is
`(key, value, line, trailing)`; `line` is one-based and `trailing` can be true
only for an object field. This is the representation available to the later
compile-time reflection work in issue #455. Directives have no meaning of
their own, except the `iron` key: `//iron:<hint>` is a compiler hint. A hint
changes how the compiler represents, optimizes or checks a declaration (a
function, object or field), never what the program does: a hint may make
the compiler reject a program, but a program that is accepted behaves the
same with its hints removed. Anything that is part of a type or changes
the type of an expression, such as `[T, layout: soa]` or `[I, unordered]`,
is language syntax instead. The hints are:

| Hint | On | Meaning |
|------|----|---------|
| `//iron:fusible` | a function or method, on the line above `func` | the function can run inside a fused list loop: no effects, no panics (sections 5.2 and 9.3.2) |
| `//iron:borrow` | a function, a method or an object | borrow-check failures in it are errors, whatever the package default (section 6.9) |
| `//iron:noborrow` | a function, a method or an object | borrow-check failures in it are not reported: the author answers for it. `//iron:noborrow: <reason>` says why (section 6.9.18) |
| `//iron:summary ITEMS` | a runtime function or method of the standard library, or a function or method of a library stub; anywhere else it is an error (`E0382`) | what the function may do with the pointers it is given, for the borrow check of its callers (section 6.9.9) |
| `//iron:caps LIST` | a function, a method or an object; above an `extern func` it is an error (`E0385`) | the capabilities (`io`, `net`, `spawn`, `time`, `random`, `ffi`, `panic`, or `none`) the function, or each method of the object, may use; checked against what it calls (section 5.11) |
| `//iron:stamp STAMP` | a function, a method or an object of a library stub, written by the compiler | what the borrow check of the library found for it: `verified`, `vouched` or `unverified`, and ` full` after the first two when nothing the function can reach is unverified; above an object, the name of a block (`drop`, `copy`, `hash`, `equals`) comes first (section 6.9.11) |
| `//iron:changes ITEMS` | a function or a method of a library stub, written by the compiler; anywhere else it is an error (`E0382`) | the places the function changes, for the rule on operands in use: `none`, `all`, or the items of section 6.9.11 |
| <!-- unreleased -->`//iron:clashes ITEMS` | a function or a method of a library stub, written by the compiler; anywhere else it is an error (`E0382`) | what the function holds while it changes something or runs a function it is given, for the rule on lists and views (section 6.9.11)<!-- /unreleased --> |

`//iron:borrow` and `//iron:noborrow` on an object are the default for the
methods written in its body; a method's own hint comes first, and the
methods of a `patch object` take only their own. The two together on one
declaration are an error (`E0373`). A hint that restates the package
default is accepted silently.

An `//iron:` hint the compiler does not know, or one written above a
declaration it does not apply to, is warning W0617, so a misspelling such
as `//iron:fusable` does not pass silently. A `//iron:fusible` function
that cannot keep the claim is warning W0618.

**Transition.** Earlier versions wrote line comments with `--`,
documentation lines with `///` and the fusion hint as `@fusible`. These
are still accepted, with the same meaning as `//`, `//` and
`//iron:fusible`, while code moves over; `iron fmt --migrate-comments
[paths]` rewrites them (section 10) and a later version will reject them.

### 1.3 Identifiers and keywords

An identifier is a letter or `_` followed by letters, digits and `_`
(ASCII only). A lone `_` is the wildcard, usable as a binding name in
`val`, `var`, tuple destructuring and `match` patterns; it is not an
expression. Identifiers are case sensitive. By convention types and enum
variants are `CapitalCase`; functions, variables and fields are
`snake_case`. An identifier is not restricted by the keywords, macros, or
runtime symbols of the language targeted by a compiler backend. For example,
`default`, `register`, and `int` are valid Iron identifiers. Capitalization is
also significant in one place: in `X.Y(args)` and `X.Y`, an uppercase `X`
makes the expression a possible enum variant construction; the resolver
distinguishes it from a method call or field access (section 3.6).

<!-- unreleased -->
A top-level declaration cannot use a built-in type name (E0201). This
applies to objects, interfaces, enums, functions and global bindings,
including private declarations and individual names in a destructuring
`val`. The names are `Int`, `Int8`, `Int16`, `Int32`, `Int64`, `UInt`,
`UInt8`, `UInt16`, `UInt32`, `UInt64`, `Float`, `Float32`, `Float64`,
`Bool`, `String`, `Void`, `Simd`, `Mask`, `Task`, `View`, `ViewMut`, `Bytes`
and `Self`. For example, rename `object View` to `object CellView`.
Local bindings, fields and enum variants can still use these names.
<!-- /unreleased -->

The following words are keywords and cannot be used as identifiers:

```text
and       await     break     comptime  continue  copy      defer     drop
elif      else      enum      extends   extern    false     for       free
func      heap      if        impl      import    in        init      interface
is        leak      match     mut       nocopy    not       null      object
or        parallel  patch     pool      private   pub       pure
readonly  return    self      shared    spawn     static    super     threadsafe
true      try       unchecked val       var       weak      while
```

`extends`, `super`, `mut`, `private` and `pool` are reserved but have no
valid use: the compiler rejects them with an explanation (`extends` and
`super` because Iron has no inheritance, `mut` and `private` because `var`
and default privacy replaced them, `pool` because named pools use the `Pool` constructor). `init`, `copy`, `drop`, `null` and `free` may additionally
appear as method names after a `.` or after `func` inside an object body,
which is how `Box.null()` and `b.free()` are spelled.

The words `as`, `layout`, `soa`, `aos`, `unordered`, `allow_drop_skip`
and `Self` are ordinary identifiers with a special meaning in specific
positions (import aliases, list attributes, `heap` options and the
receiver type). `fusible` is an ordinary identifier too; it is special only
after `@` in the transitional `@fusible` (section 1.2).

### 1.4 Literals

**Integers** are decimal (`42`), hexadecimal (`0xFF`, `0Xff`) or binary
(`0b1010`). Digits may not be separated by `_`, and a letter directly after a
number is an error. An integer literal has type `Int` (64-bit signed) unless
it initializes a binding or field of another integer type, or is an operand
whose partner has another integer type (`x + 1` with `x: Int8` is `Int8`
arithmetic), or is an arm of a `match` on an integer of another type, in which case it takes that type. A constant expression
(literals combined with `-`, `~` and the arithmetic, bitwise and shift
operators) behaves like the literal it folds to: `x + (2 + 3)` is
`x + 5`. A literal or constant expression whose value does not fit the type
it takes is an error (`E0292`). Hexadecimal and binary literals must fit in
64 bits.

<!-- unreleased -->
**Floats** start with one or more decimal digits. They have a fraction
(`.` followed by digits), an exponent, or both. An exponent is `e` or `E`,
an optional `+` or `-`, and one or more decimal digits. For example, `0.5`,
`1e-9` and `2.5E+10` are floats. So is `3e0`, even though its value is a
whole number. Neither `1.` nor `.5` is a float literal. A float literal
has type `Float` (64-bit) unless the context asks for `Float32`.
<!-- /unreleased -->
<!-- released:
**Floats** are a digit sequence, a `.` and a digit sequence: `3.25`,
`0.5`. There is no exponent form and no trailing-dot form (`1.` and `.5`
are not float literals). A float literal has type `Float` (64-bit) unless
the context asks for `Float32`.
-->

**Booleans** are `true` and `false`. **`null`** is the value of every
nullable type (section 2.2).

**Strings** are written between double quotes on one line, or between
`"""` and `"""` when they span lines (the newlines are part of the value).
A string literal is at most 4095 bytes. The escape sequences are:

| Escape | Meaning |
|---|---|
| `\n` | newline (byte 10) |
| `\r` | carriage return (byte 13) |
| `\t` | tab (byte 9) |
| `\0` | the zero byte |
| `\xHH` | the byte `HH`: exactly two hex digits, `\x00` to `\xFF` |
| `\\` | backslash |
| `\"` | double quote |
| `\{` and `\}` | literal braces (not interpolation) |
| `\u{H}` | the Unicode scalar `H` (1 to 6 hex digits), encoded as UTF-8 |

Any other character after a backslash is kept together with the backslash.
`\0` is only the zero byte: a digit after it is an ordinary character
(`"\012"` is the three bytes 0, `1`, `2`; there are no octal escapes). A
`\x` that is not followed by two hex digits, and a `\u` that does not
name a Unicode scalar, are errors (`E0002`).

`\xHH` writes one byte, not a character. A string holds bytes (binary
data is a `String`, section 9.12), so every value is allowed, but a byte
from `\x80` to `\xFF` on its own is not UTF-8 text: write characters as
`\u{...}` (`"\u{e9}"` is the two bytes `\xC3\xA9`) and keep `\x80` and
above for binary data. A literal may contain zero bytes anywhere; they are
part of its value and its `byte_len()`:

```iron
func main() {
    val s = "a\0b\x41\r\n"
    println("{s.byte_len()} {s.byte_at(1)} {s.byte_at(3)} {s.byte_at(4)}")
}
```

```output
6 0 65 13
```

A string literal that contains an unescaped `{` is an **interpolated
string**: each `{expression}` is evaluated and its text spliced in (section
3.3). Interpolated expressions may themselves contain string literals.

```iron
func main() {
    val h = 0xFF
    val b = 0b1010
    val f = 3.25
    val s = "tab\there \"quoted\" braces \{x\} unicode \u{48}\u{49}"
    val m = """first line
second line"""
    val name = "iron"
    println("{h} {b} {f}")
    println(s)
    println(m)
    println("nested {name.upper()} and {"lit".len()} and {1 + 2 * 3}")
}
```

```output
255 10 3.25
tab	here "quoted" braces {x} unicode HI
first line
second line
nested IRON and 3 and 7
```

### 1.5 Operators and punctuation

```text
+    -    *    /    %    ==   !=   <    >    <=   >=
and  or   not  &    |    ^    ~    <<   >>   is
=    +=   -=   *=   /=   &=   |=   ^=   <<=  >>=
.    ..   ,    :    ;    ->   ?    @
(    )    [    ]    {    }
```

`!` on its own is not a token (`not` is the logical negation), and
neither are `&&` and `||` (`and`, `or`); each is an error (E0002) that
names the word to write.
Section 3.1 gives the precedence of the operators.

### 1.6 Newlines and statement boundaries

Because the parser skips newlines everywhere, an expression continues onto
the next line whenever that line starts with something that can extend it: a
binary operator, `(`, `[`, `.`, or `is`. This is what allows long calls and
list literals to be split across lines, but it also means that a line that
begins with `-`, `(` or `[` continues the previous statement. A bare
`return` must be the last statement of its block, since an expression on the
following line would be taken as its value.

```iron
func f(x: Int) -> Int {
    return x
}

func main() {
    val a = 10
    val b = a
    - 3              -- continues the previous line: b is 7
    val c = f(
        1,
    )
    val d = 1 +
        2
    println("{b} {c} {d}")
}
```

```output
7 1 3
```

---

## 2. Types

Iron is statically typed. Every binding, field and parameter has a type that
is either written after a colon or inferred from its initializer. There are
no implicit conversions between numeric types, and none between numbers and
strings.

Some values have no complete type of their own and take it from where they
are used: `null`, an empty list `[]`, `weak null` and a variant without
payload of a generic enum (`Maybe.Nothing` of `enum Maybe[T] { Nothing,
Just(T) }`). An unannotated binding whose initializer is or contains such
a value, with nothing else deciding its type, is an error (`E0229`):
`val x = null`, `val o = Maybe.Nothing`, `val (a, b) = (null, 1)` and
`for x in [Maybe.Nothing]` need a written type
(`val o: Maybe[Int] = Maybe.Nothing`, `val (a, b): (Int?, Int) = (null, 1)`).
So does the subject of a `match`: `match Maybe.Nothing { ... }` is `E0229`
(bind the value with a type, then match the binding).
Another element of a list decides it (`[Maybe.Nothing, Maybe.Just(1)]` is a
`[Maybe[Int]]`), and so does another argument of a generic call (2.8).

### 2.1 Primitive types

| Type | Description |
|---|---|
| `Int` | 64-bit signed integer (the default integer type) |
| `Int8`, `Int16`, `Int32`, `Int64` | signed integers of the given width |
| `UInt`, `UInt8`, `UInt16`, `UInt32`, `UInt64` | unsigned integers (`UInt` is 64-bit) |
| `Float` | 64-bit IEEE double (the default float type) |
| `Float32`, `Float64` | floats of the given width |
| `Bool` | `true` or `false` |
| `String` | an immutable sequence of Unicode characters, stored as UTF-8 (it may also hold arbitrary bytes, section 1.4) |
| `Void` | the result type of a function that returns nothing; it has no values (section 2.1.1) |

Arithmetic on the same integer type wraps on overflow (two's complement)<!-- unreleased -->,
or stops the program in a build that checks it (section 3.2.1)<!-- /unreleased -->.
Integer division truncates toward zero and division by zero panics at run
time. Mixing `Int` with `Float`, or two different integer widths, in one
expression is an error (`E0222`, `E0202`); convert explicitly (section 2.9).

Strings are values: copying a string copies a reference to shared,
reference-counted characters and never mutates them. `len(s)` and
`s.len()` count characters (code points); `s.byte_len()` counts bytes.
Iterating a string with `for` yields one-character strings.

#### 2.1.1 Where `Void` is allowed

`Void` has no values, so nothing can hold, pass or store one. It is
written in three places only:

- **As a result type**: of a function, a method, a lambda, an interface
  method and a function type (`func() -> Void`, section 2.5), and of a
  task: `Task[Void]` is the handle of a `spawn` whose body returns nothing
  (section 7.1). The result is `Void` itself: `-> Void?`, `-> [Void]`,
  `-> (Void, Int)` and `Task[Void?]` are not results of type `Void`.
- **As the pointee of an opaque unchecked pointer**: `*unchecked Void`,
  its nullable form `?*unchecked Void`, and `Ptr.cast[Void](p)`
  (section 6.5).
- **As a type argument of an enum**: `Result[Void, E]`. A variant whose
  payload is that type parameter then carries nothing and is built with no
  argument, `Result.Ok()`. In a `match` its payload is skipped with `_`
  (`Result.Ok(_)`); it cannot be bound to a name. A type parameter can be
  `Void` only when it is the whole payload of every variant that uses it,
  as `T` is in `Ok(T)`: for `enum Pair[T] { Two(T, Int) }`,
  `enum Many[T] { All([T]) }` or `enum Maybe[T] { Some(T?) }`, `Pair[Void]`,
  `Many[Void]` and `Maybe[Void]` are errors.

Every other position is `E0388`, "Void is not allowed here", reported
where the code is written:

- a written type: a parameter (of a function, method, lambda, interface
  method, extern function or function type), a local or global binding, a
  field, an enum payload, a tuple element, `Void?`, a list or fixed array
  of `Void`, a checked pointer `*Void`, `shared Void` and `weak Void`, and
  a type argument of anything that is not an enum (`Map[String, Void]`,
  `Set[Void]`, `Channel[Void]`, `Box[Void]`, `Mutex[Void]`,
  `View[Void]`, `Simd[Void, 4]`, a generic object `Cell[Void]`, a generic
  function `f[Void](...)`);
- a call that returns nothing, or the `await` of a task that returns
  nothing, used as a value: the initializer of a binding (`val x = f()`,
  `val x = await h`), an argument, an operand (`f() == f()`), an
  element of a list or tuple, the right side of an assignment, a
  condition, the operand of `heap` or `shared`, a part of an interpolated
  string, the value of a `return` in a `spawn` body. Such a call or
  `await` is a statement of its own;
- a type parameter of a generic function, method or object that inference
  would make `Void`: `apply(f)` for `func apply[U](g: func() -> U) -> U`
  and an `f` that returns nothing, `count(r)` for
  `func count[T](r: Result[T, Int])` and a `Result[Void, Int]`, and
  `xs.map(log)` for a `log` that returns nothing (a list of `Void`), and
  `finish(h)` for `func finish[T](h: Task[T]) -> T` and a `Task[Void]`.

The lowercase word `void` is not a type: it is an ordinary identifier.

```iron
func save(n: Int) -> Result[Void, String] {
    if n < 0 { return Result.Err("negative") }
    return Result.Ok()
}

func main() {
    match save(3) {
        Result.Ok(_) -> { println("saved") }
        Result.Err(why) -> { println("failed: {why}") }
    }
}
```

### 2.2 Nullable types

`T?` is a type whose values are either a `T` or `null`. A nullable type can
be written for any non-pointer type (`Int?`, `String?`, `Node?`,
`Result[Int, String]?`, `(Int, String)?`, `[Int]?` for a list that may be absent). A plain `T` converts to `T?` implicitly, so a
function declared `-> Int?` may `return i` or `return null`. Reading a
field or calling a method through a nullable value without checking it
first is an error (`E0204`); compare with `null` first. `x != null`
narrows `x` to `T` inside an `if` or `while` body (and after an early
return in the other branch) until `x` is assigned a value that may be
null: `while cur != null { total += cur.value; cur = cur.next }` walks a
linked list. The right operand of `and` is narrowed by a true left
operand and the right operand of `or` by a false one, so
`x != null and x > 0` and `s == null or s.len() == 0` need no `if`.
Comparing a `T?` that was not checked with a value (`x == 3`, `s < "a"`)
is an error (`E0204`; `E0202` for `<`, `>`, `<=` and `>=`): check it first, as in `x != null and x == 3`. A
binding assigned inside a loop or a closure is not
narrowed there by an outer check, since the assignment may already have
run. The condition of a `while` loop is part of the loop: it runs
again after the body, so it does not read as checked a binding that the
body assigns (`while n < x.count { x = null }` is an error at `x.count`;
write `while x != null and n < x.count`). A global `var` is not narrowed by a check, in any of
these forms: any function, and any thread, may assign it after the check,
so a use of its value is the error it is without the check, with a note
at the read. Bind the value first (`val v = g`) and check the binding,
which keeps what it read whatever happens to the global. A global `val`
is narrowed like a local. A `var` that a closure captures (a lambda, a
`spawn` body or the body of a `parallel` loop) is not narrowed either, in
the closure or outside it: a call may run the closure, which may assign
the variable, and the note says so. A check made before a `defer` does not
count for a `var` inside its body, which runs when the block ends: check
again in the body. A `var` given to a `var` parameter of an optional type
(`func refill(var p: P?)`) is the callee's to assign, and the callee
receives the variable, not the value the check found: the check ends at
that call, also when the call is the right operand of `and`, and in a loop
that relies on a check made before the loop such a call is an error
(`E0204`), since the next pass would read the variable unchecked. In each
case bind the value (`val v = x`) and check the binding, or check again. A
`val` that a closure captures, a `var` that none captures, and a `var`
given to a `var` parameter of type `P` stay narrowed as before.
A `var` parameter is the caller's variable: a call, or a write through
another name, may assign it from inside the function (the variable may be
a global, a `var` that a closure of the caller captures, a field of an
object the function also reaches, or the argument of a second `var`
parameter). A check narrows a `var` parameter of type `T?` until the next
place where such code may run, which are the places listed below for a
path of fields, and until the next assignment to anything but a part of
the checked value or a `var` declared in the function. Up to there it is
read and written as a `T`: `if slot != null { into.push(slot.take()) }`,
`if p != null { p.n += 1 }`. After a call, check it again, or read what is
needed into a `val` before the call.
A check also narrows a path of fields (`p.f`, `self.a.b`) from a `val`,
a parameter, `self` or a `var` declared in the function. A path from a
`var` (`var d = Desk()`, `func f(var d: Desk)`) is narrowed by a null
check and not by a type test, and not at all when the `var` is a global
or is captured by a closure, which may replace the whole value. A field
is not the block's own, so the narrowing of a path ends where other code
may have replaced the field:

- at a call, and at anything else that runs code written elsewhere (a
  construction, a list literal, a map subscript, a closure, an object
  written into a string by interpolation, and the `copy`, `drop` or
  `equals` block of a value that is bound, replaced or compared, which
  includes a `match` whose arms bind a payload or an implementor), so also
  at a condition joined with `and` whose later part calls
  <!-- unreleased -->code of the program. A standard library method on a
  `String`, number or `Bool` with only arguments of those types keeps the
  check (`p.tag != null and p.tag.len() > 0` keeps `p.tag` narrowed in the
  block), provided evaluating the receiver and arguments keeps it too;<!-- /unreleased --><!-- released:   (`p.tag != null and p.tag.len() > 0` leaves `p.tag` unchecked in the
  block); -->
- at an assignment to a place that may be the field or contain it: the
  path itself (unless the value is of the narrowed type and has no `drop`
  block), what it is a field of (`self.inner = v` under a check of
  `self.inner.note`, `d = v` under a check of `d.name`), a field of
  another parameter, a `var` parameter, a
  place behind a shared handle or a pointer. An assignment to another
  field of the same object, to a part of the checked value
  (`self.leg.qty = 1` under a check of `self.leg`), or to a `var` declared
  in the function (unless the path crosses a pointer or a view, which may
  name that `var`), ends nothing;
- at the start of a loop (its condition included, which runs again after
  the body) and of the body of a closure, a `defer` and a `spawn`, which
  run again or later, and at the end of a block that holds a `defer`,
  whose body runs there.

The read that follows is the error it would be without the check, with a
note at the place where the narrowing ended. An operand used in place
through a narrowed path, or through a narrowed `var` parameter, cannot be
followed, in the same call, operator,
literal or assignment, by an operand that ends the narrowing (`E0377`): a
number, a `Bool` or a plain enum value is copied out and may be<!-- unreleased -->, unless
it is given by address (to a pointer parameter) or to a `var` parameter.
A narrowed `var` declared in the function is written only where the
function names it, so the one operand that ends its narrowing is one that
gives the variable to a `var` parameter of an optional type, which may
assign it null: it cannot follow an operand that uses the variable, or a
part of it, in place (given by address or to a `var` parameter, as the
receiver of a method, as the object of an assigned field, or as the list
or array of a subscript or a slice whose index it follows)<!-- /unreleased -->. A path
that stays inside a `val` declared in the function (it passes through no
shared handle and no pointer) stays narrowed to the end of the block, as
nothing else can write there. To keep what a check found across a call,
read what is needed before the call, or bind the field first
(`val note = self.note`) and check the binding.

A method that changes its receiver, and a `var` parameter, work on the
checked value where it is: `if self.leg != null { self.leg.fill(q) }`,
`if p != null { bump(p) }`. Code such a call runs may reach the place
under another name. When it leaves the place null while the call is still
running (an assignment of `null` or of an optional that is null, a
`take()`, the object the place is a field of replaced by one whose field
is null), the program stops with
`a value was set to null while a call that changes it is running`: the
call would go on with no value. A place that is given another value does
not stop, and the call sees the new value, as it does for a place that is
not optional. A `readonly` method and a parameter that is not `var` are
given the value the check found, which is kept for the call (6.8).<!-- unreleased --> A
value that is never copied (a `nocopy` object, 6.7) is read where the
caller keeps it, also by a parameter of type `T?` that the callee checks:
given another value, the place shows the new one; left null, the program
stops where the callee next reads the value, with
`a value was set to null while a call that reads it is running`. A callee
that reads it no more goes on. Where the callee gives the value on by
value, or calls a method of it, the place must keep a value until that
call returns: leaving it null stops the program at the write, as for a
`var` parameter.<!-- /unreleased --> Comparing a value whose type is not nullable with `null` warns
(`W0616`): the answer is known before the program runs.<!-- unreleased --> The value is
evaluated all the same: `xs.pop() != null` takes the last element, and
`m.get(k) != null` stops the program when the key is missing. A function
value (`func() -> Void`) is never null; `m.find(k)` gives an optional one.<!-- /unreleased -->

```iron
func find(xs: [Int], target: Int) -> Int? {
    var i = 0
    while i < len(xs) {
        if xs[i] == target {
            return i
        }
        i += 1
    }
    return null
}

func main() {
    val idx = find([4, 5, 6], 6)
    if idx != null {
        println("found at {idx}")
    }
    val missing = find([4, 5, 6], 9)
    if missing == null {
        println("missing")
    }
    var s: String? = null
    s = "now"
    println("{s}")
    println("{idx != null and idx > 1} {s != null and s == "now"} {missing == null or missing > 1}")
}
```

```output
found at 2
missing
now
true true true
```

A nullable list `[T]?` (or a nullable map, set, or object holding a list)
follows the list ownership rules of section 2.3: it has one owner, so
binding it to a second name, storing it in a field or returning a
parameter is an error (`E0328`); check it for `null`, then write
`xs.copy()` or `xs.take()`. A function returning `[T]?` returns a fresh
list or `null`:

```iron
func evens(n: Int) -> [Int]? {
    if n < 0 {
        return null
    }
    var out: [Int] = []
    for i in range(n) {
        if i % 2 == 0 {
            out.push(i)
        }
    }
    return out
}

func main() {
    val xs = evens(5)
    if xs != null {
        println("{xs.len()} {xs[2]}")
    }
    println("{evens(-1) == null}")
}
```

```output
3 4
true
```

<!-- unreleased -->
In a generic declaration, `T?` makes the whole type argument optional.
When `T` is a function, check the value for `null` before calling it.
The function's return type stays the same. If `T` is already optional,
the call or type annotation that supplies it is an error (`E0202`).
<!-- /unreleased -->

A nullable type may also be the element type of a list, fixed array or
bounded vector (`[String?]`, `[Int?; 3]`), the value type of a map
(`Map[String, Int?]`) and the element type of a channel
(`Channel[Int?]`). `null` and plain `T` values are stored as elements
(`[1, null, 3]`, `xs.push(null)`, `m.put(k, null)`, `ch.send(null)`), an
element read out of the collection is a `T?` that is checked with
`!= null` before use like any other, and `xs.contains(null)` finds a
null element. A map key mapped to `null` is present: `m.has(k)` is
`true` and `m.get(k)` returns `null`, while `get` on an absent key still
panics (such a map has no `find`, section 9.10: `null` would answer for
both). Map keys and set items must be `Hashable`, which a nullable type
is not (`E0206`). In expression position the type argument is written
the same way: `Map[String, Int?]()`, `Map[String, [Int?]]()`.

```iron
func first_present(xs: [Int?]) -> Int? {
    for x in xs {
        if x != null {
            return x
        }
    }
    return null
}

func main() {
    var xs: [Int?] = [null, 2, null]
    xs.push(4)
    println("{xs.len()} {xs[0]} {first_present(xs)} {xs.contains(null)}")
    val names: [String?] = ["ann", null]
    for n in names {
        if n != null {
            println("{n.upper()}")
        } else {
            println("nobody")
        }
    }
    var ages = Map[String, Int?]()
    ages.put("ann", 30)
    ages.put("bob", null)
    println("{ages.has("bob")} {ages.get("bob")} {ages.has("cy")}")
}
```

```output
4 null 2 true
ANN
nobody
true null false
```

<!-- unreleased -->Nullable pointers are written `?*T` (section 6.4). A weak
handle already has an empty value, `weak null`. Write its type as
`weak T` (section 6.3).<!-- /unreleased --><!-- released: Nullable pointers are written `?*T` (section 6.4), and a nullable weak
reference `weak T?` (section 6.3). -->

### 2.3 Lists, fixed arrays and bounded vectors

`[T]` is a growable list of `T`. `[T; N]` is a fixed-size array of exactly
`N` elements, where `N` is an integer constant: a literal or constant
expression (`[Int; 2 * 8]`), a `comptime` expression (section 8), or the
name of a global `val` holding one of these (`val N = comptime size(3)`,
then `[Int; N]`); anything else is an error (`E0202`). `[T; <=N]` is a bounded
vector: a list that can hold at most `N` elements and whose storage is
inline. All three are indexed with `xs[i]` from 0, checked at run time
(an out-of-range index panics; a constant out-of-range index on a fixed
array is a compile error, `E0312`), and iterated with `for`.

A list literal `[a, b, c]` takes the type it is checked against, when
there is one: the annotation of a `val` or `var`, the target of an
assignment, the parameter at a call (functions, methods, static functions,
interface methods, constructors and inits, generic ones after their type
arguments are inferred), the field in an object construction, an enum
payload, the return type of the enclosing function, or the element or
component of an enclosing list or tuple whose type is known. Each element
is checked against the expected element type, so plain values fill a list
of an optional type (`[1, 2]` where an `[Int?]` is expected, `[t]` for a
`[Tensor?]` parameter), a nested literal takes the inner element type
(`[[1], []]` as an `[[Int?]]`), and `[]` is an empty list of the expected
type. Where a fixed array `[T; N]` with `N` above 0 is
expected, `[]` is an error (`E0282`): the literal has exactly `N` elements. Without an expected type a literal has the type of its elements,
and an empty literal `[]` needs a type annotation on the binding (`E0229`).
In a literal without an expected type, an element without a type of its
own (`null`, `[]`, `weak null`, a variant without payload) takes the type
of the other elements: `[Maybe.Nothing, Maybe.Just(1)]` is a
`[Maybe[Int]]`, `[1, null]` an `[Int?]`.
`fill(n, v)` builds a list of `n` copies of `v`; a negative `n` panics
("fill with a negative count").<!-- unreleased --> A `v` that is, holds or keeps a `nocopy`
part has no copy (6.7): `fill` of it is `E0286`; push a fresh value for
each element.<!-- /unreleased -->

A list has exactly one owner. Assigning a list binding to another binding,
storing it in a field or another list, or returning a parameter list is an
error (`E0328`): write `xs.copy()` for an independent copy or `xs.take()`
to move the contents out and leave `xs` empty.<!-- unreleased --> `rows.get(i)`
and `rows.get_unchecked(i)` on a list of lists are the element `rows[i]`
where the list keeps it: read it, loop over it or pass it to a call as it
is, and write `rows.get(i).copy()` to keep it.<!-- /unreleased --> A list or a `nocopy` value passed to a
function is lent for the duration of the call (6.7).<!-- unreleased --> A list that a lambda or
a spawn reads from the enclosing function still belongs to that function:
`return xs` inside the lambda or the spawn is `E0328` as well, and
`return xs.copy()` returns a copy. A captured value that is, holds or keeps
a `nocopy` part is `E0286` there (6.7). The function that owns the list
returns it as it returns any local: `return xs` moves the list to the
caller, and a deferred block that runs after the return finds `xs` empty.
A `var` that is or holds a `nocopy` part and that a lambda or a spawn captures
cannot move out while they mention it, so `return x` of it is `E0286`
(as `x.take()` is `E0338`, 6.8.1); a map or a set of such values is
returned with `return m.take()`.<!-- /unreleased --> Growing or shrinking a
list and writing an element require a `var` binding (`E0235`).
`shared [T]` is a shared list (section 6.3). The list methods are listed in
section 9.3.

A fixed array and a bounded vector are values, like objects: their
elements live inline, and assigning one, passing it, returning it or
storing it in a field or a list copies the elements, so a write through
one binding is never seen through another. `filter` on either returns a
list `[T]`; `fixed.copy()` gives the same copy as naming the array (6.7)
and `take()` exists only on lists.
<!-- unreleased -->
An array whose elements are or own lists, maps or sets (`[[Int]; 4]`,
`[[Int]; <=4]`, an array of objects with a list field) is copied with them by
an assignment, a `return` or a store. A call is no copy: the array, and an
object, a tuple or an optional that holds it, is lent to a parameter that is
not `var` with those lists, as an object with a list field is, wherever the
argument is read from (5.2). A change that would move or free one of those
lists where the array is kept stops the program while the call runs, and so
does a write inside a list that an object in the value owns (6.9.7).
<!-- /unreleased -->
One kind is not copied by naming it: a fixed array or a bounded vector
whose elements are or hold an interface value (`[Shape; 2]`,
`[Shape; <=3]`, an array of objects or enums that hold one). An interface
value is never copied implicitly, whatever holds it (6.8): such an array
moves when it is a fresh value, is lent to a parameter, a method call, a
subscript and a `for` loop, and has a second owner only through
`a.copy()`, which copies each element, or `a.take()`, which moves a local
binding (6.8.1). Anything else is `E0328`.

```iron
func main() {
    var xs: [Int] = []
    xs.push(3)
    xs.push(1)
    xs.insert(0, 9)
    xs[1] = 30
    println("{xs.len()} {xs[0]} {xs[1]} {xs.contains(1)}")
    val fixed: [Int; 3] = [7, 8, 9]
    var bounded: [Int; <=4] = [1, 2]
    bounded.push(3)
    val zeros = fill(4, 0)
    println("{fixed[1]} {len(fixed)} {bounded.len()} {zeros.len()}")
    var other = fixed
    other[1] = 80
    println("{fixed[1]} {other[1]}")
    val dup = xs.copy()
    val moved = xs.take()
    println("{dup.len()} {moved.len()} {xs.len()}")
    val grid: [[Int]] = [[1, 2], [3]]
    println("{grid[0][1]} {grid.len()}")
}
```

```output
3 9 30 true
8 3 3 4
8 80
3 3 0
2 2
```

A list type may carry attributes after the element type:
`[T, layout: soa]` stores an object list field by field (structure of
arrays) and `[T, layout: aos]` element by element (the default); either
is used the same way. `[I, unordered]`, for an interface type `I`, keeps
the elements grouped by concrete type instead of in insertion order, so
its elements have no position: indexing it and the methods `get`, `set`,
`insert`, `remove`, `pop`, `reverse`, `get_unchecked` and `set_unchecked`
are rejected (`E0329`); iteration visits every element.

A `layout: soa` list of an object type keeps one column per field, all in
one allocation: the values of the first field of every element, then those
of the next field, and so on. Every list operation gives the same result,
and the same panic at the same line, as for the default layout; what
changes is where the bytes are<!-- unreleased -->, and that such a list has no view
(2.3.1)<!-- /unreleased -->:

- `ps[i].x` reads or writes one value of the `x` column and touches no
  other field, so a loop over one or two fields of a long list reads
  contiguous memory and can be vectorized. `ps[i].x` passed to a pointer
  parameter points into the column.
- A whole element (`ps[i]`, `for p in ps`, `pop`, `remove`) is gathered
  from the columns into a value; `push`, `insert` and `ps[i] = v` scatter
  one. `insert` and `remove` move the tail of every column.
- When a method, pointer parameter, or `var` parameter borrows a whole
  element, field access refers directly to the corresponding column.
  A whole-value read gathers the current fields and assignment updates all
  columns immediately. Other references to the same row observe those writes.<!-- unreleased -->
  A by-value parameter that borrows its argument (one of a `nocopy` type,
  6.7) refers to the columns in the same way: `read(ps[1])` reads what the
  row is, also after another name has changed it.<!-- /unreleased -->
  The lifetime rules are the same as for the default layout. The pointer lives for the
  call (a copy the callee keeps is stale afterwards), the list is pinned
  while the call runs, and the address cannot be kept (`E0330`).
- The layout belongs to the list value and is chosen where the list is
  made. A list literal, `[]` included, takes the layout of the type it is
  checked against: the annotation of the binding, field, parameter or
  return type it initializes. `copy()`, `take()`, a slice and `filter` give
  a list of the same layout as their source; any other new list (`map`, a
  literal with no annotated type) has the default layout.
- A list keeps its layout wherever it goes. `[T]` and `[T, layout: soa]`
  are the same type: a parameter, binding or field of either accepts a
  list of either layout, and passing, returning or storing a list never
  converts it.<!-- unreleased --> The exception is a call to C (an `extern func`, a function of
  the standard library implemented in C), which knows only whole elements:
  the list is given to it as such for the call. Where C reaches a list in
  another way, behind a pointer or through a function it is given, no list
  of that element type has columns (5.8).<!-- /unreleased -->
- Copy and drop hooks run exactly as for the default layout, once per
  element copied or destroyed.

For an element type that is not an object (numbers, `String`, enums) the
attribute is accepted and changes nothing. Fixed arrays and bounded
vectors take no attributes: `[T, layout: soa; 4]` and `[T, unordered; <= 4]`
are errors (`E0101`). Traversing every field of every element is
not faster in a `layout: soa` list; use it for lists whose hot loops read
a few fields of many elements. The debugger formatters show the elements
of either layout.

```iron
object Particle {
    var x: Float
    var y: Float
    init(x: Float, y: Float) {
        self.x = x
        self.y = y
    }
}

interface Drawable {
    readonly func draw() -> String
}

object Dot impl Drawable {
    val id: Int
    readonly func draw() -> String {
        return "dot{self.id}"
    }
}

object Square impl Drawable {
    val id: Int
    readonly func draw() -> String {
        return "square{self.id}"
    }
}

func main() {
    var ps: [Particle, layout: soa] = []
    ps.push(Particle(1.0, 2.0))
    ps.push(Particle(3.0, 4.0))
    var sum = 0.0
    for p in ps {
        sum += p.x
    }
    println("{sum} {ps.len()}")
    val shapes: [Drawable, unordered] = [Dot(1), Square(2), Dot(3)]
    for s in shapes {
        print("{s.draw()} ")
    }
    println("")
}
```

```output
4 2
dot1 dot3 square2 
```

#### 2.3.1 Borrowed views

`View[T]` is a read-only borrowed window over contiguous elements and
`ViewMut[T]` is writable. `Bytes` is `View[UInt8]`. A view is a two-word
value containing a pointer and a length; making or slicing one does not
copy its elements.

Use `s.bytes()` for a String, `xs.view()` for a list, fixed array or bounded
vector, and `xs.view_mut()` for a writable view of a `var` collection.<!-- unreleased --> A
growable list of interface values (`[Shape]`) has no view: it keeps its
elements by implementor, so `view()`, `view_mut()` and lending it to a view
parameter are compile errors (E0220). A fixed array and a bounded vector of
interface values have views. A list of objects kept in columns
(`[P, layout: soa]`) has no view for the same reason, and the same calls
are compile errors. `[P]` accepts a list of either layout, so where the type
does not say `layout: soa` the program stops when a view is made of a list
that is in columns and not empty (`iron: view of a list kept in columns`);
`for p in xs.view()` with a list `xs: [P]` is a loop over the list (6.9.7) and
reads either layout.<!-- /unreleased -->
`v.slice(start, end)` checks `0 <= start <= end <= v.len()` once. Indexing
and iteration use the same checked rules as lists. There is deliberately no
unchecked view access. The optimizer removes proven checks from ordinary
loops, and `--report-bounds-checks` lists those that remain.

Views have these methods:

| Method | Description |
|---|---|
| `len() -> Int`, `slice(a, b) -> Self` | length and checked subview |
| `index_of(x) -> Int?` | first index, or `null` when no element equals `x` |
| `starts_with(v)`, `ends_with(v)`, `equals(v)` | comparison with a read-only view |
| `to_list() -> [T]` | copy the elements |
| `fill(x)`, `copy_from(v)` | write a `ViewMut`; the source must fit |
| `as_view() -> View[T]` | read-only form of a `ViewMut` |

`Bytes` also has `to_string()` (a lossy UTF-8 copy) and
`load_u64_le_or(i, fill)`, which reads up to eight little-endian bytes and
uses `fill` past the end. `String.from_utf8(bytes) -> String?` copies valid
UTF-8 and returns `null` for invalid bytes. A String, list, fixed array or
bounded vector is lent automatically to a compatible view parameter.

```iron
func middle(input: Bytes) -> Bytes {
    return input.slice(1, input.len() - 1)
}

func main() {
    val bytes = "hello".bytes()
    println("{middle(bytes).to_string()} {bytes[0]}")
    var xs = [1, 2, 3]
    val writable = xs.view_mut()
    writable[1] = 9
    println("{xs[1]}")
}
```

```output
ell 104
9
```

A view cannot be stored in a field, global, list, map, nullable, tuple,
closure or detached task (`E0369`).<!-- unreleased --> Nor is a view the payload of an enum:
the declaration of an enum with such a payload is the error, as a field
of that type is, and so is a value of a generic enum whose type argument
is a view. A view is not put on the heap either (`heap xs.view()`), and a
list stage does not make a list of views (`rows.map(f)` with a function
that returns a view): loop over the rows and take the view of each.<!-- /unreleased --> A function may return a view only when
it has exactly one view, String or list parameter, and the result comes from
that parameter.<!-- unreleased --> A lambda is held to these rules as a named function is,
wherever it is written, the initializer of a global included: a call
through a function value gives its result the same source. Such a
function may return a view of a String literal as well (`"empty".bytes()`,
a slice of it, the literal lent to a view parameter): the bytes of a
literal are static data whatever its length, so they outlive every view of
them. A call that
returns a view of a temporary list or String it is given is `E0370`: the
temporary is given back when the call returns. A `var` view parameter is
assigned only a view that comes from a view, String or list parameter of
the function (`E0369`), and after the call the variable that was given
for it borrows the argument the function assigns it from (every view,
String or list argument of a fitting type when the function is called
through an interface or is generic), which cannot be a temporary. A
function that assigns the parameter on every way to its end, before
anything reads it, replaces what the variable held: the call does not
read the variable, and afterwards the variable borrows only what the
function assigns it from. Any other function (one that reads the
parameter first or leaves it as it is on some way, one with a lambda
that names the parameter, a method called through an interface) is
given the variable as it is: the call reads the view it holds, and
afterwards the variable may hold that view still. A list or a String
reached through a `shared`, heap or pointer handle cannot be the argument
such a function assigns the parameter from (`E0370`), as it cannot be
borrowed where the call is written. The
return of the function reads what the parameter holds, so the function
cannot change the source of that view after assigning it (`E0370`). A list
stage (`forEach`, `map`, `filter`, `reduce`) and a method called through
an interface run the lambda they are given, so a change the lambda makes
to the source of a view it reads afterwards is `E0370` as in the
function around it. A lambda cannot assign a view to a view variable of the
function around it, nor give that variable to a `var` parameter
(`E0369`), and neither can the block of a task (`spawn`): an object, an
array of fixed size or a parameter that the task captures is a copy that
goes with the task, and a view of a part of it would go with it too. Take
the view after the `await`, or keep positions or a copy in the variable.
The view a function takes of its parameter is a view of the
caller's argument whatever the type of the parameter. The bytes of a
String of 23 bytes or less, the elements of an array of fixed size and
those of a bounded vector lie in the value itself, so a function that
hands out a view is given the place of such an argument beside its value:
the parameter reads as a copy made when the function starts, and the view
reads the caller's place. A call cannot change the place of such an
argument while it runs, in the function, in a function it runs or in a
later argument (`E0377`, in every build); a change inside an object
declared `nocopy` in such an array that is not seen when the program is
compiled stops the program (section 6.9.7). A function value may run any
function, so a global, or a field or an element of one, is not given to
a function value that returns a view of it: give it a copy in a local.
The variable of a `for` loop is the element as the round read it, and a
view of it is a view of the variable.<!-- /unreleased --> While a view is live, its source cannot be reassigned,
resized, taken, passed to a `var` parameter or mutated directly (`E0370`);
writes go through `ViewMut`. A view borrows its source until its last use
in execution order. A change is allowed on a branch that never reaches a
use of the old view, including a path that returns or takes a fresh view
before the next read. A copy of the old view still borrows its source if
it is used later. A later use can occur on the next loop iteration or in
a deferred statement when its block exits.<!-- unreleased --> A local cannot be returned
while a deferred statement still uses a `ViewMut` of it or of a part of
it (`E0370`): the statement runs after the `return` has read the value,
which is the caller's by then (section 4.9). A read-only view may be used
there.<!-- /unreleased -->
A temporary and a list or String reached through a heap, shared or pointer
handle cannot be borrowed.<!-- unreleased --> A value bound with `heap` is
such a handle, whatever its type: a view of a list or a String inside it,
or of the list itself when the value is one, is not bound to a name, not
assigned and not left in a `var` view parameter, also when it comes out of
a call that was given the list (`val k = first(d.items)`, `E0370`). Bind a
copy (`val items = d.items.copy()`) and take the view of that. A call may
read such a view while it runs, and a `for` loop may run over one: a
`free` of the value that a later round follows, or that is made under a
view taken of the loop variable, is `E0370`, and a view taken of the loop
variable ends with the round. A loop over the bytes of a String, an array
of fixed size or a bounded vector inside a value in an arena is `E0370` as
well, since a reset hands their memory out again. The initializer of a global is held to these
rules as a function body is: a lambda written in it, wherever the
initializer keeps it, and what the initializer itself calls and
reads.<!-- /unreleased -->

<!-- unreleased -->
The block of a task (`spawn`, section 7.1) may run from the `spawn` on,
beside the code that follows it. What the block does to a list or a String
of the function around it (a `var` it captures, a part of one, a global) is
done at the `spawn` for every view that function holds: a view of a source
that the block reassigns, resizes, gives to a `var` parameter or writes
through a `ViewMut`, read after the `spawn`, is `E0370`, as it is when the
same change is a statement there. The block has run when its handle is
awaited, so a view that is taken between the `spawn` and the `await` and
read after the `await` is `E0370` as well, when the handle that is awaited
is a name the function gave it (the `val` or `var` of the `spawn`, or a
name it was moved to with `take()`). Read the view before the `spawn`, or
take it after the `await`. A function that starts a task makes the changes
of its block: under a view of a global, the call of a function whose task
changes that global is `E0377` on every build, as the call of a function
that changes it itself is (section 6.9.7). The block is held to what the
function holds at the `spawn` as a statement there is: a task that changes
the list a `for` loop of the function is running over, or the source of a
view parameter that the caller named, is `E0377` as the same change
written in the function is.

The end of a task that is awaited any other way (its handle is in a list,
a field or an optional, came out of a function, or was assigned to another
variable), or that is never awaited and answers over a channel, is not
known where the view is read. Where borrow checking is on, such a view is
a read that races with the task (`E0379`, `E0380`). A default build checks
it while the program runs: what a view reads is pinned from where the view
is taken to where it is last read, and a task that moves or frees it (the
list is replaced or grows past its capacity, the String is assigned), or
takes an element the view reads out of its place, or gives the bytes of a
String it reads to another one (`reverse()`, `sort()`), stops the program with
`value changed while a view of it is in use`. This holds for a view in any
function of a program that starts a task, for a view in the task itself,
and for the block of a parallel loop. A task that has ended before the
view is taken, that waits (for a message or a lock) until the view has
been read, or that changes something else, runs. So does one that gives an
element another value where it sits: the view reads the new one. A view
of the payload of a `match` is checked in the same way once its arm has
ended; while the arm runs it reads the value that was matched. The pin
is not a lock: a view taken at the very moment the task makes the change
is a data race, as any other read at that moment is, and taking the view
under the lock or after the message that orders the two is what avoids
it.

A view lives no longer than what it is a view of. A `var` view may be
assigned a view of a list or a String declared in a block inside its own,
and may be read there. Reading it after that block has ended (after the
`if`, on a later round of the loop, in a deferred statement of a block
around it) is `E0369` on every build, written where the view was taken. A
variable that is assigned another view before the block ends, or that is
not read again, holds nothing wrong. A variable that a call is given for
a `var` view parameter is held the same way: it borrows the argument the
function assigns it from, so reading it after the block of that argument
has ended is `E0369`, written at the argument. An argument reached
through the variable of a loop or a binding of a `match` arm is what a
view taken of it there is a view of (next paragraph).

The variable of a `for` loop and a binding of a `match` arm are names for
a value that sits somewhere else: the element in what the loop is over,
the payload in the subject. A growable list reached from the variable or
the binding through fields of objects and elements of growable lists only
(`r.items`, a row of a list of lists, a list payload) is read where it
is, when the loop is over a list reached that same way, or over a view,
and when the subject of the `match` is a variable or a part of one reached
that same way. A view of such a list is a view of the list the loop is
over, or of the subject: it may be kept past the loop or the arm, it ends
with the block of that list or subject, and a change that names the list
or the subject while it is live is `E0370`. Anything else may be a copy
made for the round or the arm: the bytes of a String (`s.bytes()`,
`r.name.bytes()`), an array of fixed size, a bounded vector, and whatever
is reached through a value of an enum, optional or interface type (the
types are the declared ones, a null check does not change them), through
a binding of a nested pattern, or through a `match` on the variable of a
loop or on a binding of another arm. A view of it ends with the round or
the arm, and reading it afterwards is `E0369`; take the view of the
element where it is instead (`xs[i].bytes()`). A loop over a temporary
(`for r in make()`), a loop over a table, a loop or a `match` over a list
or a value behind a `shared`, heap or pointer handle and a `match` on a
temporary keep their value for the loop or the arm only, so every view
taken through the variable or the binding ends with it.
<!-- /unreleased -->

A write through a `ViewMut` (`m[i] = v`, `m[i].name = s`) replaces a value
where it sits. The view it goes through, a slice of it and any other view
of the same list stay good. A view of the value that is replaced, or of a
part of it (`m[i].items.view()`, the bytes of `m[i].name`), is a view of a
source that changed, and reading it afterwards is `E0370`, as when the same
write names the list. Nothing is written through a read-only `View`: not an
element (`v[i] = x`), nor a field of one, a list inside one or a method
that changes one (`E0235`), whatever binding holds the view.<!-- unreleased --> A `ViewMut`
given to a function for a `ViewMut` parameter is such a write of an
element, whatever the function does with it, as a list given to a `var`
parameter is a change of the list: a view of an element or of a part of
one that is read after the call is `E0370`, on every build. This is read
from the call and the signature alone: a named function, a method, an
`init`, a lambda and a function held as a value are judged alike. The view
that is given, a slice of it and a view of the whole list stay good. A
view that a function returned when it was given the list, or a view of it,
may be a view of a part of any element (`first_tags(rows)`), so it ends
with a write through a `ViewMut` of that list, a statement or a call, as
it ends when the write names the list. A `ViewMut` that a function returned
may likewise be of a list anywhere under what the function was given
(`kids_mut(rows)`): a write through it ends a view of a part of any list
there that has elements of the type of the view. Take
the view of the part again after the call, or give the read-only form
(`m.as_view()`, or a function that declares a `View` parameter, which is
lent that form) when the function only reads.

```iron
object Row {
    var name: String
    var tags: [String]
    init(name: String) {
        self.name = name
        self.tags = [name]
    }
}
func rename(rows: ViewMut[Row]) { rows[0].name = "renamed" }
func count(rows: View[Row]) -> Int { return rows.len() }
func main() {
    var rows = [Row("first"), Row("second")]
    val m = rows.view_mut()
    var tags = m[0].tags.view()
    println("{count(m)} {tags[0]}")   -- a `View` parameter: no write
    rename(m)                         -- the view of the part is not read again
    tags = m[0].tags.view()           -- taken again after the call
    println("{m[0].name} {tags[0]}")
}
```
<!-- /unreleased -->

### 2.4 Tuples

`(T1, T2, ...)` with at least two element types is a tuple type. A tuple
value is written `(a, b)`; its elements are any expressions, other tuple
literals and generic constructions with written type arguments included
(`((Box[Int?](1), false), 2)`). Tuples are used to return several values; they
are taken apart with a destructuring `val` (section 4.2); `t.copy()` <!-- unreleased -->copies a
tuple. Tuples also compare element by element (section 3.2)<!-- /unreleased --><!-- released: is the
only other operation --> (there is no positional access). A list cannot hold tuples
(`E0202`), wherever the list comes from: an annotation, a literal, `map`,
`fill(n, v)` and the `keys()` / `values()` of a table (section 9.10) alike,
and an optional tuple is no more an element than a tuple is. An optional
tuple `(T1, T2)?` (section 2.2) is compared with `null` first and, once
narrowed, taken apart like a tuple binding. A tuple owns its elements like
an object its fields: a tuple binding releases them when it goes out of
scope, destructuring a tuple literal or a call's result moves the elements
into the new bindings, and destructuring a tuple binding copies them, so the
binding can be taken apart again. Where a tuple type is expected (a
return, an argument, an annotated binding), each element of a tuple literal
converts to its component as it would to a binding of that type: a plain
`T` or `null` fills a `T?` component (`return (null, "none")` from a
function returning `(Int?, String)`), a list literal takes its component's
list type and an integer literal a narrower integer component. A tuple that holds a list, map, set
or interface value (also inside an object or an optional component) is
taken apart where it is made, `val (a, b) = f()`, or through an explicit
copy, `val (a, b) = t.copy()`: destructuring a binding, parameter, field or
element holding one would copy the list or the interface value, and is an
error like any implicit copy of one (`E0328`, section 6.8).

```iron
func divmod(a: Int, b: Int) -> (Int, Int) {
    return (a / b, a % b)
}

func main() {
    val (q, r) = divmod(17, 5)
    val (_, only_r) = divmod(9, 4)
    println("{q} {r} {only_r}")
}
```

```output
3 2 1
```

### 2.5 Function types

`func(T1, T2) -> R` is the type of functions and lambdas taking `T1` and
`T2` and returning `R`. Every function type states its return type. Write
`func() -> Void` or `func(Int, String) -> Void` for a function that returns
nothing. Declarations and lambdas may omit their own `-> Void`.
Function values are created from lambda expressions (section 3.7); they
can be stored in bindings, fields and lists and passed as arguments, and a
function type can be a type argument (`Channel[func(Int) -> Int](4)`,
`Map[String, func(Int) -> Int]()`, section 13). The
name of a top-level function is a function value too (`val f = twice`,
`apply(twice, 4)`, `xs.map(twice)`). A function type has no `var`
parameters: a call through a function value passes every argument by
value, so a function that declares a `var` parameter (section 5.2) has no
function value and can only be called by name, and a lambda cannot
declare one (`E0395`).

### 2.6 Objects, enums and interfaces

Named types are declared with `object` (section 5.3), `enum` (5.6) and
`interface` (5.5). An object is a value type: assigning it or passing it by
value copies its fields. An interface type holds any object that implements
the interface and dispatches method calls to that object. An interface
value is never copied implicitly, whatever object it holds: `x.copy()`
copies it, a fresh value moves, and a call borrows its argument (6.8). When
an object that implements the interface is `nocopy` or holds a `nocopy`
value, `x.copy()` is refused too (6.7).

### 2.7 Pointer and lifecycle types

These types are part of the memory model and are described in section 6:

| Type | Meaning |
|---|---|
| `*T` | a read-only checked pointer to a `T` |
| `?*T` | a nullable checked pointer |
| `*unchecked T` | an unchecked (raw) pointer for FFI and `Box` |
| `shared T` | a strong reference-counted handle to a shared `T` |
| <!-- unreleased -->`weak T`<!-- /unreleased --><!-- released: `weak T`, `weak T?` --> | a weak handle that does not keep the `T` alive |
| `shared [T]` | a shared, reference-counted list |
| `Box[T]` | an owned heap cell that hands out unchecked pointers |

`heap` is not a type: a `heap T(...)` expression produces a value of type
`T` whose storage is on the heap and whose binding must be freed
(section 6.2). Writing `heap` in a type annotation is an error (`E0273`).

### 2.8 Generics

Functions, objects and enums may take type parameters in square brackets:
`func largest[T](xs: [T]) -> T`, `object Pair[A, B]`,
`enum Result[T, E]`. A parameter may carry an interface constraint,
`[T: Hashable]`, which every type argument must satisfy (`E0206`). The
constraint names an interface visible at the declaration, or the built-in
`ThreadSafe`; an undeclared name is an unknown type (`E0202`)<!-- unreleased -->, and
the name of a type that is no interface is an error (`E0202`)<!-- /unreleased -->. Type
arguments are inferred from the arguments of a call or construction
(`Pair(1, "one")`) or written on the type (`Stack[Int]()`,
`val r: Result[Int, String]`). An argument without a complete type of its
own (`null`, `[]`, `weak null`, `Maybe.Nothing`) decides no type argument:
for `func both[T](a: T, b: T)`, `both(Maybe.Nothing, Maybe.Just(2))` takes
`T` from the second argument, and `Pair(null, 1)` needs `A` written
(`Pair[Int?, Int](null, 1)`) or an expected type. A type argument written
in an expression may be any type: a function type, a tuple, a `shared`, `weak` or pointer
type (`id[func(Int) -> Int](twice)`, `Box[shared Node](n)`,
`Stack[(Int, String)]()`, `p.first[*Node](a, b)`). Generic code is
instantiated per set of type arguments at compile time. A type parameter's
constraint also provides its static functions, called on the parameter
itself: `T.parse(text)` in `func read[T: Parse](text: String) -> T?`
(section 5.5).

An object satisfies a constraint only when it declares `impl` for the
interface (section 5.5), which checks its methods against the interface's.
Methods with the interface's names and signatures are not enough without
`impl`, and implementing another interface whose methods cover the
constraint's is not either. Otherwise the call that instantiates the
generic is `E0206`, whose help says to add `impl`. A `Map` or `Set` key
object therefore declares `impl Hashable`.

An interface type satisfies a constraint when its methods cover the
constraint's: every method of the constraint is a method of the interface
type with the same parameters (types and `var`), the same result and a
tier at least as strict (`pure` covers `readonly`; a method without a tier
covers only a method without one). The constraint's own interface covers
itself. Then `f(t)` with `t: Taker` instantiates `f` with `T = Taker`, and
calls on a `T` value inside it dispatch at run time like any call through
a `Taker` value. `[T]` with `T = Taker` is the same type as `[Taker]`, so
lists pass between generic and other code as they are; so are `T?`,
`(T, Int)`, `Map[K, T]` and a field of type `T`. An interface value is
never copied implicitly (section 6.8), in generic code as elsewhere: an
instance with `T` = an interface whose body copies a `T` value (binds one
from a binding or a lending getter, stores or returns a parameter) is `E0328`, reported in the
generic body. Passing a `T` value as the key of a map or set lookup lends
it, as passing it to a parameter does, and inserting it (`put`, `add`)
stores it (section 9.10). The same body is `E0286` when an implementor of the interface is `nocopy`
(section 6.7). Each of the following
keeps an interface type from satisfying a constraint, and `E0206` names
the member:

- a static function in the constraint (a member without a receiver): a
  value has no implementation of it to call as `T.f()`;
- a method of the constraint whose parameters or result use `Self`,
  `-> Self` included: an interface value may hold any implementor, so
  there is no single implementing type for `Self` to stand for;
- a method of the constraint the interface type does not declare, or
  declares with other parameters, another result or a weaker tier. A
  default body in the constraint does not count: the interface type must
  declare that method itself;
- the constraint `Hashable`: of the interface types only `Hashable` itself
  satisfies it. A `Map` or `Set` key of type `Hashable` is hashed through
  its `hash` and compared through its `equals`, and so is a `T: Hashable`
  with `T = Hashable`. A lookup borrows such a key and never copies it;
`put` and `add` take ownership of it (section 9.10). Any other interface type is `E0206`, even one that
  declares `hash` and `equals`: its values convert to no `Hashable` value,
  because whether every implementor of it declares `impl Hashable` depends
  on the whole program. Two keys of different concrete types are never
  equal, even when their hashes and fields match: `equals` is called only
  on two keys of the same type, so it never sees a key of another type.

Iron interfaces have no generic methods, do not extend other interfaces,
and a type parameter takes at most one constraint, so there are no rules
for those.

```iron
interface Taker {
    readonly func take() -> Int
    readonly func label() -> String {
        return "taker"
    }
}

interface Reader {
    pure func take() -> Int
    readonly func label() -> String
    readonly func size() -> Int
}

object Cup impl Taker {
    val n: Int
    readonly func take() -> Int { return self.n }
}

object Page impl Reader {
    val n: Int
    pure func take() -> Int { return self.n }
    readonly func label() -> String { return "page" }
    readonly func size() -> Int { return 1 }
}

func total[T: Taker](xs: [T]) -> Int {
    var t = 0
    for x in xs {
        t += x.take()
    }
    return t
}

func main() {
    val t: Taker = Cup(2)
    val ts: [Taker] = [t.copy(), Cup(3)]
    val rs: [Reader] = [Page(4)]
    println("{total(ts)} {total(rs)} {total([Cup(5)])}")
}
```

```output
5 4 5
```

```iron
func largest[T](xs: [T], less: func(T, T) -> Bool) -> T {
    var best = xs[0]
    for x in xs {
        if less(best, x) {
            best = x
        }
    }
    return best
}

object Pair[A, B] {
    val first: A
    val second: B
}

object Stack[T] {
    var items: [T]
    init() {
        self.items = []
    }
    func push(x: T) {
        self.items.push(x)
    }
    func pop() -> T {
        return self.items.pop()
    }
    readonly func size() -> Int {
        return len(self.items)
    }
}

func main() {
    val big = largest([3, 9, 4], func(a: Int, b: Int) -> Bool { return a < b })
    val p = Pair(1, "one")
    var st = Stack[Int]()
    st.push(1)
    st.push(2)
    println("{big} {p.first} {p.second} {st.pop()} {st.size()}")
}
```

```output
9 1 one 2 1
```

A generic enum value takes the type arguments its payload does not fix from
where it is used: `return Maybe.Nothing` in a function returning
`Maybe[Int]`, an argument, an assignment or an annotated binding.

The same holds for a generic construction or call: type arguments that
neither are written nor follow from the arguments come from the expected
type, the type the value is checked against. That is the annotation of a
`val` or `var`, the target of an assignment, the parameter at a call
(functions, methods, constructors), the return type of the enclosing
function, the field in an object construction, or the element of a list
or tuple whose type is known; a `shared` or `T?` expected type gives its
inner type. This covers the library containers (`Channel`, `Mutex`,
`RWLock`, `Box`, `Map`, `Set`), generic objects and generic functions
whose type parameters appear in the return type. A generic object
construction or enum construct without written type arguments whose
arguments all fit the expected instance is that instance, as each
argument fits a binding of its parameter's type: `Gb(A(1))` where a
`Gb[I1]` is expected and `A` declares `impl I1`, `Gb(1)` where a
`Gb[Int?]` is, `Mb.So(1)` where an `Mb[Int?]` is. Written type arguments
are never replaced, and when the arguments do not fit (`Gb(1)` where a
`Gb[String]` is expected) they keep the type arguments they fix and the
program is rejected with a type mismatch naming both (`E0202`).

```iron
object Stack[T] {
    var items: [T]
    init() {
        self.items = []
    }
}

func empty[T]() -> [T] {
    return []
}

func counts() -> Map[String, Int] {
    return Map()
}

func size(s: Set[Int]) -> Int {
    return s.len()
}

func main() {
    val ch: Channel[Int] = Channel(4)
    var seen: Set[String] = Set()
    val st: Stack[Int] = Stack()
    val xs: [Int] = empty()
    val table: shared Map[String, Int] = shared Map()
    ch.send(len(xs) + len(st.items))
    println("{ch.recv()} {seen.add("a")} {counts().len()} {size(Set())} {table.len()}")
}
```

```output
0 true 0 0 0
```

### 2.9 Type conversions

Calling a primitive type name like a function converts a value:
`Int(x)`, `Float(x)`, `Int32(x)`, `UInt8(x)` and so on. The source must be
a numeric type or `Bool` (`E0310`; `Bool` itself is not a conversion
target); float to integer truncates toward zero, and `Int(true)` is 1. A
float outside the target's range converts to the type's largest or
smallest value and NaN converts to 0 (`Int8(x)` with `x = 300.5` is 127).
A constant that does not fit the target type, integer or float, literal
or constant expression, is an error (`E0311`). A conversion to a narrower
integer type warns (`W0601`) unless the compiler knows that the value
fits:

- a constant expression, also one that reads `val` bindings initialized
  with constant expressions (`val W = 800`, then `Int32(W / 2 - 100)`; a
  binding whose constant does not fit warns and the warning gives the
  value);
- a binding that a comparison bounds on both sides, in the code the
  comparison guards: the body of `if n >= 0 and n < 100`, the code after
  `if v < lo or v > hi { return ... }` (or `break`, `continue`), the right
  operand of `and`. The bounds are constants or bindings that are bounded
  themselves, compared with `<`, `<=`, `>`, `>=` or `==`;
- the variable of `for i in range(n)` when `n` is bounded, and a binding
  declared or assigned with a value that is known this way;
- a variable clamped by assignment: after `if v < 0 { v = 0 }` and
  `if v > 255 { v = 255 }`, `v` is between 0 and 255;
- arithmetic on such values (`+`, `-`, `*`, `/`, `%`, `&`, `<<`, `>>`,
  unary `-` and conversions) whose result cannot leave the type it is
  computed in: `q % 100`, `c & 255`, `u >> 56` for a `UInt64`, `i * 40`
  for an `i` between 0 and 9.

<!-- unreleased -->
The same warning covers any other conversion to an integer type that lacks
some values of the source type: from a signed to an unsigned type of any
width (`UInt64(n)` of a negative `Int` is a large number), and from an
unsigned to a signed type of the same width (`Int(u)` of a `UInt64` above
the largest `Int` is negative). The length of a list, an array, a view, a
map, a set or a text is known not to be negative. To keep the bits on
purpose write `n.to_bits()` or `Int.from_bits(u)` (section 9.2), which do
not warn.
<!-- /unreleased -->

What is known of a `var` ends at an assignment to it, and at a loop whose
body assigns it. It is kept only for a local `var` that the function
reads, assigns, compares, converts, interpolates and passes to integer
parameters of named functions and does nothing else with: a variable a
closure, a `defer` or a `spawn` body uses, or one given to a method or to
a `var` parameter, has no known range, and neither has a global `var` or
a `var` parameter. Bind the value to a `val` first to check and convert
that. A value nothing bounds still warns, so a function that converts its
parameter checks the range first, as here, or uses a checked conversion
(`v.to_int32()`, described below):

```iron
val SCREEN_W = 800

func to_i32(v: Int) -> Int32 {
    if v < -2147483648 {
        return -2147483648
    }
    if v > 2147483647 {
        return 2147483647
    }
    return Int32(v)
}

func main() {
    val half = Int32(SCREEN_W / 2)
    var level = 300
    level = level * 7
    if level < 0 { level = 0 }
    if level > 255 { level = 255 }
    for i in range(4) {
        println("{Int32(i * 40)} {UInt8(level)} {half} {to_i32(i - 9)}")
    }
}
```

```output
0 255 400 -9
40 255 400 -8
80 255 400 -7
120 255 400 -6
```

 Numbers are converted to strings with
`n.to_string()` or by interpolation; strings are parsed with `s.to_int()`
and `s.to_float()`, which return a `Result` because a text may not be a
number (section 9.2). There is no `String(x)`.

```iron
func main() {
    val f: Float = 3.99
    val n = Int(f)
    val small: Int8 = 100
    val u: UInt8 = 250
    val total = Int(small) + Int(u)
    println("{n} {Int(-3.99)} {Int(true)} {Float(n) / 2.0} {total}")
    println("{"42".to_int().expect("a number") + 1} {"2.5".to_float_or(0.0) * 2.0} {n.to_string()}")
    println("{"4x".to_int().is_err()} {"4x".to_int_or(0)}")
}
```

```output
3 -3 1 1.5 350
43 5 3
true 0
```

A value that may not fit the narrower type is converted with a checked
conversion. Every integer type has, for every integer type, a method
`to_<type>()` that returns a `Result` (section 9.1.1) and a method
`to_<type>_or(default)` that gives `default` instead: `n.to_int32()` is a
`Result[Int32, RangeError]`, and `n.to_uint8_or(255)` is a `UInt8`. The
names are the type names in lower case: `to_int`, `to_int8`, `to_int16`,
`to_int32`, `to_int64`, `to_uint`, `to_uint8`, `to_uint16`, `to_uint32`,
`to_uint64`. The `Ok` holds the same number in the type asked for; the
`Err` says on which side the value lies:

| `RangeError` | When |
|---|---|
| `TooSmall` | the value is below the smallest value of the type: `(-1).to_uint8()`, `(-129).to_int8()` |
| `TooLarge` | the value is above the largest value of the type: `(256).to_uint8()`, a `UInt64` above the largest `Int` converted with `to_int()` |

A conversion that cannot fail (`to_int()` of an `Int32`) is always `Ok`.
A checked conversion never warns, and neither `W0601` nor the meaning of
`Int32(x)` changes: `Int32(x)` remains the conversion for a value the
program knows to fit. The methods exist on the integer types only; a
`Float` converts with `Int32(x)`, which gives the nearest end of the range.
A patch of `Int` or `Int32` (section 5.4) cannot declare a method with one
of these names (`E0255`), and `RangeError` is declared in every program,
like `ParseError`.

```iron
-- A quantity for a 32-bit field of a wire format: wrapping or clamping
-- would send a wrong order, so the function reports the value instead.
func wire_quantity(quantity: Int) -> Result[Int32, RangeError] {
    val q = try quantity.to_int32()
    return Result.Ok(q)
}

func main() {
    val n = 70000
    println("{n.to_int32().expect("70000 fits in 32 bits")} {n.to_int16().is_err()} {n.to_uint8_or(255)}")
    match wire_quantity(5000000000) {
        Result.Ok(q) -> println("sent {q}")
        Result.Err(e) -> {
            match e {
                RangeError.TooSmall -> println("the quantity is below what the field holds")
                RangeError.TooLarge -> println("the quantity is above what the field holds")
            }
        }
    }
    val level: UInt8 = 200
    println("{level.to_int8().is_err()} {level.to_int16().expect("an Int16 holds a UInt8")}")
}
```

```output
70000 true 255
the quantity is above what the field holds
true 200
```

---

### 2.10 SIMD vectors and masks

`Simd[T, N]` and `Mask[T, N]` are copyable values with a fixed lane count.
The lane type is a fixed-width integer, `Float32` or `Float64`. The lane
count must be a power of two that yields a total of 8, 16, 32 or 64 bytes.
For 8-bit lanes the total can also be 128 bytes. Comparisons operate on
corresponding lanes and return a mask. `m.any()` and `m.all()` convert a
mask to a Boolean condition. A loaded vector holds a copy of its lanes.

`Simd[T, N]` and `Mask[T, N]` are the only spelling of these types, and they
need no import. The type is written out wherever a type goes, including as
the receiver of a constructor and as a type argument:
`Simd[UInt8, 64].load(v, 0)`, `Simd[UInt8, 16](1, 2, ...)`,
`Mask[UInt8, 16].from_bits(b)`, `bytes.blocks[Simd[UInt8, 64]](0)`. There are
no short names: `U8x64` is an ordinary identifier that a program may declare.
For the operations and an executable scanner example, see the [SIMD guide](simd.md).

## 3. Expressions

### 3.1 Operators and precedence

Binary operators are left associative. From lowest to highest precedence:

| Level | Operators |
|---|---|
| 1 | `is` |
| 2 | `or` |
| 3 | `and` |
| 4 | `\|` |
| 5 | `^` |
| 6 | `&` |
| 7 | `==` `!=` |
| 8 | `<` `>` `<=` `>=` |
| 9 | `<<` `>>` |
| 10 | `+` `-` |
| 11 | `*` `/` `%` |
| 12 | unary `-` `not` `~` `heap` `shared` `weak` `comptime` `await` `try` |
| 13 | postfix `.name` `[i]` `[a..b]` `(args)` |

`is` binds loosest of all: `not s is Circle` parses as `(not s) is Circle`
and is a type error; write `not (s is Circle)`. Comparison binds tighter
than equality, so `1 <= 2 == true` is `(1 <= 2) == true`. `and` and `or`
short-circuit. Operands are evaluated from left to right (section 7.5.1).

```iron
func main() {
    println("{2 + 3 * 4 - 8 / 2 % 3}")
    println("{1 << 4 | 1} {6 & 3 ^ 1} {~0} {-7 / 2} {-7 % 3}")
    println("{1 < 2 and 2 < 3 or false} {not true} {1 <= 2 == true}")
}
```

```output
13
17 3 -1 -3 -1
true false true
```

### 3.2 Arithmetic, comparison, logical and bitwise operators

`+ - * / %` apply to two operands of the same numeric type. `+` also
concatenates two strings. `== !=` compare numbers, booleans, strings (by
content), enum values and `null`.<!-- unreleased --> Two pointers or two
handles of the same type are equal when they refer to the same storage.
Two nullable pointers or handles are also equal when both are `null`.
A nullable pointer or handle compares equal to its non-nullable form
when both refer to the same storage. Two tuples of the same type compare
when every element type has equality. They are equal when all corresponding
elements are equal. This rule applies to nested tuples too.<!-- /unreleased --> Two enum values are equal when they are
the same variant with equal payloads; an enum with an object or list in a
payload compares only against a unit variant (`shape == Shape.Empty`).
Objects and lists have no `==`: compare their fields or elements.
`< > <= >=` compare numbers, and strings in code point order. `and`,
`or`, `not` take `Bool` operands. `& | ^ ~ << >>` take integer operands
(`E0233`) of any width; `& | ^` need both of one type, and a shift has the
type of its left operand. A shift by the operand's width or more gives 0
for `<<` and the sign (0 or -1) for `>>`; a shift by a negative count is a
panic. Compound assignments `+= -= *= /= &= |= ^= <<= >>=` are
statements (section 4.3).

<!-- unreleased -->
#### 3.2.1 Integer overflow

An integer `+`, `-`, `*` or negation whose result does not fit its type
wraps around in an ordinary build. In a build that checks overflow it stops
the program, with the operation and its line:

```text
iron: integer overflow
  site: src/orders.iron:41
  operation: 9223372036854775807 + 1 does not fit in Int
```

| Build | Integer overflow |
|---|---|
| `iron build`, `run`, `test`, with or without `--release` | wraps |
| `--debug` (without `--release`) | stops the program |
| any of them with `--check-overflow`, or `check_overflow = "on"` in `iron.toml` (section 10.2) | stops the program |
| any of them with `--no-check-overflow` | wraps |

The check covers every integer type, signed and unsigned (`UInt8(3) - 4` is
an overflow), the compound assignments `+= -= *=`, the smallest value of a
signed type divided by -1 (its remainder is 0 in every build), and `sum()`
of a list or an array of integers. A result nothing reads stops the program
too. The stop is one like that of an index out of bounds: the program ends
with the message on standard error, or as JSON with
`IRON_PANIC_FORMAT=json`, and a task that overflows ends the program.

Not checked, and the same in every build: shifts (above), conversions such
as `Int8(n)` (section 2.9), SIMD vectors and floats. Arithmetic that the
compiler or the runtime adds is not checked either. A constant expression
that does not fit the type it is given to is an error in every build
(`E0292`); one whose final value fits is accepted, whatever its parts are
(`val k: Int8 = 100 + 100 - 100`). In a checked build an overflow during
compile-time evaluation (section 8) is an error (`E0232`).

Arithmetic that wraps on purpose, as in a hash or a checksum, says so and
does the same in every build:

| Method | Result |
|---|---|
| `a.wrapping_add(b)` | `a + b`, wrapped |
| `a.wrapping_sub(b)` | `a - b`, wrapped |
| `a.wrapping_mul(b)` | `a * b`, wrapped |
| `a.wrapping_neg()` | `-a`, wrapped |

They exist on every integer type, take an argument of the receiver's type
and work in compile-time evaluation. `add_overflow` and its like (section
9.2.1) return the wrapped result with a flag.

```iron
func fnv1a(text: String) -> UInt64 {
    var h: UInt64 = 14695981039346656037
    for b in text.bytes() {
        h = (h ^ UInt64(b)).wrapping_mul(1099511628211)
    }
    return h
}

func main() {
    val top: Int32 = 2147483647
    println("{fnv1a("iron")} {top.wrapping_add(1)}")
}
```

```output
6773895175305003099 -2147483648
```

The compiler leaves out a check it can prove cannot fail, such as that of
`Int(b) * 10 + 7` for a `UInt8`. What the rest cost depends on the program:
arithmetic in the innermost loop can no longer be reordered or vectorized
past a possible stop. The standard library is held to the same rule: it
wraps only by name.
<!-- /unreleased -->
### 3.3 String interpolation and concatenation

Inside a string literal, `{e}` evaluates `e` and inserts its text. Any
value that has a text form may be interpolated: numbers, booleans,
strings, enums (the variant name), objects with a
`readonly func to_string() -> String` method (through that method, also
behind `shared`), the nullable forms of all of these (`null` when there is no
value; for an object `T?` or `shared T?`, `to_string()` runs only when there is
a value), and the results of calls and field accesses. Interpolating a
value with no text form, such as an object without `to_string()`, is an
error (`E0334`). Floats print the shortest
decimal that reads back to the same value, without a trailing `.0`
(`3.0` prints as `3`); negative zero prints as `-0`, NaN as `NaN` and the
infinities as `inf` and `-inf`, and `to_float()` reads each of them back
(section 9.2). `x.to_fixed(2)` gives a fixed number of decimals. Two strings are joined with `+`, and `s += t`
appends to a `var` string.

```iron
func main() {
    val f = 3.0
    val name = "Iron"
    val s = "a" + "b" + "c"
    println("{name}: {f} {f / 4.0} {s} {s == "abc"} {true}")
}
```

```output
Iron: 3 0.75 abc true true
```

### 3.4 Calls, methods, fields and indexing

`f(a, b)` calls a function or a function value; arguments are positional
(`E0101` names named arguments as unsupported) and a trailing comma is
allowed. `x.field` reads a field, `x.method(args)` calls a method,
`Type.method(args)` calls a named init, a static function (section 5.3) or
a standard library function,<!-- unreleased --> `Type.method(x, args)` with an `x` of that type is the call
`x.method(args)`, held to the same rules,<!-- /unreleased --> and
`Type(args)` constructs an object (section 5.3). Arguments are evaluated
from left to right, after the receiver of a method call (section 7.5.1).
`xs[i]` indexes a list,
array or string (a string index yields a one-character string), and
`xs[a..b]` takes the characters `a` (inclusive) to `b` (exclusive) of a
string; `xs[a..]` runs to the end. On a list, `xs[a..b]` and `xs[a..]`
return a new list of those elements. An index or a range outside the
string or the list is a panic (sections 9.2 and 9.3).

A pointer, `shared` handle, `heap` value or `Box` cell is accessed with the
same `.` syntax as the value it refers to (auto-dereference); there is no
prefix `*` operator.

### 3.5 List and tuple literals

`[a, b, c]` is a list literal (a trailing comma is allowed and elements may
be spread over lines); a fixed array is a list literal checked against its `[T; n]` type (section 2.3), and
`[T; n]` itself is a type, not a value (`E0202`); `(a, b)` with two or more elements is a tuple literal.

### 3.6 Enum values

`Color.Red` names a unit variant and `Shape.Circle(1.0)` constructs a
variant with a payload. A variant whose payload is a type parameter that
is `Void` is constructed with no argument: `Result.Ok()` for a
`Result[Void, E]` (section 2.1.1). Enum values are compared with `==` and
taken apart with `match` (section 4.7).

### 3.7 Lambdas and closures

`func(params) [-> T] { body }` in expression position is a lambda. When
the lambda is passed directly to a parameter of function type (of a
function, a method, a static function, an interface method, an init, or a
list method such as `filter` and `reduce`), its parameter and return types
are taken from that parameter and may be omitted; everywhere else the
parameter types must be written (`E0324`) and a lambda without `-> T`
returns nothing, whatever its body does. Where the parameter's type names
a type parameter of a generic callee, the other arguments decide it
(`apply(func(x) { return x + 1 }, 3)` for
`func apply[T](f: func(T) -> T, x: T)`); a type only the lambda could
decide, such as the result type of `map[U]`, is taken from what the lambda writes
(`xs.map(func(x) -> Int { return x * 2 })`; `E0324` when it is left
out). A lambda's parameters cannot be `var` (`E0395`, section 2.5): to
change a binding of the enclosing function, the lambda captures it. A lambda
may refer to bindings of the enclosing function. A
`val` binding is captured by value. A `var` binding that a lambda
captures moves into a reference counted cell shared by the enclosing
function and every closure that captured it: mutations inside the lambda
are visible outside, and the closure may outlive the function that
declared the `var` (a counter closure keeps its count). A lambda may
capture a list only when it is passed directly as a call argument
(`E0328` otherwise); to share a list with a stored closure use `shared [T]`.
A `nocopy` value follows the same borrow rule (6.7): a lambda may capture
one only when it is passed directly as an argument to a callee that just
calls it during the call; it then reads the caller's binding, and the
value is dropped once, by that binding (`E0286` otherwise). A callee
keeps the closure, and the capture is rejected, when it stores the
parameter, returns it, hands it to a callee that keeps it, or is a
constructor, `push`, `insert` or a function without an Iron body; the
list methods `map`, `filter`, `reduce` and `forEach` only call it.
The environment of a closure is reference counted, so a closure may be
returned, stored in a field or list, and copied. A recursive lambda is
written by assigning it to the `var` it calls through
(`fact = func(n: Int) -> Int { ... fact(n - 1) }`); the cell and the
closure then refer to each other, and the runtime frees the pair once
nothing else reaches either. Two closures that call each other through
two such `var`s are not reclaimed.

```iron
func make_adder(n: Int) -> func(Int) -> Int {
    return func(x: Int) -> Int { return x + n }
}

func apply_twice(f: func(Int) -> Int, x: Int) -> Int {
    return f(f(x))
}

object Button {
    val on_click: func(Int) -> String
}

func main() {
    val add5 = make_adder(5)
    println("{add5(1)} {apply_twice(add5, 0)}")
    println("{apply_twice(func(x) { return x * 3 }, 2)}")
    val handlers: [func(Int) -> Int] = [add5, add5]
    println("{handlers[0](4)}")
    val b = Button(func(n: Int) -> String { return "clicked {n}" })
    println(b.on_click(3))
    var local = 1
    val bump = func() { local += 10 }
    bump()
    println("{local}")
    val xs = [1, 2, 3]
    val ys = [2]
    val common = xs.filter(func(x) { return ys.contains(x) })
    println("{common.len()}")
}
```

```output
6 10
18
9
clicked 3
11
1
```

### 3.8 Allocation expressions

`heap T(args)`, `heap(in: arena) T(args)`, `shared T(args)`, `shared [a, b]`,
`weak null` and `x.weak()` create values with an explicit
lifecycle; they are described in section 6. `heap` and `shared` may only
appear in front of an allocation expression, not in a parameter or a binding keyword position, and `heap`
not in a type annotation (`E0273`, `E0297`; `shared T` is a type, section 2.7); the reserved
`pool` keyword is rejected with `E0298`. `heap` requires an object or
collection allocation; `heap` of a number or `Bool` is a type mismatch
(`E0202`).

<!-- unreleased -->
The value `heap` allocates is an object, a list, an array of fixed size, a
map, a set, a `String`, an enum, a tuple, an optional, an interface value or
a function value. The binding is read, passed and assigned like a value of
that type (section 6.2). A `shared` or `weak` handle and a pointer have no
`heap` form (`E0202`).
<!-- /unreleased -->

### 3.9 Type tests

`x is T` is `true` when the interface value `x` currently holds an object
of type `T`. Inside the `if` block guarded by `x is T` (and after an early
return in the other branch), `x` is narrowed and the fields and methods of
`T` are available. The operand must be an interface or object value
(`E0322`). A test on a path of fields (`if self.shape is Circle`) narrows
the path, and that narrowing ends as the narrowing of a null check on a
path does (section 2.2): at the next call, among others. To work on an
interface value held in a field across calls, use `match`: an arm keeps
the value it matched.

<!-- unreleased -->
A method that changes its receiver, a `var` parameter and a `*T` parameter
work on the implementor where it is, inside the interface value:
`if self.shape is Circle { self.shape.grow(2) }`,
`self.shape.center.move(1, 0)`, `bump(self.shape.center)`. Code such a
call runs may reach the field under another name. When it replaces the
interface value while the call is still running (the field assigned
another value, of another type or of the same one; `null` assigned to a
field of type `I?`; the object the field belongs to replaced or
released), the program stops with
`an interface value was replaced while a call that uses its implementor is running`:
the call would go on with the bytes of another value. What the call
changes inside the implementor does not stop it. A `readonly` method and
a parameter that is not `var` are given the value the test found, which
is kept for the call (6.8). With `borrow_check = "strict"` such a program
is refused when it is checked (6.9.10).
<!-- /unreleased -->

The test narrows a binding only while nothing the block cannot see can
replace it with a value of another type. These are tested as any other
binding, and the test is `true` or `false` as usual, but they stay of
their interface type in the block, so a field or method that only `T` has
is an error there (`E0348`):

- a global `var`;
- a `var` binding, local or parameter, that a closure captures (a lambda, a
  `spawn` body or the body of a `parallel` loop), in the closure and
  outside it;
- a `var` parameter of interface type, in every function: it names the
  caller's variable, which may also be a global, a captured local, a field
  behind a `shared` handle or the argument of another parameter, so any
  call the function makes and any write through another name may replace
  it.

`match` is the form to use there for reading: an arm reads the value it
matched through its binding, whatever happens to the variable meanwhile
(section 4.7). The borrow checker asks that the binding is not read after
the change (`E0377`, 6.9.7), so the arm takes what it needs first. The binding of an arm is
read-only, so a function that changes the implementor through a `var` parameter of interface type
assigns the parameter a whole new value, or takes the implementor's own
type (`var c: Circle`). A `val`, a read-only parameter, and a local `var`
that no closure captures are narrowed as before.

```iron
interface Shape {
    readonly func area() -> Int
}

object Circle impl Shape {
    val r: Int
    readonly func area() -> Int { return self.r * self.r * 3 }
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}

func run(f: func() -> Void) { f() }

func main() {
    var sh: Shape = Circle(2)
    val replace = func() { sh = Square(5) }
    match sh {
        Circle(c) -> {
            val r = c.r
            run(replace)
            println("was a circle of radius {r}, is now of area {sh.area()}")
        }
        else -> { println("not a circle") }
    }
}
```

```output
was a circle of radius 2, is now of area 25
```

```iron
interface Shape {
    readonly func area() -> Float
}

object Circle impl Shape {
    val r: Float
    readonly func area() -> Float {
        return 3.0 * self.r * self.r
    }
}

object Square impl Shape {
    val side: Float
    readonly func area() -> Float {
        return self.side * self.side
    }
}

func describe(s: Shape) -> String {
    if s is Circle {
        return "circle of radius {s.r}"
    }
    if not (s is Square) {
        return "unknown"
    }
    return "square with area {s.area()}"
}

func main() {
    println(describe(Circle(1.0)))
    println(describe(Square(2.0)))
}
```

```output
circle of radius 1
square with area 4
```

### 3.10 `comptime`, `spawn` and `await`

`comptime e` evaluates `e` at compile time (section 8). `spawn("name") {
body }` starts a thread and yields a handle; `await h` waits for it and
yields the value the body returned (section 7).

---

## 4. Statements

### 4.1 Blocks and scope

A block is `{ statement* }`. Blocks are the bodies of functions, methods,
control statements and lambdas, and a bare block may appear as a statement.
A binding is visible from its declaration to the end of the enclosing block.
Stack values declared in a block are destroyed when the block exits, in
reverse declaration order (section 6.1). A binding may shadow a binding of
an enclosing scope, except that a `match` pattern binding may not shadow an
existing name (`E0227`).

### 4.2 Bindings

`val name = expr` declares an immutable binding and `var name = expr` a
mutable one. Either may carry a type (`val speed: Float = 2.5`), which is
required when the initializer does not determine it (`val xs: [Int] = []`,
`val h = Channel[Int](4)`) and lets a literal take another
numeric type (`val small: Int8 = 100`). A `var` binding may be declared
without an initializer and assigned later; reading it before every path has
assigned it is an error (`E0314`).

A `val` cannot be reassigned (`E0203`), have a field written (`E0234`) or
have a mutating method called on it (`E0235`); lists follow the same rule
for their mutating methods and index writes. `_` as a binding name
evaluates the initializer and discards it: it names nothing, so a scope
may hold any number of `val _ = ...` declarations, and the value is dropped
when its scope ends (a global's when the program ends).

`val (a, b) = expr` destructures a tuple; each position is a name or `_`,
at least two positions are required, an initializer is mandatory and a type
may be written after the pattern (`val (a, b): (Int, Int) = pair()`). The
written type must be a tuple type with one component per position; the
initializer is checked against it as for `val t: (Int, Int) = ...`, and
each name takes its component (`val (s, n): (String?, Int) = ("x", 1)`
makes `s` a `String?`).

The initializer of a `val` or `var` may be a `spawn` expression (section
7.1); `spawn` cannot appear anywhere else inside an expression.<!-- unreleased -->
The declaration may be a global: its task starts when the global is
initialized (section 5.7), before `main` and after the globals the body
reads.<!-- /unreleased -->

### 4.3 Assignment

`target = expr` stores into a `var` binding, a field of a `var` object or
of a `var` parameter, an element `xs[i]` of a `var` list, or a field
reached through a pointer, `shared` handle or `heap` binding. Any other
target (a tuple of names, a call result, a literal, a slice or another
expression) is an error (`E0389`), with a plain `=` and with a compound
operator alike. A field or an element is a place only when the path to
it starts at a binding or passes a pointer, a `shared` or `weak` handle or
a view. A field of a value that a call, a construction or an operator
produced is not one (`make().qty = 9`, `m.get(k).qty += 50` on a
`Map[K, V]` of objects: `E0389`): the store would go to a temporary that
nothing reads again. With a `Map[K, shared V]` the same statement writes
the shared object and is accepted. An element of a temporary list is
`E0235`. There is no assignment to several places at once: bind
with `val (x, y) = expr` (section 4.2), then assign each place. The compound
forms `+= -= *= /= &= |= ^= <<= >>=` compute `target op expr` and store
it; they are statements, not expressions, and are only defined for numeric
operands, and `+=` for a `var` string (section 3.3). A plain assignment evaluates `expr` before the index or receiver
inside `target`; a compound one evaluates those first, once (section
7.5.1). Assignment to a `val` parameter is an error (`E0266`); declare
the parameter `var` to mutate it (section 5.2).

### 4.4 `if`

```text
if cond { ... } elif cond { ... } else { ... }
```

Conditions must be `Bool`; the braces are mandatory; `elif` and `else`
are optional. `if x is T` narrows `x` inside the block (section 3.9).

### 4.5 `while`

`while cond { ... }` repeats its block while the condition holds.

`break` leaves the innermost `while` or `for`, and `continue` starts its next
iteration (for a `for` over `range(n)`, with the next number). Both first run
the `defer`s and drop the values of every scope they leave inside the loop
body. They apply to the loop of the same function body: one inside a
lambda, a `defer` or a `spawn` block within the loop, or outside any loop, is
an error, and so is one in a `parallel` loop, whose iterations run
independently (`E0335`). A `match` arm may be a `break` or `continue`.

```iron
func main() {
    var found = -1
    for x in [4, 7, -2, 9, -5] {
        if x > 0 {
            continue
        }
        found = x
        break
    }
    var n = 0
    while true {
        n += 1
        if n == 3 {
            break
        }
    }
    println("{found} {n}")
}
```

```output
-2 3
```

### 4.6 `for`

`for name in iterable { ... }` binds `name` to each element in turn. The
iterable may be a list, fixed array, bounded vector or `shared [T]` (elements),
a string (one-character strings), a `Set[T]` (items) or `range(n)` (the
integers `0` to `n - 1`); a `Map[K, V]` is iterated with two names, `for
(key, value) in m` (section 9.10). The loop variable is immutable inside
the body. `range` takes exactly one argument and is written only as the
iterable of a `for` loop; a loop does not iterate over an integer (`for i
in 10` is an error: write `for i in range(10)`), nor over any other value
(`E0202`). Appending `parallel` after the iterable runs the
iterations on several threads (section 7.4).

A loop over a growable list reads the elements in place, so the list must
keep them where they are until the loop is done. The body may change
other lists, but adding to the iterated
list, removing from it or replacing it in the body is an error (`E0346`):
collect the changes and apply them after the loop, loop over `xs.copy()`,
or use a `while` loop over indices. Where the compiler cannot see the
change (a function or closure the body calls, another `shared` handle, a list
reached through a field), the list is pinned while the loop runs: growing
it past its capacity, removing, inserting, popping or clearing elements,
or freeing it aborts with `list changed while a pointer to one of its
elements is in use`. The pin ends on every way out of the loop.

A list of interface values keeps the elements of each implementor
together, so an element that is given a value of another implementor
(`xs[i] = v`) is added to the storage of that implementor. While the list
is pinned this is a growth like any other: when that storage is full,
the assignment aborts with the same message.

The loop variable is the element as it sits in the list or the array: the
string, the list or the handle in it is the one the list owns, not a copy.
So the body does not replace an element of the iterated list either, when
the element owns memory: a string, a list, a map or a set, a function, an
interface value, a `shared` or `weak` handle, or an optional, an object, an
array or an enum that holds one. Neither does it replace such a part of an
element (`xs[i].name = v`), nor add to or remove from a list, a map or a
set stored in one (`xs[i].items.push(v)`). Each is an error on every build
(`E0377`), for a growable list, an array of fixed size and a bounded
vector, with `xs[i] = v`, `xs[i] += t` and `xs.set(i, v)` alike, whatever
the index: nothing would stop the program at run time, since the list
itself does not change. Elements that are numbers, Bools or enums of plain
variants may be assigned, and so may a number stored in an element.

What lies behind a growable list stored in the element is not part of the
element: the loop variable has the list, and reads the buffer that list has
now. So in a loop over the rows of a `[[String]]` a cell may be replaced
(`rows[i][k] = v`), and so may `xs[i].items[k]`; the loop variable reads the
new value. Adding to the row, removing from it or replacing it as a whole is
the error above, and so is replacing a cell in a loop over the row itself,
or when the row is an array of fixed size or a bounded vector, which holds
its cells in the element:

```iron
func main() {
    var rows = [["a", "b"], ["c", "d"]]
    for row in rows {
        rows[0][1] = row[0] + "!"
        println(row[1])
    }
}
```

```output
a!
d
```

To change elements in place, loop over indices and read the element where
it is:

```iron
func main() {
    var names = ["ada", "grace"]
    for i in range(names.len()) {
        names[i] = names[i].upper()
    }
    println(names[1])
}
```

```output
GRACE
```

<!-- doctest-expect-error: E0377 -->
```iron
func main() {
    var names = ["ada", "grace"]
    for n in names {
        names[0] = n.upper()
    }
}
```

A change of an element that the body does not make itself, made by a
function or a closure it calls, is not seen without the borrow checker and
is `E0377` with it (section 6.9.7).

```iron
func main() {
    var total = 0
    for n in [1, 2, 3] {
        total += n
    }
    for i in range(3) {
        total += i
    }
    var k = 0
    while k < 3 {
        k += 1
    }
    for c in "héy" {
        print("[{c}]")
    }
    println("")
    if total > 100 {
        println("big")
    } elif total > 5 {
        println("medium: {total} {k}")
    } else {
        println("small")
    }
}
```

```output
[h][é][y]
medium: 9 3
```

With the borrow checker on (section 6.9.7), a change to the iterated list
that this error does not see, such as one to a list named by a field, is a
compile error (`E0377`) instead of the panic.

### 4.7 `match`

```text
match subject {
    pattern -> statement
    pattern -> { statements }
    else -> statement
}
```

The subject must be an enum value, an integer, or an interface value
(`E0323`; `String`, `Bool` and `Float` subjects are rejected). Each arm is
a pattern, `->`, and either a single statement or a block. The optional
`else` arm must come last. A `match` that starts a statement is a statement, and its arms
usually `return` or print; a `match` written where a value is expected
gives a value (section 4.7.1).

Patterns:

- `Enum.Variant` matches a unit variant; `Enum.Variant(a, b)` matches a
  payload variant and binds its fields to new immutable names. `_` skips a
  field. The `Enum.` qualifier may be omitted when the variant name is
  unambiguous. A pattern may not bind a name that already exists in scope
  (`E0227`), and the number of bindings must equal the payload arity
  of every pattern, nested ones included (`E0225`). A payload that is
  `Void` (`Ok` of a `Result[Void, E]`) is skipped with `_`; binding it to a
  name is `E0388`.
- An integer literal (or constant expression) matches that value of an
  integer subject; an `else` arm is then required (`E0224`).
  The arm takes the subject's type, and a value outside it is an error
  (`E0292`): `300 ->` on a `UInt8` subject, `-1 ->` on a `UInt64`. On a
  `UInt64` or `UInt` subject an arm may be above the largest `Int`
  (`18446744073709551615 ->`). The same value in two arms is `E0226`.
  Any other expression of an integer type (a binding, a top level `val`, a
  call, `n + 1`) is not a constant and is not an arm (`E0349`), nor is a
  constant expression without a value (`1 / 0`): compare such a value with
  `if`.
- For an interface subject, `Type(name)` matches when the value holds a
  `Type` and binds it as `name`, giving access to the object's fields. The
  arm takes a single name; a nested pattern in its place is an error (`E0202`).
<!-- unreleased -->
  To match without binding, write `Type` or `Type(_)`. Empty parentheses
  (`Type()`) are an error (`E0225`).
<!-- /unreleased -->

A binding of an arm is immutable. Whether it is a copy of the payload or a
view of it inside the subject depends on the payload's type, and an arm
that views its subject may not replace it while it reads the binding
(`E0377`, section 6.9.7, "A match arm and its subject").

An arm must be a pattern of the subject's kind: a variant pattern on an
integer subject, or an arm of any other type that is not an integer
(`String`, `Float`, `Bool`, `null`, another enum) on an integer or enum
subject, is a type error (`E0202`). On an enum subject a pattern written
without its qualifier must name one of the subject's variants (`E0228`).
An integer arm on an enum subject is a type error as well (`E0202`).

A match on an enum or interface must cover every variant or implementor,
or have an `else` arm (`E0224`); an arm that can never match is an error
(`E0226`). A nested payload pattern must be a variant of the payload's own
enum; on a payload of any other type, including an optional or a `shared`
handle of that enum, it is a type error (`E0202`). A nested payload pattern
such as `Outer.Some(Inner.Circle(r))` is rejected (`E0332`) when the inner enum has more than one variant, since the
inner pattern is not tested at run time: bind the payload and match it in a
second `match`.

```iron
enum Shape {
    Circle(Float),
    Rect(Float, Float),
    Empty,
}

interface Animal {
    readonly func sound() -> String
}

object Dog impl Animal {
    val name: String
    readonly func sound() -> String {
        return "woof"
    }
}

object Cat impl Animal {
    val lives: Int
    readonly func sound() -> String {
        return "meow"
    }
}

func area(s: Shape) -> Float {
    match s {
        Shape.Circle(r) -> return 3.0 * r * r
        Shape.Rect(w, h) -> return w * h
        Shape.Empty -> return 0.0
    }
    return 0.0
}

func size(n: Int) -> String {
    match n {
        0 -> return "zero"
        1 -> return "one"
        else -> return "many"
    }
    return "unreachable"
}

func main() {
    println("{area(Shape.Rect(2.0, 3.0))} {area(Shape.Empty)} {area(Shape.Circle(1.0))}")
    println("{size(1)} {size(7)}")
    val pets: [Animal] = [Dog("Rex"), Cat(9)]
    for a in pets {
        match a {
            Dog(d) -> println("{d.name} says {d.sound()}")
            Cat(c) -> {
                val lives = c.lives
                println("cat with {lives} lives says {c.sound()}")
            }
        }
    }
}
```

```output
6 0 3
one many
Rex says woof
cat with 9 lives says meow
```

Generic enums work the same way, with the two extra steps noted in section
2.8 (`Result` is the standard library's, section 9.1.1; a program declares
its own generic enums the same way, `enum Tree[T] { Leaf, Node(T) }`):

```iron
func parse_positive(n: Int) -> Result[Int, String] {
    if n > 0 {
        val ok: Result[Int, String] = Result.Ok(n)
        return ok
    }
    val err: Result[Int, String] = Result.Err("not positive")
    return err
}

func main() {
    val r: Result[Int, String] = parse_positive(-1)
    match r {
        Result.Ok(v) -> {
            val n: Int = v
            println("ok {n}")
        }
        Result.Err(e) -> {
            val msg: String = e
            println("error: {msg}")
        }
    }
}
```

```output
error: not positive
```

#### 4.7.1 A match that gives a value

A `match` written where a value is expected gives the value of the arm
that runs: in the initializer of a `val` or `var`, on the right of an
assignment, as an argument, an operand, an element, a part of a string
interpolation, a condition, or after `return`. A `match` that starts a
statement is the statement of section 4.7 and gives nothing: where it
stands decides, never what its arms look like. Subjects, patterns,
bindings and exhaustiveness (`E0224`) are those of the statement, so a
value match never lacks a value: a case without an arm is an error.
[Handling failure](handling-failure.md) shows its use on a `Result`.

```text
val name = match subject {
    pattern -> expression
    pattern -> {
        statements
        expression
    }
    pattern -> return expression
    else -> expression
}
```

**Arms.** Each arm ends in its value or leaves:

- an expression after `->` is the arm's value;
- in a block, the last statement is an expression on its own line, and it
  is the arm's value (nowhere else is the last expression of a block a
  value);
- an arm, or the last statement of a block arm, that is a `match` gives
  what its own arms give;
- `return`, `break` and `continue` leave, as they do in a statement
  `match`; such an arm gives no value and needs none.

An arm that ends in anything else (a declaration, an assignment, an `if`,
a loop), an empty arm, and a match of which no arm gives a value are
errors (`E0397`). A call that returns nothing is not a value (`E0388`).
<!-- unreleased -->

Even `OS.exit(1)` gives the arm no value. To leave the function when
conversion fails, use `return` in that arm. If failure should stop the
program, the whole match can be written `text.to_int().expect("an integer")`.

```iron
func show(text: String) {
    val n = match text.to_int() {
        Ok(v) -> v
        Err(_) -> return
    }
    println("{n}")
}

func main() {
    show("12")
    show("bad")
}
```
```output
12
```
<!-- /unreleased -->

**Type.** When the match initializes a binding with a declared type, is
assigned to a place, or is returned, that type is the one every arm must
give, by the rules of assignment (section 4.3): `val q: Int? = match ...`
takes an `Int` from one arm and `null` from another (`E0202` otherwise,
`E0215` under `return`). Anywhere else the first arm that gives a value
gives the type, and every other arm must be assignable to it (`E0396`);
when that first value has no type of its own (`null`, `[]`), declare the
type (`E0229`).

**What an arm's value is.** A value match means what the statement match
with an assignment in each arm means, and the compiler builds exactly
that:

```text
val n = match r {          var n            // a val once the match ran
    Ok(v) -> v             match r {
    Err(e) -> 0                Ok(v) -> n = v
}                              Err(e) -> n = 0
                           }
```

so `return match ...` returns from each arm, `place = match ...` stores
from each arm, and in any other position a hidden binding receives the
value and is read where the match was written.<!-- unreleased --> Where that position
keeps the value (an element given to `push`, `insert` or `set`, an element
of a list or tuple literal, a field of a construction, a payload, a map
value, the value a `shared`, `heap`, `Box` or `Mutex` cell is made from, the
start value of `reduce`), the value moves there from the hidden binding, as
a value constructed in that place does: no `copy` block runs, and its
`drop` block runs once, for the value where it is kept. An argument of a
parameter is lent the hidden binding, which then keeps the value to the
end of its block.<!-- /unreleased --> The value of an arm is
therefore copied or moved as that assignment does it: a fresh value (a
call's result, a construction, a literal) moves, a number or a string
read from a binding or a payload is copied, and a value that is never
copied implicitly (a list, an interface value, section 6.7) needs
`.copy()` (`E0328`), also when it is a payload of a subject that
something else owns. The one payload of an arm moves when the subject is
a value nothing else owns (the result of a call, of an `await` or of a
`try`, or an enum written in place) and the arm gives the payload itself
as its last line: `val conn = match connect(url) { Result.Ok(c) -> c ... }`
moves the connection out of the call's `Result`, which then holds nothing
and is not dropped.<!-- unreleased --> `return match connect(url) { Result.Ok(c) -> c ... }` moves it to
the caller in the same way.<!-- /unreleased --> A payload of a subject kept in a binding, a field or
an element, one of several payloads of a variant, and a payload named
anywhere but as the arm's value stay views (`E0286` for a `nocopy` value,
`E0328` for a list or an interface value); a deferred block of the arm
cannot use a payload that moved (`E0337`) and a closure cannot mention
one (`E0338`).<!-- unreleased --> Such a value moves out of
the hidden binding as well, so a match can stand wherever its type can be
constructed in place: `conns.push(match connect(url) { Result.Ok(c) -> c ... })`.<!-- /unreleased --><!-- released: Read from
the hidden binding, such a value can be lent (an argument) but not stored
(an element of a list, a field of a construction): initialize a `val` with
the match and move it with `take()`. --> The
bindings of an arm are views or copies of the subject exactly as in the
statement (section 6.9.7), and the subject and the temporaries of the
arms are dropped as they are there. A binding declared with `val` cannot
be assigned after its match (`E0203`). Two limits follow from the binding
being unset until an arm has run. Its type can have a destructor only
when every arm gives the value or leaves the function with `return`, so
that the binding holds a value wherever it can be named; the destructor
does not run for a binding no arm has stored into. With an arm that
leaves with `break` or `continue` such a type is `E0327` (`return match
...` has no such binding and no such limit). And a match is not a place:
nothing can be stored into it.

**Order.** The subject is evaluated once, then the one arm that matches.
A match that is the whole initializer, the whole right side of `=` or the
whole operand of `return` runs where it is written. In any other position
the match runs before the rest of its statement, and the compiler accepts
the statement only when that is the order section 7.5.1 gives anyway:
whatever the statement evaluates before the match must be a literal, a
`val` or a parameter, another value match, or a binding or field the match
cannot change; a method's receiver may always be a name or a field when
the method works on it in place (an object, a list, a handle). A call, an
element read or an operator evaluated before the match, or a binding the
match may assign, is `E0399`: bind it, or the match, to a `val` first. A
match cannot give a value in the right operand of `and` or `or`, in a
`while` or `elif` condition, in a deferred expression, or outside a
function body (`E0398`).

```iron
enum Side {
    Buy,
    Sell,
}

func parse(text: String) -> Result[Int, String] {
    if text == "" {
        return Result.Err("empty")
    }
    return Result.Ok(text.len())
}

func sign(s: Side) -> Int {
    return match s {
        Side.Buy -> 1
        Side.Sell -> -1
    }
}

func total(words: [String]) -> Int {
    var sum = 0
    for w in words {
        val n = match parse(w) {
            Ok(v) -> v
            Err(e) -> {
                if e == "empty" {
                    continue
                }
                0
            }
        }
        sum += n * match n {
            1 -> 10
            else -> 1
        }
    }
    return sum
}

func main() {
    val label: String = match sign(Side.Sell) {
        1 -> "long"
        else -> "short"
    }
    val sum = total(["a", "", "abc"])
    println("{label} {sum} {match sign(Side.Buy) { 1 -> "up" else -> "down" }}")
}
```

```output
short 13 up
```

### 4.8 `return`

`return expr` leaves the function with a value; `return` alone leaves a
function without a result type. Every path of a function with a result type
must return (`E0293`), and the value must have the declared type (`E0215`).
A `return` inside an `init` may not carry a value (`E0252`) and may not
leave fields unassigned (`E0250`).

### 4.9 `defer`

`defer statement` and `defer { block }` schedule the statement to run when
the enclosing block exits, whether by falling off its end or by `return`.
Deferred statements run in reverse order of registration, after the
block's own statements and before its stack values are destroyed. A
deferred statement evaluates its expressions when it runs, not when it is
registered. Inside a
loop body, deferred statements run at the end of each iteration. When the
program stops (a failed check, `assert`, `OS.exit`), deferred statements do
not run (section 7.5.1). The most
common form is `defer free x` for a heap value (section 6.2). A deferred
body runs while its block exits and cannot leave it: `return` inside it is
an error (`E0336`), as are `break` and `continue` (`E0335`). A lambda
inside a deferred body may return from itself. In a parallel loop inside
deferred work, a bare `return` ends only the current iteration.

<!-- unreleased -->A deferred statement runs after `return x` has read its value, so it
never changes what the caller receives. When it names the returned local
`x`, and `x` is a `var` that owns memory, the local does not simply move to
the caller. A list is taken: the deferred statement finds `x` empty, and
what it puts there is released with the block (indexing it there fails as
on any empty list). Any other value is copied for the caller, and the
local stays as it is for the deferred statement. A value that holds a
`nocopy` part can be neither taken nor copied, so the `return` is `E0286`:
do the work before the `return`, or return a map or a set of such values
with `return x.take()`. A `val`, which a deferred statement cannot change,
moves as every returned local does. A deferred statement that writes
through a `ViewMut` of the returned local is `E0370` (section 2.3.1).<!-- /unreleased -->

```iron
func main() {
    {
        defer {
            println("cleanup 2")
        }
        defer println("cleanup 1")
        println("body")
    }
    var i = 0
    while i < 2 {
        defer println("end of iteration {i}")
        i += 1
    }
    println("done")
}
```

```output
body
cleanup 1
cleanup 2
end of iteration 1
end of iteration 2
done
```

### 4.10 `free` and `leak`

`free x` releases the heap value bound to `x` and `leak x` marks it as
intentionally never freed; both are described in section 6.2.

### 4.11 `in arena { ... }`

`in a { ... }` makes `a` (an `Arena`) the default allocator for every
`heap` expression inside the block (section 6.6).

### 4.12 Expression statements

A call, method call or `spawn` expression may stand as a statement. Any
other expression on its own is accepted by the parser but has no effect.<!-- unreleased --> It
warns (`W0621`): `position == target` on a line of its own compares and does
not assign. A comparison warns whatever its operands are; any other expression
warns when nothing in it calls, constructs, allocates or waits. An element, a
slice, a read through a pointer and a division that stand alone do not warn,
because each can stop the program.<!-- /unreleased -->

A statement whose value is a `Result` warns (`W0620`): the `Err` it may
carry would be dropped without a trace. This holds for a call, a method
call, a binding or field named on a line of its own, and `try e` when the
`Ok` of `e` is itself a `Result`, in every statement position (a block, an
arm of a `match`, a lambda body, a `defer`). Only `Result` is reported, not
an optional and not another value. Using the value in any way ends the
warning: `match`, `try`, a method of `Result` (`expect`, `is_err`), an
argument, a binding. `val _ = call()` is the way to say that the result is
dropped on purpose:

<!-- unreleased -->
```iron
import io

func main() {
    IO.remove("/tmp/iron-manual-missing.txt")                -- W0620
    val _ = IO.remove("/tmp/iron-manual-missing.txt")        -- on purpose
    val _ = IO.remove("/tmp/iron-manual-missing-2.txt")
    println("done")
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

func main() {
    IO.delete_file("/tmp/iron-manual-missing.txt")                -- W0620
    val _ = IO.delete_file("/tmp/iron-manual-missing.txt")        -- on purpose
    val _ = IO.delete_file("/tmp/iron-manual-missing-2.txt")
    println("done")
}
```
-->

<!-- unreleased -->
The same warning covers a failure that no later code can see:

- **a task whose `Result` nobody can await.** A `spawn` without a handle
  whose body returns a `Result`, a call that gives a `Task[Result[T, E]]`
  and stands as a statement, and a handle of such a task that is never
  named again. Take the `Result` apart inside the task, or bind the handle
  and `await` it.
- **a `Result` under a name that is never read.** A local `val` or `var`,
  a name of a destructuring `val (a, b)` included. A mention of the name
  anywhere is a read: in one branch only, in a closure, a task, a `defer`
  or a string, as an argument or as the returned value. Assigning the
  binding is not a read, so a `var` that is only written warns.

A parameter, the variable of a `for`, a name of a pattern and a top-level
binding are not reported, nor is a value that only holds a `Result` inside
it (an optional, a tuple, a list). `_` says that the value is dropped on
purpose; another name, `_r` for example, is a name like any other:

```iron
enum OrderError { Rejected(String) }

func send(quantity: Int) -> Result[Int, OrderError] {
    if quantity <= 0 { return Result.Err(OrderError.Rejected("no quantity")) }
    return Result.Ok(quantity)
}

func main() {
    spawn("order") { return send(0) }              -- W0620: nothing can await it
    val sent = send(0)                             -- W0620: never read
    val _ = spawn("order") { return send(0) }      -- on purpose
    val _ = send(0)                                -- on purpose
    val order = spawn("order") { return send(0) }
    match await order {
        Result.Ok(n) -> println("sent {n}")
        Result.Err(e) -> println("failed: {e}")
    }
}
```
<!-- /unreleased -->

A warning does not stop a build unless the build is told so
(`--warnings-as-errors`, or `warnings_as_errors = "on"` in `iron.toml`,
sections 10.2 and 10.4). No syntax in a source file turns one warning off
or into an error.

---

## 5. Declarations

A program is a sequence of top-level declarations: imports, functions,
objects, patches, interfaces, enums and global bindings. Declarations may
appear in any order and are visible throughout the file. Most become visible
throughout the package when `pub`; section 5.10 records the current exceptions.

### 5.1 The entry point

<!-- unreleased -->
A library has no entry point. Defining a top-level `func main` in a library
is a build error (`E0202`). A method may be called `main`.
<!-- /unreleased -->

A binary program has exactly one `main`, with no result type, written
either `func main()` or `func main(args: [String])` to receive the
command-line arguments after the program name (UTF-8, `iron run file.iron
-- a b` passes `a` and `b`); any other parameter list is an error
(`E0202`)<!-- unreleased -->, and so is a result type (`E0318`)<!-- /unreleased -->.
Execution starts there and the process exits with status 0 when `main`
returns<!-- unreleased -->; `OS.exit(code)` (section 9.6.1) ends it with another<!-- /unreleased -->. A run-time failure (index out of range, division by
zero, failed `assert`, stale pointer) prints a message to standard error and
aborts.

```iron
func main() {
    val samples = [10, 20, 30, 40, 50]
    var total: Int = 0
    for sample in samples {
        total += sample
    }
    println("processed={len(samples)} total={total}")
}
```

```output
processed=5 total=150
```

### 5.2 Functions

```text
func name[T, U](p1: T1, var p2: T2) -> R { body }
```

Parameters are `val` by default: a parameter cannot be reassigned or
mutated (`E0266`; `E0235` for a mutating method called on it). A function, method or initializer that declares
`var p: T` receives the caller's place by reference. Every write through
`p` is immediately visible through other references to that place. A closure
or task that outlives the call cannot capture the parameter.<!-- unreleased --> The
capture is `E0271`, and so is one of the `self` of a method (section 5.3).<!-- /unreleased --> A function
with a `var` parameter is called by name only: its name anywhere but as
the function of a call is `E0395`, since a function type does not carry
`var` and a call through a function value would hand the body a copy
of the argument to change (section 2.5).
The argument must be a local, captured or module-level `var` binding,
or a mutable field or element of one (E0267).<!-- unreleased --> The function
may assign a value of the parameter's type to that place, so the place is
declared with the same type (`E0217`): one declared `T` cannot hold the `null`
of a `T?`, and one declared `threadsafe func()` cannot hold what is assigned
to a `func()`. An object may be given as an interface it implements; the
program stops if the function then assigns another implementor.<!-- /unreleased --> Its storage stays alive
for the call. The compiler pins an enclosing list or allocation, so
changing that list, or freeing or resetting that allocation, aborts while the
call runs (section 6.4). A list parameter is lent (never copied); a `var`
list parameter lets the body grow or shrink the caller's list. An object
parameter is lent for the call; it is not copied and its `copy` or `drop`
block does not run in the callee. A `nocopy` parameter borrows the caller's storage
(6.7). The result type follows
`->`; omit it for a function that
returns nothing. Argument count and types must match exactly (`E0216`,
`E0217`). Functions cannot be overloaded (`E0201`) and there are no default
or named arguments. Type parameters are written after the name (section
2.8).

A function or method that nothing in the program can call is checked like
any other but is not compiled into the binary. Reachability starts at
`main` (the `test` blocks in a test build), follows calls, function values,
lambdas and tasks, and keeps the `drop`, `copy`, `hash`, `equals` and
`to_string` methods of every type the kept code uses and every method named
like a method of an interface. A type nothing kept uses is not compiled
either. A library archive (`iron build` of a `lib`
package) keeps every function of the package and drops only the unused
ones of the standard library. Importing a large module such as `ml`
therefore costs build time only for what the program uses.

```iron
object Point {
    var x: Int
    init(x: Int) {
        self.x = x
    }
    func bump() {
        self.x += 1
    }
}

func by_value(p: Point) -> Int {
    return p.x + 100
}

func by_var(var p: Point) {
    p.x = 99
    p.bump()
}

func set_seven(var n: Int) {
    n = 7
}

func grow(var xs: [Int]) {
    xs.push(4)
}

func main() {
    var a = Point(1)
    println("{by_value(a)} {a.x}")
    by_var(a)
    var n = 1
    set_seven(n)
    var xs = [1, 2, 3]
    grow(xs)
    println("{a.x} {n} {xs.len()}")
}
```

```output
101 1
100 7 4
```

A top-level function name is a function value: `val f = twice`,
`apply(twice, 4)` and `[twice]` work like the equivalent lambdas. The
name of an `extern func` (section 5.8) is a function value in the same
way. A function with a `var` parameter, generic or `extern` included, is
not (`E0395`). Compiler built-ins such as `print`, `println`, `len`, `range` and `fill`
are calls, not values: naming one without calling it is `E0202`.<!-- unreleased --> So is
the name of a generic function that is not called: nothing chooses its type
arguments (`via_any(count, ys)`, `val f = count`). Call it in a lambda,
`via_any(func(xs: [String]) -> Int { return count(xs) }, ys)`.<!-- /unreleased -->

Compiler hints on the line directly above a function are
`//iron:fusible`, `//iron:inline`, `//iron:noinline` and `//iron:cold`.
They respectively allow list-loop fusion, require inlining, prevent
inlining, and put an unlikely slow function on the backend's cold path.
`inline` and `noinline` together warn with `W0617`; recursive `inline` warns
with `W0631` because it cannot be honored everywhere. The older `@fusible`
means `//iron:fusible` and is accepted while code migrates (section 1.2).

The compiler hint `//iron:fusible` on the line directly above a `func` or
a method is a checked claim: the function can run inside a fused list loop
(section 9.3.2), which means that it has no observable effect and cannot
panic. The compiler verifies the claim when it builds the program and
reports warning W0618, with the reason, for a function that does not keep
it. The hint changes nothing else: fusion is decided by the same proof for
every callback, hinted or not, and a program prints the same with its hints
removed. The older `@fusible` before `func` means the same and is accepted
while code migrates (section 1.2).

### 5.3 Objects

```text
object Name[T] impl Interface1, Interface2 {
    val immutable_field: Type
    var mutable_field: Type
    pub var exported_field: Type

    init(params) { self.field = ... }
    init named(params) { ... }

    func mutating(...) -> R { ... }
    readonly func observer(...) -> R { ... }
    pure func computation(...) -> R { ... }

    copy { ... }
    drop { ... }
}
```

An object is a value type made of named fields. Every field is declared
with `val` or `var` and a type (`E0176`); a field cannot have an inline
default value (`E0262`). An object is constructed by calling its name with
the arguments of its anonymous `init`: `Name(args)`. When an object declares
no `init`, it must have only `val` fields (`E0264`) and is constructed
positionally, one argument per field in declaration order.

**Initializers.** `init(params) { ... }` is the anonymous initializer and
`init name(params) { ... }` a named one, called as `Name.name(args)`. The
body assigns every field through `self` exactly once for `val` fields
(`E0248`) and at least once for `var` fields on every path (`E0247`); it
may not read a field before assigning it (`E0246`), call a method on the
partially built `self` (`E0249`), return early (`E0250`), delegate to
another `init` (`E0251`) or return a value (`E0252`).<!-- unreleased --> The first
store of a field of `self` ends nothing. Every other assignment in an `init`,
to a field that holds a value already or to a field of another object, ends
the old value as an assignment anywhere else does: its `drop` block runs and
what it owns is released.<!-- /unreleased --> An object has at
most one anonymous `init` (`E0201`). `Name.init(args)` is an explicit
spelling of `Name(args)`. An `init` makes a new object and is called
only through the name of its type: on a value that exists (`x.init(args)`,
`x.name(args)`, `self.init(args)` in a method, `Name.init(x, args)`) it is
`E0303`. A value is replaced by assignment, `x = Name(args)`, which
releases what the old value held; a method, which cannot assign `self`,
assigns the fields. An `init` is not a method of an interface the object
implements: a named `init` with the name of an interface's method is
`E0205`.

<!-- unreleased -->
Until every field is assigned, `self` can be used only to name a field
(`self.x`). A use of the object as a whole is `E0249`, as a method call is:
giving it to a function (`register(self)`), copying it, binding it or storing
it in another value. The code that received it would read a field that holds
nothing, or end a value that was never made. `self.x += v` reads the field
(`E0246`). The body of a lambda, a task or a parallel loop written in an
`init` may read and store the fields assigned before it; reading another
field there is `E0246`, and storing one is `E0249`. A `match` assigns a field
when every arm does, as an `if` with an `else` does. A field that a `defer`
stores is assigned where the block of the `defer` ends, not before.
<!-- /unreleased -->

`//iron:align=N` directly above an object, field, local `val` or local
`var` raises its alignment to a power of two from 1 through 4096.
`//iron:align=cacheline` means 64 bytes, or 128 on Apple arm64. An alignment
below the natural alignment is `E0368`. Stack values, fields, fixed arrays
and list elements honor over-alignment. Allocations with `heap`, `shared`,
and `heap(in: arena)` preserve the alignment of the value. Arena capacity
includes the padding needed to reach each aligned address. Interface, closure
and spawned-task storage still diagnose unsupported alignments with `E0368`.

A dynamic list can request storage alignment in its type.
For example, `var bytes: [UInt8, align: 64] = []` aligns the start of
its element buffer to 64 bytes. The numeric range and `cacheline`
spelling match the alignment directive. Growing, copying, and taking a
list preserve its storage alignment, including the empty list left by
`take()`. A `[UInt8]` parameter can borrow a list with any storage
alignment. A `[UInt8, align: 64]` parameter expects that exact list type.
The native list descriptor carries the storage alignment after capacity.
Rebuild previously generated native archives that exchange lists, or
objects containing lists, when upgrading to this descriptor layout.

**Methods** are declared inside the object body with `func`, take an
implicit receiver `self` of the object type, and are called as
`value.method(args)`. A method has one of three tiers:

| Tier | May write `self` | May call | I/O |
|---|---|---|---|
| `func` (default, mutating) | yes | anything | yes |
| `readonly func` | no (`E0238`) | `readonly` and `pure` methods (`E0239`) | no (`E0278`) |
| `pure func` | no (`E0244`) | `pure` methods only (`E0242`) | no (`E0240`) |

`readonly` and `pure` methods may be called on `val` bindings; a mutating
method needs a `var` binding (`E0235`). A `pure` method may also not write
its parameters (`E0243`) or read a global `var` (`E0241`).
A mutating method is not called on the copy that `get` or `get_or` of a
list or a map, or `get` of a lock guard, returns (`E0235`, also for a
field of the copy and for the form `T.m(xs.get(i))`): the collection
would keep the old value. Change a list element in place
(`xs[i].add(1)`), put a changed copy back (`var v = m.get(k)`, then
`m.put(k, v)`, or `g.set(v)` for a guard), or keep `shared` handles in
the collection, which `get` then hands out. The rule applies where the
copy shares nothing with what the collection holds. It does not apply to
a value with a handle, a pointer, a view, a function or an interface
value in it, or with a `nocopy` part: a method may write through the
handle the copy holds (`l.lock().get().bump()`), and an interface value
is lent, not copied. A method chain on any other fresh value
(`Builder().add(1).build()`) is allowed. A value that `get` or
`get_unchecked` lends (one with an interface value or a `nocopy` part in
it, 6.8 and 9.10) is still in its collection, so a mutating method called
on it, or on a part of it, needs a collection that can be changed, as
`xs[i].run()` does: on a `val` list or map, on a parameter that is not
`var` and on a field of `self` in a `readonly` method,
`handlers.get(i).run()` is `E0235`.
A write of a
`var` parameter is an assignment to it, to a field of it or to an element
of it, a call on it or on a part of it that may change it (a method of a
list, a map, a set or a `StringBuilder` that changes it, `take()`,
`view_mut()`, an interface method that some implementation uses to change
itself), and giving it or a part of it to another `var` parameter,
whatever the callee does with it. An object reached through a `shared` or
`weak` handle, a pointer or a writable view held in the parameter is not
part of the parameter. A function writes a global, so that a `pure` method
may not call it (`E0242`), when it or a function it calls does one of
these to a global `var`.
<!-- unreleased -->
A `pure` method can call a static function under the same rule as a
top-level function. Neither the function nor what it calls may perform
I/O or write a global (`E0242`). For a function implemented by the runtime
the compiler uses its declared capabilities (5.11). Calling an instance
method as `T.m(x)` still requires a `pure` method.
<!-- /unreleased -->
The modifiers are only valid inside object, patch
and interface bodies (`E0245`), and `init` takes none.
<!-- unreleased -->

The `self` of a mutating method, of an `init` and of a `drop` block is the
caller's object, not a copy. The object may end, or move when it is an
element of a list, once the call has returned, so a closure or a task that
may outlive the call cannot capture `self` (`E0271`). It may be captured by
a lambda passed directly to a callee that only calls it (3.7), by a `spawn`
surely awaited in the block that starts it (7.1), and by a lambda bound to
a local that the body only calls or passes to such a callee. To keep a
closure or start a task that goes on, capture the fields it reads
(`val n = self.n`), or write a function that takes the object as a
`shared` handle and capture the handle. An object that owns a list is held
to the rule of lists (6.8, `E0328`).

```iron
object Counter {
    var n: Int
    init() { self.n = 0 }
    func bump(times: Int) -> Int {
        val step = func() { self.n += 1 }
        for i in range(times) {
            step()
        }
        return self.n
    }
}

func stepper(c: shared Counter) -> func() -> Int {
    return func() -> Int { return c.bump(1) }
}

func main() {
    val next = stepper(shared Counter())
    println("{next()} {next()}")
}
```

```output
1 2
```

<!-- doctest-expect-error: E0271 -->
```iron
object Counter {
    var n: Int
    init() { self.n = 0 }
    func reader() -> func() -> Int {
        return func() -> Int { return self.n }
    }
}

func main() {
    var c = Counter()
    val read = c.reader()
    println("{read()}")
}
```
<!-- /unreleased -->

**Static functions.** `static func name(params) -> R { body }` declares a
function of the type rather than of a value: it has no receiver (`self` in
its body is `E0210`), takes no tier modifier (`E0245`), and is called on the
type, `Name.name(args)`. Calling it on a value is `E0350`; calling a method
through the type name, `Name.method(args)`, is `E0351`, because there is no
value for `self`. A static function may be `pub`, may take type parameters,
and may be added by a `patch object`. A generic object cannot declare one
(`E0245`): no value fixes its type arguments. Two members of one name,
methods or static functions, are `E0201`.

**`self` and `Self`.** Inside a method `self` is the receiver;
outside a method it is an error (`E0210`). The identifier `Self` names the
enclosing object type: it may be used as a type anywhere in a method or
static function (`Self`, `Self?`, `[Self]`<!-- unreleased -->, `Result[Self, E]`<!-- /unreleased -->), and `Self(args)` and
`Self.f(args)` construct and call through the enclosing type.

**Visibility.** Fields and methods are private to the file that declares
the object by default. `pub` on a field synthesizes a getter named after the
field and, for `pub var`, a setter `set_<field>`; call sites keep using
`obj.field` and `obj.field = v`, and a user method with one of those names
is an error (`E0237`).<!-- unreleased --> `obj.field` and `obj.field = v` read and set the
field in place, as for a field without `pub`. The accessors copy: the
getter returns a copy of the field and the setter keeps a copy of the
argument it is lent, as every method is. A call of either with a value
that cannot be copied (a `nocopy` object or a value holding one) is
`E0286`, and so is an object whose accessor of such a field would
implement a method of an interface.<!-- /unreleased --> `pub` on a method or `init` exports it; `pub init`
is only allowed inside a `pub object`. See section 5.10 for cross-file
rules.

**`copy` and `drop` blocks** run when a value is copied or destroyed
(section 6.7); `nocopy object` forbids copying (section 6.7).

```iron
import math

object Vec2 {
    val x: Float
    val y: Float

    init(x: Float, y: Float) {
        self.x = x
        self.y = y
    }

    init zero() {
        self.x = 0.0
        self.y = 0.0
    }

    static func unit_x() -> Self {
        return Vec2(1.0, 0.0)
    }

    readonly func length() -> Float {
        return Math.sqrt(self.x * self.x + self.y * self.y)
    }

    readonly func scaled(k: Float) -> Self {
        return Vec2(self.x * k, self.y * k)
    }
}

object Account {
    pub var balance: Int
    pub val id: Int
    var history: Int

    init(id: Int) {
        self.id = id
        self.balance = 0
        self.history = 0
    }

    func deposit(amount: Int) {
        self.balance += amount
        self.history += 1
    }

    pure func fee(amount: Int) -> Int {
        return amount / 100
    }
}

object Point {
    val x: Int
    val y: Int
}

func main() {
    val v = Vec2(3.0, 4.0)
    val origin = Vec2.zero()
    val p = Point(1, 2)
    println("{v.length()} {v.scaled(2.0).x} {origin.y} {Vec2.unit_x().x} {p.x},{p.y}")
    var acc = Account(7)
    acc.deposit(50)
    acc.balance = 60
    acc.set_balance(acc.balance + 5)
    println("{acc.id} {acc.balance} {acc.fee(250)}")
    var copy_of_acc = acc
    copy_of_acc.deposit(1)
    println("{acc.balance} {copy_of_acc.balance}")
}
```

```output
5 6 0 1 1,2
7 65 2
65 66
```

#### 5.3.1 The `threadsafe` modifier

A written thread-safety promise is checked on every build. A
`threadsafe object` must have thread-safe fields. Each object implementing
a `threadsafe interface` must meet the same requirement. State such an
object changes goes behind a lock or an atomic: a `Mutex[T]` field, or a
`shared Mutex[T]`, `shared RWLock[T]` or `shared` atomic field when
copies of the object are to share it, is thread-safe when `T` may be
shared under a lock (6.9.8). A
`threadsafe func(A) -> R` accepts a named function or a closure whose
captures are all thread-safe and immutable, wherever one is stored,
passed or returned (`func make() -> threadsafe func(Int) -> Int` may
`return` a lambda or a local that holds one). The parameter and result types
describe calls to the function. They are independent of its captures. The promise also covers what the function does: where the borrow checker is on, a named function or a lambda made a `threadsafe func` is held to what a task that calls it is held to (`E0380`, 6.9.8).

A field can carry a promise, for example `var job: threadsafe func() -> Int`.
Every initialization and subsequent store must meet it. A type parameter
constrained by the built-in `[T: ThreadSafe]` requires a thread-safe
concrete type at each call or construction. These promises are part of a
library's public signatures. A failed promise is `E0840`. A function
type in a parameter of an `extern func`, or in a field or an enum payload
of what the parameter hands over, must carry the promise, and an
interface type there must be a `threadsafe interface` or the type of a
field that carries it (`E0841`, section 5.8).

```iron
threadsafe interface Job { func run() -> Int }

threadsafe object Count impl Job {
    val n: Int
    func run() -> Int { return self.n }
}

func invoke(job: threadsafe func() -> Int) -> Int { return job() }
```

### 5.4 `patch object`

`patch object Name { ... }` adds methods and initializers to an existing
object declared in the same package or in the standard library. A patch may
declare `impl Interface` to make the type conform<!-- unreleased -->, unless the type is
built in (`Int`, `String`: `E0304`; such a type is no object, so an
interface value cannot hold it)<!-- /unreleased -->; it may not add fields
(`E0253`), patch an unknown type (`E0254`), redefine an existing method
(`E0255`) or take type parameters. Methods added by a patch have the same
tiers and visibility rules as methods declared in the object body, and a
`static func` in a patch is a function of the type with no receiver
(`Type.f(args)`). The removed standalone form `func Type.method()` is an
error (`E0321`) in every source, the standard library included.

```iron
object Celsius {
    val degrees: Float
}

interface Describable {
    readonly func describe() -> String
}

patch object Celsius impl Describable {
    readonly func describe() -> String {
        return "{self.degrees} C"
    }

    init freezing() {
        self.degrees = 0.0
    }
}

patch object String {
    readonly func shout() -> String {
        return self.upper() + "!"
    }
}

func main() {
    val c = Celsius.freezing()
    println("{c.describe()} {"hey".shout()}")
}
```

```output
0 C HEY!
```

### 5.5 Interfaces

```text
interface Name {
    readonly func required() -> R
    pure func also_required(x: T) -> R
    func with_default() -> R { body }
    static func make(x: T) -> Self?
    static func with_default_too() -> R { body }
}
```

An interface lists method signatures, each with a tier modifier. An object
conforms by naming the interface after `impl` and defining every listed
method without a default body (`E0205`) with a tier at least as strict as
the interface's (`E0257`; a `pure` method satisfies a `readonly`
signature). Each name after `impl`, on an object or a patch, is an
interface visible there; an undeclared name is an unknown type (`E0202`)<!-- unreleased -->, and
the name of an object, an enum or a built-in type is an error (`E0202`)<!-- /unreleased -->.
A signature with a body is a default: an implementor that does not define
the method inherits it, and may override it. Interfaces may not declare
`init` (`E0256`), and the keyword is `impl`, not `implements`. An
interface may have any number of implementors; a value of interface type
can be built from any of them and dispatches calls at run time. Interfaces
may be the element type of lists and the type of fields and parameters,
and are the subjects of `is` (section 3.9) and type `match` (section 4.7).
A `var` binding of interface type mutates the object it holds in place.
An interface value owns the object it holds, and what a copy of it costs
depends on that object, so it is never copied implicitly (`E0328`, section
6.8): write `x.copy()` for a copy, which copies the object it holds (its
lists too) and keeps the interface type. A fresh value (`Circle(2)`, a
call's result) moves into its binding, field or element; a parameter, a
method call and a `for` loop over a list borrow it. `x.copy()` on an
optional interface value gives `null` or a copy.
An interface value holds its object by value, so an implementor cannot
hold its own interface by value (`object B impl I { val inner: I }`,
`E0223`, section 6.1); it holds a `shared I` or a `shared I?`.

The implementing function must have the signature's shape: the same
parameters (types and `var`) and result (`E0353`), and `static` exactly
where the interface says `static` (`E0352`). In a signature `Self` stands
for the implementing type, anywhere a type can be written:
`readonly func same(o: Self) -> Bool` is implemented as
`readonly func same(o: Point) -> Bool` (or with `Self` again). A default
body may use `Self` the same way (`Self(args)`, `Self.make(args)`,
`var out: [Self] = []`); it is copied into each implementor with `Self`
meaning that implementor.

**Static functions** in an interface belong to the implementing types:
`static func parse(text: String) -> Self?` is implemented by a
`static func parse` in each implementor (or by the default body). A static
function is called on a type: on an implementor (`Point.parse(t)`), or in a
generic function on a type parameter constrained by the interface,
`T.parse(t)`, which each instance turns into a direct call. Calling a name
on a type parameter that its constraint does not declare as a static
function is `E0355`.

A value of interface type dispatches at run time on the object it holds, so
only methods it can dispatch are callable through it: a static function, a
method with a parameter of type `Self` (the value may hold a different
implementor than the argument) and a method whose result is built from
`Self` other than a plain `-> Self` are `E0354` there. They are callable on
the concrete type or through a constrained type parameter, which is how
such interfaces are meant to be used (for the same reason an interface
type does not satisfy a constraint with such a member, section 2.8):

```iron
interface Parse {
    static func parse(text: String) -> Self?
    readonly func same(o: Self) -> Bool
    static func label() -> String {
        return "parsed"
    }
}

object Pt impl Parse {
    val x: Int
    val y: Int
    static func parse(text: String) -> Self? {
        val parts = text.split(",")
        if parts.len() != 2 {
            return null
        }
        return Pt(parts[0].len(), parts[1].len())
    }
    readonly func same(o: Pt) -> Bool {
        return o.x == self.x and o.y == self.y
    }
}

func parse_all[T: Parse](texts: [String]) -> [T] {
    var out: [T] = []
    for t in texts {
        val v = T.parse(t)
        if v != null {
            out.push(v)
        }
    }
    return out
}

func main() {
    val pts = parse_all[Pt](["a,bb", "nope", "ccc,d"])
    println("{pts.len()} {pts[0].same(Pt(1, 2))} {Pt.label()}")
}
```

```output
2 true parsed
```

```iron
interface Shape {
    readonly func area() -> Float
    readonly func name() -> String {
        return "shape"
    }
}

object Square impl Shape {
    val side: Float
    readonly func area() -> Float {
        return self.side * self.side
    }
}

object Circle impl Shape {
    val r: Float
    readonly func area() -> Float {
        return 3.0 * self.r * self.r
    }
    readonly func name() -> String {
        return "circle"
    }
}

func total(shapes: [Shape]) -> Float {
    var t = 0.0
    for s in shapes {
        t += s.area()
    }
    return t
}

func main() {
    val shapes: [Shape] = [Square(2.0), Circle(1.0)]
    println("{total(shapes)}")
    for s in shapes {
        println("{s.name()} {s.area()}")
    }
}
```

```output
7
shape 4
circle 3
```

`Hashable` is the one interface the standard library defines
(`pure func hash() -> Int` and `pure func equals(other: Hashable) -> Bool`);
the integer types, `Bool` and `String` satisfy it without declaring `impl`.
An object used as a `Map` or `Set` key declares `impl Hashable` like any
other implementor: one with `hash` and `equals` but no `impl` is `E0206`
(section 2.8). `Map` and `Set` call its `hash` and pass the other key to
its `equals` as a `Hashable` value, which `other is Key` narrows. A key
of type `Hashable` holds keys of several implementors in one table
(`Map[Hashable, Int]`, `Set[Hashable]`); the table compares two of them
through `equals` only when they are of the same type (section 9.10).

### 5.6 Enums

```text
enum Name[T] {
    Unit,
    WithValue = 5,
    Payload(T, Int),
}
```

An enum lists variants separated by commas (a trailing comma is allowed).
A variant may carry a payload of one or more types, or an explicit integer
value (`= 5`; a variant without one takes the previous variant's value
plus one, the first 0). The value is what a variant of an enum without
payloads is at run time, and what C receives through a binding
(`KeyboardKey.SPACE` is 32). No two variants of such an enum may have the
same value (`E0201`). Unit variants are written `Name.Variant`, payload variants
are constructed with `Name.Variant(args)`. Enum values are compared with
`==` and inspected with `match`. Enums have no methods and cannot be
converted to integers; put behavior in functions that take the enum (the
one enum with methods is the standard library's `Result`, section 9.1.1).
A program cannot declare an enum with the name of one the standard library
declares in every program, `Result`, `ParseError`, `RangeError` or `IOError` (`E0201`).
Enums
may be generic, and a payload may be the enum type itself (recursive
enums): such a payload is kept in a heap cell. A payload that holds the
enum some other way, `E?`, `(Int, E)` or an object with a field of type
`E`, holds it by value, which is `E0223` (section 6.1).

```iron
enum Color {
    Red,
    Green = 5,
    Blue,
}

enum Token {
    Number(Int),
    Word(String),
    End,
}

func show(t: Token) -> String {
    match t {
        Token.Number(n) -> return "number {n}"
        Token.Word(w) -> return "word {w}"
        Token.End -> return "end"
    }
    return ""
}

func main() {
    val c = Color.Green
    if c == Color.Green and c != Color.Blue {
        println("green")
    }
    println("{show(Token.Number(4))} {show(Token.Word("hi"))} {show(Token.End)}")
}
```

```output
green
number 4 word hi end
```

### 5.7 Global bindings

`val` and `var` declarations may appear at the top level. A global `val`
is a constant initialized before `main` runs (its initializer may call
functions); a global `var` is a mutable variable shared by the whole
program (and by all threads, without synchronization). Like every other
top-level declaration a global is private to its file; `pub val` and
`pub var` share it with the package's other files (`E0320` otherwise). A
`pure` method may not read a global `var` (`E0241`). A destructuring
`val (a, b) = expr` (section 4.2) at the top level declares one global
`val` per name: the initializer runs once, its elements go to the names as
for a local destructuring, and `pub` applies to every name.

<!-- unreleased -->
A global owns its value as a local does, and the initializer of another
global cannot take it: with `val A = Mutex(0)`, `val B = A` is `E0286`, and
with a list `E0328` (sections 6.7 and 6.8). Read the value under its own
name, or make it a `shared` handle, which any number of globals can hold.
<!-- /unreleased -->

Like every declaration, a global is visible in the whole file, also above
its declaration. Globals are initialized before `main`, every one of them
whether or not anything reads it, and each after the globals its
initializer reads: directly, or through the functions, methods and
initializers it calls. Globals that do not depend on each other are
initialized in declaration order; in a package that is the order `iron`
compiles its files (section 10.2). A global whose initializer depends on
the global itself, such as `val a = b + 1` and `val b = a`, or `val a = f()`
with `f` reading `a`, is an initialization cycle (`E0345`).

The globals of a library (section 10.2) are initialized once, before the
globals of the program that uses it, as when the library's files are
compiled with the program; a `pub` global of the library is read and
written by the program under its name (section 6.9.11). They are dropped
after the program's own.

```iron
val AREA = WIDTH * HEIGHT
val WIDTH = 4
val HEIGHT = WIDTH + 1

func main() {
    println("{AREA} {WIDTH} {HEIGHT}")
}
```

```output
20 4 5
```

```iron
val LIMIT = 10
val ANSWER = compute()
var counter = 0

func compute() -> Int {
    return 6 * 7
}

func bump() {
    counter += 1
}

func main() {
    bump()
    bump()
    println("{LIMIT} {ANSWER} {counter}")
}
```

```output
10 42 2
```

### 5.8 `extern func`

`extern func name(params) -> R` declares a C function without a body. The
call compiles to a direct C call; the C name is the Iron name with each
`snake_case` segment capitalized and the underscores removed
(`init_window` becomes `InitWindow`), and a name without underscores is
used unchanged. The compiler emits a prototype from the Iron declaration.
Supply the definition at link time, for example with
`ironc build --target=windows-x86_64 -Lbuild -ladapter main.iron`.
For a package, run `iron build --target=windows-x86_64 -Lbuild -ladapter`
from the directory containing `iron.toml`. For a native adapter, use
`iron build -Lbuild -ladapter`. Pass one joined switch for each search
directory or library.
On Windows the linker looks in the supplied directories for
`adapter.lib` or `libadapter.a`. The C compiler building the adapter
includes the library's header. Declaring an extern with the
name of an Iron built-in is a duplicate declaration (`E0201`).

Each Iron type stands for one C type in the declaration:

| Iron type | C type |
|-----------|--------|
| `Int`, `Int64` | `int64_t` |
| `Int8`, `Int16`, `Int32` | `int8_t`, `int16_t`, `int32_t` |
| `UInt`, `UInt64` | `uint64_t` |
| `UInt8`, `UInt16`, `UInt32` | `uint8_t`, `uint16_t`, `uint32_t` |
| `Float` | `double` |
| `Float32` | `float` |
| `Bool` | `bool` |
| `*unchecked T` | a raw pointer |
| `String` parameter or result, `String?` result | `const char *`, terminated by a zero byte |

The declaration must use the type whose width the C function has: a C
`int` parameter or result is `Int32`, `unsigned int` is `UInt32`, and
`Int` is only right for `long long`, `int64_t` and types of the same
width. The compiler does not check the declaration against the C one, and
a wrong width passes or reads the wrong number of bits unless the C
side includes the header of `check --extern-header` (below): declaring
`strcmp` with a result of `Int` reads a negative result as a large
positive number. Arguments follow the usual rules for a parameter type, so
an `Int` value is passed to an `Int32` parameter as `Int32(x)`. A `String` argument that holds a zero byte stops the program at the call, with a panic that gives the line, the position of the zero byte and the length of the string: the C function would read the text only up to that byte. On return, Iron copies the bytes before the first zero
terminator into an owned string. The copy leaves ownership of the original buffer with its C owner. A null pointer yields an empty `String` or a null
`String?`. Use a raw pointer result when the caller must free the C buffer.

<!-- unreleased -->
C reads a list of objects as whole elements, one after the other. A list
kept in columns (`layout: soa`, 2.3) that is given to an `extern func` by
value, itself or inside an object, a list, a tuple, an optional, an array or
an enum payload, is therefore gathered into a block of whole elements for
the call, and what C wrote to the elements is put back when it returns. That
costs a pass over the list on each call, and the address of an element is
good only until the call ends. A list C returns has whole elements.

A list that C reaches in another way is not converted at the call, since the
rest of the program may be using it: one behind a pointer or a handle, in a
map, a `Box`, a view, an interface value or a recursive enum payload, and one
that a function value given to C takes or returns. When the type of a
parameter or result of an `extern func` reaches a list of `T` so, or a
`Ptr.cast` hides or names the type of a pointer that does, every list of `T`
in the program has whole elements, and `layout: soa` on it changes nothing,
as for a list of numbers. The results are the same; a loop over one field
reads more memory. To keep the columns, give C an element type of its own.
This holds for the libraries of the program too, whichever of them declares
the `extern func`. C that makes a list of such an element type for the
program sets every byte of the list's header to zero before it fills it in.
<!-- /unreleased -->

```iron
extern func llabs(x: Int) -> Int
extern func srand(seed: UInt32)
extern func rand() -> Int32
extern func strcmp(a: String, b: String) -> Int32

//iron:noborrow: the calls pass plain values, which C does not keep
func main() {
    srand(1)
    val r = rand()
    println("{llabs(-5000000000)} {r >= 0} {strcmp("a", "b") < 0}")
}
```

```output
5000000000 true true
```

<!-- unreleased -->
An Iron `object` of scalar fields has the layout of a naturally aligned
C struct with the corresponding field types in declaration order. This
includes padding between fields and at the end of the record. The same
rule applies recursively to a field that is itself such an object. On
the target's C ABI the record can cross an `extern func` boundary by
value or through a `*unchecked` pointer. For a packed record or an
unaligned field, read the data in the C adapter and pass the values to
Iron. Iron has no packed record declaration.
<!-- /unreleased -->

`ironc check --extern-header=FILE main.iron` (`iron check
--extern-header=FILE` in a package) writes a C header for the program's
own `extern func` declarations: the prototype of each, with the C types
of the table above, and for each object their signatures hand to C (by
value, behind a `*unchecked` pointer, in a field of such an object, in a
parameter of a function type) `_Static_assert`s that the C type of the
same name has the object's size and alignment and each field of the same
name at the same offset, of the same size and of the same kind (signed,
unsigned, floating, `bool`). The C file that defines the functions
includes it after the library's header, and a definition or a record
that differs is then an error of the C compiler. For a parameter of a
function type whose parameters and result are of the table below, the
header also declares the C type to call it through, named
`IronExtern_<function>_<parameter>`. A declaration with no C form (a
list, an interface value, an object holding one, a fixed-size array) is
written as a comment that says why, and gets no prototype or assertion.
The header is written only for a program without errors.
[The guide](foreign-libraries.md#the-header-of-the-binding) shows its use.

In a borrow-checked function<!-- unreleased -->, which every function is by
default (section 6.9.1),<!-- /unreleased --> a direct call to an `extern func` is an error
(`E0374`): the call goes in a function marked `//iron:noborrow` (section
6.9.3). That function's summary is inferred from its body, with the
`extern func` taken to keep nothing of what it is given; a program cannot
declare a summary for an `extern func` (section 6.9.9).

#### Function values given to C

Foreign code may call a function it is given from any thread, and may go
on calling it until it lets go of it; nothing in the program shows when.
So every function type in a parameter of an `extern func` must be
`threadsafe` (section 5.3.1); a plain `func` there is an error (`E0841`).
The value passed is then checked where it is made, in every mode: a
closure that captures a `var`, a list or a pointer, and a plain function
value whose captures nobody checked, are rejected (`E0840`).

The rule covers a function type written anywhere in the parameter's type
(an element of a list or a tuple, a pointee, a type argument) and the
result of a function type, which the foreign caller receives. It also
covers a function the parameter hands over without spelling it: one in a
field of an object, passed by value, behind a pointer or a `shared` or
`weak` handle, or held in a list, a tuple or a type argument, and one in
the payload of an enum, through the objects and enums those hold in
turn. The error is reported at the parameter and names the field or the
variant where `threadsafe` is missing. The rule does not cover the
parameters of a function type or the result of the `extern func`: those
values come from the foreign side.

An interface value hands over whatever the object behind it holds, and
its type does not say what that is. So an interface type the parameter
hands over, written in it or reached in any of the ways above, must be a
`threadsafe interface`, or be the type of a field that carries the
promise (`val listener: threadsafe Listener`; the promise counts when the
field's type is the interface itself, not an optional or a list of it).
Otherwise it is an error (`E0841`), reported at the parameter, that names
the interface and the field or the variant. Every object that implements
a `threadsafe interface`, and every value stored in such a field, is then
checked (`E0840`, section 5.3.1): one with a plain `func` field is
rejected.

<!-- doctest-skip: Declares functions a C adapter defines. tests/integration/foreign_callbacks.sh builds and runs such a program. -->
```iron
extern func feedOpen(handler: threadsafe func(Int, Float, String) -> Void) -> Bool
extern func feedOpenAll(handlers: [threadsafe func(Int) -> Void]) -> Bool
```

<!-- doctest-skip: Declares a function a C adapter defines, to show the error. -->
```iron
extern func feedOpenPlain(handler: func(Int) -> Void) -> Bool   -- E0841

object Hooks {
    val onQuote: threadsafe func(Int) -> Void
    val onClose: func() -> Void
}
extern func feedOpenHooks(hooks: Hooks) -> Bool   -- E0841: the field `Hooks.onClose`

interface Listener { func id() -> Int }
threadsafe interface SafeListener { func id() -> Int }
object Registration {
    val listener: threadsafe Listener
}
extern func feedAttach(listener: Listener) -> Bool       -- E0841: `Listener`
extern func feedAttachSafe(listener: SafeListener) -> Bool
extern func feedAttachAll(r: Registration) -> Bool
```

A function value arrives in C as an `Iron_Closure`, by value
(`runtime/iron_runtime.h`): two words, the environment and a code pointer.

```c
typedef struct { void *env; void (*fn)(void *); } Iron_Closure;
```

The code pointer is stored as `void (*)(void *)` and has a different real
type. To call the function, convert `fn` to a C function type that takes
the environment first, as `void *`, and then the parameters of the Iron
function type in order, and returns its result; pass `env` as the first
argument, also when it is null (a function that captures nothing, a named
function). Parameters and result use the table above, with one
difference: a `String` is an `Iron_String`, by value, and not a
`const char *`.

| Iron function type | C type to call `fn` through |
|---|---|
| `threadsafe func() -> Void` | `void (*)(void *env)` |
| `threadsafe func(Int, Float) -> Bool` | `bool (*)(void *env, int64_t, double)` |
| `threadsafe func(Int32, String) -> Void` | `void (*)(void *env, int32_t, Iron_String)` |
| `threadsafe func(String) -> String` | `Iron_String (*)(void *env, Iron_String)` |

A `String` argument is lent for the call: the C caller makes it (for
example with `iron_string_from_cstr`, which copies) and releases it with
`iron_string_release` after the call returns. A `String` result belongs to
the C caller, which releases it. The convention is specified for the
types of the table above and `String`; for other parameter and result
types it is whatever the compiler emits and may change. The compiler does
not check the C type against the Iron one.

The `Iron_Closure` an `extern func` receives is lent for the call. C code
that keeps it calls `iron_closure_retain` before the `extern func`
returns and `iron_closure_release` once, after the last call through it
has returned; the count is atomic, and the two calls may be made on
different threads. A thread the Iron runtime did not start calls
`iron_thread_adopt()` before it calls `fn`, and does not call it when
that returns false.

#### Calling a C library that calls back on its own threads

On Windows x64 a C adapter can load a DLL with `LoadLibraryW`, resolve
its exports with `GetProcAddress`, and register a C function with the
signature in the DLL's header. Declare the adapter's registration
function in Iron with a parameter such as `threadsafe func(Int) -> Void`;
the previous section gives the C side of that value.
Build the adapter against the matching compiler's `runtime/iron_runtime.h`.
Retain its `Iron_Closure` before registration, call `iron_thread_adopt()`
on the calling thread and check that it returned true before entering
Iron. If the OS cannot register cleanup, return a failure to the library
or stop the process. After successful adoption, invoke the typed code
pointer with the environment as its first argument. Release the closure
after the DLL has joined every producer, then unload the DLL.
The runtime header's `iron_library_open`, `iron_library_enter`,
`iron_library_leave` and `iron_library_close` do the loading part: they
bind a table of exports in one call, naming every missing export, guard
each call into the DLL, and unload it only once no call is in flight
([the guide](foreign-libraries.md#loading-the-library)).

The adapter reads packed or unaligned fields according to the vendor's
C declaration and copies borrowed text before returning. For Windows
wide strings, count UTF-16 code units, including the terminator when
the API requires it. Convert with `iron_string_from_utf16` on reception
and `iron_utf16_from_utf8` on transmission, both declared in
`runtime/iron_runtime.h`; each reports invalid text as an error result
instead of replacing it. An Iron callback can send the
owned values to a `shared Channel` captured by the handler. Keep its
consumer running through finalization. A bounded channel can block a
producer when full. A synchronous call back into the DLL can re-enter
the handler before the outer call returns.

Put the raw extern calls in a binding module. B5 requires the binding
author to vouch for that boundary when borrow checking is enabled. The
application registers the handler with an ordinary checked function. For
example, given a binding with a `Quotes.start(threadsafe func(Int) -> Void)`
method, the application can write:

<!-- doctest-skip: Requires the application binding. tests/windows/callbacks/run.py builds and runs the callback client. -->
```iron
func register(q: shared Channel[Int]) {
    Quotes.start(func(seq: Int) { q.send(seq) })
}
```

The Windows example's `client/src/native.iron` implements the binding.
Its annotation covers the raw extern operations. Application code in
`client/src/main.iron` needs no borrow annotation.

The handler parameter of the registration function is `threadsafe`
(`E0841` otherwise), so the captures are checked at registration. B7
(6.9.8) sees Iron task creation and joins, and knows nothing of the
library's threads. The adapter answers for when native code
invokes or releases a callback, for its argument lifetimes, and for
synchronization of any state shared with C. The runnable example checks
these boundaries using two callback signatures, an aligned and a packed
layout, a caller-filled buffer, thread replacement, re-entry and shutdown.
[Win64 callback example](../tests/windows/callbacks/README.md)

[Binding a Windows library that calls back on its own threads](foreign-libraries.md)
is the step-by-step guide: an adapter that needs no Windows SDK, the rules
it must follow, the build commands and how to run the program under Wine.

### 5.9 Imports

`import name` makes a standard library module available (section 9), or
documents a dependency on a source file of the package: `import util`
matches `src/util.iron` or any file under a directory named `util`, and a
dotted path `import a.b` matches consecutive directory components. Importing
an unknown module is an error (`E0209`)<!-- unreleased -->.
An import of a standard module that requires one warns (`W0611`) if no
file in the package names a declaration from that module.<!-- /unreleased --><!-- released: ; an unused import is accepted without a warning. -->
`import x as y` is rejected: Iron has no module namespaces, so imported
declarations are used by their own names.

The modules that require an import are `math`, `io`, `time`, `log`,
`hint`, `os`, `atomic`, `net`, `http`, `websocket`, `url`, `json`, `crypto`,
`encoding`, `mysql`, `ml`, `raylib` and `decimal`<!-- unreleased -->, `compress`, `testing`, `regex` and `image`<!-- /unreleased -->; their functions are
called on the capitalized module object (`import math`, then
`Math.sqrt(x)`).
Everything else in section 9 (strings, lists, `Result`, `ParseError`,
`RangeError`, `IOError`, `Box`,
`Arena`, `Channel`, `Mutex`, `RWLock`, `FileHandle`, `Hashable`, `Ptr`)
and the vector types of section 2.10 are available without an import.
<!-- unreleased -->There is no standard module named `simd`. Remove `import simd` (E0209).
Use `Simd[T, N]` and `Mask[T, N]` directly.<!-- /unreleased --><!-- released: `import simd` is still accepted and makes nothing available. -->

A standard library import is per package, not per file: a module imported
by one file of a package is usable in every file of it, and the other
files need not repeat the import.

An import gives the declarations of the module it names and of no other.
A module may depend on another one (`websocket` on `http` and on `net`); that stays
the library's own: a program that names
`HttpConnection` or `HttpRequest` writes `import http`, also when it
already imports `websocket`, and one that names a variant of the `NetError`
inside a `WebSocketError.Connect` writes `import net`.

### 5.10 Visibility

Functions, extern functions, objects, patches, interfaces, enums and global
bindings are private to their file unless marked `pub`; global bindings use
`pub val` and `pub var`. Using a private declaration from another file of
the package is an error (`E0320`); for an interface that is naming it in a
type, an `impl` list or the bound of a generic parameter.<!-- unreleased -->
Naming a private object, enum or interface in a type, an `is` test or a
patch also counts as a use. A caller can hold a value returned by a public
function and pass it back without naming its type. An interface default
may use the private members of its own implementor. For other types the
rules of the file containing the default apply.<!-- /unreleased --> Object members are private to the declaring
file unless marked `pub` (section 5.3). The word `private` is not accepted
(`E0101`). Visibility does not make names local: all files of a package
share one namespace, so two files may not declare the same top-level name,
whether or not either is `pub` (`E0201`).

**The standard library.** The declarations of the standard library
(section 9) are not marked `pub`, and a program may use them, with these
exceptions, which are private to the library (`E0320` in any file of a
program):

- its top-level helper functions and tables, and its `extern`
  declarations (the scanner of `json`, the functions that open and close a
  worker pool);
- the fields in which an object of the library holds a runtime handle: a
  pointer, a handle of the runtime, a placeholder for the runtime's own
  representation, or a `shared` reference to an object made only of
  these (`handle` of `Pool`, `inner` of `Arena`, `owner` of `Tensor`).
  Reading and writing such a field are both uses;
- the three fields of a `Decimal` (section 9.14), which hold its
  invariants: a program makes one with `Decimal.parse`, `from_int`,
  `from_scaled` or `from_float`;
- `stamp` of `HttpServer` and `HttpConnection`, which says which socket
  the value owns: a program gets one from `Http.listen`,
  `HttpServer.accept` or `HttpPoller.next`<!-- unreleased -->;
- the three fields of a `StringBuilder` (section 9.3.1): its buffer, its
  length and its capacity, which `bytes()`, `spare(n)` and the pushes
  trust. `len()` gives the length.<!-- /unreleased --><!-- released: . -->

An object with such a field has no field-wise constructor in a program:
`JsonBuffer(4096)` is `E0320`. Values of these types come from the
documented constructors and functions (`Arena(bytes)`, `Pool(name,
workers)`, `AtomicInt.new(0)`, `Json.parse(text)`).

The rule goes by where code is written, not by what it is expanded for: a
reflection loop (section 8.1) in a program that reaches such a field with
`value.(f)`, or names such a function in its body, is rejected like the
written access, and the error is reported on the function that holds the
loop. Reflection in the library's own functions is unaffected, and so are
the properties of a field (`f.name`, `f.type`).

The list is `src/analyzer/stdlib_private.c`. Everything else in the library
is usable from a program whether or not it is documented in section 9:
other fields, methods, static functions and types have not been divided
into public and private yet. Descriptor fields (`fd` of `FileHandle`,
`TcpSocket` and the http connection types) and `handle` of <!-- unreleased -->`WebSocket`
are still readable for that reason: the runtime acts on a descriptor
only under the stamp it registered it with, and looks a WebSocket handle
up in its table, so a made-up value reaches no memory. The `handle` of a
`Hasher`, `MysqlStmt` and `MysqlResult` is the address of native state
and is private like the others.<!-- /unreleased --><!-- released: `Hasher`,
`MysqlStmt`, `MysqlResult` and `WebSocket` are still readable for that
reason. -->

### 5.11 Capabilities

Every function has a set of *capabilities*: the kinds of effect on the
world outside the program that it, or anything it calls, may have. There
are seven:

| Capability | What uses it |
|------------|--------------|
| `io` | standard input and output (`println`, `print`, `IO.read_line`), files, directories, the environment, processes, logging, the window, keyboard, mouse and audio of `raylib` |
| `net` | sockets, HTTP clients and servers, WebSockets, MySQL |
| `spawn` | starting a task (`spawn`, section 7.1) or a parallel `for` (section 7.4) |
| `time` | reading a clock (`Time.now`, `Time.now_ms`, `Window.get_time`, ...) |
| `random` | random numbers (`Math.random`, `Crypto.random_bytes`, `ml` generators, ...) |
| `ffi` | a call to an `extern func` (section 5.8) |
| `panic` | a deliberate stop: `assert`, `assert_eq`, `assert_ne`, `OS.exit`. The run-time checks of the language (bounds, null, overflow, section 6.4) are not counted |

The compiler infers the set from the call graph: a function has the
capabilities of the standard library functions it calls, and of every
function it calls. Calls are counted as the borrow checker resolves them
(section 6.9): a call through an interface counts every implementation;
the blocks the compiler runs for a value used in the function (`drop`,
`copy`, `hash`, `equals`) count as calls, and a pointer to a value runs
none of them (6.9.10). A function value belongs to the
code that makes it: naming a function as a value, or writing a lambda, gives
the enclosing function the capabilities of that function or lambda body,
and a call through a function value adds none. So a function that only
calls what it is given (`apply(f, x)`) has no capability of its own. A
`comptime` expression adds nothing: it runs in the compiler.
<!-- unreleased -->
An interface value has the blocks of every object that implements the
interface, and a function value those of what it may have captured: of the
values that the program's closures with as many parameters own. Both end
with the value's owner, so a function that is only lent one, as a parameter
that is not `var`, runs none of them by calling it or handing it on; it runs
them when it copies the value, replaces one, or ends a list, an object or an
optional that holds one. The stub of a library does not say what such a
value from the library holds: with a library linked, ending a function value
or a value of an interface the library declares counts as every capability.
<!-- /unreleased -->

Allocation is not a capability: nearly every function allocates.
<!-- unreleased -->
The initializer of a global (section 5.7) runs before `main`, whether or
not anything reads the global. It has the capabilities of what it calls, as
a function does, and they belong to the initializer: a function that reads
the global does not have them.
<!-- /unreleased -->

**Claiming a bound.** `//iron:caps` on the line above a function or method
lists the capabilities it may use, separated by spaces or commas; `none`
claims none and `all` lifts any bound. When the function can use a
capability outside the list, the call that adds it is an error (`E0384`),
with the way from that call to the source of the capability:

<!-- doctest-expect-error: E0384 -->
```iron
import io

func load(path: String) -> String {
    return IO.read_file(path).value_or("")
}

//iron:caps none
func parse(path: String) -> Int {
    return len(load(path))
}
```

```text
error[E0384]: `parse` may use `io`, which its `//iron:caps none` does not allow: it calls `load`, which calls `IO.read_file`
```

Above an object or a `patch object`, `//iron:caps` is the bound of each
method in its body; above an object it is also the bound of the methods of
a `patch object` of it in the same file that has no hint. A method's own
hint comes first. Each call is reported once, at the call
site in the bounded function; a call to a function whose own bound already
excludes the capability is not reported again there.

A misspelled capability, `none` with other names, two `//iron:caps` above
one declaration, the hint above a declaration that is not a function, a
method or an object, above an interface method or above an `extern func`
are errors (`E0385`).

**The package default.** `caps = "..."` in `iron.toml` (section 10.2) is
the bound of every function of the package's `src/` that has no hint of its
own and is not in an object that has one<!-- unreleased -->, and of the
initializer of every global there: a global takes no `//iron:caps`, so what
an initializer may do is what the package may<!-- /unreleased -->. `test` blocks and vendored code
are not bound by it: a vendored package with its own `iron.toml` takes the
`caps` of that manifest, other vendored code is not bound.

<!-- unreleased -->
**A limit on a vendored library.** The bounds above are set by the code they
bound. For a library in `vendor/` (section 10.3) the program sets one of its
own, in its `iron.toml`:

```toml
[vendor.csv]        # the library in vendor/csv
caps = "none"
```

No function in `vendor/csv/` may then use a capability outside the list,
whether the program calls it or not, and neither may the initializers of
its globals. The limit is a ceiling: the library's own `caps` and its
`//iron:caps` hints can bound it further and never lift it, not with `all`
either. What goes past it is an `E0384` at the call in the library, with
the library, the capability and the way to its source:

```text
error[E0384]: `parse` of the vendored library `csv` may use `io`, which the program's `[vendor.csv] caps = "none"` does not allow: it calls `IO.read_file`
```

- **What the library reaches counts,** also through another vendored
  library or a function of the program that it calls by name. The limit
  does not extend to that other library: it takes its own table.
- **What the program gives the library counts for the program:** the body of
  a function value, the methods of the program's types that implement an
  interface or stand for a type parameter, and the `drop`, `copy`, `hash`
  and `equals` blocks of those types.
- **A function value counts where it is made,** as above: one the library
  makes is the library's, and a call of one it reads from a global of other
  code adds nothing to it.
- **Reading a file while the program is built** (`comptime read_file`) needs
  `io` here, though it gives the program no capability.
- **Its `test` blocks,** which `iron test` runs, are held to the limit too,
  except that they may always use `panic`, which is how `assert` fails.

A library with no table has no limit of the program's. The limit is a check
of Iron code, against mistakes and surprises, not a sandbox: an `extern
func` has every capability, so a limit refuses it, but memory written
through an unchecked pointer (section 6) is no capability and is not seen.
<!-- /unreleased -->

**Foreign code.** What C code does is not checked, so a call to a
program's own `extern func` has every capability, `ffi` included. The
standard library states the capabilities of each of its runtime functions
with `//iron:caps` above it or above its object (there, the bound of the
object is the declaration of its runtime functions; its Iron methods are
inferred). A library is used through its stub, which states the
capabilities of each public function (section 6.9.11); a stub that states
none has every capability.<!-- unreleased --> The program runs the
library's initialization before `main`, even if it calls no function of
the library. The program's package bound applies to that initialization.
If the stub gives no capabilities for it, it counts as having them
all.<!-- /unreleased -->

**The report.** `iron check --report-caps` (or `ironc check FILE
--report-caps`) lists each function of the program with its capabilities,
its location and its bound<!-- unreleased --> (and `[limit ...]`, the
program's limit on its library)<!-- /unreleased -->, then totals:

```text
none     digits  src/main.iron:6  [caps none]
io       load  src/main.iron:12
io time  main  src/main.iron:20
functions: 3, 1 with no capability, 1 bounded
capabilities: io 2, time 1
```
<!-- unreleased -->
A global whose initializer has a capability has a line too, marked
`(initializer)`; the others are not listed. The same holds for the
initialization of each library used through a stub.
<!-- /unreleased -->

`--report-caps=json` prints the same as one JSON object: `functions`, each
with `name`, `file`, `line`, `caps` and `bound` (lists of names; `bound` is
`null` without one)<!-- unreleased -->, `limit` (the program's limit on a
vendored library, or `null`)<!-- /unreleased --> and `via`, which for each capability names the first
call that brings it in (`{"io": {"call": "IO.read_file", "line": 13}}`),
and `totals`.<!-- unreleased --> Each also has `kind`, `function` or
`initializer`.<!-- /unreleased --> The capabilities are a property of the call graph, separate
from the borrow check: `--report-borrow` does not show them.

The checks run in every build; the cost is one pass over the call graph
the borrow checker already builds.
<!-- unreleased -->

**What may allocate, what may panic (prototype).** `--report-allocs` and
`--report-panics` list, over the same call graph, whether each function of
the program may ask for memory and whether something may stop it, with one
path to where that happens:

```text
no       Ratio.scaled  p.iron:7
may      Ratio.per  p.iron:4
           p.iron:5  Ratio.per: divides by a value that may be zero
unknown  poll  p.iron:14
           p.iron:15  poll: calls `c_poll`
           p.iron:12  c_poll: an `extern func`: what C code does is not known
panics: may 1, unknown 1, no 1
```

They report and enforce nothing: no annotation goes with them, and their
form may change. `may` is an operation the function can reach that does it
for some value, not for the values this program has. `unknown` is a call of
code nothing states it for: an `extern func`, a library read through its
stub, a function value that is stored, a runtime function the report has no
fact about. A function that calls a function it is given as a parameter is
answered for its own code and names the parameter (`[and what it is given:
f]`); what the value does counts in the function that writes it.

- *Counted as an allocation:* a list, a map or a set that gets elements, a
  copy of one, a String that is built, `heap`, `shared`, a container of the
  runtime, a closure with captures, a task, a value of a recursive enum.
  Buffers of the C library are not.
- *Counted as a panic:* a broken contract of an operation. That is a divisor
  that may be zero, a shift count that may be negative, an index or a range
  that may be outside, `pop` of a list that may be empty, `assert`,
  `OS.exit`. The report knows a divisor, a count or an index of a fixed array where a test
  or a loop around it bounds a local or a parameter (`if n != 0 { ... }`).
  An index of a growable list always counts. The checks that a pointer is
  live and that a value is not changed while it is held count only in a
  function the borrow checker did not verify (6.9), at what it found. A
  mistake the borrow checker is known to miss is missed here too.
- *Counted as neither:* a resource that runs out (memory, the stack, a
  thread the system refuses). It can happen at any call, so every answer
  would be `may`.

`=json` prints one JSON object: `report` (`allocates` or `panics`),
`functions`, each with `name`, `kind`, `file`, `line`, `answer`, `calls`
(the parameters it calls) and `path` (steps of `function`, `file`, `line`
and `what`, empty for `no`), and `totals`.
<!-- /unreleased -->

---

## 6. Memory

Iron has no garbage collector. Every value has one of five lifecycles,
chosen at the point where the value is created: stack (the default),
`heap`, `shared`, `weak`, and arena. Pointers (`*T`) and `Box[T]` refer to
values without owning them. The compiler and runtime check the common
mistakes: freeing a non-heap value, forgetting to free, escaping a heap
value, dereferencing a stale checked pointer.

### 6.1 Stack values

A binding initialized with a plain expression holds its value directly.
Objects are copied on assignment and when stored in lists or fields; each
copy is destroyed independently. Passing an object to an ordinary parameter
lends it for the call, while a `var` parameter can change the original
place (section 5.2). A value is destroyed
when its block exits (in reverse declaration order) or, for a temporary,
as soon as the expression that used it is done: a field read off a
temporary (`make().name`) copies the field out and then drops the
temporary.<!-- unreleased --> A method called on a part of a temporary
(`make().orders[1].cancel()`) and a part lent to a function
(`show(make().orders[1])`) use the part where it lies in the temporary: a
change the method makes is made there, nothing is copied, and the
temporary lives until the full expression is done, since what the call
returns may still read it. A list or a String made in an expression whose
view is taken there (`make().view()[0]`, `name().bytes().len()`,
`total([1.5, 2.5])` with a `View` parameter) is dropped when the statement
ends, or when the loop is left for one a `for` loop reads a part of
(`for s in rows().view()[0]`). A value read through several steps
(`make().desk.lead.id`) is read where it lies too: only that value is
copied out. The same holds for a part of the object behind a `shared`
handle a call returns (`show(session().user)`, `session().desk.lead.id`,
`handles()[0].user`, `if session().route is Direct`): the object owns the
part, so it is used where the object has it and nothing of it is dropped,
as with the handle in a binding. The handle is kept for as long as the
part is used, for a `match` until the match is done.<!-- /unreleased --> A `match` subject that is a temporary (`match make() { ... }`,
`match make().res { ... }`) is the exception: it lives until the match is
done, so the arm's pattern bindings can view its payload, and is dropped
when the arm ends or leaves the match with `return`, `break` or
`continue`, as a subject bound with `val` first would be.<!-- unreleased --> So
does a part of a list literal or of an object built where the match is
written (`match [a, b][1] { ... }`, `match Pair(1).b { ... }`). A subject
that is a part of a temporary and cannot be copied (it is or holds a
`nocopy` object) is viewed where it lies: the whole temporary lives until
the match is done. So does the temporary a subject is read out of through a
view (`match make().orders.view()[0] { ... }`) or through the pointer of a
`Box` (`match load().unwrap().state { ... }`), whatever the subject is. A
value made only to be tested with `is`
(`if shape(1) is Square`) is dropped after the test. A part of a temporary
that is only tested (`make().spare != null`, `make().shape is Square`) or
is a statement of its own is not copied either. A part that cannot be
copied, or that a method is called on, and that stands to the left of a
`try` in the same statement (`show(make().one, try load())`) stays in its
temporary while the `try` is evaluated; an argument that cannot be copied
and lies behind a `shared` handle is `E0347` there, as a part of a binding
is.<!-- /unreleased --> Lock guards and the resource temporaries listed in section 7.3
live through the enclosing full expression. Destruction runs the object's
`drop` block, if any (section
6.7), then the drops of its fields in reverse declaration order.

A value holds its parts inline: an object its fields, a `T?` its `T`, a
tuple and a fixed array or bounded vector their elements, an enum value
its variant's payload, an interface value the object it was built from.
A type that contains itself along these has no finite size and is
`E0223`, which names the cycle: `object N { val next: N? }`, an
implementor holding its own interface (directly or through another
interface, a tuple, an optional or an enum), an object holding an enum
whose payload holds the object. A list, a map, a set, `shared`, `weak`, a
pointer, `Box` and a closure keep what they hold elsewhere and break the
cycle, as does an enum payload that is the enum itself (section 5.6).

<!-- doctest-expect-error: E0223 -->
```iron
interface Expr {
    readonly func eval() -> Int
}

object Num impl Expr {
    val v: Int
    readonly func eval() -> Int {
        return self.v
    }
}

object Neg impl Expr {
    val inner: Expr
    readonly func eval() -> Int {
        return 0 - self.inner.eval()
    }
}

func main() {
    val e: Expr = Neg(Num(1))
    println("{e.eval()}")
}
```

```iron
interface Expr {
    readonly func eval() -> Int
}

object Num impl Expr {
    val v: Int
    readonly func eval() -> Int {
        return self.v
    }
}

object Neg impl Expr {
    val inner: shared Expr
    readonly func eval() -> Int {
        return 0 - self.inner.eval()
    }
}

func main() {
    val one: Expr = Num(1)
    val e: Expr = Neg(shared one.copy())
    println("{e.eval()}")
}
```

```output
-1
```

Since `one` is not used again, `shared one.take()` moves the value into
the allocation instead of copying it (6.8.1).

```iron
object Res {
    val id: Int
    drop {
        println("drop {self.id}")
    }
}

func main() {
    val a = Res(1)
    val b = Res(2)
    {
        val c = Res(3)
        println("inner")
    }
    println("end of main")
}
```

```output
inner
drop 3
end of main
drop 2
drop 1
```

### 6.2 `heap`, `free` and `leak`

`heap T(args)` allocates the object on the heap and yields a binding that
is used exactly like a stack value (fields through `.`, mutation only when
the binding is `var`). The program must release it with `free x`, usually
scheduled with `defer free x`, or declare that it is never released with
`leak x`. Heap values are not freed automatically: a heap binding that is
neither freed nor leaked warns (`W0606`) and the memory and the `drop`
block are lost. A heap value cannot leave the function that allocated it:
returning it or storing it where it outlives the scope is an error
(`E0207`); to share ownership use `shared`. `free` and `leak` apply only to
heap bindings (`E0212`, `E0213`, `E0274`, `E0275`), and a `shared` handle
cannot be leaked (`E0214`). Freeing runs `drop`. Using a value after it was
freed, including a second `free`, is caught at run time by a generation
check and aborts the program with a "stale pointer dereference" message.

<!-- unreleased -->
Like a `shared` allocation (6.3), a `heap` allocation copies a value read
from an existing binding, field or list element: `heap v` owns its own
lists, strings and maps, and `v` keeps its own. A list or an interface
value read from one is copied or moved explicitly (`heap xs.copy()`,
`heap xs.take()`, `E0328` otherwise), and a local that is not used again
can be moved instead of copied (`heap v.take()`, 6.8.1). A value that is
or holds a `nocopy` part, by value or through a list, a map or a set,
cannot be copied (`E0286`): construct it in the allocation. `free` drops
the whole value it releases (an object's `drop` block and what its fields
own, the elements of a list, the payload of an enum) before it gives the
memory back, and it makes the generation check first: a second `free` stops
before anything is dropped. The check is made at every use of the binding,
whatever the value is (a method of a list or a map, a view, a copy into a
field or another binding).

Assigning a value to a `var` made with `heap` stores it in the allocation,
where the old value is dropped; assigning a new `heap` allocation replaces
the allocation itself, and the old one must have been freed. A global made
with `heap`, and a binding that was not made with `heap` and is assigned a
`heap` allocation, keep the value itself: it is dropped like any other
value of a binding, and `free` of it is `E0212`.
<!-- /unreleased -->

```iron
object World {
    var seed: Int
    init(seed: Int) {
        self.seed = seed
    }
    drop {
        println("drop world {self.seed}")
    }
}

func main() {
    var world = heap World(42)
    defer free world
    world.seed = 43
    println("seed {world.seed}")
    val forever = heap World(7)
    leak forever
    println("leaked {forever.seed}")
}
```

```output
seed 43
leaked 7
drop world 43
```

<!-- doctest-expect-error: E0207 -->
```iron
object Node {
    val value: Int
}

func make() -> Node {
    val n = heap Node(1)
    return n
}

func main() {
    val m = make()
}
```

Inside `in arena { ... }` (section 6.6) `heap` allocates from the arena
instead and needs no `free`.

### 6.3 `shared` and `weak`

`shared T(args)` allocates a shared, reference-counted object and yields a
handle of type `shared T`. Copying the handle (assignment, passing, storing in
a field or list, capturing in a closure) increments the count; destroying a
copy decrements it, and when the last handle goes away the object's `drop`
runs and the memory is released. All handles see the same object, and a
field may be written, or a method that changes the object called, through
any handle, including a `val` one. Handles
are not nullable (`?shared T` is rejected, `E0297`) and cannot be `leak`ed
(`E0214`). <!-- unreleased -->`shared` of a value that is a handle already,
strong or weak, is `E0297`, as the types `shared shared T` and
`shared weak T` are.<!-- /unreleased --> The type `shared T` may be used for fields, parameters and results.

A `shared` allocation copies an object read from an existing binding, field
or list element; a list or an interface value read from one is copied
explicitly first (`shared xs.copy()`, `shared s.copy()`, section 6.8).
A local binding that is not used again can be moved instead
(`shared xs.take()`, `shared s.take()`, 6.8.1).
To share a `nocopy` object, construct it directly in the
allocation with `shared T(args)`. Copying an existing one is `E0286`.<!-- unreleased --> So is
copying a value that holds one through a list, a map or a set.<!-- /unreleased -->

`weak T` is a handle that does not keep the object alive. It is obtained
with `handle.weak()` on a `shared` value or written as the constant
`weak null`, and turned back into a usable handle with `w.shared()`,
which yields a nullable strong handle, written `shared T?`, that is `null` when
the object has already been destroyed. A value of an optional type is not
shared directly: `shared x` with `x: T?` is `E0302`. Test it first and share
what it holds, `if x != null { shared x }`, which gives a `shared T`; a
`shared T?` binding takes that handle or stays `null`. An optional that is
not a binding (a call's result) is bound first. A weak handle cannot be
dereferenced directly (`E0299`). Weak handles break reference cycles, for
example a child that points back to its parent.

`shared` describes ownership. It does not make concurrent writes safe.
When tasks can write the same object, guard access as described in section
6.9.8.

`shared [a, b, c]` is a shared list: every copy of the handle reaches the same
list, it can be grown and indexed through any copy, and it is freed with the
last copy. It is the way to share a list with a closure or between fields.
Like a plain list literal, it takes its element type from the type expected
of it, wherever that comes from: a binding's annotation, a parameter, a
field, an enum payload, a tuple component or an enclosing list
(`Maybe.Just(shared [true])` where a `Maybe[shared [Bool?]]` is expected,
`shared [Circle(1)]` where a `shared [Shape]` is), and an empty `shared []`
needs such an expected type.

```iron
object Player {
    val name: String
    drop {
        println("drop {self.name}")
    }
}

object Owner {
    val name: String
    var pet: weak Pet
    init(name: String) {
        self.name = name
        self.pet = weak null
    }
}

object Pet {
    val owner: shared Owner
    val nick: String
}

func make_counter() -> func() -> Int {
    val seen: shared [Int] = shared [1, 2, 3]
    return func() -> Int { return len(seen) }
}

func main() {
    val strong = shared Player("Alice")
    val weak_ref = strong.weak()
    {
        val another = strong
        val maybe = weak_ref.shared()
        if maybe != null {
            println("alive: {maybe.name}")
        }
    }
    val owner = shared Owner("Ann")
    val pet = shared Pet(owner, "Rex")
    owner.pet = pet.weak()
    val link: weak Pet = owner.pet
    val back = link.shared()
    if back != null {
        println("{back.owner.name} owns {back.nick}")
    }
    val nums: shared [Int] = shared [1, 2]
    val alias = nums
    alias.push(3)
    println("{nums.len()} {nums[2]} {make_counter()()}")
}
```

```output
alive: Alice
Ann owns Rex
3 3 3
drop Alice
```

### 6.4 Checked pointers

Where a checked pointer `*T` or `?*T` is expected, a place of type
`T` supplies its address. This includes arguments and method receivers,
typed bindings, field and list stores, and return values. A place may be
a binding, `self`, a field (including one reached through a pointer), or
an array element. Growable list elements can only be lent for one call.
An expression already of the expected pointer type supplies the pointer
it holds. A binding without an annotation follows ordinary value semantics.

Checked pointers are read-only. Read fields with `p.field` and call
readonly methods with `p.m()`. Interpolating a pointer to a primitive
prints its pointee. A pointer to a collection can be stored and passed
on. To mutate an object during a call, use a `var` parameter. To share
mutable access across calls or store it in a field or list, use `shared T`.
A nullable pointer may hold `null`. A generic pointer parameter infers
its pointee type from its argument.

**Lifetimes.** Every pointer refers to storage with a lifetime, and every
dereference (a field read, a method called through the pointer,
a value read out of it, `p.field`) checks that the storage is still
alive, whatever produced the pointer: a typed binding in the same function, a
parameter, a field, a list element, a call result, a capture. A
dereference of dead storage aborts the program with a message naming the
kind of storage:

| The pointer was taken from | It stays valid while | Message after that |
|---|---|---|
| a local (`val`, `var`, a value parameter, a pattern binding) | the local has not been destroyed: its block has not ended, see below | `dangling stack pointer to frame` |
| a `var` parameter or its field | the caller’s place is live | as for the caller’s place |
| a `var` that a closure captured (section 3.7) | the variable's cell exists: the declaring block has not ended, or a closure that captured it is alive | `stale pointer dereference` |
| a global | always | |
| a `heap` value or a field of one | the value has not been freed | `stale pointer dereference` |
| an arena value or a field of one | the arena was not reset, restored to a save point taken before the value, or destroyed (section 6.6) | `stale pointer dereference (arena)` |
| a field of a `shared` object | some strong handle to the object exists | `stale pointer dereference` |
| a field of `self` in a method | the receiver is valid (the rules above, for the value the method was called on) | as for the receiver |
| a field of `self` in a method called on a variable, a field or an element of an interface type | the place is live and still holds the value the method was called on: it has not been assigned (below) | `stale pointer dereference` |
| a list element (only as a call argument, below) | the call has not returned | `stale pointer dereference` |
| through another pointer (`p.field`) | `p`'s storage is valid | as for `p` |

The block of a local is its innermost `{ ... }`: a function body, the body
of an `if` or `else`, a loop body (each iteration has its own locals), a
`match` arm, or a plain block. A pointer kept past the end of its block,
in an object, a list, a closure, an enum payload or an interface value
that outlives it, dangles even though the function is still running. The
same holds for a pointer read on another thread: a task that reads a
pointer to a local of a function that has returned panics, and one that
is awaited inside the block that owns the local reads it normally. The
check is exact for every program without data races; a program that frees
or ends storage on one thread while another reads it races, and the race
is not guaranteed to be detected.

At the end of a block its `defer` statements run first, while every local
is still alive, and then the locals are destroyed in reverse order of
declaration (section 6.7). A `drop` block that runs then may dereference a
pointer to a local declared before its own value, which is still alive (a
guard holding a pointer to what it guards), and panics on a pointer to a
local declared after it, which is already destroyed. A panic raised while
a destructor runs is reported as `destructor panicked`, followed by the
type, the `cause` (one of the messages above) and the site.

The variable of a `for` loop is a local of the iteration. A `var` narrowed
from `T?` by a null check, or to one implementor of an interface by `is`,
holds a value that the next assignment destroys or replaces: its address
can only be a call
argument (`E0270` otherwise), the pointer lives for that call, and so does
a pointer a method called on the narrowed `var` takes from `self`. A `var`
that is never assigned again and a narrowed `val` have no such limit.

<!-- unreleased -->
**A pointer into the value of a narrowed place.** A pointer made to the
value of an optional field that a null check narrowed, or to a place inside
the value of a narrowed optional (`val p: *Holder = b.opt`,
`val q: *Leg = b.opt.leg`, the result of a function or a method that was
given it and returns a pointer into it), and kept, is good for as long as
the storage of the optional lives and the optional holds a value without a
break. It ends when the optional is left null: `null` assigned, a `take()`,
or what the optional lies in replaced by a value where it is null. A
dereference after that stops the program with `stale pointer dereference`,
also when a value was assigned again since. Another value assigned does not
end the pointer, which reads the value that is there. A pointer made to the
implementor that an `is` test found in a field, or to a place inside it,
ends when the field is given any value, as the pointer a method takes from
`self` does (below).
<!-- /unreleased -->

A variable, a field or an element of a fixed array or a bounded vector
whose type is an interface holds a value of one of its implementors, and a
method called on it runs on that value. A pointer the method takes from
`self` refers into the value, not into the place: it ends when the place
is assigned, by any code that can reach it (the variable itself, a `var`
parameter or a closure that is the variable, the object or the array the
value is in, a `take()`, an operation that moves the elements of the
array), whether the new value has the same implementor or another, and it
ends with the storage of the place. A pointer made by a later call refers
to the new value. A variable of an object type has no such limit: a
pointer to one of its fields reads the field of whatever value the
variable holds.

Inside a lambda, a captured `val` is the closure's own copy: a pointer to
it taken in the lambda ends when the lambda returns. A captured `var` is
the variable itself (the table above).

**List elements.** The address of an element of a growable list, or of
anything stored inside one (`xs[i]`, `xs[i].field`,
`xs[i].inner.field`, `xs[i].fixed[0]`), is only allowed directly as a
call argument (`E0330`), in either list layout (section 2.3), and so is
passing an element to a `*T` parameter. The pointer lives for that call: a copy the
callee keeps is stale once the call returns. While the call runs the list
is pinned: growing it past its capacity, removing, inserting, popping or
clearing elements, or freeing it, through any handle and on any thread,
aborts with `list changed while a pointer to one of its elements is in
use`. A `for` loop over a list pins it in the same way (section 4.6). A method called on a list element (`xs[i].m()`) pins the list in
the same way when it might change a list.
<!-- unreleased -->
A `reverse()` or a `sort()` of a list frees and moves no buffer, but it
puts another element at the address the call was given. So it stops the
program with the same message while a call has an element of the list, or a
place in one, through a `var` parameter, a pointer parameter or as the
receiver of a method that changes it, from the moment the operand is
evaluated until the call returns. A built-in method of a list, a map or a
set that is an element counts too, also one that only reads it
(`xs[0].contains(f())`). A `reverse()` goes on when the element is
the middle one of an odd number, which stays where it is. A `for` loop over
the list does not stop either, and neither does a call that was given the
element by value, or a `shared` handle that is an element (the call has the
object behind it). An array of fixed size, whose elements lie in the array
itself, stops both in the same cases, with `array
reversed or sorted while a call that uses one of its elements is running`.

An element reached through a view (`v[i]`, `v[i].field`, section 6.9.7) is
the same element by its other name, and what the view is a view of may be
such a list: its address is allowed only directly as a call argument too
(`E0330`), and the pointer lives for that call.
<!-- /unreleased -->

<!-- unreleased -->
**Elements of a bounded vector.** A bounded vector keeps its elements
inline, so nothing moves when it changes, and a method that changes its
receiver, a `var` parameter and a `*T` or `?*T` parameter are given the
address of the element where it lies (`v[i].fill(q)`, `bump(v[i])`,
`show(v[i])`, and the same for a place inside the element). The element
has to stay in its slot from the moment the operand is evaluated until
the call returns, whether the call names the vector itself or reaches it
through a view of the list around it (`w[1].bv[0]`). Code the call runs,
a later argument of the call, or a task the call starts may reach the
vector under another name. When it takes the element out (`pop()`,
`remove(i)`, `clear()`), or leaves the vector with no element at that
index (a shorter vector assigned to it, or the object, the optional or the
outer vector it lies in replaced by one whose vector is shorter), the
program stops with `an element left its bounded vector while a call that
uses it is running`. When it removes an element before this one, inserts
one before it or at its index, or reverses or sorts the vector
(`reverse()`, `sort()`), the slot goes to another element, and the program stops with `an element moved in its bounded vector while a
call that uses it is running`: the call would go on with an element it was
not given. The same holds for the outer vector when the vector lies in an
element of another one. A change behind the element does not stop, and
neither does a `reverse()` when the element is the middle one of an odd
number, which stays in its slot. A `sort()` of two elements or more stops
under any element. A change that leaves the vector's elements in their
slots does not stop either: the element assigned, a vector at least as
long assigned. The call then sees the value that is in the slot.
With the borrow checker on, a change of the vector the checker can see
under the call is `E0377` (section 6.9.7).
<!-- /unreleased -->

<!-- unreleased -->
**A pointer to an element of a bounded vector.** A pointer made to an
element of a bounded vector, or to a place inside one, and kept
(`val q: *Part = v[i]`, `val q: *Leg = v[i].leg`, the result of a function
or a method that was given the element and returns a pointer into it), is
good for as long as the storage of the vector lives and the element keeps
its slot. It ends when the element leaves the vector (`pop()`,
`remove(i)`, `clear()`), when it moves to another slot (`remove(j)` before
it, `insert(j, v)` before it or at its index, `reverse()` unless it is the
middle one of an odd number, `sort()` of two elements or more), and when
the slot is left with no element: a shorter vector assigned to it, or the
object, the optional or the outer vector it lies in replaced by one whose
vector is shorter. A dereference after that stops the program with `stale
pointer dereference`, also when an element was put into the slot again
since. A change that leaves the elements in their slots does not end the
pointer, which reads the value that is there: the element assigned, a
vector at least as long assigned, an element after it removed or inserted.
A pointer to an element of an array of fixed size ends in the same way
when a `reverse()` or a `sort()` moves the element. A kept pointer given to a call is a value, not `v[i]`: the call
does not hold the element in the vector, and the program stops where the
pointer is next read once the element has left its slot.
<!-- /unreleased -->

**Receivers.** A method called on a `shared` object read out of a field,
a list or a global keeps the object alive until the method returns, even
if the method drops the last other handle.

**Compile-time rules.** Pointer arithmetic is rejected (E0268, E0295).
A temporary or a field inside a temporary lacks stable storage (E0270).
Returning the address of a local would let it escape its frame (E0271).
A shared handle cannot supply a checked pointer (E0296), though a field
of its object can. Keeping the address of a growable list element would
allow the list to invalidate it by reallocating (E0330). A checked pointer that is not `?*T` is never
null: comparing it with `null` is a constant (`W0616`).

**Limits.** A program can have 2^30 heap values, `shared` objects with a
pointer into them and arena segments alive at once, 4095 running threads
that have taken the address of a local, and scopes with addressed locals
nested 1,048,575 deep; past any of them it aborts with a
message naming the limit. No count of allocations, scope entries or
threads over the life of the program makes a dead pointer valid again.

```iron
object Player {
    var hp: Int
    init(hp: Int) {
        self.hp = hp
    }
}

func observe(p: *Player) -> Int {
    return p.hp
}

func heal(var p: Player) {
    p.hp += 10
}

func maybe(p: ?*Player) -> Bool {
    return p != null
}

func main() {
    var player = Player(80)
    val view: *Player = player
    heal(player)
    println("{observe(player)} {view.hp} {maybe(player)}")
}
```

```output
90 90 true
```

A pointer into the receiver taken by a mutating method, an element borrow
for a call, and a pointer to a local of an enclosing block are all valid
while their storage is:

```iron
object Counter {
    var n: Int
    init(n: Int) {
        self.n = n
    }
    func handle() -> *Int {
        return self.n
    }
}

object Slot {
    var p: ?*Int
    init() {
        self.p = null
    }
}

func show(p: *Int) -> String {
    return "{p}"
}

func main() {
    var c = Counter(1)
    val h = c.handle()
    c.n = 5
    println("{h}")

    var xs = [10, 20, 30]
    println(show(xs[1]))
    xs.push(40)

    var slot = Slot()
    val outer = 7
    {
        val inner = 8
        slot.p = outer
        println("inner {inner}")
    }
    val q = slot.p
    if q != null {
        println("outer {q}")
    }
}
```

```output
5
20
inner 8
outer 7
```

<!-- doctest-expect-error: E0271 -->
```iron
object Res {
    val id: Int
}

func escape() -> *Res {
    val local = Res(1)
    return local
}

func main() {
    val p = escape()
}
```

The borrow checker (section 6.9.5) reports most of these mistakes when the
program is compiled, where it is turned on: a pointer used after the
storage it points to is gone is `E0376`.

### 6.5 Unchecked pointers, `Box` and `Ptr`

`*unchecked T` is a writable C pointer with no
generation check; it exists for the FFI boundary and for `Box`. Iron code
obtains them from `Box[T]`: `Box(value)` moves a value into an owned
heap cell (`Box` is `nocopy`<!-- unreleased -->; the cell owns its value as a
field does, with or without the type argument written (`Box[T](v)`), and
so do `Mutex[T](v)` and `RWLock[T](v)`: a list, an interface value or a
value that holds one, taken from a binding, a parameter or a field, is
`E0328`, and a `nocopy` value that has an owner is `E0286`; write
`v.copy()` or `v.take()`, 6.8<!-- /unreleased -->), `b.unwrap()` returns a
`*unchecked T` to the contents, `b.is_null()` tests the cell,
`b.free()` releases it, and `Box.null()` is an empty cell, whose element type
comes from where it is used (an annotation, a parameter, a return type, a
field); with none it is `E0229`. Fields are
accessed through the pointer with `.` as usual. Checked and unchecked
pointers are distinct types (`E0289`, `E0294`) and implicit addressing never produces an
unchecked pointer.

`Ptr.of(x)` takes the address of a binding, field or list element of type
`T` and returns a `*unchecked T`. The address is valid only while that
storage lives and stays in place. `Ptr.cast[U](p)` converts a
`*unchecked T` to a `*unchecked U` at the same address. The caller must
ensure that the storage is suitable for `U` before accessing it.

`Void` can also serve as the pointee of an opaque unchecked
pointer. `*unchecked Void` and its nullable form `?*unchecked Void` both
use C `void *` in extern declarations. Cast to the concrete pointee type
before reading, writing, accessing a field, indexing or doing pointer
arithmetic (E0383). A checked `*Void` is E0388 (section 2.1.1). In borrow-checked
code, use unchecked pointers inside functions marked `//iron:noborrow`.

A pointer to a collection does not expose that collection's methods or
indexing. Calling a list, map, set, channel or lock operation through a
pointer is `E0220`; pass or retain the collection value itself instead.<!-- unreleased -->
The methods of a `Box` can be called through a pointer or a `shared` handle to
it: `bb.unwrap().unwrap()` reads the inner box of a `Box[Box[T]]`, and
`bb.unwrap().free()` releases it where it lies.<!-- /unreleased -->

```iron
object Config {
    var width: Int
    var title: String
    init(width: Int, title: String) {
        self.width = width
        self.title = title
    }
}

//iron:noborrow
func main() {
    val boxed = Box(Config(640, "Iron App"))
    val cfg: *unchecked Config = boxed.unwrap()
    cfg.width = 800
    println("{cfg.width} {cfg.title} {boxed.is_null()}")
    boxed.free()
    val empty: Box[Config] = Box.null()
    println("{boxed.is_null()} {empty.is_null()}")
    var n: Int = 7
    val raw: *unchecked Void = Ptr.cast[Void](Ptr.of(n))
    val p: *unchecked Int = Ptr.cast[Int](raw)
    println("{p}")
}
```

```output
800 Iron App false
true true
7
```

### 6.6 Arenas

`Arena(bytes)` creates a bump
allocator. `heap(in: a) T(args)` allocates from arena `a`, and inside
`in a { ... }` every plain `heap T(args)` does. Arena values are never
freed individually: `a.reset()` releases everything at once, and
`a.save()` / `a.restore(point)` roll the arena back to an earlier mark.
Because the arena frees in bulk, the `drop` block of an object allocated
in it does not run, and neither does the cleanup of a field that owns
memory outside the arena (a list, a string, a map or set, a `shared` handle,
a closure), which then leaks; the compiler warns about it (`W0605`) unless the
allocation says `heap(in: a, allow_drop_skip: true) T(args)`. Accessing an
arena value after `reset` or `restore` is a stale pointer error at run
time, also through a pointer kept in another object or read in a callee
(section 6.4). A save point is only valid while everything allocated
before it is: restoring to one taken before a `reset`, or before an
earlier `restore` to an older save point, or to a save point of another
arena, aborts with `arena restored to a stale save point`. A value allocated after a restore never reuses the
validity of one the restore ended. `shared` allocation inside an `in arena`
block is an error (`E0301`).<!-- unreleased --> `free` of a `val` made with `heap(in: a)` is
an error (`E0212`), and `free` of any other binding that holds an arena
value aborts with `free of a value allocated in an arena`.<!-- /unreleased -->
`a.used()` and `a.capacity()` report the arena's byte counts. An arena
value releases its memory when its binding ends; a `heap Arena(bytes)` is
freed with `free`, like any heap value.<!-- unreleased --> An object may hold an
arena in a field, and destroys it when it ends. Such an object has one
owner, as one that holds a lock has (6.7): it is not copied, and an arena
that has a name, or lies in another field, is not stored in it (`E0286`):
write `Frames(Arena(65536))`.<!-- /unreleased -->

<!-- unreleased -->
An `Arena` is a handle: `val b = a`, `a.copy()`, an arena a function hands
back and one stored in a list or an optional name the same arena, and it
releases its memory when the last of them ends. Giving a variable another
arena ends only the variable's own handle: a call that was given the old one,
an `in a { ... }` block entered with it and every other name of it go on
using it. The arena of `heap(in: expr) T(args)` is evaluated before `args`.
An arena without a name there, as in `heap(in: Arena(64)) T(args)`, ends with
the block the allocation is written in; one without a name after `in` ends
with that block.
<!-- /unreleased -->

```iron
object Particle {
    val x: Int
    val y: Int
}

func main() {
    val frame = Arena(65536)
    in frame {
        val p1 = heap Particle(10, 20)
        val p2 = heap Particle(30, 40)
        println("p1 ({p1.x},{p1.y}) p2 ({p2.x},{p2.y})")
    }
    val mark = frame.save()
    val p3 = heap(in: frame) Particle(1, 2)
    println("{p3.x} {frame.used() > 0}")
    frame.restore(mark)
    frame.reset()
    println("{frame.used()}")
}
```

```output
p1 (10,20) p2 (30,40)
1 true
0
```

With the borrow checker on, a value allocated in an arena that is used
after the arena was reset, restored past it or left is a compile error
(`E0376`, section 6.9.5).

### 6.7 `drop`, `copy` and `nocopy`

An object body may contain a `drop { ... }` block, run once when each
instance is destroyed (stack scope exit, `free`, last `shared` handle released,
list cleared), with `self` bound to the dying value.<!-- unreleased --> A block has no name
to call it by: `x.drop()` is an error, unless the object has a method `drop`.<!-- /unreleased --> It may contain a
`copy { ... }` block, run after each implicit or explicit copy of the value
(`x.copy()` copies an object explicitly, retaining its `shared` fields and
cloning its list fields; on an interface value it is the same copy of the
object the value holds, and has the interface type; on a tuple it copies
each part; on an optional object, tuple or interface value it gives `null`
or a copy, with no `null` check). `copy()` exists on every type: on a value
that is copied implicitly (a number, a `Bool`, a string, an enum, a fixed
array or bounded vector, a function value, a `shared` or weak handle, an
optional of one of these) it gives the value, as naming it does, so a
`shared` handle's `copy()` is another reference to the same object; an
optional list gives `null` or a copy of the list. <!-- unreleased -->A generic body can store a copy of a parameter `v: T` as another `T` when
`v.copy()` returns `T`. An object's own method named `copy` still runs,
including through a `shared` handle to it. On a `shared [T]`, `shared Map`
or `shared Set`, `copy()` copies the collection. For example, if `h` is
a `shared [Int]`, `h.copy()` gives a separate `[Int]`. Use `h` itself
for another handle to the same list. To store the handle in a generic
container that calls `v.copy()`, wrap it in an object.<!-- /unreleased --><!-- released: A generic body can
therefore store a parameter of any type with `v.copy()`. Three receivers
keep a `copy` of their own: an object that declares a method named `copy`
(also through a `shared` handle to it), and a `shared [T]`, `shared Map` or
`shared Set`, whose `copy()` copies the collection. --> An enum, a fixed
array or a bounded vector that holds an interface value is not copied by
naming it (6.8): its `copy()` copies each part, as an object's does. An object declared `nocopy object` (`pub nocopy
object` when it is public, in that order) cannot be
copied. Giving a second owner an existing value by assignment, return or
storage is an error (`E0286`), which is how `Box`, `Channel`, `Mutex`,
`RWLock`, `FileHandle` and raylib resources (9.13) guarantee a single owner.<!-- unreleased -->
Returning a local the function owns moves it to the caller, including a
`nocopy` local. A parameter, global, field, loop variable or captured
binding stays with its owner. So does a local `var` named by a pending
`defer`. Returning one of those by name would copy it.<!-- /unreleased --> A list of `nocopy`
objects moves its elements (`take()`, `pop()`, `remove()`) and lends them
(field reads, `for`, methods), but anything that would duplicate one is
`E0286` too: `copy()`, a slice, `filter`, and binding an element or a
field (`val p = ps[i]`). The same holds for an element that holds a `nocopy`
value (in a field, an optional, a tuple, an enum payload, or a nested list or
table), and for a map whose values hold one (9.10): `m.get(k)` and `for (k, v)
in m` lend the value in place, while binding it, `values()`, `get_or`
and `copy()` are `E0286`. Taking apart a tuple binding that holds a `nocopy`
value (`val (a, n) = t`) copies it as well; take it apart where it is made
(`val (a, n) = f()`).<!-- unreleased --> A copy of a value is made field by field, and of a list, a map or a
set element by element, so what holds for a `nocopy` value a tuple holds
itself holds for one the tuple keeps in a list, a map or a set
(`(Map[Int, Session], Int)`, or an object with such a field): taking the
tuple binding apart is `E0286`. So is taking apart a tuple that is a field
of a call's result (`val (a, n) = mk().t`), which is copied out of that
result, and `x.copy()` on an object, a tuple or an optional that holds a
`nocopy` value or keeps one in a list, a map or a set. An interface value
whose implementor keeps one that way has no `copy()` either, on the value
or on a list or a map of such values. The same holds for an enum with
such a list as a payload and for a fixed array of such lists: `copy()` is
`E0286`, and so is every place that would copy such an enum or array
implicitly (a second binding, an assignment, a field, an element, a
`match` arm's value), `shared v` of a binding of such a value, and `get()`
of a lock guard (7.3). An interface with an implementor that keeps such a
container is copied nowhere, like one with a `nocopy` implementor
(below).<!-- /unreleased -->

<!-- unreleased -->
A value leaves its place before its `drop` block runs. An assignment (to a
variable, a field, an element, through a `var` parameter or a handle) puts
the new value in the place first and ends the old one last: a `drop` block
that names the place finds the new value there, may use it, and may assign
the place again. `remove`, `pop` and `put` over a key take the one element
out of the collection first in the same way. `clear()` and the end of a
collection take every element out first: a `drop` block that reads the
collection sees it empty, never an element that has ended, and one that
puts elements into it meanwhile stops the program (`collection changed
while its elements were ending`).

At the end of the program the globals end where they are, the last declared
first, and a `drop` block that runs then can still name them. A global whose
own `drop` block is running can be read as before. A global, or a part of
one, that has ended is empty: a number is 0, a string and a collection are
empty, an optional is `null` (one of a `shared` handle keeps it), an array
of fixed size keeps its length and has empty elements, an enum keeps its
variant and an interface value its object, each with empty contents. A
`shared` handle that was in it can still be used: it names the object as it
is while another handle holds it, an object that ended as well, which is
then empty in the same way, or an object that owns nothing, whose numbers
stay. A `shared` array of fixed size that has ended has no elements. A weak
handle to an object that has ended is null. A `Mutex`, an
`RWLock` or a `Channel` that has ended stops the program when it is used. A
function value that captured nothing can still be called. What a `drop`
block puts into a value that has ended is not ended again. A value with a
`drop` block that is ending cannot be given another value: an assignment of
it, or keeping a new handle to a shared object that is ending, stops the
program, and so does a call of a function value while what it captured ends,
or after that. The globals of a library end after those of the program that
uses it, so all of this holds for a `drop` block of the library that calls a
function value of the program then. A `copy` block that frees, clears or
shrinks the collection being copied (`copy()`, a slice, `keys()`,
`values()`) stops the program as such a change under a `for` loop over the
collection does. Where the checker runs, both are rejected at the operation
(6.9.7, `E0377`).
<!-- /unreleased -->

An interface value is never copied implicitly (6.8), so the only copy of
one a program can ask for is `x.copy()`, on the value or on what holds it
(an object, a tuple, a list or table of them, `keys()` and `values()`).
An interface value can hold a `nocopy` implementor, and which object a
particular value holds is not known where it is copied: when any object
that implements the interface (its own `impl`, or a `patch` of it, in the
program or a module it imports) is `nocopy` or holds a `nocopy` value,
those copies are `E0286`, as is every place that would copy the value
implicitly, and the diagnostic names the implementor and where it is
declared. Moving a fresh value in and lending (parameters, list and map `get`, list elements and map values in a `for`
loop, method calls, the key of a map or set lookup) keep working. Use the concrete type where
values must be copied.

A parameter of a `nocopy` type, or of a type holding one by value, borrows
its argument. With `func keep(t: Token)`, call `keep(t)` to lend the
binding or `keep(Token(1))` to lend a temporary until the full expression
ends. The caller owns and drops the value. The callee can read its
fields, call readonly methods and lend it again. Copying, storing,
returning or freeing the value, or capturing it beyond the permitted
borrows below, is `E0286`. The rule also applies to methods, generic
instantiations, interface dispatch and calls through function values.
A foreign function needs an explicit pointer parameter to borrow a value.
A map or set lookup borrows its key in the same way (9.10): with a
`nocopy` key type, `m.has(t)`, `m.get(t)`, `m.get_or(t, d)` and
`m.remove(t)` read `t` and leave it with its owner, whose `drop` runs once,
where the owner ends. `m.put(t, v)` and `s.add(t)` of a binding are `E0286`:
insertion takes ownership, so insert a fresh value. A value that is borrowed only because it owns a `Box` is read by the callee as it was when the call was made, like a value that is copied (section 6.9, "Operands kept in compiled code").

So a function or an `init` cannot keep a `nocopy` argument: `self.j = j`,
`xs.push(j)` and `return j` are `E0286`, and `j.take()` of a parameter is
`E0338`, because the caller still owns the value. A value to be kept by what
it is handed to is made behind a `shared` handle (6.8.1), and the
parameter and the field are `shared T`: `shared Journal("trades")`, or
`shared j.take()` of a local whose type moves. A `Mutex`, a `Channel`, an
`RWLock` and the other resources of the runtime stay where they are made,
so one that is kept is constructed as `shared Mutex(0)` from the start. Every
holder of the handle sees what the others do to the value, which is
dropped once, when the last handle ends. A program's own wrapper around a
file, a connection or a lock uses this form.

```iron
nocopy object Journal {
    val name: String
    drop {
        println("close {self.name}")
    }
}

object Reader {
    val j: shared Journal
    init(j: shared Journal) {
        self.j = j
    }
}

func main() {
    val j = shared Journal("trades")
    val a = Reader(j)
    val b = Reader(j)
    println("{a.j.name} {b.j.name}")
}
```

<!-- unreleased -->
`return x` moves a `val` or `var` local out of the function. Any other
binding belongs to something else: a parameter to the caller, a global to
the module, the variable of a `for` loop to the collection, a payload named
in a `match` arm to the value the `match` looks at, and the value behind a
`heap` binding to its allocation. Returning one of these is a copy, so it is
`E0286` when the value is, holds or keeps a `nocopy` part, whatever the
result type is (`T`, `T?`, the type a null test found). Return a fresh
value, or hold the part behind a `shared` handle. The payload that
`return match f() { ... }` gives moves (4.7.1).

<!-- doctest-expect-error: E0286 -->
```iron
nocopy object Session {
    val id: Int
    drop { println("close {self.id}") }
}

object Desk {
    val s: Session
}

val desk: Desk = Desk(Session(1))

func current() -> Desk {
    return desk
}

func main() {
    val d = current()
    println("{d.s.id}")
}
```
<!-- /unreleased -->

A closure or a thread can only borrow a `nocopy` value, as it borrows a
list (6.8): a lambda passed directly as an argument to a callee that only
calls it (3.7), or a `spawn` surely awaited in the block that starts it
(7.1), reads the value through its binding and never copies or drops it.
Any other capture, by a lambda bound to a `val` or `var`, returned, stored
in a field, list or map, passed to a callee that keeps it, or by a spawn
that is not surely awaited, is `E0286`. The rule covers a `val` binding or
parameter whose type is a `nocopy` object or holds one by value (in a
field, a fixed array, an optional, a tuple or an enum payload).<!-- unreleased --> A value that
keeps a `nocopy` part in a list, a map or a set it owns (an object with a
field `[Account]` whose accounts each hold a lock, a `Map[Int, Session]` of
`nocopy` sessions, a map of interface values with an implementor that owns
such a list) is captured the same way: the closure or the thread
borrows it in those two places and never copies or drops what the list or
the map holds; anywhere else the capture is `E0286`, or `E0328` when the
value holds a list (6.8).<!-- /unreleased --> It does not
cover a `var` binding, which a closure shares through its counted cell
(3.7), a `heap` binding, `shared` values and pointers, or a binding that is
itself a `Mutex`, a `Channel`, an `RWLock` or an `Arena` (or an optional of
one): these are reference counted handles, and a closure or
thread holds its own reference to them (7.1). A lock or a channel held
inside another value (`object Counter { val n: Mutex[Int] }`) is covered
like any other `nocopy` part: the object has a single owner, so a closure
or a thread can only borrow it, and `val d = c`, `xs.push(c)` and a stored
closure that captures `c` are `E0286`. To share a `nocopy` value
with a closure that is stored or returned, or with a thread that may
outlive the block, make it reference counted, `val h = shared Hasher.new(alg)`:
each closure then holds its own reference and the value is dropped once,
when the last holder is gone. Two threads that both use it guard the
reference with a lock, `Mutex(shared Hasher.new(alg))`. Each object has at most
one `drop` and one `copy` block (`E0284`, `E0285`); `drop` may not be
`readonly` (`E0287`) and may not `return` early (`E0288`).

A closure may capture a `nocopy` value only as a borrow: the lambda must be
passed directly as a call argument and the callee must not keep it. A spawn
may borrow one only when it is awaited in the same block. Binding, returning
or storing such a closure, passing it to a callee that keeps it, or letting
the spawn escape is `E0286`; the diagnostic names `shared` as the ownership fix.

```iron
object Point {
    val x: Int
    copy {
        println("copied {self.x}")
    }
    drop {
        println("dropped {self.x}")
    }
}

nocopy object Token {
    val id: Int
}

func main() {
    val p = Point(3)
    val q = p
    val t = Token(5)
    println("{q.x} {t.id}")
}
```

```output
copied 3
3 5
dropped 3
dropped 3
```

<!-- doctest-expect-error: E0286 -->
```iron
nocopy object Token {
    val id: Int
}

func main() {
    val t = Token(1)
    val u = t
}
```

```iron
nocopy object Res {
    val id: Int
    drop {
        println("drop {self.id}")
    }
}

func twice(f: func() -> Int) -> Int {
    return f() + f()
}

func reader(r: shared Res) -> func() -> Int {
    return func() -> Int { return r.id }
}

func main() {
    val a = Res(1)
    println("{twice(func() -> Int { return a.id })}")
    val t = spawn("t") {
        return a.id * 10
    }
    println("{await t}")
    val b = shared Res(2)
    val get = reader(b)
    println("{get()}")
}
```

```output
2
10
2
drop 2
drop 1
```

<!-- doctest-expect-error: E0286 -->
```iron
nocopy object Res {
    val id: Int
}

func main() {
    val a = Res(1)
    val get = func() -> Int { return a.id }
    println("{get()}")
}
```

### 6.8 List and interface value ownership

Two kinds of value are never copied implicitly: a list (a map and a set
with it), and an interface value. A list owns a buffer, and an interface
value holds an object that the place using it cannot see, which may own
lists of its own: either copy can be large, so the program writes it.
The rules, all enforced at compile time with `E0328`:

- `val b = a` where `a` is a list, storing a list binding in a field or in
  another list, and returning a list parameter are rejected; write
  `a.copy()` or `a.take()`.
- The same holds for an interface value, whatever object it holds, and
  for a value that holds one by value, in an object field, a tuple, an optional, an enum payload, or an element of a fixed array or a bounded vector, nested in any way (`[Shape; 2]`, an `enum E { A(Shape) }`, a `Result[Shape, String]`, an object with a field of one of these): binding or assigning it
  from a binding, parameter, field or element, storing one of those in a
  field, list, map, set, tuple, optional or enum payload, returning a
  parameter, a field or an element, sending it on a channel, `shared x`
  of one, and destructuring a tuple binding that holds one are rejected.
  Write `x.copy()`.
  `x.take()` moves the value out of a local binding (6.8.1).
  A fresh value moves: a
  construction (`val s: Shape = Circle(2)`), a call's result, a local
  that is returned.<!-- unreleased --> An optional local that a null test narrowed (2.2)
  is returned as the local it is: `return o` moves the value the test
  found to the caller and the local is not dropped, whatever the value
  is (a list, an interface value, a `nocopy` object or a value that
  holds one) and whether the function returns `T` or `T?`. No copy is
  made and no `copy` block runs. A narrowed parameter, global, field or
  loop variable is not a local of the function, and returning it follows
  the rules of this section and of 6.7.<!-- /unreleased --> A `for` loop over a list of interface values lends
  each element, as it does for a list of lists, and a `match` arm views
  the payload of its subject (`E.A(s) -> ...` with a payload that is or
  holds an interface value): neither copies, and binding the element or
  the payload to another owner is the same error. For these types
  `xs.get(i)`, `xs.get_unchecked(i)` and `m.get(k)` lend the element for
  the expression. A map loop lends its value for the iteration (9.10).
  Use `m.get(k).copy()` to keep a copy. A value that holds its interface
  values in a list, a map or a set (`Map[String, [Shape]]`, an object
  with a `[Shape]` field, a tuple with one) is lent in the same way and
  by the same accessors: `m.get(k)` and a map loop never copy the list,
  and `val xs = m.get(k)` is the same error. A `for` loop over what
  `get` lends (`for s in m.get(k)`, `for s in m.get(k).items`) and a
  `match` on it read the value in place until they end, and the table
  cannot change meanwhile: a `put`, `remove` or `clear` of it in the
  body is a panic. The key of a map or set lookup
  is lent for the call, whatever its type: `m.get(k)`, `m.get_or(k, d)`,
  `m.find(k)`, `m.has(k)`, `m.remove(k)`, `s.has(x)` and `s.remove(x)` read a key that
  is a binding, a parameter, a field or an element where it is and never
  copy it, and a key that is a fresh value is dropped when the call
  returns. Insertion takes ownership: the key and the value of `put`, the
  item of `add` and the default of `get_or` are stored, so one that comes
  from a binding is written `k.copy()`. A map's `get_or` and a mutex or
  read/write guard's `get` produce owned results. Write
  `m.get_or(k, d).copy()` or `g.get().copy()` to request that result.
  Removing an element with `pop` or `remove` from a list or `recv`
  from a channel moves it.
- A function or method receives a list argument by reference for the
  duration of the call; it may read it, and mutate it only through a `var`
  parameter. A pointer to one of its elements may only be passed to a call,
  which pins the list until it returns (section 6.4). A list
  passed to a `var` parameter cannot be passed again in the same call (the
  callee may move its elements while the other parameter refers to them);
  pass `xs.copy()` for the other one.
- A lambda may capture a list only when the lambda is passed directly as a
  call argument to a callee that only calls it (3.7); a lambda that is
  bound, returned or stored, or given to a callee that keeps it, cannot
  capture a list. A `spawn` body that captures a list must be awaited in the
  block that started it, by a later statement that always runs (no
  `return`, `break` or `continue` before it). `nocopy` values follow the
  same rules (6.7), and so does an interface value in a `val` binding or a
  parameter, or a value holding one, which any other capture would
  copy: the closure or the task borrows it, and no copy is made. A
  captured `var` is shared with the closure and is not copied.
- To share a list, use `shared [T]`; to share an interface value,
  `shared I`.

<!-- doctest-expect-error: E0328 -->
```iron
func main() {
    val a = [1, 2, 3]
    val b = a
}
```

<!-- doctest-expect-error: E0328 -->
```iron
interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int {
        return self.side * self.side
    }
}

func main() {
    val a: Shape = Square(2)
    val b = a
    println("{a.area()} {b.area()}")
}
```

With the copy written, and the other ways to give a value an owner:

```iron
interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int {
        return self.side * self.side
    }
}

func total(shapes: [Shape]) -> Int {
    var t = 0
    for s in shapes {
        t += s.area()
    }
    return t
}

func main() {
    val a: Shape = Square(2)
    val b = a.copy()
    val shapes: [Shape] = [a.copy(), b.copy(), Square(3)]
    println("{a.area()} {b.area()} {total(shapes)}")
}
```

An enum, a fixed array and a bounded vector keep what they hold by value,
so one that holds an interface value follows the same rule. `val d2 = d`
and `val p2 = pair` below would be `E0328`:

```iron
interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int {
        return self.side * self.side
    }
}

enum Drawing {
    One(Shape),
    Nothing,
}

func size(d: Drawing) -> Int {
    match d {
        Drawing.One(s) -> { return s.area() }
        Drawing.Nothing -> { return 0 }
    }
}

func main() {
    val d = Drawing.One(Square(2))
    val d2 = d.copy()
    val pair: [Shape; 2] = [Square(3), Square(4)]
    val p2 = pair.copy()
    var all: [Drawing] = [d.copy(), Drawing.Nothing]
    all.push(d2.take())
    println("{size(d)} {size(all[2])} {pair[0].area() + p2[1].area()}")
}
```

**A copy made to keep an argument.** A function that keeps what it is
lent writes the copy, and the caller need not think about it:

```iron
object Row {
    var id: Int
    var cells: [Float]
    init(id: Int, cells: [Float]) {
        self.id = id
        self.cells = cells.copy()
    }
}

object Table {
    var rows: [Row]
    init() {
        self.rows = []
    }
    func add(r: Row) {
        self.rows.push(r.copy())
    }
}

func main() {
    var t = Table()
    t.add(Row(1, [0.5, 1.5]))
    val r = Row(2, [2.5])
    t.add(r)
    println("{t.rows.len()} {t.rows[1].cells[0]}")
}
```

```output
2 2.5
```

Neither call above copies a row, and `Row`'s `init` does not copy the
cells either. In an optimized build (the default; not `--debug` and not
`--no-optimize`), when the argument is a temporary or a local of the
caller that is not used again, and the function does not read the
parameter after its last copy of it, the compiler gives the function the
argument itself instead of copying it and dropping the original. A
function that does not keep the parameter itself but passes it on, as it
is and for the last time, to a function that does
(`func wrap(r: Row) { self.add(r) }`) hands it on the same way, however
long the chain. This
never changes what a program does, so it is done only for values whose
copy and drop run no code of the program and can be seen by nothing
else: lists, strings, numbers, optionals and tuples of them, enums whose
payloads are of these kinds, objects
made of these with no `drop` block, no `copy` block and no method named
`copy`, and interface values whose objects are all of that kind. A value
that holds a `shared` or `weak` handle, a map or a set (the copy of one
is a new table, which may list its entries in another order), and a call
through an interface method or a function value, are copied as written.
It is a matter of cost only: a program is never wrong for writing the
copy, and `IRON_KEEP_MOVE_REPORT=2 ironc build` says for each copy of a
parameter whether it is made and why.

---

With the borrow checker on, a list changed while a call holds one of its
elements, or while a `for` loop over it runs, is a compile error where the
checker can see the change (`E0377`, section 6.9.7).
An operand that names a place is read where it is, and the same section
rejects a later operand of the same operation that changes the place.

#### 6.8.1 Moving a value: `take()`

`x.take()` moves the value out of `x` and gives it to whatever receives
the call's result: a field, a `shared` handle, a list, a map, a binding,
a return value. Nothing is copied and no `copy` block runs. The result is
a fresh value, so every place that rejects `x` with `E0328` or `E0286`
accepts `x.take()`. It exists on the types that are never copied
implicitly; on any other type it is `E0220`, since naming such a value
copies it.

| Type of `x` | What `take()` leaves | `x` afterwards |
|---|---|---|
| a list, a map, a set | the empty collection | usable; `x` is any mutable place (9.3, 9.10) |
| a task handle | an ended handle | consumed (7.1) |
| an interface value; an object or a tuple that is `nocopy` or holds a list, an interface value or a `nocopy` part; an enum, a fixed array or a bounded vector that holds an interface value or a `nocopy` part<!-- unreleased -->, or keeps a `nocopy` part in a list, a map or a set it owns<!-- /unreleased -->; an optional of one of these | nothing | moved: `x` is a local binding, and it cannot be used until it is assigned again |
| an optional of one of the types of the row above, where `x` is a field, an element of a list, a `var` parameter or a `var` global | `null` | usable: it holds `null` |

For the types of the third row `x` must be a local binding of the function,
declared with `val` or `var`. The move ends the binding: any later use is
`E0337` until the binding is assigned again (which needs a `var`). An
optional local is moved whole (`val t = o.take()` has the type of `o`) or,
where a `null` test narrowed it, as the value the test found. The check
runs in every build, with the borrow checker off, on or strict, and
follows every path:

- after an `if` or a `match` in which only some branches move the
  binding, it is moved "on some paths" and equally unusable;
- a `take()` in a loop of a binding declared outside the loop is an error
  at the `take()` itself, unless every path through the body assigns the
  binding again or leaves the loop;
- a deferred block runs when its block is left, so a binding it reads
  must not have been moved by then.

The value's `drop` runs exactly once, where its new owner ends: a binding
that was moved is not dropped at the end of its scope, and one that was
moved on some paths is dropped on the others.

```iron
interface Shape {
    readonly func area() -> Int
}

object Square impl Shape {
    val side: Int
    readonly func area() -> Int {
        return self.side * self.side
    }
}

object Canvas {
    var shapes: [Shape]
    var last: Shape?
    init() {
        self.shapes = []
        self.last = null
    }
}

func make(n: Int) -> Shape {
    return Square(n)
}

func main() {
    var canvas = Canvas()
    val a = make(2)
    canvas.shapes.push(a.take())
    var b = make(3)
    canvas.last = b.take()
    b = make(4)
    val handle = shared b.take()
    val found: Shape? = make(5)
    if found != null {
        canvas.shapes.push(found.take())
    }
    println("{canvas.shapes.len()} {canvas.last != null} {handle.area()}")
}
```

```output
2 true 16
```

**A place that can hold `null`.** A value kept in a field, in an element
of a list, in a `var` parameter or in a global cannot be moved as a local
binding is: the place goes on existing after the move. When its type is
optional, `take()` moves the value out and leaves `null` there. The place
must be one an assignment could write (`p.take()` is accepted exactly
where `p = null` is): a field of `self` in a method that is not `readonly`
or `pure`, a field or an element reached from a `var` binding or a `var`
parameter, a `var` global. The result has the type of the place, `T?`;
where a `null` test narrowed the place it is the value the test found, of
type `T`, and the narrowing ends at the `take()`, since the place then
holds `null`.

```iron
interface Order {
    readonly func id() -> Int
}

object Limit impl Order {
    val n: Int
    readonly func id() -> Int {
        return self.n
    }
}

object Desk {
    var pending: Order?
    var book: [Order]
    init() {
        self.pending = Limit(1)
        self.book = []
    }
    func file() {
        if self.pending != null {
            self.book.push(self.pending.take())
        }
    }
    func release() -> Order? {
        return self.pending.take()
    }
}

func claim(var slot: Order?, var into: [Order]) {
    if slot != null {
        into.push(slot.take())
    }
}

func main() {
    var desk = Desk()
    desk.file()
    println("{desk.book.len()} {desk.pending == null}")
    desk.pending = Limit(2)
    claim(desk.pending, desk.book)
    var slots: [Order?] = [Limit(3), null]
    val third = slots[0].take()
    println("{desk.book.len()} {desk.release() == null} {third != null} {slots[0] == null}")
}
```

```output
1 true
2 true true true
```

Every rule that applies to the assignment `p = null` applies to
`p.take()` in the same way, in every mode: the thread rule (6.9.8), a view
of a list inside the place (`E0370`), an element of the list a `for` loop
is running over (`E0377` in every build), an operand of the same operation
that is still being read (`E0377` with the borrow checker on). One thing differs when
the program runs without the borrow checker. An assignment to a place
whose value an operation is still reading keeps the old value alive until
the operation ends (6.8); a value that moved to a new owner cannot be kept
in that way, so such a `take()` stops the program with
`take() of a value that is in use`.

A `take()` that cannot be written is `E0338`:

- on a parameter that is not a `var` parameter of an optional type: a
  parameter is lent, the caller owns the value and drops it. Write
  `p.copy()`;
- on a field, an element or a global whose type is not optional: the
  object or the list would go on existing with a part that holds nothing.
  Declare the place as an optional and take from that, take the whole
  binding, move an element out with `pop()` or `remove()`, or write a
  copy;
- on an optional place that cannot be assigned where the `take()` is
  written: a field of a `val` binding or of a parameter that is not
  `var`, a field of `self` in a `readonly` or `pure` method, a `val`
  global;
- on a `Mutex`, an `RwLock`, a channel or another resource of the
  runtime, optional or not: it stays where it was made (a
  `FileHandle` is not one of them: it moves as any `nocopy` object
  does, though a program meets one only behind the `shared` handle that
  `FileHandle.open` gives, section 9.5.1);
- on a binding that views a value owned elsewhere: a `for` variable, a
  `match` payload, a binding narrowed by `is`, `self`, a part of
  a destructuring `val`;
- on a binding that a closure or a `spawn` body mentions, and, inside a
  closure, a `spawn` body, the body of a parallel loop or a deferred
  block, on a binding declared outside it. To give a closure a value of its own, move it into a `var`
  first (`var kept = x.take()`): a captured `var` lives as long as the
  closures that use it (3.7);
- on a binding whose address is taken anywhere in the function (a `*T`
  made from it or from a part of it);
- in an expression that has already read the binding
  (`width(b.name, eat(b.take()))`): every operand is read before the
  operation runs, and a read of a place is not a copy;
- inside a `for` loop that runs over the binding or over a part of it.

While a view of a list inside the binding is in use the move is `E0370`,
and in a `match` arm that reads the payload of a part of the binding it is
`E0377`, as an assignment of the binding would be.

### 6.9 Borrow checking

The borrow checker is <!-- unreleased -->a compile-time check, on by default,<!-- /unreleased --><!-- released: an optional compile-time check --> for the memory
mistakes the earlier sections catch while the program runs: a pointer used
after its storage is gone, a value used after `free`, a list changed while
it is iterated, data shared between threads without a lock. Where it is
turned on, such a mistake is a compile error instead of a panic.

It changes nothing about how a program runs. No syntax is added, there are
no lifetime annotations, and the run-time checks of sections 6.2 to 6.8
stay in every build. A program that is accepted with the checker on
behaves the same with it off: the same observable behaviour, in the same
order (section 7.5). A release build can ask to drop the checks
the checker has proven cannot fail (`elide_checks`, 6.9.16); no rule
allows that yet, so every check still runs.

The ownership rules of section 6.7 apply in every mode, including
`E0286` when a `shared` allocation would duplicate a `nocopy` object.

Field reflection (section 8.1) expands before borrow checking. Each
iteration has its own locals, and its deferred work runs before the next
iteration begins, including when the loop itself runs inside a deferred body.
A selected `comptime if` or `comptime match` arm also ends its locals and
runs its deferred work when control leaves the arm.

The check is per function. Every function of a program is analyzed on
every build, and the result is recorded as its *stamp* (6.9.2). Turning the
checker on for a function only decides whether a failure in it is reported
as an error.

#### 6.9.1 Turning it on
<!-- unreleased -->
The checker is on by default: with no flag and no `borrow_check` in
`iron.toml`, `iron` and `ironc` build, run, check and test in the mode
`on`, and the language server reports the same errors. A program is built
without it by asking for that: `--borrow-check=off` on the command line, or
`borrow_check = "off"` under `[package]`. Such a program still behaves
correctly or stops with a message: the run-time checks of sections 6.2 to
6.8 do not depend on the checker.
<!-- /unreleased -->

Strict reachability includes instance methods added to primitive types.

There are three switches, from the most to the least specific:

| Switch | Where | Effect |
|--------|-------|--------|
| `//iron:borrow` | above a function, a method or an object | failures in it are errors |
| `//iron:noborrow` | above a function, a method or an object | failures in it are not reported; the author vouches for it |
| `--borrow-check`<!-- unreleased -->, `--borrow-check=off`<!-- /unreleased -->, `--borrow-check=strict`, `--borrow-check=changed`, `--no-borrow-check` | the command line of `iron build`, `run`, `check` and `test` | the default for the package's own code, for this invocation |
| `borrow_check = "off" \| "on" \| "strict" \| "changed"` | `[package]` in `iron.toml` | the default for the package's own code |

The setting of one function is the first of these that applies: the hint on
the function, the hint on its object (section 1.2), the command line, the
manifest, and otherwise <!-- unreleased -->on. So a package can mark the exceptions
`//iron:noborrow`, or turn the checker off and mark new code
`//iron:borrow`.<!-- /unreleased --><!-- released: off. So a package can leave the checker off and
mark new code `//iron:borrow`, or turn it on and mark the exceptions
`//iron:noborrow`. --> Both hints on one declaration, and a `borrow_check`
value other than the four above, are errors (`E0373`).

<!-- unreleased -->
`--borrow-check=off` and `--no-borrow-check` differ in one thing. A few
mistakes the checker finds are errors of every build, whatever its mode;
`--no-borrow-check` waives those as well, `--borrow-check=off` does not. It
is for tools that run a rejected program to see what it does.
<!-- /unreleased -->

`"changed"` is `"on"` for the code that changed since a git revision and
`"off"` for the rest of the package: a declaration is changed when one of
its lines, from its first directive to the end of its body, differs from
the revision, or its file is one git does not track yet (a method also
when the header of the object it is written in changed). The revision is
`HEAD` (so the changes not committed yet), or the one `--borrow-base=REV`
gives to `iron build`, `iron check` or `iron test`; it is compared through
the merge base with `HEAD`, so in a branch `--borrow-base=origin/main`
checks everything the branch changed. Legacy code keeps building while
every new or edited function is held to the rules. Outside a git
repository, or with a revision git does not know, the build stops.

`"strict"` checks what `"on"` checks and adds one thing: a call that
leaves the package's strict code for code that is not verified is an error
too (`E0381`, 6.9.10).

The package default and the command line cover the package's own code
(`src/` and its tests). Vendored code (section 10.3) does not take them: a
vendored directory with its own `iron.toml` follows the `borrow_check`
written there, other vendored code is off, and hints apply in both. The
standard library is never affected.

<!-- unreleased -->
So a library and the program that vendors it may run in different modes.
A library is checked by default where it is developed, as its own package.
In the build of a program that vendors it, a mistake in the library is an
error only when the library's manifest has a `borrow_check` that says so:
the program's author cannot fix it there. In the other direction a program
is checked against what a library function does whatever mode the library
is in, because every function is analyzed on every build and calls are
judged by its summary (6.9.9). A program in the mode `strict` may not call
library code that is not verified (`E0381`).
<!-- /unreleased -->

```iron
object Buffer {
    val id: Int
}

//iron:borrow
func checked() -> Int {
    val buf = heap Buffer(7)
    val id = buf.id
    free buf
    return id
}

func main() {
    println("{checked()}")
}
```

```output
7
```

#### 6.9.2 Stamps and `--report-borrow`

Every function, method, `test` block and global initializer has one of
four stamps:

| Stamp | Meaning |
|-------|---------|
| `verified` | its body breaks none of the rules below |
| `vouched` | it is under `//iron:noborrow`: the author answers for it, the checker claims nothing |
| `unverified` | it breaks a rule, and the checker is not turned on for it |
| `foreign` | it has no Iron body: an `extern func`, a function of the runtime, or a function of a library stub that records no stamp. Nothing is claimed about it |

A function that breaks a rule where the checker is turned on does not get a
stamp: the program does not compile.

A function the checker could not finish analyzing is `unverified` too, and
so is every function that calls it: a loop that needs more passes than the
checker allows is the one case in practice. Recursive summaries are revisited
until their facts stop growing. That is not an error under
`on`, since nothing was found; the report says "the analysis did not
finish", and `strict` reports a call that reaches it (6.9.10). A function of a library used through
its stub has the stamp the library's own build gave it (6.9.11).

`verified` is a statement about the function's own body. What it calls is
taken at its summary (6.9.9), and a `vouched` or `foreign` callee is
trusted. A verified function is *fully verified* when nothing it can reach
through calls is unverified either (6.9.10).

The package borrow setting and command-line override apply to both test blocks
and standalone `test_*.iron` programs run by `iron test`.

`iron check --report-borrow` prints, on standard output, one line for each
function of the package and of its vendored code: its stamp, its name and
location, and `[on]` or `[strict]` when a failure in it would be an error.
Under a function follow, each on a line of its own, where they apply: the
first failure of an `unverified` function, the summary when it is not the
default, and, for a verified function that is not fully verified, the
shortest chain of calls to a function that is not verified with that
function's first failure, and for a vouched function the reason of its
`//iron:noborrow` (`vouch: <reason>`, marked `(new)` when it was written
since the base revision of 6.9.1, and followed by `not needed` when the
checker finds nothing in the function, 6.9.18). When several `var` parameters carry expired loans
at return, their declaration order determines which is reported first. Then come the totals for the package, the
vendored code and the part of the standard library the program uses, how
many of the verified functions of each are fully verified, and the foreign
boundary: how many functions of the runtime (built-in functions such as
`println` included) and how many `extern` functions the package's own code
can reach.

```text
foreign     getpid      src/main.iron:1
verified    Slot.init   src/main.iron:9
verified    Slot.set    src/main.iron:12
            summary: writes(self), x>self, replaces(x>self)
unverified  read_pid    src/main.iron:17
            E0374 at line 18: direct call to the extern function `getpid` in a function that is borrow-checked
vouched     process_id  src/main.iron:22
            vouch: no reason given
verified    report      src/main.iron:26
            not fully verified: reaches read_pid (E0374 at src/main.iron:18)
verified    main        src/main.iron:30
            not fully verified: reaches report -> read_pid (E0374 at src/main.iron:18)
package: 4 verified, 1 vouched, 1 unverified, 1 foreign
standard library: 7 verified, 2 vouched, 0 unverified, 81 foreign
package: 2 of 4 verified functions are fully verified
standard library: 7 of 7 verified functions are fully verified
foreign boundary: the package reaches 1 runtime functions and 1 extern functions
elision: 0 of 7 rules eligible to drop run-time checks (elide_checks)
  B1 not eligible  a loan does not outlive its origin: open gaps (#1110): ...
  ...
  B7 not eligible  threads: open gaps (#1110): ...
```

In a package each location is printed with the full path of its file; the
examples of this section shorten it.

The functions of a library used through its stub are counted on a line of
their own, `libraries:`, with the stamps the stub states; those the
library did not verify are listed too, marked `[library]`. The `elision:`
lines are the table of 6.9.16: for each rule, whether a release build may
drop the run-time checks it stands for, and if not, why. In a package
that stores its borrow results (section 10.4; a small package stores none),
the report ends with how many functions were analyzed and how many were
loaded from the stored results (`cache: 80 analyzed, 0 loaded`).

`--report-borrow=json` prints every function, the standard library's
included, as JSON in a stable order, each with its `stamp`, its
`enforcement`, its `summary` in the syntax of the hint (`none` for the
default), the first failure, if any, `fully_verified`,
`unverified_path` where there is one, `foreign`, the names of the
functions without an Iron body it calls itself, and for a vouched function
`vouch`, with its `reason` (`null` for none), whether it is `needed` and
whether it is `new`; the totals and the two
counts follow as `totals`, `fully_verified` and `foreign_boundary`, then
`elision`, the table of 6.9.16 (`rules`, each with `rule`, `title`,
`eligible` and `blocked`, and `checks`, each with `check`, `rules` and
`eligible`). In `foreign_boundary`,
`functions` names each function of the boundary with its `kind`
(`runtime` or `extern`). A function of the boundary that takes or returns
a pointer, a view or a function and has no declared summary (an
`extern func` never has one) is marked
`"summary": "assumed"`: the checker takes it to keep nothing of what it is
given (6.9.9), which nothing checks. They are counted as `assumed`, and
the text report adds a line with that count when there are any. This is how a package
that has the checker off finds what would have to change before turning it
on.

<!-- unreleased -->
**The entry point.** The counts above are those of the whole package: they
start from every function in it. The part headed `entry point main` starts
from `main` and says what a run of the program can reach that the checker
takes on trust or did not verify, with one call path to each, a shortest
one, and the line of each call:

<!-- doctest-skip: Declares a function a C adapter defines. tests/integration/borrow_entry_test.py checks this program. -->
```iron
extern func c_fill(p: *Int)

//iron:noborrow
func bridge() {
    val x = 7
    c_fill(x)
}

func main() {
    bridge()
}
```

```text
entry point main: reaches 2 functions the checker takes on trust or did not verify
  vouched       bridge  example.iron:4
    main -> bridge (vouched) at example.iron:10
  assumed       c_fill  example.iron:1
    main -> bridge (vouched) at example.iron:10 -> c_fill (assumed) at example.iron:6
```

With an empty `main` it reaches none, while the totals and the foreign
boundary of the package stay the same. `--borrow-entry=NAME`, beside
`--report-borrow`, starts from another function, a method (`Slot.set`) or a
`test` block (`test "name"`); without it, a program that has no `main`, such
as a library, has no such part.

What counts as reached:

- every call, and the `drop`, `copy`, `hash` and `equals` the compiler calls;
- through an interface, the method of every type that implements it;
- a function whose value is taken in reached code, whoever calls it later: a
  list's `map` or a C library may, and no call in the program shows it. A
  function that only unreached code takes is not reached;
- the initializers of all globals, which run before `main`. A function only
  they reach is marked `before it`.

A call through a function value or an interface is listed as `unresolved`,
with the functions it may call as far as the reached code shows them. All of
them are followed. A function value that C code or a library made is not among
them, and when there is none the report says so. The initializers of a used
library's globals are listed there too: its stub does not say what they
reach.

In the JSON this part is `entry` (`null` where there is none): `name`,
`file`, `line`, `stamp` and `fully_verified` of the function; `reached`, the
number of functions reached by origin; `assumptions`; and `unresolved`, each
with its `kind` (`function_value`, `interface` or `library_initializers`),
the function it is `in`, its place and its `candidates`. An assumption has its
`name`, `kind`, `group`, `file`, `line`, `stamp`, `origin` and `summary`, a
`reason` when it fails a rule, `vouch` for a vouched function, `from`
(`entry` or `initializer`) and `path`: the functions from the entry point to
it, each after the first with its `call` (`file`, `line`, `column`, and
`via`: `call`, `interface`, `value` or `inserted`). The standard library's
functions are there too; the text form counts them on one line. The
assumptions are sorted by name.

`origin`, which every entry of `functions` has as well, says where what is
known of a function comes from:

| `origin` | In the text | Meaning |
|---|---|---|
| `inferred` | (not listed) | the checker analyzed its body, and the body breaks no rule |
| `failed_rule` | `unverified` | the checker analyzed its body, and it breaks a rule |
| `incomplete_analysis` | `not finished` | the analysis did not finish: nothing is proved |
| `generated_contract` | `library` | the stamp and the summary a library's own build wrote into its stub |
| `trusted_declaration` | `vouched`, `declared` | a declaration stands for it: `//iron:noborrow`, a summary the standard library declares, or a signature of plain values only |
| `missing_summary` | `assumed` | it has no Iron body and no summary, and a value it takes or returns can hold a pointer, a handle, a list or a function: the default summary stands for it, and nothing checks that |

`missing_summary` is wider than the `"summary": "assumed"` of
`foreign_boundary`, which looks for a pointer, a view or a function in the
signature itself.

What the rules themselves are known to miss belongs to no function. It is
under `rule_limits`: each rule with known gaps, with its `rule`, `title` and
`limit`. Neither it nor `entry` changes what the checker reports or which
run-time checks a build may drop (6.9.16).

The report is the same for the same sources, so CI can keep a list and fail
when the entry point reaches something new, also when no total changed:

```sh
iron check --report-borrow=json |
    jq -r '.entry.assumptions[] | "\(.origin) \(.name): \(.summary)"' > reached.txt
diff trusted.txt reached.txt
```

The JSON has `"version": 2` since `entry`, `origin` and `rule_limits` were
added; every key of version 1 is there as it was.
<!-- /unreleased -->

#### 6.9.3 Raw memory stays in vouched functions

An object field or enum payload can carry raw memory through a parameter
even when the function only reads a scalar sibling. A vouched object may
encapsulate a private raw field. Reading that field still requires a vouched
function.

A borrow-checked function may not obtain an unchecked pointer: a parameter,
a result, a field or an element whose type holds `*unchecked T`, or a call that yields one such as `Box.unwrap()`, `Ptr.of(x)`
or `Ptr.cast[T](raw)` (section 6.5). It may not call an `extern func`
(section 5.8) or use one as a value either (`E0374`). The checker cannot
follow such memory. Reading or writing through an unchecked pointer belongs in
a function marked `//iron:noborrow`.

<!-- doctest-expect-error: E0374 -->
```iron
extern func getpid() -> Int32

//iron:borrow
func main() {
    println("{getpid()}")
}
```

The code belongs in a function marked `//iron:noborrow`, which
borrow-checked functions may call. That function is the boundary: it takes
and returns ordinary values, and its author answers for what happens
inside.

```iron
extern func getpid() -> Int32

//iron:noborrow
func process_id() -> Int {
    return Int(getpid())
}

//iron:borrow
func main() {
    println("{process_id() > 0}")
}
```

```output
true
```

With raw memory out of the way, the only uninitialized storage a checked
function could read is a `var` without a value, which is `E0314` on every
build (section 4.2).

#### 6.9.4 A freed binding is not used again

Reading the length of a local list preserves the consumed state of its
elements. Task bodies are checked independently. A loop with a known
single iteration carries its final state to the code after the loop.
A Boolean literal under `not` also has a known value. For example,
`while not true` cannot consume a binding, and `(not false) or f()`
cannot invoke the callback.

A local binding that was freed, by `free x` or by `defer free x` when its
block ends (section 6.2), is not read, written, passed, captured or freed a
second time until it is assigned a new value (`E0375`). This holds on every
path: a binding freed in one branch of an `if`, or in a loop body, counts
as freed after it, and the message then says it *may* have been freed.
The same rule applies when a stub declares `consumes(a)`, such as a
raylib resource’s `unload()` method (9.13).

<!-- doctest-expect-error: E0375 -->
```iron
object Buffer {
    val id: Int
}

//iron:borrow
func main() {
    val buf = heap Buffer(99)
    free buf
    println("{buf.id}")
}
```

```iron
object Buffer {
    val id: Int
}

//iron:borrow
func main() {
    var buf = heap Buffer(1)
    println("{buf.id}")
    free buf
    buf = heap Buffer(2)
    println("{buf.id}")
    free buf
}
```

```output
1
2
```

Diagnostics for implicit copies identify the source expression. For a
nocopy value, `E0286` names the type and the operation that needs a second
owner. For a list, `E0328` explains how to copy it, transfer its contents
from a mutable place, or share ownership through `shared`.

The same rule covers the other ways a binding is used up:

- A heap value read by a `spawn` body is freed only after that task was
  awaited on every path, and a value a closure captures is freed only when
  the closure cannot run afterwards. A lambda written as an argument runs
  during the call, unless the callee keeps it: in a global, in its
  receiver or in another argument, or in what it returns (its summary says
  which, 6.9.9). What the lambda uses is then freed only once the value
  that keeps the lambda is no longer used.
- A task handle is consumed by `await h` and by `h.take()`: any later use
  of `h` is `E0375`. The same holds for a handle in a field (`await
  last.handle`) and for one in an element of a list whose index is an
  integer literal, a local binding, a field of a local value (`pick.at`),
  or `+`, `-` and `*` of those (`await jobs[0]`, `await jobs[i + 1]`,
  `await jobs[pick.at]`): the same index written the same way names the
  same element until a binding it mentions is assigned, or, for a field,
  until a field of that local is written or a call names the local. A field
  of a local that a closure mentions or whose address is taken is not
  followed. A second `await` or
  `take()` stays `E0325`, which points to an earlier await or move on every build (section 7.1)
  and distinguishes fields and list elements as described there. A binding
  that shadows a list or its index has its own await history. Calling a
  user-defined method, including `len()`, can reorder a caller-owned list.
  A deferred await uses the index at block exit, including when a return,
  break or continue exits the block. Passing an integer index by value
  preserves its position. A `var` parameter can change the index,
  including from a closure.
  A call consumes a handle too, when the function awaits or takes one in
  what it is given on every one of its paths: in a field of a parameter or
  of its receiver (`h.job`, `self.jobs[1]`), or in an element whose index
  is a literal or one of its value parameters (`jobs[index]`), itself or
  through a function it calls. `get(jobs, 0)` then consumes the caller's
  `jobs[0]` as an `await` or a `take()` written there would. A function
  that gives the place a new task afterwards, or that ends the handle only
  on some of its paths, leaves the caller's place usable.
- A `Box` is null after `b.free()`, so testing it or freeing it again is
  allowed. Only `b.unwrap()` after the `free()` is reported, whether the
  `Box` is a local, a global or a field.

`leak x` frees nothing, and `take()` on a list, a map or a set leaves it
empty and usable, so neither uses the binding up. With borrow checking on
or strict, reading an element of a local list after `take()` or `clear()`
can produce warning `W0619`. The warning points to an operation that emptied
the list. It applies to indexing, `get`, `get_unchecked`, `pop` and `remove`
when the list is known to be empty on every path to the read. After a
`take()`, read from the returned list or refill the original first.

#### 6.9.5 A pointer does not outlive what it points to

Restoring an arena through a helper ends loans known to have been
allocated after the supplied save point. A save taken inside the helper
preserves allocations already present on entry.

A pointer borrows from the storage it points to, and so does any value
that holds one: an object with a pointer field, a list of pointers, an enum
payload, a closure that uses one. Such a value is not used after that
storage is gone (`E0376`):

- after the block of a local it points to has ended;
- after `free x` of a heap value it points into;
- for a value allocated in an arena (section 6.6), and for pointers to it,
  after `a.reset()`, after `a.restore(point)` to a save point taken before
  the value was allocated, and after the block of the arena;
- for a pointer to an element of a growable list, or into one (section
  6.4), after the call it was passed to has returned;
- for a pointer into a `shared` object, after the last local handle to the object
  was replaced or went out of scope (below).

A value returned from a function may not borrow from a local of that
function, also when a deferred `free` releases what it points to. A `var`
parameter may not hold a pointer to a local when the function returns,
since its final value is the caller's. And a value whose type has a `drop`
block, or a list of such values, may not be destroyed after a local it
points to: declare that local first.

<!-- unreleased -->
A task that reads through a pointer, or a value allocated in an arena, may do
so at any time until it is awaited. What the pointer points into is freed,
reset, replaced or left behind after the `await`, and the error is reported
where the storage ends. A message on a channel that says the task has read the
value does not count: the `await` does. `take()` moves what the task uses to
the new handle.

<!-- doctest-expect-error: E0376 -->
```iron
object World {
    val seed: Int
}

//iron:borrow
func main() {
    val world = heap World(42)
    val p: *World = world
    val t = spawn("report") { println("{p.seed}") }
    free world                  -- E0376: the task may read `p` after this
    await t
}
```

<!-- /unreleased -->

<!-- unreleased -->
A closure copies a `val` it uses and shares a `var`, so what it reads of a
`var` is what the `var` holds when the closure runs. A call of the closure
after `p = world` and `free world` is `E0376`, also when the closure was
written while `p` pointed to something else, and a call after `p` was given
a pointer to storage that is still there is not. The same is asked where
the closure is given to a function that can call it, is returned, or is
kept in a place that outlives the function, and again when the function
returns.
<!-- /unreleased -->

<!-- unreleased -->
A `return` computes its value first; then the `defer` blocks of the blocks
it leaves run, and the locals are dropped. A returned pointer into storage
that one of them ends, or into an interface value that one of them replaces,
is `E0376` at the `return`. The initializer of a global is held to the rules
of this section as the body of a function is, and a pointer to an element of
a growable list may not be left in the global (`E0376`).
<!-- /unreleased -->

<!-- unreleased -->
A condition that is tested twice selects the same paths both times when
nothing can change its value in between: a comparison or a `Bool` made of
literals, local `val`s, parameters that are not `var` and loop variables. A
value that takes a borrow under `if first` may be read under `if not first`
after the storage is gone, and an object that is released under `if first`
may be used and released under `if not first`. Whether such a binding is null
counts too. The second test may be written another way: `x == y` and `x != y`
are opposites, and so are `x < y` and `x >= y` between integers. Between
floats `x < y` and `x >= y` are not, since both are false for a NaN. A
local `var` counts while it is not assigned between the tests, if the function
only assigns it and reads it: does not give it to a function, a method or a
closure. A condition over a field or a call says nothing about its next test.

```iron
object Item {
    val value: Int
}
object Slot {
    val item: *Item
}

//iron:borrow
func show(first: Bool) {
    val kept = Item(2)
    var slot = Slot(kept)
    if true {
        val inner = Item(1)
        if first {
            slot = Slot(inner)
        }
    }
    if not first {
        println("{slot.item.value}")
    }
}

func main() {
    show(false)
    show(true)
}
```

```output
2
```
<!-- /unreleased -->

A save point belongs to the arena that took it: `b.restore(m)` with `m`
taken from another arena is `E0376` when both arenas are locals declared
with `Arena(...)`.

<!-- doctest-expect-error: E0376 -->
```iron
object Item {
    val value: Int
}

//iron:borrow
func main() {
    var pointer: ?*Item = null
    {
        val inner = Item(5)
        pointer = inner
    }
    if pointer != null {
        println("{pointer.value}")
    }
}
```

The fix is the one the run-time check of section 6.4 asks for: what is
pointed to must live at least as long as the pointer.

```iron
object Item {
    val value: Int
}

//iron:borrow
func main() {
    val item = Item(5)
    var pointer: ?*Item = null
    pointer = item
    if pointer != null {
        println("{pointer.value}")
    }
}
```

```output
5
```

An object counts as one holder: reading a field that cannot hold a pointer
(`slot.count`) is not a use of what the object borrows. A parameter's
storage never ends inside the function it is passed to.

A `var` that a closure captures lives in a cell, which lasts as long as a
closure that shares it, so its block ending does not end it. When no such
closure is returned, stored, or passed to a callee that keeps it, every
closure that shares the cell is a local of the `var`'s block or a lambda
that ends with its call, so the cell ends with that block: a pointer to
the `var` may not be used after the block, left in storage of the caller
or returned. A `val` is captured by value. It stays
an ordinary local, and `x` inside the lambda is the address of the
lambda's own copy, which is gone when the lambda returns: it may not be
stored where it outlives that.

A lambda written as an argument runs while the callee does. So does a
lambda held by a `val` when the `val` is called or passed, and one held by
a `var` that is never assigned again and only ever called. If it resets
or restores an arena, what lived in the arena is gone for the rest of the
callee:

- a value that is the receiver of the call, or is passed to a `var`
  parameter, is in use for the whole call, so the reset is reported;
- a pointer argument is reported when the callee may use that parameter
  after it called the function it was given. This is read off the callee's
  body: a use that comes after the call in a block around it, or anywhere
  in a loop around it.

<!-- doctest-expect-error: E0376 -->
```iron
object P {
    var hp: Int
    init(hp: Int) {
        self.hp = hp
    }
}

func read_twice(p: *P, f: func() -> Void) -> Int {
    val before = p.hp
    f()
    return before + p.hp
}

//iron:borrow
func main() {
    val a = Arena(4096)
    val h = heap(in: a) P(3)
    println("{read_twice(h, func() { a.reset() })}")
}
```

A call is checked against the callee's summary (6.9.9), never against its
body. Here `Slot.set` keeps its argument in the receiver, so after the call
`slot` borrows from `inner`:

<!-- doctest-expect-error: E0376 -->
```iron
object P {
    val hp: Int
}

object Slot {
    var p: ?*P
    init() {
        self.p = null
    }
    func set(x: *P) {
        self.p = x
    }
}

//iron:borrow
func main() {
    var slot = Slot()
    {
        val inner = P(8)
        slot.set(inner)
    }
    val q = slot.p
    if q != null {
        println("{q.hp}")
    }
}
```

The message names the callee and the line of it that makes it so
(`` `Slot.set` keeps `x` in `self`, slot.iron:11 ``). In the same way the
result of `wrap(local)` borrows from `local` when `wrap` may return what it
is given, and a function that resets the arena it is handed ends what was
allocated in it. A function value that is a parameter is taken only to use
what it is given; any other function value that is called (one read from a
field, say) is assumed to return or keep it.

What a call stores is added to what the destination held: after
`pair.set_b(inner)` and `pair.set_a(outer)` the pair still borrows from
`inner`. A setter that provably replaces everything its receiver held is
the exception, and a local it is called on borrows from the new argument
alone, as after an assignment: `slot.set(inner)` then `slot.set(outer)`
leaves `slot` borrowing from `outer` only. The compiler finds this for a
method that ends, on every path, by assigning a parameter to the only field
of its object that can hold a pointer, without reading that field or using
`self` as a whole before (`replaces(x>self)`, section 6.9.9). A setter of
any other shape, or one called through a pointer or a `shared` handle, adds.

Storage of the caller outlives every local of the function, so a value
that borrows from a local may not be left there either (`E0376`): in what a
pointer parameter points to, or in `self`, whether the function stores it
itself (`h.p = x` with `var h: Hub` a parameter and `x` a local) or
calls a function that does. What a function does with a pointer it
received as a parameter is its caller's to answer for.

**Narrowed variables.** When a direct setter stores the address of a
narrowed, changeable `var` in a field of a caller's local, the pointer
expires on return. A later field or method access through that pointer
is `E0376`, including through a local `val` copied from the field. To
keep a pointer past the call, bind the narrowed value to a stable `val`
first. Passing the local to a direct setter to replace the pointer field
only writes the field.

**List elements.** The address of an element of a growable list is lent to
one call (section 6.4). What that call leaves behind is stale as soon as it
returns, so it is reported where it is next used: a value the callee kept
the pointer in (`keep(hub, xs[0])`, then a read of `hub`), the call's own
result (`val q = xs[0].handle()` where `handle` returns `self.x`), and a
result passed straight on to another call (`show(pass(xs[0]))`)<!-- unreleased -->, or used
in any other way where the call is written, whether the result is the
pointer or a value that holds it (`show(mk(xs[0]).p)`, `mk(xs[0]).total()`,
`pass(xs[0]).n + 1`, `return pass(xs[0])`). A part of such a result that
can hold no pointer, read by value (`mk(xs[0]).count`), is not a use of
the pointer, and neither is a call written as a statement<!-- /unreleased -->. Keeping
such a pointer in storage of the caller, in a global or in a `shared` object
is reported where it is stored. A function that does so in storage it was
given says so in its summary (`stale(a)`, 6.9.9), so that a caller that is
checked is told even when the function is not: the argument is reported
where it is next used after the call, unless nothing read there can hold
the pointer. An unchecked pointer is not followed here.

**`shared` objects.** A pointer into a `shared` object is good while some handle
keeps the object alive. The checker follows the object when it can tell
that one local holds the only handle: the local is built in place from a
new `shared` object (`var h = H(shared P(3))`), its type has that one handle field
and nothing else that can hold a handle, the object cannot hold one either,
and the function only ever reaches the handle to read or write inside the
object, to call a method of the object, or to assign the field. Then
assigning the field (`h.r = shared P(9)`), or the end of the local's block,
frees the object, and whatever points into it is not used afterwards. A
call that is given `h` keeps this knowledge when it has nowhere to put a
second handle (it reads and writes no global, starts no task, and neither
its result nor its other arguments can hold one); if it may assign the
field, what points into the object is stale after the call, and an argument
of that same call that points into the object is reported at the call,
unless the callee itself first copies the handle into a `val` of its body
that lasts to the end of the function (`val keep = h.r`): the object then
lives as long as the call. Any
other use of the handle (`val other = h.r`, passing `h`, a closure that
mentions it) means another handle may exist, and the object is not
followed.

When the handles are themselves locals, the checker follows copies such as
`val b = a` and assignments such as `b = a`. A pointer into an object
created by `shared` stays valid while any of these handles still holds it.
Replacing the last handle or leaving its scope releases the object. A call
can borrow a handle for its duration when the checker can establish that
the callee keeps no copy. Storing a handle in a field, container, global
or closure, returning it, or passing it to a callee that may keep it ends
this tracking. A handle received as a parameter may have another holder
in the caller. A closure written as an argument of a function that calls
it and keeps it nowhere (its summary says `calls`, and neither `escapes`
nor a store, 6.9.9) is not such a store: it runs during that call and
never again, so a handle it assigns is released there, on the paths where
the function calls it.

A release on some paths only is a release: what points into the object
may then be used after it, and such a use is `E0376` ("may be used
after"). The checker remembers the condition the release was under when
nothing can change its value before it is tested again: literals and plain
values held by a `val`, by a parameter that is not `var` or by a loop
variable, combined by `not`, `-`, comparisons, arithmetic, `and` and `or`.
Where the same condition is known not to hold, the pointer is not stale:

```iron
object P {
    val hp: Int
}

object Ref {
    val p: *P
}

object Owner {
    val p: P
}

func pick(replace: Bool) -> Int {
    var a = shared Owner(P(3))
    val r = Ref(a.p)
    if replace {
        a = shared Owner(P(4))
    }
    if replace {
        return a.p.hp
    }
    return r.p.hp
}

func main() {
    println("{pick(true)} {pick(false)}")
}
```

A condition that calls a function, reads a field or a `var`, or is
written differently the second time is not recognized as the same.

<!-- doctest-expect-error: E0376 -->
```iron
object P {
    val hp: Int
}

object Hub {
    var p: ?*P
    init() {
        self.p = null
    }
}

//iron:borrow
func fill_hub(var h: Hub) {
    val x = P(1)
    h.p = x
}

func main() {
    var hub = Hub()
    fill_hub(hub)
}
```

#### 6.9.6 A long-lived place holds no pointer to a local

Reading a field carries the origins known for that field. Replacing its
value ends its previous borrow. Removing an element from a list can return
a pointer that still borrows its original storage.

Some places the checker cannot follow at all, because anything may read
them at any later time: a global, and a `shared` object, reached through any
handle or just being built. Such a place may not be given a value that
borrows from a local (`E0378`): by assignment to it or to a field of it, by
`push` to a list in it (`all.push(x)`), by building the object (`shared
Ref(x)`), or by a call to a function whose summary says it keeps its
argument there (`escapes`, 6.9.9); the message then names the function and
the line that stores it. A closure that holds such a pointer counts as the
pointer does.

<!-- doctest-expect-error: E0378 -->
```iron
object P {
    val hp: Int
}

var saved: ?*P = null

//iron:borrow
func remember() {
    val x = P(1)
    saved = x
}

func main() {
    remember()
}
```

A long-lived place may hold pointers to globals, values and `shared` handles,
and a pointer read back out of one is used freely:

```iron
object P {
    val hp: Int
}

var origin: P = P(4)
var saved: ?*P = null

//iron:borrow
func remember() {
    saved = origin
}

func main() {
    remember()
    val back = saved
    if back != null {
        println("{back.hp}")
    }
}
```

```output
4
```

Two stores that look like this one belong to other rules, and each is
reported once, by the rule that knows more about it. A view kept in such a
place is `E0369` on every build, with the checker on or off. A pointer to
a local that goes to another thread, sent on a channel or captured by a
task that is not awaited, is `E0379` (6.9.8): the place it is kept in is
the other thread. This holds also when the channel is itself a global, or
outlives the local: the send is reported once, as `E0379`.

#### 6.9.7 A list is not changed while it is borrowed

A growable list is not added to, removed from or replaced while its
elements are borrowed (`E0377`): while a `for` loop over it runs (section
4.6), and while a call holds a pointer to one of its elements (`f(xs[i])`,
an element passed to a `*T` or `var` parameter, a method called on an
element; section 6.8). `push`, `pop`, `insert`, `remove`, `clear` and
`take` change a list in this sense, and so does assigning to it or to the
object that owns it. Writing an element (`xs[i] = v`) does not change the
list, and a call that holds a pointer to an element sees the new value.
The variable of a `for` loop does not: see "An element is not replaced
under the loop that reads it" below.

<!-- unreleased -->
A change made by a method called through an interface counts while a call
holds a pointer to an element, whether that method is given the element or
runs while another function has it. What counts is what any type of the
program that implements the interface does: `job.take(xs[0])` is `E0377`
when one implementation of `take` adds to `xs`. For a `for` loop over a
growable list such a change of the list is left to the run-time check of the
loop, also when the variable of the loop is what the method is given.
<!-- /unreleased -->

<!-- unreleased -->
A method called through a `shared` handle that lies in an element
(`slots[i].h.peek(f)`, `handles[i].peek(f)`) does not borrow the element.
Its receiver is the object behind the handle, which lies in no list, and
the call keeps the handle until the method returns. The list may grow, or
lose the element, while the method runs:

```iron
object Quote {
    var price: Int
    init(price: Int) { self.price = price }
    readonly func after(f: func() -> Void) -> Int {
        f()
        return self.price
    }
}

func main() {
    var quotes: [shared Quote] = [shared Quote(10), shared Quote(20)]
    println("{quotes[1].after(func() { quotes.clear() })}")   -- 20
}
```

The element is borrowed as before when

- the method may change its receiver (it is not `readonly` or `pure`);
- the object holds a `nocopy` value or a lock, also in a list of its own;
- the receiver is a part of the object (`slots[i].h.part.peek(f)`), or a
  value in the element (`slots[i].part.peek(f)`);
- an argument may lie in an element as well. A number, a `Bool`, a `String`,
  a function, and a variable or a field of one do not. A parameter may;
- the call returns a view or a pointer.
<!-- /unreleased -->

A view of a list also borrows its source until its last use in execution
order. This is checked on every build (`E0370`, section 2.3.1).

A direct change in a loop over a list named by a plain binding is `E0346`
on every build. The checker adds the cases that error does not see: a list
named by a field path, a change made in a lambda written as an argument of
a call in the loop body or of the call that holds the element (when the
callee may call that parameter before it returns, whatever else it does
with it; a function of a library says so in its stub), and a change made by
a function that is called. Code the compiler runs for a value counts as
called where it runs: the `init` of a value made in the loop, and the `copy`
and `drop` blocks of a value that is copied, replaced or ends there (section
6.7). A value that is only read, indexed, called a method on or lent to a
function is neither copied nor ended. A function that runs the function it is
given inside its own `for` loop over a global list holds that list while the
given function runs, as it holds a list it is given or a field of its
receiver.<!-- unreleased --> That is so when the receiver or the argument
is a `shared` handle too: the call names the list as the caller does
(`h.each(func() { h.items.clear() })` is `E0377`), unless the handle may be
pointed to another object before the call returns, by the callee or by a
function the call gives it. A function that is given the list, or a handle
that leads to it, by the callee inside such a loop is held to what it does
to its own parameter: `each(xs, clear_it)` is `E0377` when `each` calls
`f(xs)` in a loop over `xs` and `clear_it` empties the list it is given,
and is accepted when `each` gives it another list there.<!-- /unreleased -->

A function value that the code can see is the function it holds. A `val`
of the function bound to a named function, to a lambda, to a parameter or
to another such `val` is bound once, so calling it calls that function,
and giving it to a callee gives that function: `val f = wipe`, then `f()`
or `apply(f)` in a loop over the list `wipe` replaces, is rejected as the
call `wipe()` is, and a callee that runs `val g = f`, then `g(it)`, runs
its parameter `f`. A function given by name to a callee that calls it
counts for the function that gives it as a call of it.<!-- unreleased --> A lambda that is
called where it is written (`func() { wipe() }()`) runs there, as a `val`
bound to it and called by name does. Under a `for` loop, a function value
that has no one function is held to each function the code shows it may be:
what a `var` of the function was given, what a field or an element of a
local `val` was built with, what the initializer of a global `val` holds,
and what the `return`s of the function that made it give. `each(hook)` is
`E0377` when `hook` is a global `val` bound to `wipe`, and so is
`each(pick())` when `pick` returns it. Only a change of the list itself
counts there, which stops the program when it runs; an element that is given
another value does not.<!-- /unreleased --> Any other function
value is not followed here (6.9.12).

A `val` that copies a handle is a second name of the object the handle
names: after `val k = h`, a loop over `k.items` whose body changes
`h.items` is rejected as a loop over `h.items` is, and so is a call that
gives `k` to a function which loops over the list behind its parameter and
changes it through `h`. This holds for a copy of a local `val`, of a
parameter that is never assigned and of a global `val`. A local copy of a
global `var` names the global's object until the global is assigned: it is
a second name when no statement after the copy in its block may assign the
global (itself, through a function it calls or a function value it runs),
none of them awaits a task, and no lambda, task or `defer` mentions the
copy. Otherwise the copy is a name of its own (6.9.12).

<!-- unreleased -->
Also when one of them does, the copy is a second name up to the first
assignment of the global that may run after the copy, and a name of its own
only after it:

```iron
object Book {
    var items: [Int]
    init() { self.items = [1, 2] }
}

var book: shared Book = shared Book()

func main() {
    val old = book
    book = shared Book()
    for x in old.items {
        book.items = []       // another object: accepted
        println("{x}")
    }
}
```

With the assignment of `book` after the loop, the change in the loop is
rejected: `old` and `book` are one object there. A lambda that is called or
given to a function which runs it counts where it runs.
<!-- /unreleased -->

<!-- unreleased -->
A checked pointer is another name of what it points to. A loop over a list
behind a pointer holds the list of the object the pointer was made from, also
when a function or a method of an interface value returned it:

```iron
object Cell {
    val marks: [Int]
}

object Bag {
    var k: Cell
    var n: Int
    init() {
        self.k = Cell([1, 2])
        self.n = 0
    }
    func cell() -> *Cell { return self.k }
    func count() { self.n += 1 }
}

func main() {
    var b = Bag()
    for m in b.cell().marks {
        b.count()                // another field: accepted
        println("{m}")
    }
}
```

With `b.k = Cell([3])` in the loop, written there or in a method the loop
calls, the program is `E0377`.
<!-- /unreleased -->

<!-- unreleased -->
Two elements of one list are told apart by constant indices. A loop over
`books[0]` whose body changes `books[1]` is accepted:

```iron
func main() {
    var books: [[Int]] = [[1, 2], [3, 4]]
    for x in books[0] {
        books[1].push(x)
    }
    println("{books[1].len()}")   -- 4
}
```

An index is constant when it is a whole number, or a `val` bound to one.
The two are elements that stay apart only while nothing moves the elements
of `books`, so the loop must show that:

- the change is a statement of the body of the loop itself, not of a
  function or a closure it runs;
- the body names `books` only to go on to an element of it (`books[i]`, also
  as an argument) or for `books.len()`. A `books.reverse()`, an
  `insert`, a call `f(books)` anywhere in the body, also after the change,
  makes it `E0377` again;
- `books` is a local that no closure, task, `defer`, pointer or view of
  the function refers to. A list under `self`, in a `var` parameter or in a
  global may have another name, so there the body must also run no other
  code: it calls nothing but `len`, `get` and the changes of lists above
  (and `print` and `println`), and writes only to locals and to places under
  the same binding.

A change with an index that is not constant, or with the index the loop
reads, stays `E0377`. The same holds for lists further down
(`b.sides[0].px` and `b.sides[1].px`), and for the maps in a list
(`ms[0]` and `ms[1]`, of a local list).

A map that lends its values (9.10) is held in the same way by the loop it
lends to. While a `for` loop runs over what `m.get(k)` lends, or over a part
of it (`m.get(k).items`), no change of `m` is accepted: `remove`, `clear`,
`take`, an assignment, and `put`, also of a key that is there or of
another key. The same goes for each map on the way (`m.get(a).get(b)`), and
for a `put` into the map the loop itself is over:

<!-- doctest-expect-error: E0377 -->
```iron
interface Show {
    readonly func show() -> String
}
object Name impl Show {
    val text: String
    readonly func show() -> String { return self.text }
}

func main() {
    var m: Map[String, [Show]] = Map()
    m.put("k", [Name("one"), Name("two")])
    for s in m.get("k") {
        m.put("k", [Name("three")])   -- E0377: `m` lends what the loop reads
        println(s.show())
    }
}
```

With the checker off the program stops at the `put`. Loop over
`m.get("k").copy()`, or make the change after the loop. A map whose `get`
hands out a copy (`Map[String, [Int]]`) is free to change.
<!-- /unreleased -->

**An element is not replaced under the loop that reads it.** The variable
of a `for` loop is the element as it sits in the list (section 4.6), so
while the loop runs nothing gives back memory the element holds where it
is. For a loop over a growable list, an array of fixed size or a bounded
vector `xs`, these are `E0377`:

- an element is assigned (`xs[i] = v`, `xs[i] += t`, `xs.set(i, v)`, an
  element given to a `var` parameter that is assigned), or a part stored in
  it is (`xs[i].name = v`, a method called on an element that assigns a
  field), and what was there owns memory: a string, a list, a map or a
  set, a `StringBuilder`, a function, an interface value, a `shared` or
  `weak` handle, or an optional, an object, an array or an enum that holds
  one;
- a list, a map or a set stored in an element is added to, removed from
  or replaced (`xs[i].items.push(v)`, `xs[i].index.put(k, v)`);
- a `StringBuilder` that is the element, or is stored in it, is changed
  (`xs[i].out.push_str(s)`): added to (`push_str`, `push_byte`,
  `push_bytes`, `push_int`, `push_uint`), given room (`reserve`,
  `spare`), emptied (`clear`) or finished (`finish`). A builder is the
  address of its buffer and two numbers, and the loop variable would go
  on with the buffer the builder left. `len()`, `bytes()` and `commit(n)`
  move nothing and are accepted;
- an array of fixed size or a bounded vector whose elements own memory
  is given another value as a whole, or the bounded vector loses elements
  (`pop`, `remove`, `clear`). Adding to a bounded vector moves nothing
  and is accepted.

The index is not compared: the loop variable is some element, and an index
names another element after any change of the order.<!-- unreleased --> (An element of
*another* list is told apart by constant indices as above, for a local list
and a body that runs no other code: `b.sides[1].px[0] = v` in a loop over
`b.sides[0].px`.)<!-- /unreleased --> What lies behind a
list stored in the element is not in the loop variable, which reads the
buffer that list has now: `xs[i].items[k] = v` is accepted, and so is
`rows[i][k] = v` in a loop over `rows` (not in a loop over `rows[i]` or
over the variable of the outer loop, where the cell is the element).
Numbers, Bools and enums of plain variants own nothing and may be written.

A change written in the body of the loop itself is an error on **every
build**, with or without borrow checking: the list does not change, so no
run-time check stops the program. A change made by a function or a method
the body calls, by a closure a callee runs, by a `drop` or `copy` block,
or by a function that loops over the list under one name and changes it
under another (as for the other changes of this section) is `E0377` where
borrow checking is on. The rule does not wait for the loop variable to be
read again.

A `shared` list kept in a field (`for s in l.lines`, with `lines` a
`shared [String]`) is not held as a list, since the field may be given
another list. Its elements are held all the same: `l.lines[0] = v` in the
body of that loop is `E0377` on every build, as it is for any other list,
when the body assigns no handle on the way to the list.

Some changes are made by code whose body the rule above does not read: a
method called through an interface, a function value read out of a field,
a list, a global or a `var`, a function without a body, a method of the
object that keeps a `shared` list in a field. For those the loop variable
is held as the binding of a `match` arm is (below): for one round of the
loop it views its element, and where borrow checking is on it is `E0377`
when a call that may change that element is followed, in the same round,
by a read of the variable, when the variable is lent to that call, or
when a task reads it. A variable that is read before the call and not
after it is accepted: the next round reads its own element. A loop over an
array of fixed size or a bounded vector is the exception: it walks the
elements as they were when it started, so there such a call is `E0377`
whenever another round of the loop may follow it, read or not. Leaving
the loop right after the call (`break`, `return`) is accepted.<!-- unreleased --> A part
of the element that owns no memory and has a `drop` block (an object of
numbers with one, `nocopy` or not) is held in the same way, whoever makes
the change, the body of the loop included: `xs[0].tok = Token(2)` is `E0377`
where borrow checking is on when the variable is read after it in the same
round, and is accepted when it is not, also in a loop over an array. Without
the check the program stops where the block would run. A loop over
a view of such an array or vector (`for s in arr.view()`) walks no copy:
each round reads its element where it is, so it is held as the loop over a
list is, by the read of the variable after the call.
A loop over a list in the variable of an outer loop (`for r in d.items` in
`for d in ds`) is held in the same way. Where the list is known by two
names, as when a method loops over `self.rows` and calls a function that
calls a method through an interface, which changes `g.rows[0]`, the function
that loops is accepted and the call that gives one object for both
(`g.show()`) is `E0377`. A function that is given to a callee which runs it
in such a loop is held in the same way, when the callee reads the variable
after it ran the function.<!-- /unreleased --> What such a
call may change:

- a call through an interface, what any method of the program that
  implements it changes;
- a function value, every global and every local that a closure shares.
  A list behind `self`, a `var` parameter, a pointer or a handle is not
  taken to be reached by it (6.9.12);
- a function without a body, what its summary or the stub of its library
  says, and for an argument it may change, anything under it;
- a change behind a `shared` handle, an element of any `shared` list of
  the same type: two handles may hold one list.

Only a change that reaches the element counts here (the element, a part
of it, a list or a `StringBuilder` stored in it, an array of fixed size
replaced as a whole).
The list itself added to or removed from by such code is stopped by the
run-time check of the loop. An array of fixed size and a bounded vector
have no such check. For a loop over one, a change of the vector, or of a
place it is stored in (the object that holds it given another value, the
list on the way to it emptied), counts as a change of the element, unless
it only adds to a list: `push` and `insert` on the bounded vector itself,
or on a list on the way to it, release nothing the loop reads.

A view is a view of a list, and both rules of this section see the list
through it. A loop over `xs.view()`, `xs.view_mut()`, a slice of one, a
`val` bound to one (or a `var` that is never assigned) or the result of a
function that was given one holds `xs` as a loop over `xs` does: the loop variable is the element as it sits
in `xs`. A function that loops over a view parameter holds what the call
gives it a view of.<!-- unreleased --> That includes what the function changes by code
whose body the rule does not read (a method called through an interface):
the call that gives the view is `E0377` when the variable of the loop is
read after such a call in the same round, is lent to it or is read by a
task. A function the call gives beside the view, which the loop runs, is
held as when it makes the change by name: whatever the loop
reads. A method or a function that loops over an array of fixed size or a
bounded vector of its receiver or of a `var` parameter holds it against
such a change in the same way. A loop over a list or an array in an
element of a view parameter (`for s in v[0].parts`) holds that part of
what the call gives a view of.<!-- /unreleased --> An element assigned through a writable view
(`m[i] = v` with `m` a `ViewMut` of `xs`) is an element of `xs` assigned.<!-- unreleased --> So it
is for whoever is given the view: a function the code names, a method
called through an interface, which is any of its implementations, and
what either gives the view on to; and wherever the view is made, by the
function that loops or by one it gives the list to. A function value has
no body to read where it is called, so a writable view given to one (a
function read out of a field or a list, a function parameter) counts as
its elements assigned, whatever the function behind it does; a view that
cannot be written through, and a writable view of elements that own no
memory, may be given to anything.<!-- /unreleased -->
A change of the source of a live view that names the source is `E0370`
already (section 2.3.1) and is reported once, as that.

<!-- unreleased -->
The run-time check of the loop is there for a view made where the loop
starts: `for s in xs.view()`, and the same with `xs.view_mut()` or
`xs.view_mut().as_view()`, when `xs` is a list, is compiled as the loop
over `xs`, which reads the same elements. So is a loop over a slice of
such a view made there too, `for s in xs.view().slice(a, b)`, when its
bounds only read (numbers, names and fields of type `Int` that are not
`pub`, `len()` of a list or a view that is a name or a field, and `+`,
`-`, `*`, `/`, `%` of those): it is the loop over `xs` from `a` to `b`, after the
range check of `slice`. So code the checker does not
follow that adds to `xs`, removes from it or replaces it under such a
loop stops the program, and the loop variable is kept wherever the
variable of a loop over `xs` is. A loop over any other view (a slice
with a bound that calls a function, a slice of a slice, a
view bound to a name, a view parameter, the result of a call, a view of
an array of fixed size or of a bounded vector) reads the view: it has no
run-time check, and a list that such code adds to or removes from is
read where it was. Its loop variable is kept for the round all the same
while the bytes of the view stay where they are: what the element owns
is kept as below, and an interface value, an optional one or an enum in
it that such code replaces is released at the end of the round. A part
that is changed where it is and then replaced in the same round, or
whose list is changed, stops the program.
<!-- /unreleased -->
<!-- released:
The run-time check of the loop is there for a view made where the loop
starts: `for s in xs.view()`, and the same with `xs.view_mut()` or
`xs.view_mut().as_view()`, when `xs` is a list, is compiled as the loop
over `xs`, which reads the same elements. So code the checker does not
follow that adds to `xs`, removes from it or replaces it under such a
loop stops the program, and the loop variable is kept wherever the
variable of a loop over `xs` is. A loop over any other view (a slice, a
view bound to a name, a view parameter, the result of a call, a view of
an array of fixed size or of a bounded vector) reads the view: it has no
run-time check, and a list that such code adds to or removes from is
read where it was.
-->

<!-- doctest-expect-error: E0377 -->
```iron
object Order {
    var note: String
    init(note: String) {
        self.note = note
    }
    func annotate(text: String) {
        self.note = text
    }
}

//iron:borrow
func main() {
    var orders = [Order("new order, waiting for a fill")]
    for o in orders {
        orders[0].annotate("filled at the open, in full")
        println(o.note)
    }
}
```

Write the loop over indices (`for i in range(orders.len())`, reading
`orders[i]`), collect the changes and apply them after the loop, or loop
over `orders.copy()`.

*The loop variable kept in compiled code.* The rule above is the
checker's, and it does not follow every way an element can be replaced: a
function value read out of a field, an element or a global, a method
reached through an interface and a function without a body are not
followed when the list is behind `self`, a `var` parameter, a pointer or
a handle (6.9.12), and a program the checker does not check is not held
to the rule for what a callee does. Neither may read freed memory, so the
compiled code keeps the element for each round of a loop over a list or
a view, in every mode, as it keeps an operand in use ("Operands kept in
compiled code", below):

- A `String`, a function value, and an object, tuple, optional or enum
  that may be copied implicitly and owns no list, map or set are held for
  the round as a `val` binding would hold them. The loop variable reads
  the value the element had when the round started, also after the
  element was replaced; the next round reads the element the list has
  then.
- A `shared` or `weak` handle is kept by a count: the object the variable
  refers to lives until the round ends.
<!-- unreleased -->
- A `Mutex`, an `RWLock` and a `Channel` in the element are kept by a
  count in the same way: the lock or the channel the variable refers to
  lives until the round ends, also after the element was replaced, and
  what it guards or queues is shared with whoever else holds it. When
  the round was its last holder, the lock or the channel is freed at the
  end of the round, and the `drop` block of a value it guards or still
  queues runs then and not when the element was replaced. A
  `FileHandle` owns no memory and is not kept: replacing its element
  closes the file, for the loop variable as well.
<!-- /unreleased -->
- An interface value, and an optional one, in a list of objects, in a
  field or in an array is held where it is: its release waits for the end
  of the round.<!-- unreleased --> So is an enum that is not copied by a count (a recursive
  enum, one with a list payload, one whose payload has a `drop` or `copy`
  block) in an element that is not copied for the round, and an enum
  that is the element when a copy of it would run a `copy` or a `drop`
  block: replaced in the round, it is released, and its `drop` blocks
  run, when the round ends. A method that changes an interface value
  where the element keeps it, run under the round, is not seen by the
  loop variable either: the variable reads the value the round started
  with, whatever the size of the implementor and whichever other
  implementors the program constructs. A loop over an array of fixed
  size or a bounded vector reads the value each element had when the
  loop started. So is an interface with an implementor that has a
  `drop` block or holds a lock, a channel or a file; replacing or
  dropping such a part where the element keeps it, while the round reads
  it, stops the program before its `drop` block runs, whatever the size
  of the implementor. An implementor that holds an object declared
  `nocopy` is not copied for the round: a method that changes it where
  the element keeps it, run under the round of a loop over a list or
  while a loop over an array has still to read that element, stops the
  program with `an object that is in use was changed`, whatever its
  size.<!-- /unreleased -->
- A list, a map and a set are never copied implicitly. One that is the
  element, or that the element owns, is pinned for the round, and the
  loop variable goes on reading it where it is: an element of that list
  assigned in the round<!-- unreleased --> is what the
  variable reads afterwards<!-- /unreleased --><!-- released: , or a value put into that map, is what the
  variable reads afterwards -->. A change that would move or free the buffer
  of the list (replacing the element, growing the list in it past its
  capacity, removing from it, clearing it), or that replaces, frees or
  grows the table of the map or the set, stops the program with a panic.
<!-- unreleased -->
  So does every other `put`, `add`, `remove`, `clear` and `take` of that
  map or set while the round may still read the variable, whatever the
  capacity and whether or not the entry was there: the variable has the
  length the table had when the round started, which would no longer say
  what the table holds. A loop over a list or a view goes on when the
  table is changed after the last read of the variable in the round. A
  loop over an array of fixed size or a bounded vector pins the tables of
  the elements it has still to read as well, each until its round ends.
  To change the table of the element under its loop, loop over the
  indices and name the element (`xs[i]`).
<!-- /unreleased -->
  What else the element owns is kept by a count.
<!-- unreleased -->
- The variable of a loop over interface values (a list, an array of
  fixed size, a bounded vector or a view of one) reads what a method
  that changes its element where it lies has left. A view of a `String`
  or of a list in that variable (`x.name.bytes()`, `x.points.view()`, a
  function that returns a view of such an argument) keeps what it is a
  view of for as long as it can be read in the round: the view of a
  `String` reads the text the `String` had when the view was made, also
  after the `String` was replaced (a `String` short enough to be stored
  in the object itself has no text of its own: its view shows the new
  text), and the buffer of the list is pinned,
  so a change that would move or free it (replacing the list, growing it
  past its capacity, removing from it, clearing it) stops the program
  with the same panic. A list that is changed after the last read of its
  view is not stopped. The bytes of a `StringBuilder` in that variable
  (`x.out.bytes()`) pin the buffer of the builder in the same way: what
  would move it or give it away while the view can still be read (adding
  to the builder past its capacity, `reserve`, `finish()`, replacing or
  dropping the builder) stops the program with the panic of a builder
  described below. The pins of a round end together, where no view made
  in it can be read any more: a builder or a list that is changed after
  that is not stopped, and one that is changed while another view of the
  round is still to be read is. In the round of a loop over other values
  the bytes of a builder behind a list of the element (`s.rows[0].sb`)
  are kept in this way too; the builders in the element itself are held
  for the round, as described below.
- That variable read as one of its implementors (`if x is Dot`, the
  binding of an arm of `match x`), or a part of it, given to a function or
  a method, or the receiver of a method that does not change it: where it
  holds a `StringBuilder`, a `nocopy` object or another part that is never
  copied, what it owns is kept for the call, from when the arguments have
  been evaluated until the call returns, as it is for a value that owns
  only lists. A builder, a list, a map or a set in it that is changed in a
  way that would move or free its buffer while the call runs stops the
  program with the panic of its kind, also when the callee reads nothing
  of it after the change. An argument that changes the element before the
  call is made does not. A part that is an interface value is kept the
  same way, from where it is written: an argument after it that changes a
  list in it stops the program too.
- A `Box` and a `nocopy` object are never copied either. An element that
  holds one, or an interface value one of whose implementors does, is
  kept by what it owns: a `nocopy` object like any other object, part by
  part, and a `Box` like a list. The box is pinned for the round and read
  where it is, and replacing the element that holds it, or freeing the
  box, stops the program with the same panic.
- A `StringBuilder` is never copied, and the loop variable has the
  address of the buffer the builder had when the round started. The
  buffer of a builder that is the element, or that the element holds by
  value (in a field, in an optional, in an array of fixed size, in an
  implementor of an interface value), is pinned for the round. What would
  move it or give it away (adding to the builder past its capacity,
  `reserve`, `spare`, `finish()`) stops the program with
  `StringBuilder changed while a for loop is reading the element it is
  in`; replacing or dropping the builder stops as described next, a
  builder having a `drop` block. `clear()`, `commit(n)` and what is
  added within the capacity move nothing. The builder of another element
  may change, and so may the element's own once the round no longer
  uses its variable (reading another field of it, or giving it to a
  function, is a use). A loop over an array of fixed size or a bounded
  vector reads out of its own copy of the array: it pins the builder of
  every element it has still to read, each until its round ends. To
  change the builder of the element under its loop, loop over the
  indices and name the element (`xs[i]`).
- An object with a `drop` block that is the element, or that the element
  holds by value (in a field, in an optional, in an array of fixed size
  or a bounded vector), has one owner, and its `drop` block does not run
  under a round that reads it. Replacing or dropping such an object where
  the element is (assigning the element or the field, setting the
  optional to `null`) stops the program with
  `an element that a for loop is reading was released`, before the `drop`
  block runs; moving it out with `take()`, `pop()` or `remove()` stops
  with the panic of that operation. This holds for a `nocopy` object and
  for one that may be copied. Such an object in an interface value or in
  the payload of an enum that the round holds where it is, as described
  above, is released with that value when the round ends; where the
  round does not hold the value, replacing it stops the program in the
  same way. The element of another round may be replaced: its `drop`
  block runs then, and its round reads the element the list has then. A
  part of the element without a `drop` block may change under the round,
  and so may one that holds no such object when the round starts: an
  optional that is `null`, an enum in a variant without one, an interface
  value with another implementor. What is stored there is not read by the
  round and may be replaced again.
- A loop over an array of fixed size or a bounded vector reads every
  element out of the copy of the array it took when it started, so the
  same holds there for every element the loop has not finished reading:
  the element of the round under way and those of the rounds to come. An
  object with a `drop` block that is such an element, or that it holds by
  value, is not replaced, dropped or moved out where the array lies; the
  program stops as above. Such an object in an interface value or in the
  payload of an enum that the loop holds where the array keeps it (as
  described below) is released with that value when the round of its
  element ends, and the round reads the value as it was; where the loop
  does not hold the value, replacing it stops the program in the same
  way. An element, or a part of one, that held no such object when the
  loop started may be given one. An element whose round is over
  may be replaced, and so may the element of the round under way once its
  variable is no longer read. A bounded vector may gain elements, at its
  end or in between. A list the array is an element of may grow, and may
  gain and lose other elements, under the loop, in either layout (2.3);
  clearing or sorting it, or removing the element the array is in, stops
  the program.
<!-- /unreleased -->

The element is kept while the round can still read it: until the loop
variable, and a view of a list in it bound to a local, can no longer be
read in the round. A round that reads the variable and then runs code
that replaces the element, which the rule above accepts, is not stopped
by a pin: nothing is kept any more when the replacement runs.<!-- unreleased --> A round that never reads its variable keeps nothing.<!-- /unreleased --> A `String`,
a handle or another value bound to a local is a copy and keeps nothing.
Where the read and the replacement are both inside a loop of the body,
the element is kept to the end of the round.

Only a round that can run such code pays for this: one that calls a
function value, a method through an interface, a function of a library
or a foreign function, a function that itself assigns a global, a field
or an element of something it did not create, or that makes such an
assignment itself. Every other loop compiles to the code it compiled to
<!-- unreleased -->
before.

A loop over an array of fixed size or a bounded vector reads every
element out of a copy of the array it took when it started: what a round
does to the array is not seen by the loop, which goes on over the
elements the array had. Where the loop can run code of the kind above,
that copy owns what it copied until the loop is left: a `String`, a
handle, a function value, and an object, tuple, optional or enum made of
these and of plain values are held as a `val` binding of the array would
hold them, so the variable of every round reads the value its element
had when the loop started, also after the element, the whole array or a
later element was replaced, and after a bounded vector lost elements.
No `copy` or `drop` block runs for the loop. (An element that is or
holds an object with a `drop` block is not replaced while the loop has
still to finish reading it: the program stops, as said above.)

An element that is or owns a list, a map, a set or a `Box`, or that
holds a `nocopy` object, a lock or a channel, is not copied: the loop
keeps what every element owns, as a round of a loop over a list keeps
its one element. Its strings, handles, locks and channels are held by a
count, and its lists, tables and boxes are pinned and read where they
are. A change that replaces a `String` in an element goes on, and the
variable reads the one the element had. A change that frees or moves a
list, a table or a box of the element a round is reading, or of an
element the loop has still to read, stops the program with the panic of
a list changed under a loop; where borrow checking is on it is `E0377`.
What an element owns is let go when its round ends, so a change of an
element the loop has finished with is not stopped.

An element that is or holds an interface value, and one where an enum
whose payloads are not all held by a count (a recursive enum, a payload
with a list or a lock) comes with a part that is not copied (that lock,
a list, a `Box`), is kept in the same way, and the loop also holds the
place of every such interface value and enum where the array keeps it.
A value that is replaced there, alone or with the element or the array
around it, is released when the round of its element ends or when the
loop is left, and the variable reads it until then. An operation that
would hand such a value to another owner while the loop has still to
read it stops the program: `pop()` and `remove(i)` of that element,
from the vector or from a list the array lies in, and `take()` of an
optional that holds the value. A list the array lies in may grow, and
its other elements may be inserted and removed; clearing it or giving
it another value stops the program. Where the array is a parameter
taken by value or the result of a call, the loop keeps what its elements
own and holds no place: replacing an
element that owns a list, a `Box` or a large implementor of an
interface while the loop has still to read it stops the program. Where
borrow checking is on, each of these is `E0377`.
<!-- /unreleased -->
<!-- released:
before. Not kept yet: the variable of a loop over an array of fixed size
or a bounded vector, and an element that holds an interface value or is
an enum whose payload has a `drop` or `copy` block.
-->

A view is held by itself as well, whether or not a loop is over it: from
where it is taken to where it is last read, in the order of section 2.3.1.
A view is a pointer into its source and a length, and nothing keeps the
source where it is for it. A change of the source that names it is `E0370`.
A change made in between by a function or a method that is called, by a
closure or a function a callee is given and runs, by an `init`, or by a
`drop` or `copy` block is `E0377` where borrow checking is on:

- a view of a growable list: the list is added to, removed from or
  replaced (`spare(n)` and `free()` count: the first may move the
  elements, the second gives them back), what it is stored in is replaced,
  or a list it is inside of loses the element;
- the bytes of a String (`s.bytes()`): the String, or what it is stored in,
  is assigned<!-- unreleased -->, or it lies in an element of a list or an array whose elements
  change places (`reverse()`, `sort()`, `insert` into a bounded vector): a
  String of 23 bytes or less is stored where it sits, and the view would go
  on with the text of another one<!-- /unreleased -->;
- the bytes or the spare room of a `StringBuilder` (`sb.bytes()`,
  `sb.spare(n)`): the builder is added to, given room, emptied or finished
  (every method but `len()`, `bytes()` and `commit(n)`), it or what it is
  stored in is assigned, or a list it is inside of loses the element. A
  list that grows around the builder is accepted: the builder moves with
  its element, and its buffer stays where it is. A builder, and a value
  that holds one, is never copied: a function that is given it by value
  reads the caller's, so `read(out)` is rejected when `read` takes
  `sb.bytes()` of its parameter and then adds to `out` by its own name,
  and so is `append(out, out)` when `append` adds to its first parameter
  under the bytes of its second;
- a view of an array of fixed size, of a bounded vector or of the bytes of
  a String that is stored in an element of a growable list: that list is
  added to, removed from or replaced (a String of 23 bytes or less is
  stored where it sits, and the view points into the buffer of the list);
<!-- unreleased -->
- a view of a bounded vector, whatever its elements are: the vector loses
  elements (`pop`, `remove`, `clear`), it or what it is stored in is
  assigned, or it lies in an element that changes places as above. The
  view keeps the length it was taken with, and the vector may be shorter
  than that from there on. Numbers count as well: nothing is freed, but
  the view would read elements the vector no longer has. `push`, `insert`,
  `reverse()`, `sort()` and the assignment of an element are accepted: the
  vector has as many elements as before, or more;
- a view of an array of fixed size that lies in an element of a bounded
  vector: that vector loses elements, or it or what it is stored in is
  assigned;
<!-- /unreleased -->
<!-- released:
- a view of a bounded vector whose elements own memory: the vector loses
  elements or is replaced.
-->
<!-- unreleased -->
- a view of anything that lies in the value an interface value holds (a
  list, an array of fixed size, a bounded vector or a String of the
  implementor, reached through a field that an `is` test narrowed, as in
  `self.shape.points.view()`): the interface value, or what it is stored
  in, is given another value. The implementor is released then, and where
  it lay are the bytes of the other one. A part of the implementor that is
  replaced where it lies is the element given another value below.
- a view of anything that lies in an optional value (reached after a null
  check, as in `self.last.best.view()`, and the optional array or String
  itself): the optional is set to null, is given a value that may be null
  (one whose type is optional), or loses its value to a `take()`, or what it
  is stored in is replaced: there may be no value to read then. An optional that is given a value that is not null
  (`self.last = Snapshot()`) is again the element given another value below.
<!-- /unreleased -->

An element that is given another value where it sits is accepted: the view
reads the element that is there. So are an array of fixed size that is
replaced<!-- unreleased --> (outside a bounded vector)<!-- /unreleased -->, and a list that grows around the list the view is of.<!-- unreleased --> So are
elements that change places under a view of the whole list, and under a view
of what one of them keeps in a buffer of its own (a list in it, the bytes of
a `StringBuilder` in it), which goes along with it. A call that is given such
an element where it lies (`show(v[0], turn)` with `show(p: *P, f: func() -> Void)`,
a `var` parameter, a method that changes its receiver) is `E0377` on every
build when the elements change places before it returns: it would go on with
another element. A view of a bounded vector is held in the same way, and an
`insert` counts there too.<!-- /unreleased --> A function
that reads a view it was given, or a view of a list it has through a `var`
parameter or its receiver, after it changed a global, another `var`
parameter or its receiver is accepted by itself: the call that makes the
two one place is `E0377`. So is the call that gives a function or a
closure that changes the source to a function that runs it and reads the
view afterwards<!-- unreleased -->, or that gives it beside the view to a function value<!-- /unreleased -->.

<!-- unreleased -->
Where the view is of a global, of something stored in one, of a local that
a closure shares, or of something behind a `shared` handle, each of these
is `E0377` on every build, whether or not borrow checking is on: the code
that is called reaches the source without being given it, or through
another handle to the object, and nothing stops the read at run time. That
includes the call that makes two names one place, as when a method called
on an element of a global list replaces a part of `self` while it reads a
view of the same part taken through the global, or loops over a view of its
own list while a function it calls adds to that list through the global. A
call whose function changes nothing the view reads is accepted, whatever else it does. A view
of another local, of a parameter or of the receiver is held this way where
borrow checking is on, and so are two views that a build without the checker reads
safely: a view of a part of the variable of a `for` loop, read in the
round it was taken in (the round keeps the element, or the program stops
at the change), and a view of a `val`, which nothing changes; on every build a change of it is followed where the
call shows it (a `var` argument, a writable view that is given).

The call that makes two names one place because it is written with one place
twice is an error on every build, whatever the view is of: `run(w.c, w.c)`,
`run(cs[i], cs[i])`, `c.join(c)`, or `stock(c, c.items)` with a part of the
other argument, where the function reads a view it took under one name after
a change it made under the other. Give one of them a `copy()`. Two elements
that may be one (`run(cs[i], cs[j])`) are held this way where borrow checking
is on, and a build without the checker stops at the change when they are one.

A function value whose function the code does not show (one read from a
`var`, a field, a list or a global, a parameter, the result of a call) may
change anything it can reach, and a function that is called through one
may be given a view of anything. Under a view of a global such a call is
`E0377` on every build. Under any other view it is `E0377` where borrow
checking is on, and a build without the checker checks it while the program runs: what
the view reads is pinned while the function value runs, and the program
stops with `value changed while a view of it is in use` when the function
moves or frees it (the list grows past its capacity or is replaced, the
String or the `StringBuilder` is assigned), takes an element the view
reads out of its place (`pop`, `remove`, `insert`, `clear`), gives the bytes of a
String the view reads to another one (`reverse()`, `sort()`), leaves a
bounded vector with fewer elements than the view reads (an assignment of the
vector or of what it is stored in, elements that change places around it) or
empties the builder. A function
value that changes something else, gives an element another value where
it sits, or gives a bounded vector another value that is long enough for the
view, runs. A call through an interface and a call into a library are
checked in the same way, since they may run a function value. So is
everything a function changes under a view when two of its parameters may
be one place by their types (`func run(var a: Crate, var b: Crate)`, a
receiver and a `var` parameter): `run(cs[i], cs[j])` runs when `i` and `j`
differ, and stops at the change when they are equal. So is a change made
while a `drop` block, or a function it calls, holds a view: when the program
ends a global is released where it lies, and a function that changes the
global changes the value the block runs for. Where borrow checking is on
that block is `E0377`. To keep such
a program running, read what is needed before the call, take the view again
after it, or take it of a `copy()`.

An element that a call is given where it lies through a view (`show(v[0], f)`
with a pointer or a `var` parameter, a method that changes its receiver, a
value that is never copied) is pinned from there until the call returns,
whether or not the view is read again. While it is, the element may not be
freed or taken out, and it may not change places with another one either:
`reverse()`, `sort()`, `sort_by()` and an `insert` before it stop the program with the same
message. Another value given to it where it sits is what the call reads from
then on, and other elements may be taken out behind it. The same holds for a
change made by a running task.
<!-- /unreleased -->

<!-- unreleased -->
A call that borrows an element reached through a view until it returns
(`use(v[0])` with a pointer or a `var` parameter, `v[0].update()`, and the
same for a part of the element) reads the view when it returns: a callee
that changes the source while it has the element is `E0377`, as it is for
the element of the list by its name (section 6.4, "List elements"). A call
whose result keeps the pointer it was given stands for it where the
result is an operand (`use(first(v[0]))`, which the rule of the lent
pointer reports as well, `E0376`). This `E0377` is one of every build,
whatever the view is a view of (a local, a parameter, a field of the
receiver), for a change that runs while the call has the address of the
element: one made by the callee, by an argument written after the
element (`use(v[0], grow(xs))`), or by a callee that is an expression.
The call has the address when the element is given to a pointer or a
`var` parameter, is the receiver of a method that is not `readonly`, or
is read where it lies by a method of the library or of an interface (a
String or a number is read out first). An array of fixed size or a
bounded vector inside the element is held in the same way while the index
or a bound of its subscript or slice runs (`v[0].cells[grow(xs)]`). So has
the caller of a function
that reaches the element through a view of one parameter and changes the
list through another, when it gives one object for both. Two elements
of one list (`cs[0]` and `cs[1]`) are not told apart. With the list
by its name the call pins the list and such a change stops the program;
a view has no list to pin. An assignment to a
place under a writable view (`m[0].note = e`) reads the view when the
value is stored: an `e` that changes the source is `E0370` when it names
it and `E0377` when a function it calls does.

The view a call returns is a view of the one view, String or list it was
given, or of something stored under it when the type of the argument can
hold such a thing (the bytes of an element of a `[String]`, a list in an
element of a `[[Int]]`), also when the call goes through a function value
or an interface. A list stage that is given a view (`reduce` with a view
as its start value) holds it while the function it was given runs.
<!-- /unreleased -->

<!-- unreleased -->
A closure with parameters is held to the same rule wherever the code
shows what it is run with. Called by the name of the `val` it is bound
to, or given to a function that calls its parameter with places of its
own, the closure is read with those places in the place of its
parameters: `val both = func(x: shared Book, y: shared Book) {
x.copy_from(y) }` is accepted by itself, and `both(book, book)` is
`E0377` when `copy_from` reads a view of its own list after it added to
the list of the object it is given. A handle the closure captured counts
as the place it is. The error is reported in the body of the closure,
with a note that says where the closure runs and which place stands for
which parameter. A function whose closures run each other in more ways
than the checker follows (closures written ten deep one inside the
other, each given the handles of the one around it) is not accepted:
`E0377` says that the call cannot be checked.

A method called through an interface counts for what any type that
implements it changes.

The `drop` block of a value counts where the value ends, also where no
expression says so: a local at the end of its block, a payload that a
match arm copied (or the value a round of a loop over a map copied) at
the end of the arm or the round, what a `for` or a `match` was entered
with when it is left, and a value that is made in an expression and not
kept when the call it was made for returns, or at the end of the
statement. A view that was taken before that end and is read after it is
`E0377` when the block changes what the view is of:

<!-- doctest-expect-error: E0377 -->
```iron
var orders: [String] = ["carry the overnight position"]
var archive: [String] = ["yesterday"]

object Session {
    val name: String
    init(name: String) { self.name = name }
    drop { orders.push("close every position of {self.name}") }
}

func main() {
    var shown = archive.view()
    if archive.len() < 10 {
        val morning = Session("the morning")
        shown = orders.view()
    }
    println(shown[0])
}
```

Take the view after the block, or declare the value around everything
that reads the view. A local that was moved out by `take()`, that was
returned or that is `null` on every path runs nothing at its end. A
second name of a `shared` value (`val d = h`) counts once a call or an
assignment may have ended the other holder. The type of the value says
which blocks may run: an interface value may be any object that
implements the interface, but for a `val` that is bound to a value of an
object type.

A function value whose function the code cannot see where it runs (one
read from a field, a list element, a `var` or a global, the result of a
call, a parameter of a lambda, or a parameter that a closure kept for
later hands on) may change whatever such a function can reach: a global,
what is behind a `shared` handle, and a local that a closure captured. A
view of one of those that is read after such a value ran is `E0377`. A
function that holds a view of a list behind its receiver or a `var`
parameter while it runs one is accepted by itself, and the call that
gives it one of those places is `E0377`. A view of a local that nothing
else refers to is not affected, and neither is a function that is named
where it is given or a lambda written there: those are read for what they
change. A global `val` bound to a lambda is a function value read from a
global, as one bound to a named function is: the lambda is written in no
function, and a function that calls it does not show what it
changes. A loop over a view made in the loop header is the loop over the
list (above) and follows the rule for loops: the list's run-time check
stops it.

A function may hold a view while it runs a function it is given, and a
call through a function value does not say which function that is. When
the function value is a parameter of the function that makes the call
(`func each(run: func(func() -> Void) -> Void) { run(refresh) }`), the
call that names a function for that parameter is read as if it called
that function with what it is given: `each(show)` is `E0377` when `show`
reads a view after it ran a function that changes what the view is of,
as `show(refresh)` is. When it is a function value whose function the
code cannot see (above), that function is taken to hold a view of
whatever it can reach, and to give any function to what it is given. So
giving such a value a function or a closure that changes a global,
something behind a `shared` handle or a local that a closure captured is
`E0377`, and so is giving it another such value, or a function that
itself holds a view while it runs a function it is given or hands a
function on to one. The same holds for a function that takes functions
and is given to `forEach`, `map`, `filter` or `reduce` over a list of
functions: it is run with functions the code does not show. A function or
a closure that changes none of those places is accepted. The same call
through an interface method is compared with the implementations of the
method, and a function that is given what it changes as an argument
changes no global.

<!-- doctest-expect-error: E0377 -->
```iron
var log: [String] = []

func note() {
    log.push("called")
}

func first(next: func() -> Void) {
    next()
}

//iron:borrow
func main() {
    val chain: [func(func() -> Void) -> Void] = [first]
    chain[0](note)
    println("{log.len()}")
}
```

A function value may be given a `shared` handle beside the function. The
function behind it can then hold a view of what lies behind the handle,
taken in a method of the object, while it runs the function. Where a
caller names the function for a parameter, the call is read as that
function's call with the handle and the function it is given: with
`func each(run: func(shared Book, func() -> Void) -> Void, b: shared
Book, f: func() -> Void) { run(b, f) }`, `each(walk, book, refresh)` is
`E0377` when `walk(book, refresh)` is. A function value whose function
the code cannot see is taken to hold a view of everything behind the
handle it is given: a closure given beside the handle that adds to,
removes from or replaces a list or a String behind it is `E0377`, and a
closure that only reads it, changes a number in it or changes another
object is accepted. A function that holds a view behind a handle it is
given while it runs a function it is given is not given to such a value,
which could give it any handle and any function. In a closure that is
kept and runs later, a function parameter is such a value too: no caller
is asked which function it is when the closure runs.

A function value may also be given handles, or a view and a handle, and
no function. A function can hold a view of what lies behind one handle
while it changes what lies behind another, or a global: it is accepted
by itself, and the call that names it and gives it one object for both
is `E0377`. Where the function value is a parameter, the call that names
a function for it is read as that function's call with what the
parameter is called with: with `func twice(run: func(shared Book, shared
Book) -> Void, b: shared Book) { run(b, b) }`, `twice(merge, book)` is
`E0377` when `merge(book, book)` is, and a function that calls `run(a,
b)` with two objects, or is given a function that only reads, is
accepted. The same holds when the function that calls its parameter
holds the view itself and the function it is given changes what lies
behind its argument, and a function that gives another function a
function by name and a handle (`func settle(b: shared Book) {
apply(add_line, b) }`) changes what that function changes behind it.
A closure that calls a function parameter with a handle is read in the
same way: with `func each(visit: func(func() -> Void) -> Void, change:
func(shared Book) -> Void, b: shared Book) { visit(func() { change(b) })
}`, the call that names a function for `change` is read as a closure
that makes that function's changes behind `b`, and it is `E0377` when
the function named for `visit` holds a view of them while it runs what
it is given.

A view that is given to a function value is a view of the same list for the
function behind it, whether that function reads it or writes through it.
With `func apply(m: ViewMut[Item], f: func(ViewMut[Item]) -> Void) { f(m)
}`, `apply(items.view_mut(), rename)` is `E0377` on every build when
`rename(items.view_mut())` is: when `rename` assigns `m[0].name` and then
reads a view of `items[0].name` that it took before. `reduce` with a
writable view as its start value is held to the same.

<!-- doctest-expect-error: E0377 -->
```iron
object Book {
    var orders: [String]
    init() {
        self.orders = ["buy 100 at 101.25", "sell 50 at 101.50"]
    }
    func add(line: String) {
        self.orders.push(line)
    }
    func copy_first_to(other: shared Book) {
        val seen = self.orders.view()
        other.add("copy")
        println(seen[0])
    }
}

func merge(from: shared Book, to: shared Book) {
    from.copy_first_to(to)
}

func twice(run: func(shared Book, shared Book) -> Void, b: shared Book) {
    run(b, b)
}

//iron:borrow
func main() {
    val book = shared Book()
    twice(merge, book)
}
```

<!-- doctest-expect-error: E0377 -->
```iron
object Book {
    var orders: [String]
    init() {
        self.orders = ["buy 100 at 101.25", "sell 50 at 101.50"]
    }
    func each(f: func() -> Void) {
        val seen = self.orders.view()
        f()
        println(seen[0])
    }
    func add(line: String) {
        self.orders.push(line)
    }
}

func walk(b: shared Book, f: func() -> Void) {
    b.each(f)
}

object Hooks {
    var on_tick: func(shared Book, func() -> Void) -> Void
    init(h: func(shared Book, func() -> Void) -> Void) {
        self.on_tick = h
    }
}

//iron:borrow
func main() {
    val book = shared Book()
    val hooks = Hooks(walk)
    hooks.on_tick(book, func() {
        book.add("buy 10 at 101.30")
    })
}
```

<!-- doctest-expect-error: E0377 -->
```iron
var quotes: [String] = ["bid 101.25 for 300 shares", "ask 101.50 for 200 shares"]

object Feed {
    var on_quote: func() -> Void
    init() {
        self.on_quote = func() {}
    }
}

//iron:borrow
func main() {
    val feed = Feed()
    val seen = quotes.view()
    feed.on_quote()
    println(seen[0])
}
```

A `shared` handle that is read out of a field, a list element or the
result of a call is a handle to an object nobody can name, and so are a
`var` handle, a `val` bound to one of those, the variable of a loop over
handles, the binding of a pattern, the handle parameter of a function
that is given as a value, and the handle parameter of a lambda that may
run where the code does not show what it is run with (stored, returned,
given to a function value or to a function that keeps it). A lambda
that is only called by name with places, or given to a function that
does not keep it, is read with what it is run with instead (see above). A view of a list in an
object behind a `shared` handle (the view a method takes of a list of its
receiver, a view of a `shared` list) is held against a change made behind
such a handle to an object of the same type, and a view that is held
behind such a handle against a change made behind any handle of the type:
the two may be one object, the read after the change is `E0377`, and the
message says `may`. Two handles are known to be to two objects when each
is a parameter that is no `var` (the call that gives one handle for both
is `E0377`) or a `val` bound to a `shared T(...)` written there. A `val`
bound so that is only ever used as the object of a field or of a method
call (`x.items`, `x.add(line)`; not `x.copy()` or `x.weak()`, which give
a second handle) is the only handle to its object: nothing that is done
behind another handle changes it. An object that is not `shared`, another
list of the same object and an object of another type are not affected.

<!-- doctest-expect-error: E0377 -->
```iron
object Book {
    var lines: [String]
    init() {
        self.lines = ["bid 101.25 for 300 shares"]
    }
    func each(f: func() -> Void) {
        val seen = self.lines.view()
        f()
        println(seen[0])
    }
    func add(line: String) {
        self.lines.push(line)
    }
}

object Desk {
    var book: shared Book
    init() {
        self.book = shared Book()
    }
}

var desk: Desk = Desk()

func note() {
    desk.book.add("ask 101.50 for 200 shares")
}

//iron:borrow
func main() {
    desk.book.each(note)
}
```
<!-- /unreleased -->

<!-- doctest-expect-error: E0377 -->
```iron
var quotes: [String] = ["bid 101.25 for 300 shares", "ask 101.50 for 200 shares"]

func record(line: String) {
    quotes.push(line)
}

//iron:borrow
func main() {
    val seen = quotes.view()
    record("bid 101.30 for 100 shares")
    println(seen[0])
}
```

Read what is needed from the view before the call, or take the view again
after it.

A list inside an element of another list or of an array (`rows[i]`,
`groups[i].items`, `rows.get(i)`, or a list of the variable of a loop over
`groups`) is borrowed together with the element it is in. While a loop runs
over it, or a call holds a pointer to one of its elements, the list around
it is not replaced and loses no element, and the element is not assigned;
the list around it may grow, which moves its elements and ends none. One
element is not told from another: a change of `rows[1]` under a loop over
`rows[0]` is reported too<!-- unreleased -->, unless both indices are
constant and nothing in the loop can move the elements of `rows` (section
6.9.7)<!-- /unreleased -->.

<!-- doctest-expect-error: E0377 -->
```iron
object Group {
    var items: [Int]
    init() {
        self.items = [1, 2]
    }
}

var groups: [Group] = [Group()]

//iron:borrow
func main() {
    for x in groups[0].items {
        groups = []
        println("{x}")
    }
}
```

<!-- doctest-expect-error: E0377 -->
```iron
object Bag {
    var xs: [Int]
    init() {
        self.xs = [1, 2, 3]
    }
    //iron:borrow
    func dup() {
        for x in self.xs {
            self.xs.push(x)
        }
    }
}

func main() {
    var b = Bag()
    b.dup()
    println("{b.xs.len()}")
}
```

Iterate a copy, or use an index loop, which borrows nothing:

```iron
object Bag {
    var xs: [Int]
    init() {
        self.xs = [1, 2, 3]
    }
    //iron:borrow
    func dup() {
        for x in self.xs.copy() {
            self.xs.push(x)
        }
    }
}

func main() {
    var b = Bag()
    b.dup()
    println("{b.xs.len()}")
}
```

```output
6
```

For the last case the checker knows, for every function with an Iron body,
which lists it adds to, removes from or replaces, itself or through what it
calls: lists reached from a `var` or pointer parameter, from `self`, from
a `shared` handle it is given, and globals. A call in the loop body, or the
call that holds the element, is reported when one of them is the borrowed
list, and the message names the function and the line that makes the
change:

<!-- doctest-expect-error: E0377 -->
```iron
func grow(var xs: [Int]) {
    xs.push(0)
}

//iron:borrow
func main() {
    var xs = [1, 2, 3]
    for x in xs {
        grow(xs)
        println("{x}")
    }
}
```

A function may also hold a list under one name and change a list under
another: a method that loops over `self.list` and replaces `g.list` of a
global `g`. That is right for every receiver but `g`, and nothing in the
method says which it is run on, so it is the call that is reported: one
that gives the function a single place under both names. The names are the
receiver, a `var` or pointer parameter, a `shared` handle the function is
given, and a global; the call is reported whether it reaches the function
directly or through functions that hand the place on.<!-- unreleased --> A closure
that the function returns or keeps is part of it for this rule: when the
closure holds a list behind a `shared` handle parameter it captured and
changes a list of a global or behind another such parameter, the call of
the function that gives one object for both is reported, since no later
call of the closure says which objects it was made with.<!-- /unreleased -->

<!-- doctest-expect-error: E0377 -->
```iron
object Book {
    var pages: [Int]
    init() {
        self.pages = [1, 2]
    }
    func walk() {
        for p in self.pages {
            reset()
            println("{p}")
        }
    }
}

var book: Book = Book()

func reset() {
    book.pages = []
}

//iron:borrow
func main() {
    var other = Book()
    other.walk()
    book.walk()
}
```

`other.walk()` is accepted: the loop is over the list of `other` and the
change is of the list of `book`.

A `val` that copies a `shared` handle names the same list as the handle it
copies. A function that changes a list behind a `shared` handle it read out of
a field may be changing any shared list of that element type, so a call to
it is reported while a list of that element type behind a `shared` handle is
borrowed; the message then says `may change`.

A map or a set iterated by a `for` may not lose entries in the same way:
`remove`, `clear`, `take` and replacing it are reported. `put` and `add`
are not, since they change no entry when the key is present. And a pointer
into the value a nullable `var` holds (`opt.field`) is not used after
`opt` was assigned `null` or another nullable value.

The same holds when the pointer is made by a call. Under `if o != null`, a
`var o: T?` passed to a pointer parameter, or used as the receiver of a
method, hands the callee a pointer to the value `o` holds now. If the
callee keeps it (its summary says so), what it is kept in is not used
after `o` was assigned `null` or another nullable value. An interface
`var` known to hold one implementor (`if sh is Sq`) is treated alike, and
there any assignment to the variable ends the value.

Arguments finish evaluating before a callee runs a callback. A numeric or
Boolean field passed by value can still be read by the callee after the
callback resets the arena that held the field. A lent `nocopy` argument
still refers to the caller's storage while the callee uses it. A callback on the
skipped side of a literal short-circuit condition is never invoked.
Passing a callback to a function that ignores it does not run the callback
during iteration. Two independent lists bound by the same destructuring
declaration remain distinct for the iteration check.

An interface value is also in use while one of its methods runs. A lambda
passed to that method, which the method may call, may not assign the
variable the method was called on (`E0377`). For a global variable this
includes calling a function that may assign it, directly or through what
it calls:

<!-- doctest-expect-error: E0377 -->
```iron
interface Act {
    func act(f: func() -> Void)
}

object Small impl Act {
    var n: Int
    init(n: Int) {
        self.n = n
    }
    func act(f: func() -> Void) {
        f()
        self.n += 1
    }
}

//iron:borrow
func main() {
    var x: Act = Small(7)
    x.act(func() {
        x = Small(1)
    })
}
```

**Operands in use.** The operands of a call, a construction, an operator,
a string interpolation, a subscript and a compound assignment are evaluated
in the order they are written (section 7.5.1), and an operand that names a
place (a variable, a field, an element, the value behind a handle) is read
where it is: no copy is made and no handle is retained. Such an operand is
in use from its evaluation until the operation has used it, and a later
operand of the same operation may not change the place it was read from
(`E0377`). Where the checker does not run, the program is not rejected
and the compiled code keeps the operand for the operation instead (see
"Operands kept in compiled code" below):

<!-- doctest-expect-error: E0377 -->
```iron
func width(k: String, n: Int) -> Int {
    return k.len() + n
}

func drain(var xs: [String]) -> Int {
    xs = []
    return 0
}

//iron:borrow
func main() {
    var xs = ["a long enough name", "another"]
    println("{width(xs[0], drain(xs))}")
}
```

The rule in full:

- *An operand is in use by value* when its type owns memory (a `String`, a
  list, a map, a set, an object or enum with such a part, an optional of
  one, a handle) and the operation receives the value: an argument of a
  value parameter, the receiver of a `readonly` method or of a method on a
  handle, an operand of an operator or an interpolation, the list or map of
  a subscript, the receiver and the arguments of a built-in accessor
  (`get`, `get_or`, `contains`, `len` and the like). A number, a Boolean or
  a pointer is not in use: reading it again later is the plain read of a
  value.
- *An operand is in use by address* when the operation receives where it
  is (a `var` argument, the receiver of a method that changes it, the left
  side of a compound assignment) and where it is can move: an element of a
  growable list or of a map, the payload of an optional, a place behind a
  handle. A variable or a field of a variable does not move: `p.bump(f(p))`
  and `xs.push(f(xs))` are accepted, and the method runs on what `f` left.
<!-- unreleased -->- *A view written as an operand* of a list, an array or a `String` that
  lies behind a `shared` handle (`show(lib.b.items.view(), f)`,
  `gx.title.bytes()`, a slice of such a view, a view a function makes of
  one) puts the handle it was read through in use by value, as if the
  handle were the operand. A view retains nothing: the object lives only
  while the place the handle was read out of keeps it. A later operand,
  the function called or a function it runs that gives that place another
  handle, replaces a value around it or removes the element that holds it
  is rejected (`E0377`). A handle that is an element of a view the
  function was given lies in a list the function cannot name: any place
  a reference or a global reaches that can hold such a handle counts as
  that list. A handle that is the result of a call is kept by the
  statement, and so is the copy a map hands out. To keep the object for the call, bind the
  handle to a `val` and take the view through that (`val h = lib.b`,
  `show(h.items.view(), f)`). The compiled code keeps such a handle for
  the operation in every mode ("Operands kept in compiled code" below), so
  a program the checker does not check reads the object the view was taken
  of.<!-- /unreleased -->
- *A later operand changes a place* when evaluating it assigns the place or
  a place it is part of, adds to, removes from or replaces a list, a map or
  a set that holds it, or calls a function that does, directly or through
  what it calls. A value that is copied, replaced or dropped runs the
  `copy` and `drop` blocks of its type: what they change counts. A closure
  held by a `val` of the same function counts as what its body does; a
  call of any other function value counts as changing every place that is
  not a local of the function free of captures and pointers, and every
  place it is given as an argument (no function value has a `var` parameter, section 2.5, which the checker does not use yet). A value whose type is an
  interface, a function or a type parameter may run any `drop` or `copy`
  block of the program. A built-in that ends, replaces or copies the
  values in its receiver (`clear`, `remove`, `pop`, `put`, `set`, `free`,
  `copy()`, a slice) runs their blocks while it works on the receiver: a
  block that changes that receiver is rejected at the operation.
- Two places are the same when they are the same path from the same
  variable. A handle that is the result of a call is some object of its
  type. When one of them is reached through `self`, a `var` parameter,
  a pointer or a handle, they are also the same when the other may be the
  same storage by its type, or may hold it: a `var s: String` may be a
  field of the object another `var` parameter refers to, and `self` may be
  a part of a global. An object reached through a handle that is a local
  or a value parameter is not inside a value that is replaced elsewhere:
  the handle keeps it.
- A value stored by the operation is not in use: an argument of a
  positional construction, an element of a list, tuple or enum literal, a
  value given to `push`, `insert` or `put`. The store keeps its own copy
  or handle, taken when the operand is read.
- Replacing one element where it is does not change a growable list that
  is in use whole by an operation that has not started, and a change made
  through a handle is not a change of a place that holds the handle. A
  fixed array and a bounded vector are read element by element: replacing
  one of their elements changes them.
- The function called is held to the same rule for what it was lent: a
  call may not lend by value a place the callee itself changes during the
  call. This covers a global the callee assigns (`f(g)` where `f` assigns
  `g`), a lambda written in an argument or a named function given as one,
  which the callee may run (`xs.forEach(f)` and `xs.map(f)` included), and
  any other function value the callee runs, which counts as changing every
  global and every local that a closure or a pointer shares. When the
  function called is itself a value, it is such a function value, and it
  is an operand of the call like the arguments<!-- unreleased -->.
  An operand that is itself a function is read once,
  before the call runs, and is kept for the call wherever it was read from:
  a variable, a global, a field or an element. So a function value that is
  only possibly replaced, because another function value runs, is not in
  use: with `g` a mutable global of function type, `g(1)`, `xs.filter(g)`
  and `run(g)` are accepted, also when the function `g` holds gives `g`
  another one, which the next read of `g` finds. A change the call shows (a
  function named there, or a lambda written there, that assigns `g`) is
  rejected as any other. A task that assigns `g` while another reads it is
  a data race (`E0380`, section 6.9.8).<!-- /unreleased --><!-- released: : `g(1)` with `g` a mutable
  global of function type is rejected, since the function may replace `g`
  while it runs. A function called through a local binding is kept for
  the call. --> During the call, replacing an
  element whose type owns memory is a change of the list too: the callee
  may have read the element before. A method that changes its receiver is
  held to it for a receiver that is an element or lies behind a handle,
  whose address the change ends. An object behind a `shared` handle is
  exempt as a receiver: the method keeps it alive while it runs.
- A function that is given a function is held to what it lends while
  that function may run. When it hands the function on (its parameter, a
  `val` the parameter was put in, or a lambda that calls it) to a call of
  its own, or calls it, every place that call holds by value or by address
  is in use while the function runs, when the place lies under the
  receiver, under a `var` parameter, under a global, or behind a pointer or
  a handle. A call
  that gives such a function a lambda, written there or kept in a `val`,
  or a function by name, may not have it change that place (`E0377`; the
  program after this list).
  The same holds through any number of calls: a function that passes its
  function parameter to such a function lends what that one lends. Whether the inner
  call runs the function before it is done with the place is not asked.
  When the function is given a part of a value and not a variable
  (`visit(n.kids[i], f)`), what it lends of that part is lent of every
  value of the part's type. A function value of another origin (read from
  a field, an element or a `var`, the result of a call) counts there as
  changing every global and every local that a closure or a pointer
  shares, and nothing else.
<!-- unreleased -->
- An element of a view parameter is an element of the list the call gives
  a view of. A function that lends a place under such an element to a call
  of its own, or reads it for an operation, while that call or a later
  operand changes it (by its name, through what it calls, through a second
  view parameter, or by a function it is given) is not rejected where it is
  written: it cannot tell which list it is given. The call that gives the
  view is rejected (`E0377`) when the place the function holds and the
  place it changes are the same there, as `walk(xs.view())` is for a `walk`
  that calls `use(v[0].items)` with a `use` that replaces `xs[0]`, and
  `fill(xs.view(), xs.view_mut())` for a `fill` that reads through one
  view what it assigns through the other. A function that is given beside
  the view and called with it (`apply(walk, xs.view())`), a function bound
  to a `val`, a method called through an interface and a lambda whose
  parameter is a view are held to the same. A function value that nothing
  is known of where it is called (the result of a call, a value read out
  of a field or a list) may hold anything under a view it is given: giving
  it two views of one list, one of them writable, or a view beside a
  function the callee made, is rejected. The function that gives the views
  may be given as a value too: `call(ap, walk)`, with a `call(a, g)` that
  does `a(g)`, is `E0377` as `ap(walk)` is, through any number of functions
  that hand the two on. Where nothing is known of the giver (the result of
  a call, a value read out of a field or a list), it may give any view: a
  function that holds a place under a view it is given while it changes
  one is not given to it.
- A value given by value is lent with its lists: the call keeps what the
  value owns itself and pins its lists, and does not keep the elements of
  those lists. A function that holds a view of something in such an element
  (`val b = e.items[0].bytes()` with `e` a parameter) while it, or a
  function it calls, replaces or removes what the view is of under another
  name is not rejected where it is written. The call that gives the value
  is `E0377` on every build when the two are one place there, as
  `use(rows[0])`, and `for e in rows { use(e) }`, are for a `use` that
  calls a function which assigns `rows[0].items[0]`. A change of the value
  itself frees nothing the call uses, and one that resizes a list the call
  pins stops the program, as described above. Elements at two positions are
  not told apart. Of an object declared `nocopy` the call keeps nothing and
  pins nothing, so there a view of any part of it counts, a String of its
  own as well, and so does any change that ends what the view reads. Copy
  what is read (`b.to_string()`) before the change, or read it after.
<!-- /unreleased -->
- A call through an interface does what the methods that implement it in
  the program do.

A function that lends a place of its receiver while it runs the function
it is given:

<!-- doctest-expect-error: E0377 -->
```iron
func after(xs: [String], f: func() -> Void) -> Int {
    f()
    return xs[0].len()
}

object Shelf {
    var items: [String]
    init() {
        self.items = ["a long enough name"]
    }
    func run(f: func() -> Void) -> Int {
        return after(self.items, f)
    }
}

//iron:borrow
func main() {
    var s = Shelf()
    val n = s.run(func() {
        s.items = []
    })
    println("{n}")
}
```

`run` lends `s.items` to `after`, which runs the closure and then reads the
list the closure replaced.

*Operands kept in compiled code.* The rule above is the checker's, and
the checker runs only where it is asked to (section 6.9). A program it
does not check must not read freed memory either, so the compiled code
keeps an operand that is in use by value, in every mode:

- A `String`, a function value, a `shared` or `weak` handle, and an
  object, tuple, optional or enum that may be copied implicitly are held
  for the operation as a `val` binding would hold them, and let go when
  the operation is done. The operation is given the value the operand had
  when it was evaluated: with the program above, `width` receives
  `"a long enough name"` and `xs` is empty afterwards.<!-- unreleased -->
- A view keeps nothing by itself. The `shared` handle a view was read
  through where it is written as an operand (`show(gx.items.view(), f)`,
  `lib.b.title.bytes()`, a slice of such a view, a view a function makes
  of one), the nearest handle on the way to the list or the `String`, is
  held until the operation on the view is done. When the place the handle
  was read out of is given another handle meanwhile, the operation goes on
  reading the object the view was taken of, and a `drop` block of that
  object runs when the operation is done. This keeps the object and not
  the buffer of its list: a list that is changed where it is (`push`,
  `clear`) under a view of it is not kept.
- The elements of an array of fixed size and of a bounded vector, and the
  bytes of a short `String`, lie in the bytes of the value they are a field
  of. When that value is in an arena, the memory of the arena they lie in is
  kept until the operation on a view of them is done (`show(d.three, a)`,
  `use(p.t.bytes(), f)`). An arena that is reset, restored or replaced
  meanwhile goes on in other memory of the same capacity, so the operation
  reads what it was given, and the value itself is stale as after any reset.
  The memory is used again when the operation is done.<!-- /unreleased -->
- A list and a map are never copied implicitly (`E0328`). They are pinned
  for the operation instead, as a list is by a `for` loop over it: a later
  operand, or a function the callee runs, that would move or free the
  list's buffer (growing it past its capacity, `pop`, `remove`, `insert`,
  `clear`, replacing or freeing the list; for a map, `put`, `remove` and
  `clear` as well) stops the program with a panic. Replacing an element
  where it is, and adding within the capacity, are not stopped.
<!-- unreleased -->
- The list of a slice is pinned in the same way while its bounds run, and
  the list of `get_unchecked` while its index runs, as the list of a
  subscript and of `get` is: with a list `gs` of objects that each hold a
  list `items`, `gs[0].items[0..upto()]` stops the program when `upto`
  replaces `gs[0]`, which frees the list the slice was about to read.
- An array of fixed size and a bounded vector keep their elements in
  themselves, so there is no buffer to pin. The array of a subscript, of
  `get`, of `get_unchecked` or of a slice whose index or bounds run code
  is read after them instead, where the element then lies, when it is a
  variable or reached from one by fields and elements: in `g[bump()]` the
  element read is the one `bump` left in `g`. Indexes on the way to the
  array still run first, in the order they are written: `m[k()][f()]`
  calls `k`, then `f`, and reads `m` at the index `k` gave.
- The target of an element assignment, of `set` and of `set_unchecked` is
  a place, not a value, and is found after the index and the value have
  run, when it is a variable or reached from one by fields and elements:
  with `pick` replacing `gs[0]`, `gs[0].items[pick()] = v` stores into the
  list `pick` left in `gs[0]`, as `gs[0].items[pick()] += v` and
  `gs[0].items.push(f())` do. Indexes on the way to the list still run
  first, in the order they are written.
  A variable or a field that a null check or a type test narrowed is such
  a place too, here and in the item above: under `if s != null`,
  `s[pick(s)] = v` stores into the list `pick` left in `s`.
<!-- /unreleased -->
- An interface value, and an optional one, is never copied implicitly
  either. The place it was read from is held for the operation instead:
  when the value in it is released while the operation runs (the place is
  assigned, or what it lies in is replaced or freed), the release waits
  for the end of the operation. The operation goes on reading the value it
  was given; a new read of the place sees the new value; a `drop` block of
  the replaced value runs when the operation is done. This holds for a
  variable, a field (behind a handle or a pointer as well), a global, an
  element of a fixed array and an optional variable narrowed by a null
  check. An element of a list of interface values (`xs[i]`, `xs.get(i)`,
  `xs.get_unchecked(i)`, the variable of a `for` loop over the list) is
  held as well, and so is a place that lies in an element of a list
  (`xs[i].shape`): replacing the element or the place while the value is
  lent, by a value of the same type or of another, leaves the operation
  reading the value it was given.
- The list such an element is in may grow while the value is lent, and
  other elements may be inserted into it and removed from it (`push`,
  `insert`, and `pop` and `remove` of another element): the operation
  reads the value it was given, so a queue can be drained by index while
  the function that handles each element appends to it, whatever the
  capacity of the list is at that moment.

  ```iron
  interface Event {
      readonly func size() -> Int
  }
  object Fill impl Event {
      val qty: Int
      val tag: String
      readonly func size() -> Int { return self.qty }
  }
  var events: [Event] = []
  func handle(e: Event) -> Int {
      if events.len() < 100 {
          events.push(Fill(events.len(), "next"))
      }
      return e.size()
  }
  func main() {
      events.push(Fill(1, "first"))
      var total = 0
      var i = 0
      while i < events.len() {
          total += handle(events[i])
          i += 1
      }
      println("{events.len()} {total}")
  }
  ```

  ```output
  100 4951
  ```

  The element that is lent stays in its list for as long: `pop` or
  `remove` of that element stops the program with `remove() of an element
  that is in use` (`pop()` for `pop`), and `clear`, a new list in the place and freeing the
  list stop it with `list changed while one of its elements is lent by
  value`. A `for` loop over the list holds the whole list for itself
  (section 4.6), so under its variable growing the list past its capacity
  stops the program as in any loop. Giving the call a copy
  (`handle(events[i].copy())`) lets it change the list in any way.
- What the lent interface value owns is kept for the operation as well,
  so that a change of the value where it is (a method of the interface
  that changes its receiver, called on the place while the value is lent)
  frees nothing the operation reads. A `String`, a `shared` or `weak`
  handle and a function value it owns are kept: the operation reads the
  ones it was given, also after the method assigned the field. A list, a
  map, a set and a `Box` it owns are pinned like a list in use by value:
  a change that would move or free the buffer (growing it past its
  capacity, removing from it, clearing it, replacing it or what holds it)
  stops the program with the same panic, and replacing an element where it
  is, or adding within the capacity, is not stopped<!-- unreleased --> by the pin (a method of the value that writes inside one is stopped for a reason of its own, below)<!-- /unreleased -->.<!-- unreleased --> A map and a set are stricter: `put`, `add`, `remove`, `clear` and `take` under the pin stop the program, whatever the capacity and whether or not the entry was there, because the length the operation was given would no longer say what the table holds. A `StringBuilder` in an element of such a list, in the cell of such a `Box` or behind a handle, and one that is lent itself, is held where a view of its bytes is made: a function that made one of a parameter, of `self` or of what a lambda captured holds the buffer until the view can no longer be read, and a change that would move the buffer or give it away before that stops the program with the panic of a held builder.<!-- /unreleased --> This reaches the
  parts inside an object, a tuple, an optional, a fixed array, an enum
  and another interface value that the value holds. A value in an element
  that `remove` or `insert` shifts inside a bounded vector stays held
  where the element went: replacing it there keeps it for the operation.
  `remove` and `pop` hand the element they take out of a bounded vector
  to a new owner, and a value that moved to a new owner cannot be kept in
  that way: when the element, or a value in it, is in use by an operation
  or by an arm of a `match` that is still running, the program stops with
  `remove() of an element that is in use` (`pop()` for `pop`). `reverse()`
  moves the elements of a list, of an array of fixed size and of a bounded
  vector where they are, and a value that is held follows its element: it
  is released where the element went.
- A part of the lent interface value whose release runs code cannot be
  kept or pinned in that way: an object with a `drop` block, a lock or a
  channel that the value holds by value (in a field, or inside an object,
  an optional, a tuple, an array of fixed size or a bounded vector it
  holds). There is one of it, the operation reads the bytes it was given,
  and its `drop` block does not run under the operation. Replacing or
  dropping such a part where the value is (a method of the interface that
  assigns the field, called on the place while the value is lent) stops
  the program with `a part of a value that is in use was released`,
  before the `drop` block runs; moving it out with `take()`, `pop()` or
  `remove()` stops with the panic of that operation. Assigning the whole
  value is not stopped: the value it replaces is kept for the operation,
  as described above, and its parts are dropped when the operation is
  done. The same holds for an element of a list of interface values that
  is lent, and for the variable of a `for` loop over such a list where
  the variable is a copy of the element. <!-- released: A large value that is lent where
  the variable keeps it (below) is read there, and replacing a part of it
  is not stopped. --><!-- unreleased -->A large value
  (one kept behind a pointer, below) is read out of a copy as well, and
  replacing or dropping such a part where the variable keeps it stops the
  program in the same way.<!-- /unreleased -->
<!-- unreleased -->
- A value of any other type that is lent by value and holds such a part
  in its own bytes (an object, a tuple, an optional, an enum or an array
  of fixed size that holds an object with a `drop` block, a `nocopy`
  object, a lock or a channel, or an interface value whose implementor
  does; such an object lent itself) is guarded in the same way for the
  operation: an argument of a call of a function, of a function value or
  of a method, the receiver of a method that does not change it (written
  `x.m()` or `T.m(x)`), and the element a list stage (`forEach`, `map`,
  `filter`, `reduce`) hands to its function.
  Replacing or dropping the part where the value was read from (in a
  variable, a field, through a handle, in an element of a list, of an
  array of fixed size or of a bounded vector, also after the list grew)
  stops the program with `a part of a value that is in use was released`,
  before the `drop` block runs, and `take()`, `pop()` and `remove()` stop
  with their own panic. Nothing keeps a value of these types that is
  replaced, so assigning the whole value while it is lent, clearing or
  replacing the list it is an element of, and a callee that assigns the
  place it was lent from its own parameter stop the program as well.
  What releases no such part goes on: another value or another element is
  changed, a field of the value that is no such part is assigned, the list
  grows or loses another element, the result of the call is assigned to
  the place when the call is done. A value that is copied for the call
  (its copy runs no `copy` block and counts what it shares) is not
  guarded: the operation reads the copy, which is dropped after it. What
  `get` and `get_unchecked` lend from a list is guarded as the element
  `xs[i]`, whatever the index is. A value bound with `heap` or kept in an
  arena is guarded where its handle points, the object behind a `shared`
  handle or a pointer when it is the receiver itself, an element read
  through a view (`v[0]`, `xs.view()[0]`) in the list or the array the
  view is of, and a field read through a pointer a call returns
  (`at().part`) behind that pointer. An element of a list that is laid
  out in columns (`layout: soa`) is guarded in its columns, and the guard
  follows the element when the list grows or other elements are inserted
  and removed, as in a list in rows. Such an element that holds a `nocopy`
  object, a lock or a channel is lent to a call where it lies, and there
  the list may not grow, or gain or lose an element, until the call is
  done. Not guarded: a part read
  through a `shared` handle a call returns (`make().part`).
- A value of these types whose only such part lies in an interface value
  it holds (it holds no object with a `drop` block, `nocopy` object, lock
  or channel in its own bytes) is given to the operation as its bytes, and
  what it owns is kept for the operation as for a value that holds any
  other interface value: a `String`, a handle and a function value are
  kept, and a list, a map, a set, a `Box` and a large value of the
  interface are pinned, so a change that would free one stops the program
  with `list changed while a pointer to one of its elements is in use`.
  An enum of this kind that is read from a variable, a field or an element
  of an array of fixed size is kept like the interface value itself:
  assigning the whole enum while it is lent is not stopped, the value it
  replaces is kept for the operation, and its parts are dropped when the
  operation is done. A method that changes a `nocopy` object in an
  interface value that such a value holds stops the program as the next
  paragraph describes for the interface value lent on its own.
- Nor can an object declared `nocopy` be changed where it is while the
  operation reads the value it is in. The operation reads a copy of the
  bytes of the lent interface value, and for an object declared `nocopy`
  (other than a `Box`) that copy is a second set of bytes of an object
  there is one of: the operation would go on reading it as it
  was, and be told that a connection is usable after `close()` ran. So a
  method that changes its receiver, called on such an object where the
  value is kept (a method of the interface called on the variable, the
  variable given to a `var` parameter, a method of the object itself)
  while the value is lent (also by a later operand of the same call, as
  in `show(l, l.step())`), stops the program with `an object that is in
  use was changed`, before it changes anything, also when the method
  changes only a plain part of the value beside the object. A method that does not
  change its receiver is not stopped, nor is a change made before the call
  or when it is done, a change of another value, a method of an object the
  value is only a field of, or assigning the whole value (which is kept
  for the operation, as above). The same holds for an element of a list of
  interface values that is lent, and for the variable of a `for` loop over
  such a list that is given to a call; the loop itself reads what the
  method left. A large value (one kept behind a
  pointer, below) is stopped in the same way, and so is the variable of a
  `for` loop whose element holds such an interface value ("The loop
  variable kept in compiled code", above).
  An interface value whose type holds no such part is read as it was at
  the call and is not stopped either.
- Nor can a method write inside a list, a map, a set or a `Box` of a lent
  interface value while the operation reads the value. The operation reads
  a copy of the bytes of the value, and a list, a map, a set and a `Box`
  the value owns are not copied: after such a write the operation would
  read the plain fields as they were and the list as it is now, two
  answers in one value. With `func f(s: Shape) -> Int` that calls
  `g.grow()` and then returns `s.area()`, where `grow` adds 100 to a
  number of the value and assigns an element of a list the value owns,
  `f(g)` would return a sum the value never had. So a method of the value,
  or of an object the value holds by value, called where the value is
  kept while the value is lent (also by a later operand of the same call,
  as in `show(g, g.step())`: write `val n = g.step()` before the call),
  stops the program with `a value that is in use was changed` when it
  reaches a statement that may write inside such a part: an element
  assigned, a method that changes it called on the list or on an element
  of it, the list handed on to a function. A method that only replaces
  parts of the value is not stopped, and the operation reads the value as
  it was at the call: a number, a `String`, an enum, a field of an object
  held by value, an element of an array of fixed size (replacing a whole
  list, map, set or `Box` is stopped by the pin, as above). Nor is a
  method that does not change its receiver, a path of a method that
  reaches no such statement, a change made before the call or when it is
  done, a change of another value, or assigning the whole value. This
  holds for an interface value in a variable, a field, an element of an
  array or of a list of interface values, small or large, and for the
  variable of a `for` loop over such a list that is given to a call; the
  loop itself reads what the method left.
- The same holds for every value that owns a list or a `Box` and is read
  by value, and for every statement that writes there, not only for a
  method of an interface value. An object of a concrete type, an enum, a
  tuple, an optional or an array of fixed size of them that is given to a
  parameter that is not `var`, or is the receiver of a `readonly` method
  (also one called through an interface that declares the method without
  `readonly`),
  is read from a copy of its bytes that shares the elements of each list
  and what each `Box` holds with the place the caller keeps the value in.
  While the operation runs, a statement that writes one of those elements
  where it is stops the program with `a value that is in use was
  changed`: an element assigned (`w.xs[0] = 70`, `w.xs[0] += 1`,
  `w.ps[0].a = 1`), by name or through a `var` parameter that was given
  the list or the element (also one that was given it before the call
  started), a writable view of the list written or filled, `sort`,
  `reverse`, a method of an element that changes it, what `unwrap()` of a
  `Box` hands out written. With `func through(s: Wide, f: func() -> Void)
  -> Int` that calls `f` and then returns `s.xs[0] + s.r`,
  `through(w, func() { w.xs[0] = 70 })` stops, and
  `through(w, func() { w.r += 100 })` returns the sum as it was at the
  call: a number of the value itself is the callee's own copy. A later
  operand of the same call counts as under the call (`show(w,
  put(w.xs))`), and so do the turns of a parallel `for` in the callee,
  whichever thread runs them. Adding to a list within its capacity is
  not stopped (the operation reads the number of elements it was given),
  nor is a write to another value, to a list of the function's own, or
  before the call or when it is done. An array of fixed size whose
  elements own lists is copied in depth where the callee is one that
  writes, and its callee reads the value as it was. What an element owns
  in memory of its own is shared the same way and stops the same way: an
  inner list, the lists of an element that is an object, what a `Box` in
  an element or in the payload of an enum holds, an interface value in
  an element, a `StringBuilder` in an element. So is what a value of a
  `Map` owns where the map lends the value (one that is or holds a `Box`,
  an interface value or a `nocopy` object): with a `Map[Int, Box[Pt]]` in
  the value, `w.m.get(0).unwrap().a = 70` stops. A write by another
  task counts as well when the operation waits for it: the task was
  started, or was sent a message, while the operation runs, it writes, and
  the operation goes on only after that. A task started there that its
  block always awaits stops where it writes; any other stops the code that
  waits for it, at the `await`, where the pool it runs on ends, or at the
  `recv` (or the `send` into a full channel, or the `next` that finds the
  channel closed) that a message of the task
  lets go on, when the operation is still running there. The order may
  pass through other tasks. A task that is waited for after the operation
  is done stops nothing, whenever it wrote. What a `Mutex` or an
  `RWLock` in the value guards is shared by everybody who holds the lock,
  the operation included: setting it while the operation runs is not
  stopped, and the operation reads what the lock guards as it is then. Nor
  is a write through a pointer that was cast to another type with
  `Ptr.cast`.
- An operation that may be ordered after a write of another task by a
  lock or an atomic number is given a copy of what the value owns, and
  nothing written where the value is kept stops it or is seen by it.
  That is an operation that takes a `Mutex` or an `RWLock` or loads an
  atomic number while it runs, itself, in anything it calls or in a
  later operand of the same call. In a program that asks tasks to stop
  (section 7.6), `Tasks.cancelled()` and the waits that end early for a
  request count as such a load. A call of a function value, of a
  method of an interface and of an `extern` function counts as one that
  may, in a program that has a lock, an atomic number or an `extern`
  function; so does waiting for a task or a message in a program that
  has a lock or an atomic number, because the task that is waited for
  may have gone on from one. With `func go(v: Wide) -> Int` that starts
  a task which writes `w.xs[0]` and then sets a flag under a `Mutex`,
  waits until the flag is set and returns `v.xs[0] + v.r`, `go(w)`
  returns the sum as it was at the call. The copy is made when the
  operand is evaluated, before the callee takes the lock: a value that
  another task writes under that lock is read outside it, so take the
  lock before the call, or give the callee the place with `var`. The
  copy runs no `copy` and no `drop` block. A `String`, a `shared`
  handle, a function value, a lock and a channel in the value are named
  by the copy and not copied. A program that starts no task copies
  nothing, unless it is a compiled library or uses one: what the other
  side does is not known. A list, a map and a set that are given on
  their own are lent and not read by value (section 6.4): the operation
  sees what is written in them. Still shared, so that the bullets above
  hold and a write that a lock orders is seen: a list, a map or a `Box`
  whose elements are or hold a file, an object with a `drop` block or
  one declared `nocopy` (such a part that lies in the value itself is
  copied, and releasing it where the value is kept while the operation
  runs stops the program, as above); a value that a parameter borrows
  because the only thing it owns is a `nocopy` part (section 6.7); the
  value given to an operation
  that returns a pointer or a view, or leaves one in a `var` argument;
  a value that the operation, or what it calls, writes inside through the
  pointer `unwrap()` or `Ptr.of` gives, or keeps such a pointer into;
  the subject of a `match` and the variable of a `for` loop during its
  round.
- An object of a concrete type given to a parameter of interface type is
  converted to the interface where the call is written, and the callee
  reads the interface value that was made: a copy of the object as it was
  when the operand was evaluated. The two rules above hold for the object
  where it is kept as they do for a variable of the interface type. With
  `func use(l: Link, f: func() -> Void) -> Bool` that calls `f` and then
  returns `l.usable()`, and `var t = Tcp()` of a type that is declared
  `nocopy` or holds such an object, `use(t, func() { t.close() })` stops
  the program with `an object that is in use was changed` when `close()`
  is called; when `Tcp` owns a list and `close()` writes inside it, with
  `a value that is in use was changed`. This holds for an object in a
  variable, a field, an element of a list or of an array of fixed size
  and the variable of a `for` loop, given to a function, a method, a
  function value, a method of an interface or an init, also where the
  parameter is optional, and for a change made by a function value, by a
  function the callee calls or by a later operand of the same call. An
  object that holds neither (numbers, a `String`) is read as it was at the
  call and nothing is stopped. It holds as well for an object behind a
  `heap` binding, for an element of a `layout: soa` list (which cannot
  grow past its capacity, or have elements inserted or removed, while
  the call runs) and for an object reached through the pointer
  `unwrap()` of a `Box` hands out: freeing that `Box` while the call
  runs stops the program with `a part of a value that is in use was
  released`. An object in one of those places, or in a bounded vector,
  that owns a list or a `Box` is stopped where an element is written, by
  the rule above.
<!-- /unreleased -->
- The operation reads the lent interface value as it was when the operand
  was evaluated, whatever type the value holds and however large that type
  is: with `func read(a: Shape, f: func() -> Void) -> Int` that calls `f`
  and then returns `a.size()`, `read(s, func() { s.grow() })` returns the
  size `s` had before `grow` ran, and `s` has grown when the call is done.
  A change made to the variable where it is, by a method of the interface
  that changes its receiver, is seen by a new read of the variable and not
  by the operation that was given the value before the change. The same
  holds for an interface value inside a value that is lent (a field of an
  object, an element of a fixed array) and inside an element of a list of
  interface values. <!-- released: An interface whose values can hold a lock, a channel,
  a file, a `nocopy` object other than a `Box`, or an object with a `drop`
  block is the exception: a large value of it is lent where the variable
  keeps it, and the operation sees such a change. --><!-- unreleased -->A value whose implementor holds
  a `nocopy` object other than a `Box` is the exception: a
  change of it where the variable keeps it while it is lent to a call
  stops the program, as described above. The binding of an arm of a
  `match` on such a value reads it as it was when the `match` started,
  whatever the size of the implementor. A value that holds a
  lock, a channel, a file or an object with a `drop` block is read as it
  was like any other.<!-- /unreleased --> (A list, a map,
  a set and a `Box`
  the value owns are not copied: what the operation reads in them is what
  they hold when it reads, and a change that would move or free them is
  stopped, as described above.)<!-- unreleased --> A method of the value that writes inside one while the operation runs is stopped as well, as described above.<!-- /unreleased -->
- A function holds what it was lent for as long as it runs when its own
  body may change a place that is not its own (it assigns a global, a
  field or an element of something it did not create, or calls a function
  that does): a parameter taken by value that is a `String`, a function
  value, a `shared` or `weak` handle, or an object, tuple, optional or enum
  made of such parts and of plain values only. The parameter keeps the
  value it was given: with `func f(k: String)` that assigns the global `g`
  and then reads `k`, `f(g)` reads the string `g` held when the call was
  made. Nothing is retained at the call. A list or a map lent to such a
  function is pinned by the caller for the call, and the function stops
  with the same panic when it changes that list or map.
- The other values lent to such a function are kept by the caller for the
  call, whatever the operands of the call are: the function may assign the
  place itself, or run a function value it finds in an object, a list, a
  global or its receiver. The place of an interface value, of an optional
  one, and of an enum whose payload is recursive or holds a list is held
  as described above. An optional or an object that holds such an enum, a
  fixed array of values that own memory, and such an enum read from an
  element of a list are held as a `val` binding would hold them. A call of
  a function that changes no place but its own variables keeps nothing.
- A value that is not copied for a call is kept by what it owns: an
  object, a tuple, an optional, an enum or a fixed array that owns a list,
  a map or a set or holds an interface value; a set; an optional list, map
  or set; and, when the only reason is what the called function does, an
  object with a `copy` or a `drop` block, which a call does not run. This
  holds for an argument and for the receiver of a `readonly` method. A
  `String`, a `shared` or `weak` handle and a function value it owns are
  kept: the operation reads the ones it was given, also after the place
  was assigned. A list, a map, a set and a `Box` it owns are pinned like a
  list in use by value: a change that would move or free the buffer
  (growing it past its capacity, removing from it, clearing it, replacing
  it or the value that holds it) stops the program with the same panic,
  and replacing an element where it is, or adding within the capacity, is
  not stopped.<!-- unreleased --> A map and a set are stricter: `put`, `add`, `remove`, `clear` and `take` under the pin stop the program, whatever the capacity and whether or not the entry was there, because the length the operation was given would no longer say what the table holds.<!-- /unreleased --> With `func first(c: Crate) -> String` that assigns the
  global `g` and then reads `c.items[0]`, where `Crate` owns the list
  `items`, `first(g)` stops with that panic; when it assigns only
  `g.tag`, a `String`, it runs and reads the tag `g` had when the call
  was made. No value is copied and no `copy` block runs; a `drop` block
  runs when the place is assigned, as for any assignment. A call of a
  function that changes no place but its own variables keeps nothing.
- A value that owns a `Box` (in a field, an optional, the payload of an
  enum or an element of a fixed array, or the `Box` itself) is not copied
  for a call either: its parameter borrows it (section 6.7). It is kept
  by what it owns in the same way, and the operation reads the value as it
  was when the operand was evaluated, a number in it included: with
  `func read(x: Boxed, f: func() -> Void) -> Int` that calls `f` and then
  returns `x.n`, where `Boxed` owns a `Box`, `read(b, func() { b.set(2) })`
  returns the `n` that `b` had before `set` ran, and `b.n` is 2 when the
  call is done. The same holds for the receiver of a method that does not
  change it, and for a change made by a later operand of the same call or
  by the called function itself. The cell of the `Box` is pinned for the
  operation: replacing or freeing the `Box`, or assigning the variable,
  the field or the element that holds the value, stops the program with
  the same panic. What lies in the cell is not copied: the operation reads
  what the cell holds when it reads. <!-- released: A value that also holds a lock, a
  channel, a file, a `nocopy` object other than a `Box`, an object with a
  `copy` or a `drop` block or an interface value is the exception: it is
  lent where the variable keeps it, and the operation sees a change made
  to the variable there. --><!-- unreleased --> A value that also holds, in its own
  bytes, a lock, a channel, a file, an object declared `nocopy` other than
  a `Box`, an object with a `copy` or a `drop` block or an interface value
  is lent in the same way: the operation reads the value as it was when
  the operand was evaluated, a plain field of it included, whether the
  value is read from a variable, a global, a field, an element of a list,
  of an array of fixed size or of a bounded vector, or the variable of a
  `for` loop. Such a part is still the caller's where the value lies.
  Releasing it there while the operation runs (assigning the variable or
  the part, when the part is a lock, a channel or has a `drop` block)
  stops the program with `a part of a value that is in use was released`.
  Changing an object declared `nocopy` there stops it with `an object that
  is in use was changed`: there is one such
  object, and the operation would go on reading it as it was. That is a
  method that changes it, an assignment to a field or to an element of an
  array in it, a field of it given to a `var` parameter, a method that
  changes a part of it, a list in it that grows or shrinks, an array of
  fixed size or a bounded vector in it that is sorted or reversed, and an
  assignment that replaces the object, alone or with the value that holds
  it, also through a writable view. So is a method of an array of fixed
  size or of a bounded vector of such objects, or of values that hold
  one, when the array lies in the value: `set` and `clear` replace or
  release them, and `reverse`, `sort`, `pop`, `remove`, `insert` and
  `take` move them. When the value is an element of a list, the list may
  grow and its other elements may be inserted and removed; clearing,
  replacing or freeing the list stops the program with `list changed
  while one of its elements is lent by value`. The variable of a `for`
  loop, and the element a `forEach`, `map`, `filter` or `reduce` of an
  array of fixed size or a bounded vector gives its function, stand
  for the element where it lies when the call starts: the list or the
  array may have been reversed, or a bounded vector may have gained and
  lost other elements, since the loop began. Where the element was replaced before the call, the object that
  was given is in the array no more, and changing the new one stops
  nothing. An element that `pop`, `remove` or `take` handed out during the
  loop is followed to where it was stored: changing or replacing the object
  there while the call runs stops the program. Such an object is known by its value. Two
  that own no memory and are equal in every field are not told apart, and
  one that was changed after it left is told from others of its type by its
  `val` fields; where nothing tells them apart the program stops. The same holds for the
  variable of a loop over a view, which stands for the element the view
  read when the round began, and for a view of an array in the variable of
  another loop, which stands for the array in the element of that loop. A
  lambda or a task that captured the variable and lends it to a call lends
  the same element. An object declared `nocopy` that is lent out of a view
  of an array in the variable stands for the one in the element too, and
  so does each element of such a view that is given to a call, where a
  change of their order counts as well. A
  `StringBuilder` is an object declared `nocopy`: pushing to it, reserving,
  clearing or finishing it is a change. Taking a pointer to a place in
  the object (`Ptr.of`) or a writable view of an array in it counts as
  the change, since what is written through them is written unasked. A
  plain field of the value beside that object may be changed. A value that is itself an
  object declared `nocopy`, a lock, a channel or a file is borrowed
  (section 6.7): the operation reads it where it is kept and sees a change made there. An object behind a `heap` or an arena binding is lent as the
  same object in a variable is: given by value, it is read when the operand
  is evaluated, before the later operands run. The variable of
  a `for` loop is not where the object is kept: an object declared
  `nocopy` in it, or that is the element, is the loop's copy when it is
  given to a parameter of its own type or is the receiver of a method, so
  changing it where the list or the array has it stops the program with
  `an object that is in use was changed`, as for a value that holds one.
  Replacing the object there is no such change: the loop keeps what its
  copy owns, and where nothing else stops the program (`a part of a value
  that is in use was released`) the call goes on with the object it was
  given.
  A `forEach` over a growable list gives its function the element where
  the list has it, and the function sees the change.<!-- /unreleased -->
- The element that `forEach`, `map`, `filter` or `reduce` hands to its
  function is an operand of a call of that function, and is kept for the
  call as the variable of a `for` loop given to the function would be: a
  `String`, a handle and a value whose copy takes counts are held by the
  function; an element that is a list, a map or a set is pinned; the
  place of an interface value or of an enum is held; any other element is
  kept by what it owns. With `var xs: [Crate]`, where `Crate` owns a
  list, `xs.forEach(func(c: Crate) { xs[0] = Crate(5) ... })` stops with
  the panic of a list in use when the assignment would free the list
  `c` owns; over a list of an enum or of an interface type the function
  goes on and reads the element it was handed, and the replaced value is
  released when the call is done. The list is in use for the whole stage,
  as it is for a `for` loop. A `filter` keeps a copy of the element as it
  is when its function has returned. A fixed array and a bounded vector
  are in use element by element for the whole stage: what every element
  owns is kept, the stage reads the elements it was given, and replacing
  any of them stops the program when that would free a list, a map or a
  set the element owns.<!-- unreleased --> Each element is in use until
  the function has returned for it, as in a `for` loop over the array: one
  the stage is done with may be replaced. An interface value or an enum
  that is replaced in an element the stage has still to read is read as it
  was, also when it owns a list or a `Box`, and is released when the
  function has returned for that element.<!-- /unreleased --> A stage over a temporary list, or
  over a local list that no closure shares, keeps nothing: no function
  can name its elements.<!-- unreleased --> A function that captures a writable view names the
  elements of the list the view is of: a stage over a local list that is
  given such a function keeps its elements as it does for a list a
  closure shares. An element that holds an interface value one of
  whose implementors holds a `Box`, a lock, a channel or a `nocopy`
  object is kept for its turn by what it owns, as the variable of a `for`
  loop over the list is: the function reads the element it was handed
  when a function value it runs replaces the element, or the interface
  value in it, where it is. A fixed array or a bounded vector is in use
  element by element here too, whether its elements hold a `Box`, a
  lock, a channel or a `nocopy` object in a field of their own, hold
  such an interface value or are one: the stage reads the elements it
  was given, also when the object that holds the array is replaced, and
  replacing an element it has still to read stops the program when that
  would free a `Box` in a field of the element, as it does for a list, a
  map or a set. A part whose release runs code (a lock, a channel, a
  `nocopy` object, an object with a `drop` block) is guarded while the
  element of a list is lent, as for any value lent by value: replacing it
  stops the program. Over an array an object with a `drop` block is
  guarded until the function has returned for its element, as in a `for`
  loop over the array; a lock and a channel are kept and may be replaced,
  and a `nocopy` object without such a block may be replaced in any element
  but the one the function is running for. The value a `reduce` is started with is
  the accumulator's own: a `shared` handle read from a variable is
  another reference to what the variable names, and the variable keeps
  its own.<!-- /unreleased -->
- The function that `forEach`, `map`, `filter` or `reduce` is given is
  read once, before the first element, and kept for the whole stage, as
  the function value of an ordinary call is kept for the call. With
  `var f: func(Int) -> Int`, a function that assigns `f` while
  `xs.map(f)` runs it goes on running, with what it captured, for every
  element; the function put in `f` runs for the next stage that reads
  `f`.

An operand is kept when something that runs before the operation is done
could free it: a later operand that is a call, a construction or anything
else that runs code of the program; a function value among the operands of
a call, which the callee may run; a call of a function of the program that may change a place that is not its own, as described above; a call of a function value, for the
function value itself when it is read from a field, a global or an element
(the function may replace the place it is kept in while it runs). It is
not kept, and costs nothing, when the later operands are constants,
variables, field and element reads, arithmetic on those, `len()`, a
built-in method of `String` on such values (`s.byte_at(i)`), or a lookup in
a map or a set with a number, a Bool or a `String` for key and a number or
a Bool for result (`m.get(k)`, `m.has(k)`), or
when the operand is a part of a variable of the function itself that owns
its value, is reached through no handle or pointer, is shared with no
closure and is not named by the later operand that runs code: nothing else
can change it.<!-- unreleased --> Such a part is kept all the same when the call gives the
callee the address of the variable, or of a part of it that the operand
lies in or holds (a `var` argument, the receiver of a method that changes
it): the callee reaches it through that address. `xs[0].absorb(xs[0])`
keeps what the element owns, so a method that replaces a `String` of its
receiver reads the one it was given, and a method that grows a list of
its receiver stops the program, as it does when `xs` is a global. What
`get` of a list lends is the element where the list keeps it wherever it
is an argument, as `xs[i]` is: `xs[0].absorb(xs.get(0))` is the call
above. What `get` of a map lends, and an element of a list laid out in
columns, is given as a copy of its bytes, and what that copy owns is kept
for the call. A writable view is a second way to the list it is a view of:
beside an operand that is a writable view of elements that own memory, or
a lambda that captures one, and before a later operand that names one,
such a part is kept as it is when it is read from a global. With
`func cl(g: In, m: ViewMut[In])` that assigns `m[0]` and then reads `g`,
where `In` owns a `String` and a list, `cl(gs[0], gs.view_mut())` stops
with the panic of a list in use when the assignment would free the list
`g` owns; when `cl` assigns only `m[0].label`, the `String`, it runs and
reads the label `gs[0]` had when the call was made.<!-- /unreleased -->

Not kept, and so not protected where the checker does not run: an operand
in use by address (a `var` argument, the receiver of a method that changes
it), an interface value that is an element of a list,
and a collection changed by the `drop` or `copy` block of its own elements
while a built-in works on it. The checker rejects each of these where it
runs.

Write the later operand first to fix such a call (`val n = drain(xs)`,
then `width(xs[0], n)`), or pass a copy (`xs[0].copy()`).

This rule is checked where borrow checking is on (section 6.9.1). A
program built without it is not checked and can read freed memory in these
calls.

**A match arm and its subject.** An arm of a `match` that binds a payload
does not always copy it. A payload that owns a list, a map or a set, that
is or holds an interface value or a `nocopy` part, or that is a value of a
recursive enum is read where the subject keeps it, and the binding of an
arm of a type match on a local variable is the variable itself, read as
the type the arm names. Such a binding is a *view* of the subject. A
`String`, a number and an object of plain fields are copied into the arm.
A subject that is the result of a call, including `m.get(k)` of a map that
hands out a copy, belongs to the match and cannot be replaced.

An arm may not replace the subject of its `match` while it reads a view:

<!-- doctest-expect-error: E0377 -->
```iron
enum State {
    Idle,
    Running(String, [Int]),
}

object Runner {
    var state: State
    var total: Int

    init() {
        self.state = State.Running("job", [1, 2, 3])
        self.total = 0
    }

    func finish() {
        match self.state {
            State.Running(name, steps) -> {
                self.state = State.Idle
                self.total = steps.sum()
            }
            State.Idle -> println("idle")
        }
    }
}

func main() {
    var r = Runner()
    r.finish()
}
```

The assignment frees the list `steps` refers to. Finish with the payload
first (`self.total = steps.sum()`, then `self.state = State.Idle`), or
copy what is needed (`val kept = steps.copy()`). The rule in full:

- *The subject is a variable or a path of fields* (`s`, `self.state`,
  `w.slot.state`, a global), and the arm replaces it or a place it lies
  in: by an assignment, by a function or method it calls, by a lambda
  written in the arm, by `free` of the object it is a field of. Reading a
  view after that is `E0377` **on every build**, with or without borrow
  checking; only `--no-borrow-check` on the command line and
  `//iron:noborrow` waive it. "After" follows the order of evaluation: an
  arm that replaces the subject as the last thing it does is accepted, a
  change in one branch does not count in the other, and a change in a
  loop counts for the next round. A number or a Boolean read out of a
  view is a value from then on (`use(steps[0], reset())` is accepted).
- *What reads a view.* Naming it; a `match` on it or a `for` loop over
  it; a pointer, a `View` or a function value made out of it (`val p:
  *Token = t`, `val v = steps.view()`, `val f = func() { ... steps ...
  }`), wherever that is used; a task that names it, from its `spawn`
  until it is awaited; and a call that is given the view and itself
  makes the change (`self.handle(steps)` where `handle` assigns
  `self.state`): the parameter refers to the payload until the call
  returns, as for the operands above.
  <!-- unreleased -->It does not matter whether what is made of the view has
  a name: a slice, a `view()` or the result of a function written as an
  argument, in a loop header or in an operand
  (`use(steps.view().slice(0, 1), reset)`) reads the payload as the view
  bound to a `val` does, and a lambda given to a call beside a function
  that replaces the subject reads what it names when the callee runs it.
  A callee that runs that lambda before it changes the subject is
  accepted.<!-- /unreleased -->
<!-- unreleased -->
- *A view kept past the arm*, in a variable of the function
  (`keep = steps.view()`), stays a view of the payload it was made of. It
  is held after the arm as it is in it, in later rounds of a loop too, and
  entering the `match` again does not renew it. It ends when the variable
  is given another view, by an assignment or by a function that assigns
  it on every way to its end. A change of the subject before the view was
  made does not count, unless a task that was not awaited makes it. A
  function value of unknown origin that runs while such a view is kept may
  change a global or a variable that a closure shares: reading the view
  after the arm is then an error on every build. When the subject lies in a growable list the pin
  ends with the arm, so a list replaced or cleared after the arm by a
  function that names it is an error on every build when the view is read
  afterwards; one that is only added to keeps every payload where it is,
  and is `E0377` where borrow checking is on.
<!-- /unreleased -->
- *The subject is an element of a growable list, or lies in one*
  (`xs[i]`, `xs.get(i)`, `rows[i].state`). The list is pinned while an
  arm that binds a view runs, as it is for the body of a `for` loop over
  it (section 4.6): removing from it, clearing it, replacing or freeing
  it, or growing it past its capacity, in the arm or in what it calls,
  is a panic (`list changed while a pointer to one of its elements is in
  use`), whether or not the arm reads the payload again. Where borrow
  checking is on, the change is `E0377` at compile time. An arm that
  binds no view (`Slot.Empty -> xs.clear()`) is not pinned. Assigning
  the matched element where it is (`xs[i] = v`), or an element of a
  fixed array or the array itself, moves no buffer and no pin sees it:
  it follows the first rule and is an error on every build when a view
  is read afterwards. The index is not compared, so `xs[j] = v` counts
  as the element that was matched. A `match` on what `m.get(k)` lends
  keeps the table pinned in the same way (section 6.7).
<!-- unreleased -->
- *A view of the payload that is kept past the arm* (`keep = steps.view()`
  with `keep` declared around the `match`) is a view of the subject like
  one taken of a list by its name. The arm holds the subject only while it
  runs, so what a function changes after that is not held off, nor is what
  it changed during the arm once the arm has ended. A function that reads
  such a view after it ran a function it was given, or after it changed the
  subject under a second name, is not rejected where it is written: the
  call that gives a function which replaces the subject, or one variable
  for both names, is `E0377` on every build. Reading the view in the arm,
  or giving the variable another view first, is accepted by a plain check.
<!-- /unreleased -->
- *A change that only may reach the subject*: through another handle or
  pointer to the object that holds it, through a `var` parameter that
  may be given the same variable, or by a function value whose body is
  not known where it is called. This is `E0377` where borrow checking is
  on. A program built without it is accepted, and the generated code
  holds the subject for the arm: when the value the arm matched is
  released while the arm runs, the release waits for the end of the arm.
  The arm goes on reading the payload it matched; a new read of the
  subject, in the arm or in what it calls, sees the new value; a `drop`
  block of the replaced value runs when the arm ends. The hold is taken
  for every subject that other code can reach (a field of the receiver or
  behind a handle or a pointer, a global, a `var` parameter, a variable a
  closure shares, an element of a list or of a fixed array) and costs
  nothing for a subject that is a local of the function. The binding of
  a type match on a local variable that other code can reach (a `var`
  parameter, a variable a closure writes) is the variable itself until
  the variable is replaced, so a change a method makes inside the
  variable is seen through the binding; from the replacement on, the
  binding is the value the arm matched, read as the type the arm names,
  and the variable is the new value. A checked pointer made from such a
  binding refers to what the binding is when the pointer is made. Made
  before the replacement it refers to the variable, and is valid until
  the variable is replaced or the arm ends, whichever comes first; made
  after the replacement it refers to the value the arm matched, and is
  valid until the arm ends. A read through it after that stops the
  program like any read through a checked pointer whose storage has
  ended (6.4); it never reads the new value as the type the arm matched.
  (The binding of a type match on a variable nothing else can reach is
  the variable for the whole arm, and a pointer made from it is valid
  as long as the variable.) The variable of a `for` loop is such a
  subject too: the element it stands for can be assigned by a function
  the arm calls, and the binding of a type match on the variable is
  then the value the arm matched, as above (or, for an element that
  has an address of its own, the variable, whose value is kept until
  the arm ends). The hold follows an element that `reverse()` moves
  inside its list, and it covers an element of a list kept in columns
  (`layout: soa`) and a subject read with `get` at a computed index
  (`xs.get(i + 1)`: the index is evaluated once); a list reached through
  a computed index (`gs[f()].rows[0]`) is pinned for the arm like any
  other. `reverse()` of a list
  stops the program when a method that may change its receiver is
  running on an interface value kept in one of the elements, as an
  assignment of that value does: the method would go on with another
  element.<!-- unreleased --> A list of interface values stops in the same way while one of its
  elements is given to a `var` parameter, to a pointer parameter or to a
  method that changes it, from the moment the operand is evaluated until
  the call returns, also when a library made the call; a `for` loop over
  the list and an arm that reads an element do not stop it.<!-- /unreleased -->

**A type match on a place whose value cannot be copied.** The subject of
a type match that is not a local variable is a field, an element or a
global (`match self.shape`, `match xs[i]`, `match xs.get(i)`,
`match rows[i].shape`). When no value of the interface can be copied,
because one of its implementors is or holds a `nocopy` object, the match
is lent the value where the place keeps it, as a call is lent an operand
of interface type (above), from the `match` until the match is left, by
the end of an arm or by `return`, `break` or `continue`:

- There is one value and it has one owner, the place. Its `drop` blocks
  run once, when the place lets go of it, and not again when the match
  ends.
- An arm reads the value it matched. A value the arm replaces in the
  place (an assignment, a method or a function it calls, a function
  value) is kept until the match ends and released then; a new read of
  the place, in the arm or in what it calls, sees the new value.
- A list the subject is an element of, or lies in, is pinned until the
  match ends, with the panic described above for an arm that binds a
  view. Assigning the matched element where it is moves no buffer and is
  not stopped: the element it replaces is kept for the match.
  <!-- unreleased -->The list may also grow, be reversed, and gain and lose
  other elements; what stops is clearing, taking or replacing it, and
  removing the matched element. A map that lends the value
  (`match m.get(k)`) may not change at all.
  <!-- /unreleased -->
- A buffer the value owns (a list, a map or a set in a field of the
  implementor) is pinned in the same way, so a method that grows or
  frees it where the value lies, called on the place while the match
  runs, is that panic.

<!-- unreleased -->
- A `StringBuilder` in the bytes of the value (a field) is held for the
  match: adding to it past its capacity, `reserve`, `spare`, `finish()`
  or replacing it stops the program with the panic of a held builder
  (`StringBuilder changed while a for loop is reading the element it is
  in`). One behind a list or a `Box` of the value (`d.lines[0]`, a
  builder in an object in a list) is held while a view of its bytes made
  in the arm can still be read, and so by a function it is lent to. A
  change when no view is left to be read, one within the capacity and one
  to a builder of another value are not stopped.
<!-- /unreleased -->

<!-- released:
The checker reports none of these: the programs are accepted with and
without borrow checking.
-->
<!-- unreleased -->
Where borrow checking is on, a change that stops the program here is
`E0377` at compile time, in every arm, whether or not it binds or reads the
value. Without it the program is accepted and stops.

<!-- doctest-expect-error: E0377 -->
```iron
nocopy object Lock {
    var n: Int
    init(n: Int) { self.n = n }
}

interface Job {
    readonly func id() -> Int
}

object Running impl Job {
    var lock: Lock
    init(n: Int) { self.lock = Lock(n) }
    readonly func id() -> Int { return self.lock.n }
}

object Done impl Job {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func id() -> Int { return self.n }
}

func main() {
    var jobs: [Job] = [Running(1), Done(2)]
    match jobs[1] {
        Running(r) -> println("running {r.id()}")
        Done(d) -> { val gone = jobs.remove(1) }
    }
}
```

Note in the arm what is to be done, and do it after the `match`.

- Which element is removed is told by its index: a number, or a name that
  is never assigned with a number added to it (`i + 1`), followed past what
  the arm inserted or removed in front of it. An index that is not shown to
  be another element's counts as the matched one's, and so does `pop()`,
  but for an element the arm has just pushed. An arm that gave the place
  another value first (`jobs[1] = Done(3)`) may remove it.
- A method called on the place is the method of the implementor the arm
  names. One that leaves the buffers of the value as they are is accepted.
- A change that only may reach what the match holds is accepted: one by a
  function value whose body is not known, one through another handle to an
  object of the type, a method called on an element whose index is not shown
  to be the matched one's, or a part of an interface type replaced, when one
  of its implementors owns such a buffer. The function is then not fully verified, and `strict` reports
  it (`E0381`).

What the match is lent is the value as it was matched. A method that
changes the value where it lies, called on the place while an arm runs, is
not seen through the binding, and a `nocopy` object is one object: the
binding would show a connection as open that the arm has closed. So an arm
may not read its binding after such a change:

<!-- doctest-expect-error: E0377 -->
```iron
nocopy object Conn {
    var open: Bool
    init() { self.open = true }
    func close() { self.open = false }
    readonly func usable() -> Bool { return self.open }
}

interface Link {
    readonly func usable() -> Bool
    func close()
}

object Tcp impl Link {
    var c: Conn
    init() { self.c = Conn() }
    readonly func usable() -> Bool { return self.c.usable() }
    func close() { self.c.close() }
}

func main() {
    var links: [Link] = [Tcp()]
    match links[0] {
        Tcp(t) -> {
            links[0].close()
            println("{t.usable()}")
        }
    }
}
```

Read the binding first, or read the place (`links[0].usable()`) after the
change. The rule is the one for a variable, above: the change may be made by
a function or a method the arm calls, "after" follows the order of
evaluation, an index is not compared unless both are numbers and no element
was moved, and the error is one of every build when the change names the same variable. A change
through another handle to the object that holds the place is `E0377` where
borrow checking is on. Giving the place another value is not such a change,
as said above, nor is anything done to the place after the arm itself
assigned it. An implementor of numbers and Strings alone is the value that
was matched, as a copy would be, and is not reported. A change that the
checker cannot follow, by a function value whose body is not known or by a
function of a library, is not reported, and the binding then shows the value
as it was.
<!-- /unreleased -->

<!-- unreleased -->
A subject read through a view (`match v[0]`, `match v[i].shape`,
`match d.shapes.view()[0]`) is lent in the same way, where the array or the
list keeps it. The view does not pin the list it is of.
<!-- /unreleased -->

A subject that is a part of the binding of an arm of a `match` around it
(`match s { Slot.Full(h) -> match h.shape { ... } }`, `match o { Wrap(w)
-> match w.shape { ... } }`) is lent in the same way, with the subject of
the match around it kept for the inner match.

<!-- unreleased -->A part of an object that the function was given by value, also where
the function is a lambda (`func(o: Holder) { match o.shape { ... } }`), is
lent where it lies in the parameter: the caller keeps what its argument
owns for the call, as described above, so a function that replaces the
caller's place while the match runs stops the program there. A part of the
binding of an arm of an enum `match` is lent as well when the subject of
that match is a value the function was given by value, a temporary
(`match make() { ... }`), the variable of a `for` loop, an element at an
index that is computed (`match ss[at(k)] { ... }`) or a field of a local
read as one of its implementors.

A part of any other parameter of a lambda (a list, an interface value read
through the arm of a `match` on it, a `nocopy` object) is lent as it is in
a named function, and so is the subject of a `match` in a `defer` block of
the body of a `for` loop.

A `for` loop over a list or an array that is a part of a temporary, or
that lies behind a handle a call returns (`for s in feed()` with `feed()`
returning a `shared` list, `for s in make().row`), keeps the temporary
until the loop is left when the elements cannot be copied, and reads them
where they lie: each object in them is dropped once. The same holds for a
list in a value built where the loop is written
(`for s in (shared Bag(0)).rows`), for an array of fixed size that a call
returns and for a literal. Behind a handle a call returns it also holds
for elements that can be copied when copying them runs a `copy` or a
`drop` block of the program: such a loop is the loop over the same list of
a named handle, and a body that changes the list stops as it does there.

A value also cannot be copied when an implementor keeps the `nocopy`
object in a list, a map or a set of its own (`object Row impl Group` with
a field `xs: [Shape]`): a `match` on a place of such a type is lent the
value in the same way.<!-- /unreleased --><!-- released: Not every such subject is lent yet. A part of an optional narrowed by a
null check (`o.h.shape` with `o.h` optional), a part of an object or an
enum that the function was given by value and a part of a parameter of a
function value are still read into a copy of the bytes that is dropped
when the match ends: a `nocopy` object in such a value is dropped a second
time. -->
<!-- unreleased -->

When every value of the interface can be copied, a subject that is a
field, an element or a global is copied for the match, and the copy is
released when the block the `match` is written in ends. `match xs[i]`,
`match xs.get(i)` and `match xs.get_unchecked(i)` are the same read: a
`copy` block of the implementor runs, the list is not pinned, and an arm
that assigns the element or empties the list goes on reading the value it
matched. Only what `m.get(k)` of a map lends is read where the table keeps
it, with the table pinned as described above, and an element of a list
that is the result of a call (`items().get(0)`) is read in that list,
which is kept until the match ends.
<!-- /unreleased -->

#### 6.9.8 A task shares only what is safe to share

This rule keeps a borrow-checked program free of data races (section
7.5.3): what threads share, they share through the happens-before edges of
section 7.5.2.

A deferred access takes place when its scope exits. In a string
interpolation the expressions run from left to right, so a read before an
await can overlap the task. A channel created and used only inside one
worker stays local to that worker. Passing a global as a `var` argument
in a task counts as a write to that global.

What a task (the body of a `spawn` or of a parallel `for`, section 7.1)
shares with other threads must be **thread-safe** (`E0379`). Scalars and
strings qualify. For an object, list, map, set, optional, tuple or enum,
the checker examines its fields, elements and payloads. Checked pointers,
views and `heap` values refer to another owner's storage. A closure must
capture only immutable bindings of thread-safe values.

If a parameter reaches a task via a spawn, parallel loop, channel or
another function, its function summary records `task(parameter)`. A type
parameter can similarly acquire `task(T)`. At a call the checker can see
the argument's concrete type or the captures of a closure. An error there
names the parameter, the function giving it to a task and the unsafe
part of the argument. The timing exceptions below require the actual task
to be visible. Library stubs carry these summaries across package boundaries.
<!-- unreleased -->
A task that is over before the function returns gives its caller nothing to
time: the call is a use of the handle for as long as it lasts, as the call of
a function that starts no task is, and the summary does not record
`task(parameter)`. The function awaits the task on every way out, or it is a
parallel `for`, and the task leaves none running. What the function does while
the task runs is held to the rules below inside the function, where two
parameters may be the same object. The fact stays where that is not enough:
when the function itself has an error of this rule; when it runs, beside the
task, a function value, a method of an interface value, or a function that uses
a global which may hold a shared object; when a value in it has a `drop` or
`copy` block (a lock, a channel and an atomic do), or is a function value,
whose type does not say; and when another parameter (a `var` parameter, a lent list or
object, `self`) may be a part of the object the task uses.

```iron
func total(xs: shared [Int]) -> Int {
    var t = 0
    for x in xs {
        t += x
    }
    return t
}

func total_in_task(prices: shared [Int]) -> Int {
    val h = spawn("total") {
        return total(prices)
    }
    return await h
}

func main() {
    val prices: shared [Int] = shared [1, 2, 3]
    println("{total_in_task(prices)}")
    prices.push(4)
    println("{total_in_task(prices)}")
}
```
<!-- /unreleased -->

A field or interface fact covers every instance of that type, including
instances never shared. Such facts appear in `--report-borrow`. Checking
stores to a field or implementations of an interface requires a written
`threadsafe` promise (5.3.1). Without the promise, a field of function
or interface type is judged by the closures and the implementing types
the program has ("Values that hide state" below).

- **Pointers and views.** A value the task captures may not hold a checked
  pointer or a view, which point into storage another thread owns. A
  read-only pointer (`*T`) is allowed when the task is over before the code
  that started it goes on: in a spawn surely awaited in its own block. A
  parallel `for` may not capture one, by itself or in a value that holds
  it (a field, an element, an optional): its turns run beside each other,
  a turn may write its own element of a list (7.4), and a pointer taken
  before the loop is a second name of the list, of the object that holds
  it or of one element, through which a turn reaches what another turn
  is writing. The loop is rejected whatever its body does with the
  pointer, as a function whose parallel `for` uses a pointer parameter
  is for every call. Name the binding itself in the body (`book.xs[i]`),
  or copy what the turns need before the loop
  (`val first = p.xs[0]`).<!-- unreleased --> For a parallel `for` this is an error
  of every build, also in a function that is not borrow-checked.<!-- /unreleased -->
- **Values that hide state.** The type of a function value or of an
  interface value does not show what the value holds. The program does: a
  `func` value is one of the program's closures of that type, and an
  interface value is an object of a type that implements the interface. A
  closure that captures a `var`, a `heap` value, a checked pointer or a
  view shares it with every copy of the closure, and no lock orders the
  copies. So a `func` type is not thread-safe when some closure of that
  type in the program captures one of these (or a value that is not
  thread-safe for this reason), and an interface is not when a type that
  implements it holds such a value. A value with such a part at any
  depth (a field, a list element, an optional, a tuple part, an enum
  payload, a generic object, behind a `shared` handle, inside a `Mutex`
  or an `RWLock`) may not be captured by a task, awaited or not, may not
  be sent on a channel another thread uses, and a task may not read a
  global that holds one (`E0380`). A lock does not change this: it orders
  its guards, and the state of the closure is reached as well through the
  copy of the closure outside the lock. Two things are exempt. A type
  written `threadsafe` (`threadsafe func(A) -> R`, a `threadsafe
  interface`, a field `val f: threadsafe func() -> Int`) is checked where
  the value is made (5.3.1, `E0840`) and crosses freely. And a `func`
  value that is itself captured or sent, when the closure it holds is in
  view (a local `val` initialized with a lambda or with a named
  function), is judged by the captures of that closure. State that the
  copies of a closure are to share goes in a `Mutex` or an atomic the
  closure captures.

- **`shared` handles.** A `shared` or `weak` handle shares one object. When
  that object can be written (it has a `var` field, or it is a list, a map
  or a set<!-- unreleased -->, or a `val` field of it holds an interface or a function value behind which the program can put an object that can be written<!-- /unreleased -->), the code that started the task may not use the same binding
  while the task may run: between the `spawn` and its sure `await`, or
  anywhere after a spawn that has none. A lambda that starts a task and does not `await` it on every way out has left the task running when it returns: the code after a call of the lambda is code after the spawn. A lambda held by a local `val` that is only called runs where it is called. Any other lambda (one given to a function, stored, returned, put in a list, named by another closure) may run at any time from where it is written on, and more than once, so its task counts as started there, in a loop; a lambda or a task that names the `val` of such a lambda may start the task too. A local that the task names from outside the lambda is not private in the sense below: the lambda may run more than once for each time the local is declared. A parameter of a lambda holds what each call gives it, so an object a task reaches through one (or through a `val` or a `var` that copies it by name) has no identity, as under "Objects reached another way". A spawn in a loop reached again
  while the task of an earlier turn may still run (its `await` was
  skipped) leaves that task with no handle, and no later `await` ends it.
  The same holds for a captured `var` below. The task of an earlier turn
  is another thread too: a spawn in a loop whose task writes the object
  may not be reached again while that task may still run, unless it was
  awaited first. A binding declared again on the next turn holds another
  object only when the checker can show it: a local `val` or `var` whose
  value is new (`shared T(...)` or a constructor of values that hold no
  handle, a list literal of them, a call to a function that makes a new
  object and touches no global), and that is only reached through, never
  copied, stored, passed on to be kept or captured by a closure. A copy
  of an outer handle, a handle read from a field or a list, a parameter,
  a loop variable and a pattern binding may be the same object on every
  turn, so the earlier task still counts. For direct local strong handles,
  the checker follows copies and reassignments. While the task may run,
  another local that may still hold the object may not be used to write
  it, and may not be used at all when the task may write it. Assigning
  the local a different object before the access ends that alias. A write
  here is anything that may write: an assignment to a field, a call of a
  method that is not `readonly` or `pure`, a call that is given the
  handle, and a `send` of the handle, since the thread that receives it
  may write the object. A field of the object here is any place the
  object itself holds, at any depth up to the next handle: a field of a
  part it holds by value (`h.part.k`), an element of a list it holds
  (`h.items[0]`). Assigning such a place writes the object, and so does
  giving it to a `var` parameter, calling on it a method that is not
  `readonly` or `pure` (`h.part.bump()`, `Part.bump(h.part)`), and
  changing a list, a map or a set the object holds (`h.items.push(1)`). What may happen counts, not only what must: a
  write under an `if` in the task is a write. Another task started while
  the first may run is code around the first too: it may not capture the
  same binding, nor a second binding of the object when either task may
  write it.
- **Objects reached another way.** The checker knows which object a
  local strong handle holds, and follows copies of it by name. An object
  reached any other way has no identity it can follow: through a field
  (`b.c`), a list element (`l[0]`), a part of a tuple taken apart, a
  handle made from a `weak` one (`w.shared()`), a handle received on a
  channel, a parameter, or a binding initialized from one of these. When
  the task reaches a `shared T` that way, any access to an object of type
  `T` by the code that started it, while the task may run, may be the
  same object; and when that code reaches a `T` that way, so may any `T`
  the task uses. Either is `E0379` when one of the two writes (an
  assignment to a field or to another place the object holds, as above,
  such a place given to a `var` parameter, a method that may change a
  part or a list of it, a method call, which may write `self`, or a call
  that is given the handle, which may write the object). A method called
  on any value, and a function given one, may also write every object the
  value reaches through the `shared` and `weak` handles it holds: in its
  fields, list elements, tuple parts and enum payloads, and in the
  objects those handles share, at any depth (64 levels are followed). An
  interface value reaches what the fields of the objects that implement
  the interface reach, and a function value what the captures of the
  program's lambdas of the same signature reach: calling a method of the
  one, or calling the other, is a write of those objects. A generic
  function or method is checked for each instantiation, with the types it
  is given there: a value of a type parameter reaches what a value of
  that type reaches. A lock
  held in a field, an element or a part of the value is reached too, with
  what it holds<!-- unreleased -->, also when the value is a handle, or holds one, to an
  object that threads may share as it is (`shared Slot`, where `Slot` has a
  `val m: Mutex[T]`), and a guard reaches what its lock holds<!-- /unreleased -->. A `readonly` or `pure`
  method reads the object it is called on, and so does a function whose
  `shared T` parameter is only read through: fields that hold no handle,
  `readonly` and `pure` methods, and functions it hands the parameter to
  that do the same (a place of the object it gives to a `var` parameter
  is a write, not a read). Two such reads of one object do not conflict. A
  constructor is a function given its arguments. Not counted as calls
  that write: methods of lists, maps and sets and of the synchronization
  types (they move handles and write none of the objects the handles
  share; a list the object itself holds is a place of it, as above<!-- unreleased -->,
  and a map or a set behind a handle is itself the object the handle
  shares: `h.put(k, v)`, `add`, `remove`, `clear` and `take` write it, and
  its other methods, and a `for` over it, read it<!-- /unreleased -->), built-in
  functions, built-in methods (`copy()`, `to_string()`, `weak()`,
  `shared()`), and a function called on a type name. A function that
  uses a global `Mutex` or `RWLock` holding a handle, itself or through
  what it calls, counts as a write of what that lock holds, made under
  that lock. What another task started in the window does
  counts as done by the code around the first task, and a closure that
  code calls is followed. Two tasks of one spawn in a loop are checked
  against each other the same way: the spawn may not be reached again,
  while the task of an earlier turn may run, when the task writes an
  object it has no identity for (and no lock orders the two turns). Those objects are reached
  with no identity either, so `h.bump()` on an object `h` that holds a
  `shared T` counts as a write of some `T`, on either side. A method of a
  list, a map or a set, of a lock, a channel or an atomic, and a built-in
  function write none of the objects they are given. A
  local that holds a new object (`shared T(...)`, a constructor or a call
  as above, or a copy of such a local), never copied, stored, passed on to
  be kept or captured, cannot be the object the task reaches through a
  field, and is let through. Neither side counts an object the task keeps
  to itself (a capture or a `val` of the task holding a new object that
  is only reached through, or that the task hands over on a channel).
  **Private objects.** What a local reaches has an identity too when
  nothing else can reach it. That holds for a local `val` or `var` that
  is declared with a value new at every depth and then only used in
  place. New at every depth: `T(...)` or `shared T(...)` whose arguments
  are numbers, `Bool`s, strings or new values themselves, a list literal
  of such values, a call of a function that makes a new object, touches
  no global and is given only such values (a function of the program
  called by its name, or a `static func` called through the name of its
  type, `Json.int(i)`, that is written in Iron, leaves no task running and
  is given numbers, `Bool`s and strings); and a local `val` that holds a
  new value and is named exactly once, there, in the same loop and
  closure it is declared in (`val one = shared Cell(0)` and then
  `shared Holder(one)`: the cell has moved into the holder). Used in
  place: fields and elements are read and written through the local, and
  what is stored through it is a number, a `Bool`, a string or a new
  value; a method called on it or on what it reaches, and a function
  given it, is given besides it only such values, returns a value with no
  handle in it, touches no global and no lock, and leaves no task
  running; the local is never copied, stored, returned, sent or captured
  by a closure, and no handle is read out of it into another binding.
  Every object reached through such a local is then reached through it
  alone. So `a.bump()` in the task and `b.bump()` beside it do not
  conflict when `a` and `b` are two such locals, and neither conflicts
  with an object reached with no identity. For a local the task captures
  this needs the spawn to run at most once for each time the local is
  declared: no loop lies between the declaration and the spawn (a loop
  around an enclosing task starts that task again and is checked there).
  A local declared in the task is the task's own. The local itself is one
  binding: used on both sides while the task may run, it is the capture
  rule above.
  <!-- unreleased -->
  **What the task captures.** The object a capture holds is known, as for
  the code around the task, when the binding was made from a new object or
  copies one that was. A capture made from a field, an element, a call, a
  channel, a parameter or a `var` given other values has no identity, and
  neither has the variable of a loop: `val d = h.c`, a task that reads
  `d`, and a write of `cell` beside it are `E0379` when `d` may be `cell`.
  A `var` that holds a handle keeps the object of the turn or the block
  that assigned it. A `shared Map` or a `shared Set` is an object like any
  other: `put`, `add`, `remove`, `clear` and `take` write it, its other
  methods read it. An object made for the access itself
  (`Holder(shared Cell(1))`) is no object of the task. A value lent
  through a checked pointer (`h: *Holder`) reaches what the value reaches.
  The task is awaited through its handle under any name it was given once:
  `val u = t.take()` and `await u`, or `await go(h)`.
  **A function that leaves a task running** is a `spawn` for its caller.
  When a function returns while a task it started may still run, the code
  after the call is code beside that task, and any object of a type the
  task reaches may be the task's, unless the function was given only new
  values. The same holds for a function value that starts a task: a
  function that makes such a lambda has started the task where it makes
  it, as a lambda that is handed on has, and so has the code that names
  such a function as a value. `val f = go`, with `f` only called, starts
  it at those calls. When the function returns the handle of the task on
  every way out on which it has not awaited it, an `await` of the result
  ends it; a task that only some ways out return may run on after the
  others. A function that waits for its task, by
  `await` or by the one signal of the task (above), leaves nothing
  running. Two rules keep ordinary code apart. A local that holds a new
  value, used in place as a private object is but for methods that leave
  tasks running and for what cannot hold an object of the type in question
  (a channel of numbers, a lock around a counter), shares its objects of
  that type with those tasks alone: two services
  each started with `start()` do not conflict, and the same one started
  twice does. And a task that reaches its object under a lock the function
  was given, or under a global one, is ordered with every access under
  that lock.
  **What runs without its name being written.** A call of a function value
  does what the functions it may hold do. For a global (`val F = body`, a
  `var`, a list or an object of functions) these are every function the
  program puts in it, anywhere; for a parameter, the functions given to it
  at the call. Any other function value may be any function or lambda the
  program uses as a value: it reaches the globals those reach, and is taken
  to write an object it is given a handle to. The `drop` block of a value is
  code of the function in which the value ends: at the end of its scope, at
  the end of the statement for a value no name holds, where it is assigned
  over, replaced through a guard (`g.set(v)`) or removed from a list or a
  map, and in the task for a value the task
  captures. The `copy` block runs where the value is copied, by a slice, a
  `filter` or a `send` too. So a block that
  starts a task has started it there, and one that reads or writes a shared
  object or a global does so beside every task that may still run there:
  `await` the task before the value ends. A value of an interface type may
  run the block of any type that implements the interface, one that a library
  keeps to itself included. Only a local that is declared with a new object
  (`var a: Runs = Own(c)`), and of which nothing else is done than to call its
  methods and read its fields, outside of closures and tasks, runs the blocks
  of that object's type and no other.
  **A handle to an interface value** (`shared Shape`) is a handle like any
  other: two of them may be the same object unless both hold a new one. A
  handle to an implementor is never the same object as one to the interface.
  <!-- /unreleased -->
  **The turns of a parallel `for`.** The iterations of a parallel `for`
  run the same body at the same time, so each is code around the others,
  as the tasks of one spawn in a loop are. A `shared` or `weak` handle
  declared outside the loop is the same object in every turn: when that
  object can be written, a turn may not write it (an assignment to a
  field, a method that is not `readonly` or `pure`, a call that is given
  the handle, a `send` of it), by the binding or by a copy of it made in
  the turn. A turn that reaches a `shared T` with no identity (through a
  field, an element, the loop variable of a list of handles, a handle
  made from a `weak` one, a parameter) and writes it conflicts with every
  use of a `T` by a turn, as above. A task or a closure of the turn may
  not write a `var` declared outside the loop, and a task a turn starts
  and does not `await` is still running after the loop: the code after
  the loop is code around it. Not counted: reads on every side; an access
  ordered by one lock declared outside the loop (a lock a turn declares
  is another lock in each turn, and orders two turns with nothing); the
  turn's own element, `xs[i]` with `i` the loop variable of a loop over a
  range (7.4); and an object the turn makes and keeps to itself, as for a
  task. The own element of a list in a `shared` object, written through
  one binding (`b.xs[i] = ...`), is one element of that object: the turn
  may not use an object of that type through another binding from outside
  the loop (`c.xs[0]`, with `val c = b`), unless one of the two bindings
  holds a new object that nothing else holds.<!-- unreleased --> A `copy` or a `drop` block is a call that a
  turn makes where it copies a value, or where the copy ends: when every turn copies one
  value from outside the loop, and the block writes an object that the value has a `shared`
  handle to, the turns write one object.<!-- /unreleased --> Turns that run one at a time are not compared at all: the first
  statement of the body takes a lock declared outside the loop and holds
  it to the end of the turn (7.4). All of these are `E0379`. A write of an outer binding the body
  makes itself is `E0208` (7.4), in every build.
  **The turns are compared in every build.** A parallel `for` is the one
  place where two threads are certain, and conventional code carries no
  marker: what this paragraph rejects is an error in a function that is
  not borrow-checked too, with no `//iron:borrow` and no `--borrow-check`.
  Only `//iron:noborrow` on the function (the author vouches for it) and
  `--no-borrow-check` turn it off. One case stays an error of a
  borrow-checked function only: a turn that writes an object it reaches
  through a binding of its own (`var l = shared Ledger()`, `val b = a`,
  `d.book`) when it can hold no object of that type but those it made
  itself, because nothing declared outside the loop that it uses, no
  global it names and no global that a function it calls reads or writes
  can hold one. No two turns share such an object, and the rule above does not yet
  tell the turn's own objects from each other.
  **What the turns do to globals, in every build.** A write of a global
  by a statement of the body is `E0208` (7.4). A turn may not run a
  function that writes a global either: a function it calls or names, at
  any depth of calls, a `drop` or `copy` block of a value it copies or
  ends, a lambda bound outside the loop that it calls. <!-- unreleased -->It
  writes the global under another name too: `val h = page` and then
  `h.n += 1`, `poke(page)` where `poke` writes through its parameter, a
  handle that a function returns, and one read from a field of the global,
  because every turn then has the same object. So it has where nothing the
  function is given decides which element it is: `val h = pages[0]`, and
  each `h` of `for h in pages { h.n += 1 }`; the same where a call gives the
  element, or a part of its result, and is given the same by every turn:
  `at(pages, 0)`, or `val (a, b) = both(page)` where `both` returns
  `(h, shared Page())` and the function writes `a`. An object read from an element
  that the turn may choose (`pages[i]`, or `if k == i { h.n += 1 }` in such a
  loop), and such an element of an object (`h.rows[i] = v`), may be the
  turn's own, and is left to the checked modes, unless two turns are seen
  to write one object with the numbers they have: `pages[i % 2]` is one
  for turns 0 and 2, and so is the element of a list that a function
  filled from a global. The message names the two turns. Where nothing
  says how many turns there are, there may be enough of them.
  <!-- /unreleased -->And where a turn
  writes its own element of a global list (`G[i] = ...`, 7.4), it may not
  run a function that reads that global: the element read may be the one
  another turn is writing. Both are `E0380` in every build, unless a lock
  could order the turns. <!-- unreleased -->A lock could order them
  where a turn may hold it, and nowhere else: from the statement that takes
  a guard of a `Mutex`, or the `write()` guard of an `RWLock`, to the end of
  the block of the `val` that keeps the guard, or of the statement when
  nothing keeps it. `bump()` is an error before `val g = m.lock()` and
  accepted after it; a lock that was let go, one that is only named and a
  `read()` guard change nothing. A `Channel`, an atomic, an `extern func`, a
  function of a library's stub, and a `Mutex` that a loop asks until it finds
  what it waits for, may be a lock made by hand: what comes after its first
  use is left to the checked modes, and so is a write that only some turns
  come to (`if i == 0 { bump() }`) in a loop that has one. A function value
  is no lock, whatever it hides: with one that is, keep the global in a
  `Mutex`. A method called through an interface of the program does what its
  implementations do. A function that takes the lock
  itself, one that is given to a function that takes it, a `defer` and a
  `drop` block are left to the checked modes when the turn uses any lock.
  Unless two turns are seen, with the numbers and the locks they have, to
  write the global at once, or one to write what the other one reads (an
  object of the global that it took out of a channel): turn 0 under a guard of `a` and turn 1 under one
  of `b`, both under locks of their own, or both behind
  `for k in range(m.lock().get())`, whose guard has ended when the body runs.
  The message names the turns, and the locks when they hold different ones.<!-- /unreleased --><!-- released: A function that is not borrow-checked does not
  say which lock is held where, so the loop is left to the checked modes
  when there is any way to a lock: the body, or a function a turn runs,
  names a global that is or may hold a `Mutex`, an `RWLock`, a `Channel`
  or an atomic, or a function or interface value, which does not show
  what it holds; the loop captures a value that may hold one, or goes
  over a list of them; or a turn runs code that is not in view (a
  function value that nothing shows the function of, an `extern func`, a
  function of a library's stub). --> A lock a turn makes orders nothing
  between two turns. This is less than a task of a borrow-checked
  function is held to, which may not write a global, or read one that
  some function writes, whatever lock is held: a global written under a
  lock that is another global, and a global that is only read while the
  loop runs, are accepted here. It is not exact in one direction: a function
  that is given the loop variable and writes the turn's own element
  (`set(i)`) is rejected, as a function that is given the whole list is
  (7.4).
  <!-- unreleased -->**A function held in a field, in every build.** A turn may not call a
  function held in a field unless its type is `threadsafe func` (5.3.1):
  two turns run it at once, and nothing at the loop shows what it does.
  That is `h.cb(i)`, an element of a list in a field (`h.cbs[0](i)`), a
  local that was given one (`val f = h.cb`), one given to a function that
  calls what it is given (`run(h.cb)`), and a call of a function or a
  method that makes such a call itself (`h.fire(i)`). It is `E0380` in
  every build, whatever the function does and whether or not a lock is
  held. Declare the field `val cb: threadsafe func(Int) -> Void`. Only a
  function that is not borrow-checked may make the call in a loop whose
  turns all take one lock first.<!-- /unreleased -->
  The other checks of this section stay those of a borrow-checked
  function, and four of them are what finds a race between two turns: a
  function that is given a lock and keeps the handle it takes from the
  guard after the guard is released ("A handle taken from a guard ends
  before the guard", below), a function that writes a global in a loop
  whose turns a lock could order, a function value or an interface value
  the loop captures whose type hides what it holds, and a `ViewMut` the
  loop captures<!-- unreleased --> and slices at a place the turn works out (every other use of
  one is held to the turn's own element in every build, 7.4)<!-- /unreleased -->. In a function that is not borrow-checked a turn that
  races in one of these ways is accepted: mark the function
  `//iron:borrow`.<!-- unreleased --> Two turns that each reach an object under a lock behind
  a `shared` handle, or through a guard they are given, are also left to the
  checked modes; a turn that uses the object outside any lock beside one that
  has the lock is an error in every build.<!-- /unreleased -->
  **Locks.** An access through what a guard's `get()` hands out, made
  while the guard is held, is ordered by the lock against every other
  access made under a guard of the same lock: `l.lock().get().v` used in
  one expression (the guard lives to its end, 7.3), or `g.get()` and a
  local `val x = g.get()` where `g` is a local `val` made by `l.lock()`,
  `l.write()` or `l.read()` and used only by `get()` and `set()`, and `x`
  is only reached through, never copied, stored, passed on to be kept or
  captured. The lock `l` must be named the same way at both accesses: by
  a `val`, a parameter or a chain of `val` fields of one.<!-- unreleased --> The chain may go
  through a `shared` handle (`app.slot.m`), and a copy of a handle names what
  the handle names: `val same = slot`, `slot.weak()`, the field of an object
  made by `App(slot)` when `App` has no `init` of its own. A method called on
  a value, or a function given one, takes the lock the value holds when its
  type has one `val` path to a lock of that type. An access under a lock is
  not ordered against a use of the object by a name outside the lock, or
  under another lock: beside a task that reads `cell`, `slot.put()` is
  `E0379` when what `slot.m` holds may have a handle to `cell`. A lock inside what
  another lock holds is another lock: `val m = pool.lock().get()[i]`, then
  `m.lock()`, is ordered by the inner lock only, and an element has no name.
  An interface value or a function value may have the lock inside
  it, in the object or in what the closure captured: calling it uses what that lock
  holds, under that lock. Two calls of one such value (`sink.put()` in four
  tasks, `hook.f()` in two) are ordered when every type that implements the
  interface, or every closure of the function type, has one lock for that
  object.
  **Many locks.** A lock needs no name when no object is in two of them: an
  engine with a cache behind each of eight locks may be used by any number
  of tasks, and so may the elements of a list of locks. Two accesses, each made
  with the lock of its object held, are then ordered whichever lock that is, also
  when a function left the task running that makes one of them. The
  program shows it by what it puts in its locks (`Mutex(x)`, `RWLock(x)`,
  `g.set(x)`): each value from which an object of that type is reached is new and has no
  other name. It is made there (`Mutex(shared Cache())`, or by a function that
  makes all it returns), or is a local `val` that is named nowhere else, only
  before it is put there, or only while the guard it is put in with is held. A parameter that an `init` puts in
  a lock is asked about where the `init` is called. One value of the type put in a
  lock in any other way, anywhere in the program, and each lock needs its name again.
  A function that only puts another value in a lock (`g.set([])`), takes no
  handle out of one and does not go on using what it put there uses none of the
  objects in it.<!-- /unreleased --> A write through
  what a read guard hands out is not ordered against the other readers.
  Between the tasks of one spawn in a loop the name must also stand for
  one lock on every turn: a lock declared in the loop, in a closure
  around the spawn or in the task itself is another lock each time, and
  orders the tasks of two turns with nothing.
  **A handle taken from a guard ends before the guard.** When what a lock
  holds has a `shared` or `weak` handle in it, `get()` hands out a copy
  of the handle, and a copy that outlives the guard reaches the object
  with no lock held. So in every function, with or without a task in
  view, the value of such a `get()` is used in one of two ways, and
  anything else is `E0379`: where it is taken (`g.get().v`,
  `l.lock().get().bump()`, an argument of a call that does not keep it),
  or bound by `val x = g.get()` where `g` is a guard held in a local
  `val` or a parameter, and `x` is only reached through: never copied to
  another binding, stored, returned, captured, sent, or passed on to be
  kept. `x` is declared where `g` is in scope, so it is gone first.
  `val x = l.lock().get()` is rejected: that guard is a temporary and is
  released at the end of the declaration. A write through a handle taken
  from a read guard (`l.read().get().v = 1`, a method that is not
  `readonly`) is rejected too: take `write()`. A value with no handle in
  it is a copy of what the lock holds, not a way into it, and goes
  anywhere: `val n = g.get().v`, or the whole of a `Mutex[Pair]`. To keep
  something past the guard, copy out the fields.
  **A lock guards everything reached from what it holds.** What a lock
  holds may reach further objects through handles inside it: a
  `Mutex[Holder]` whose `Holder` has a `shared Cell` field, a
  `Mutex[shared Node]` whose nodes link to others. All of them are
  reached under the lock: `g.get().c.v` and `g.get().bump()` are ordered
  against the other users of the lock like `g.get().v`, and a lock around
  such a value is thread-safe (a checked pointer or a view in it is still
  not). For that the inner handles must stay in the lock and no outer one
  may get in, so the value of `get()` is then also used in place in the
  sense of the private objects above: no handle is read out of it into
  another binding, what is stored through it is a plain or new value,
  and a method called on it or a function given it takes besides it only
  such values, returns a value with no handle in it, touches no global
  and no other lock, and leaves no task running. Anything else is
  `E0379`.
  Against any other access the object a lock holds has no identity: a
  handle to it may also be held outside the lock (`Mutex(cell)` with
  `cell` used again, or a handle taken out with `get()` and kept), and
  the mutex orders only its own users. A function that is given a lock
  reaches what the lock holds under the lock's guards: the call counts as
  a write, made under that lock, of an object with no identity. A function that uses a global lock holding a handle counts the same way when it is called through a function value: a `val` bound to it, a lambda that calls it, the function given to a callee, and any function value the code cannot follow (a parameter, a field, a list element, the result of a call, a `threadsafe func` included), which may be such a function. The message says which way the object was
  reached; `await` the task first, share the object as `Mutex[T]`, or give
  the task a copy of what it needs. Correct shapes are rejected where the
  checker cannot show that two objects of one type differ: the task
  writes `b.c.v` while the code around it writes an unrelated `T` that
  comes from a parameter, a list element, a field of another object, a
  tuple part, a weak upgrade, a channel, a loop variable or a lock that
  holds another object, or calls a method on an object that holds a
  handle to an unrelated `T`<!-- unreleased -->; or both sides take one lock that is not
  named the same way on both, because its handle, or the interface or
  function value it is in, comes from a list, a channel, a `copy()` or a
  field that an `init` sets, and an object of that type may be in two
  locks<!-- /unreleased -->.
- **Tasks a task leaves running.** `await t` orders what `t` did, and
  starting another task is one of those things, but what that task does
  is not. An `await` ends the window of a task only when the task's body,
  closures it calls included, leaves no task running: every `spawn` in it
  has a `val` handle awaited on every way out of the body it is written
  in and used for nothing else (a `take()`, a copy or passing it on keeps
  the task), no function it calls `detaches` (6.9.9), and it calls no function
  value whose body is not in view. A closure counts where it may run: one
  held by a local `val` that is only called is followed at its calls (and
  starts nothing when it is never called), any other closure in the body
  counts as if it ran. A task that sends a `shared` or `weak`
  handle on a channel hands the object to some other thread, so its
  `await` does not end the window either, unless the channel stays in
  the task: declared in it and used there only as the receiver of its
  methods, outside closures and nested tasks. The same applies to the
  atomic publication below and to captured `var`s.
- **Captured `var`s.** A captured `var` is one cell both threads see. The
  task may not write it while the code around it may use it, and that code
  may not write it while the task may read it. A write is an assignment to
  it or to a part of it (a field, an element), passing it or a part of it
  as a `var` argument, and a call, on it or on a part of it, of a method
  that may change the value it is called on: a method that is not
  `readonly` or `pure`, a method of a list, a map or a set that changes
  it, and an operation that changes a `StringBuilder`. This is the call
  that needs a `var` receiver (`E0235`), so an interface method with no
  tier counts when some implementation of it is neither `readonly` nor
  `pure`, and what the method's body does is not read. `T.m(x)` is the
  call `x.m()`. A part reached through a `shared` or `weak` handle or a
  pointer is another object, which the rules above cover. A task that
  writes it and is awaited before anyone looks is allowed. Two tasks of one spawn in a loop
  that writes it may not overlap: each must be awaited before the spawn
  runs again. In a borrow-checked function this
  replaces the warning `W0604`.
<!-- unreleased -->
- **A value lent under another name.** What a task reads through a checked
  pointer, a list or `var` parameter, the variable of a `for` over a list,
  a payload a `match` lends or a pointer kept in an object, a list or a
  global is the storage of someone else, and the code that started the
  task may reach the same storage by its own name: `board.n = 1` while the
  task reads `p.n`, with `val p: *Board = board`. While the task may run,
  neither side may write what the other uses under any name (`E0379`).
  The checker compares places. A pointer is the place it was made from; a
  `var` pointer is what it was last given before the task, on every path;
  a pointer in a list, an object or the result of a call is any it may
  have been given there. Two fields by different names, two elements by
  different literal indexes, `len()` and an element, and two locals are
  apart. A write is what it is for a captured `var`, below; a method that
  is not `readonly` or `pure` writes all of its receiver, and a call all
  of a `var` argument and all of each global the function writes. A
  function writes a global too when it writes the object the global shares
  under another name: through a local (`val n = g`, then `n.v = 3`), a
  field, an element or a result that holds the handle, or by a function it
  gives the handle to (`poke(g)`). A part
  of a `shared` object may be that part of any object of the type, unless
  both are new objects held by locals. Uses under one lock (`val g =
  m.lock()` before each, on the same `m`) are ordered.

  A view is a part of what it was taken of, anywhere in it, so a use of a
  view taken before the task is a use of the list. An element assigned,
  `fill()` and `copy_from()` write it, and so does a call that is given a
  `ViewMut` for a `ViewMut` parameter, unless the body of the function
  shows that it only reads through it; a call through an interface or an
  unknown function value always does. A view given for a `View` parameter
  is only read. A view that a function hands back, or leaves in a `var`
  view parameter, is a view of what the function was given.

  Two parameters, or a parameter and a global, are one value only when a
  caller makes them so. The function is accepted, and the call that gives
  it one value under both names is the error, through any number of
  functions: `work(board.xs, board)` where `work` starts a task that reads
  its list and writes its `var` parameter beside it. Give the call a copy,
  or use the value after the `await`. The stub of a library says which
  parameters a function gives to a task and which it writes, not in what
  order, so a call of one that gives one value as both is an error. An
  object, a tuple, an enum or an optional captured from a `val` is the
  task's copy and lends nothing.
<!-- /unreleased -->
- **Channels.** A value sent on a channel may not hold a checked pointer or
  a view, and a `shared` handle to an object that can be written may not be
  sent from a binding the sender uses again, itself or through a second
  binding of the handle. The thread that takes the handle may write the
  object, ordered with nothing the sender does after the send. So after
  sending a `shared T` the sender may not reach a `T` with no identity (a
  field, a list element, what a lock holds, and the other ways listed
  above), and when what it sent has no identity itself (`ch.send(b.c)`),
  it may not reach any `T` that is not a new object of its own. A task
  that has received a handle from the channel is not in conflict with the
  send that gave it the object. A local holding a new object that is only
  reached through and then sent is handed over: nothing of the sender
  reaches it afterwards. A channel that stays a local of one thread is
  exempt. **A channel of new objects.** What `ch.recv()` hands out is a
  new object, as `shared T(...)` is, when the channel only ever carries
  objects made in the send: `ch` is a local `val` made in this function
  (`Channel[T](n)` or `shared Channel[T](n)`), used in it, its closures
  and tasks included, only as the receiver of `send` and `recv`<!-- unreleased -->, `next` and
  `close` too<!-- /unreleased -->, and
  every value sent is written in the send and new at every depth
  (`ch.send(shared Cell(i))`, not a binding and not a value built from
  one that is named again). Nothing names such an object but the channel,
  so whoever takes it holds the only handle: a local `val c = ch.recv()`
  that is only reached through is no object another thread reaches. On
  any channel, sending a value written in the send and new at every depth
  is no access by the sender, whether the sender is a task or the code
  beside one; what the send reads to make it (`shared Cell(c.v)`) is.
- **Handles to locks, channels and atomics.** A `shared` or `weak`
  handle to a `Mutex`, an `RWLock`, a `Channel`, an atomic, an `Arena`
  or a `Pool` is that object under one more name. Every operation on it
  synchronizes whichever handle it is reached through, so the handle is
  thread-safe exactly when the object is: a channel and an atomic always,
  a lock when what it holds may be shared under it (no checked pointer,
  no view and no value that hides state in it). A task may capture the handle, copy it, keep it in
  a `val` field, hand it to a function and send it on a channel, and the
  code that started the task may go on using its own; an object holding
  such handles in `val` fields is thread-safe too. Nothing else changes.
  What a lock holds is reached under its guards, and a handle taken from
  a guard ends before the guard, as above. `l.lock()` on a `val` handle,
  a parameter or a chain of `val` fields names one lock, and so does a
  local `val` copy of such a handle (`val l2 = l`); a handle reached any
  other way (received from a channel, read from a list, made from a
  `weak` one) is a lock with no name, whose guards are not known to be
  those of any other. A value sent on a channel held through a handle is
  handed over as on any channel, and that channel stays a local of one
  thread only when the handle is a local `val` made with it
  (`shared Channel[T](n)`), never copied and never turned into a `weak`
  one. A global `val` holding a handle to a lock is a lock global. A
  guard and a task handle are not shared this way: `shared` around one
  is `E0386` or stays a part that cannot cross threads. A `var` that
  holds a handle is a captured `var`: assigning it in a task is a write
  of the variable, whatever it holds.

**Publishing through an atomic flag.** An atomic store happens before
the load that reads its value (7.5.2), so a task can hand a `shared`
object back without being awaited: it makes all its accesses to the
object, then stores a value into a flag; the code that started it waits
until it loads that value, and the object is its own from there on. The
checker follows this one shape, and in it the window of the task closes
as at an `await`:

- the flag is a local `val` of the function, `AtomicInt.new(i)` or
  `AtomicBool.new(i)` with a literal `i` (or a handle made with it,
  `shared AtomicBool.new(i)`). Anywhere in the function,
  closures and tasks included, it is used only by `get()` and by one
  `set(v)`, with a literal `v` other than `i`. So the flag holds `i` until
  that store and `v` after it, and a load that returns `v` read that
  store;
- that `set(v)` is a statement of the task's own body, not nested in
  anything, and the spawn runs once per flag: no loop or closure lies
  between the flag's declaration and the spawn;
- before the store, the task reaches the object only as `h.f`, where `h`
  is the handle it captured and `f` a field of a number, `Bool` or
  `String` type, and not inside a closure, a nested task, a `defer` or a
  parallel `for`. After the store, and anywhere in a closure, a nested
  task, a `defer` or a parallel `for` (which may run after it), it names
  neither `h` nor any binding that may reach a `shared` object that can be
  written: a `shared` or `weak` handle, an object, a tuple, an enum, a
  list or a lock that holds one at any depth, a closure, an interface
  value or a value of a generic type. A method called on such a binding,
  or a function given it, could reach the object. A binding the task
  declares from the store on is exempt, since its value comes from what
  is named there, and a call to a named function is allowed: it reaches
  an object only through what it is given and through globals (`E0380`).
  A local that holds a private object (above), captured or declared in
  the task, may be named after the store outside closures, nested tasks
  and `defer`s: what it reaches is not the published object. When the
  code that started the task uses that local too, the capture rule
  reports it as for any shared binding, signal or not.
  The exception is a function that uses a global lock holding a handle
  (`E0380` leaves locks alone): a handle to the same object may be held
  outside the lock, so such a call after the store is not allowed;
- the code that started the task waits in one of two ways. It leaves a
  `while` loop by its condition, not by `break`, and the condition is
  `flag.get() != v` or `flag.get() == i` (either side), or for an
  `AtomicBool` `not flag.get()` (`v` is `true`) or `flag.get()` (`v` is
  `false`). Or it leaves the block of an `if` whose condition, when true,
  shows the flag holds `v` (`flag.get() == v`, `flag.get() != i`, for an
  `AtomicBool` `flag.get()` or `not flag.get()`), or the `else` block of
  an `if` whose condition is one of the `while` conditions above. The
  usual polling loop `while true { if flag.get() == v { break } }` is
  this shape: the window closes where the `break` leaves the block.

The task still holds its own handle after the store and releases it when
it ends, possibly while the starting code copies or drops the object.
The counts of a `shared` object are atomic, and the release of the last
handle happens after everything every holder did (7.5.2), so that release
and the object's `drop` race with nothing. Accesses before the waiting
loop, and on a path that skips it, are checked as before.

**Signalling on a channel.** A `send` happens before the `recv` that
takes its value (7.5.2). A task that makes its accesses and then sends
on a channel that nothing else sends on hands the object back the same
way: the window of the task closes where a `recv()` on that channel
returns. The conditions are those of the flag, with the channel in its
place: a local `val` made by `Channel[T](n)` in the function, used
anywhere only by `recv()` and by one `send(x)` that is a statement of the
task's own body, the spawn runs once per channel, the task reaches the
object only as `h.f` before the send, and in the send and after it names
nothing the flag's rule excludes after the store.

A signal orders everything the task did. When every object the task
reaches is one it publishes this way through the same signal, the code
that started it may, after the wait, also use objects it has no identity
for (`results[i].v`); when the task reaches any object another way, those
stay in conflict until the task is awaited.

```iron
object Cell {
    var v: Int
    init(v: Int) {
        self.v = v
    }
}

//iron:borrow
func main() {
    val done = Channel[Int](1)
    val cell = shared Cell(0)
    val t = spawn("worker") {
        cell.v = 41
        done.send(0)
        return 0
    }
    done.recv()
    cell.v = cell.v + 1
    println("{cell.v}")
    await t
}
```

```output
42
```

```iron
import atomic

object Cell {
    var v: Int
    init(v: Int) {
        self.v = v
    }
}

//iron:borrow
func main() {
    val flag = AtomicInt.new(0)
    val cell = shared Cell(0)
    val t = spawn("publisher") {
        cell.v = 7
        flag.set(1)
        return 0
    }
    while flag.get() != 1 {
    }
    cell.v = cell.v + 1
    println("{cell.v}")
    await t
}
```

```output
8
```

<!-- unreleased -->
An object all of whose fields are `val` cannot be written through a
handle, whatever it keeps in them: a list, a map or a set in a `val` field
is not changed there (`E0235`), so it is shared as a number is. What is
behind a handle of its own is still written through that handle: a `val`
field of type `shared [Int]`, or a list of `shared` objects with a `var`
field, makes the object one that can be written.

```iron
object Market {
    val names: [String]
    val prices: Map[String, [Int]]
}

//iron:borrow
func main() {
    var prices = Map[String, [Int]]()
    prices.put("ACME", [3, 4])
    val market = shared Market(["ACME"], prices.take())
    val t = spawn("last") {
        return market.prices.get("ACME")[1]
    }
    println("{market.names[0]} {await t}")
}
```

```output
ACME 4
```

Some types of the standard library keep what their methods change in C
code, where no field shows it. Such a type counts as written, like an object
with a `var` field: a `Hasher`, a `JsonWriter`, a `MysqlConn`, a `MysqlStmt`,
a `MysqlResult`, an `MlGenerator`, an `MlScriptModule` or `MlIValue`, a raylib
`Image` or `Font`. Share one under a lock. Those that two tasks may use at once are
declared `threadsafe object` in the library, and tasks share them as they are: files (`FileHandle`, `MappedFile`, `CompressReader`,
`CompressWriter`), sockets and their pollers, the HTTP servers, connections
and `HttpClient`, `WebSocket`, `MysqlPool`, `MlNode`, and raylib's `Wave`, `Sound`,
`Music` and `AudioStream`. A `Tensor`, a model and an optimizer are not
checked by their type: tasks may compute with one, and it is an error when one
changes it in place (`add_`, an optimizer's step) meanwhile, as said above.

A `val` field of an interface type holds one of the types that implement
the interface. When one of them has a `var` field, and the interface has a
method that is neither `readonly` nor `pure`, or when one of them holds a
handle to an object that can be written, so can the object with the field.
A function value whose closure holds such a handle counts the same. Code
that only reads the other fields of the object is let through; this is not:

<!-- doctest-expect-error: E0379 -->
```iron
interface Step {
    func step() -> Int
}

object Counter impl Step {
    var n: Int
    init() {
        self.n = 0
    }
    func step() -> Int {
        self.n = self.n + 1
        return self.n
    }
}

object Engine {
    val step: Step
}

//iron:borrow
func main() {
    val engine = shared Engine(Counter())
    val t = spawn("worker") {
        return engine.step.step()
    }
    println("{engine.step.step()}")
    await t
}
```
<!-- /unreleased -->

A handle to an object whose fields are all `val`, a `Mutex`, `RWLock`,
`Channel`, `Arena`, `Pool` and the atomic types are shared freely, and
what a `Mutex` or `RWLock` holds is guarded by it, with everything
reached from it through `shared` and `weak` handles. A `shared` or `weak`
handle to one of them is shared as freely as the object:

```iron
object Job {
    val seq: Int
}

//iron:borrow
func main() {
    val jobs = shared Channel[Job](4)
    val done = shared Mutex(0)
    val t = spawn("worker") {
        val j = jobs.recv()
        done.lock().set(j.seq)
        return 0
    }
    jobs.send(Job(7))
    await t
    println("{done.lock().get()}")
}
```

```output
7
```

<!-- unreleased -->
A `Tensor`, a layer, a model and an optimizer of the ml library (section
9.11.3) share what LibTorch keeps for them, and their types do not say who
writes it: `t.mul_tensor(u)` only reads `t`, `t.mul_tensor_(u)` changes it.
The rule asks what each side does. Two that only read go together; when one
changes a tensor that the other uses, it is `E0379`:

<!-- doctest-expect-error: E0379 -->
```iron
import ml

func count(t: Tensor) {
    for i in range(1000) {
        val _ = t.add_scalar_(MlScalar.int(1))
    }
}

func run(seen: Tensor) {
    val t = spawn("count") {
        count(seen)
        return 0
    }
    count(seen)
    await t
}

func main() {
    match Ml.zeros([1]) {
        MlResult.Ok(t) -> run(t)
        MlResult.Err(e) -> println(e.to_string())
    }
}
```

A view of a tensor (`narrow`, `detach`, `m.parameters()`) is the same tensor
here, and the result of an operator that computes one is another. Two
parameters may be the same tensor. `docs/ml.md` lists what changes a model.
<!-- /unreleased -->

<!-- doctest-expect-error: E0379 -->
```iron
//iron:borrow
func main() {
    var n = 0
    val t = spawn("writer") {
        n = 7
        return 1
    }
    println("{n}")
    await t
}
```

<!-- unreleased -->
The owner writes what the task reads through a pointer; after the `await`
it may:

<!-- doctest-expect-error: E0379 -->
```iron
object Board {
    var best: Int
    init() {
        self.best = 0
    }
}

//iron:borrow
func main() {
    var board = Board()
    val p: *Board = board
    val t = spawn("reader") {
        println("{p.best}")
    }
    board.best = 7
    await t
}
```
<!-- /unreleased -->

A value that hides state does not cross, whatever holds it:

<!-- doctest-expect-error: E0379 -->
```iron
object Counter {
    val bump: func() -> Int
}

func make() -> Counter {
    var n = 0
    return Counter(func() -> Int {
        n = n + 1
        return n
    })
}

//iron:borrow
func main() {
    val c = make()
    val t = spawn("bump") {
        c.bump()            -- E0379: the closure in `c` writes a `var`
        return 0
    }
    c.bump()
    await t
}
```

```iron
//iron:borrow
func main() {
    var n = 0
    val t = spawn("writer") {
        n = 7
        return 1
    }
    await t
    println("{n}")
}
```

```output
7
```

A task may not write a global, and may not read a global that some
function writes, unless the global is a lock, a channel or an atomic
(`E0380`). Passing a global to a `var` parameter counts as a write
because the callee can mutate its storage. A global only its
initializer writes is free to read.

<!-- unreleased -->One write is not one of these: a turn of a parallel `for` over a range,
outside every task, may write its own element of a global list (`G[i] = ...`
with `i` the variable of the loop, `b.xs[i] = ...` for a list in a global
object), as it may of a local one (7.4). Three things must hold. The value
the global holds has no handle, pointer, view, function or interface value
in it, at any depth. No code a turn runs besides the body uses the global:
no function, no `drop` or `copy` block, and every function a turn runs is
in view. And the program does not give the global, or a part of it that is
no number, `Bool` or `String`, another name under which a task could reach
it while the loop runs: a checked pointer to it, a `val` or a loop variable
that names an element in place around code that starts a task or writes the
global, an argument or a receiver of a function that keeps or returns it,
that writes the global itself or through what it calls, or that runs a
function it is given. Lending the list to a function that only reads it
(`total(G)`) is no such name. The write still counts as one for every other
task: a task that uses `G`, or runs a function that does, is `E0380`, and so
is one that runs a function with the loop in it.

```iron
var squares: [Int] = [0, 0, 0, 0]

//iron:borrow
func main() {
    for i in range(4) parallel {
        squares[i] = i * i
    }
    println("{squares[3]}")
}
```

```output
9
```
<!-- /unreleased -->

A call from a task counts as what the called function does. Its summary
(6.9.9) lists the globals it may write and may read, itself or through the
functions it calls, and the call is reported as the write or the read
would be, with the function that touches the global. The `copy` and `drop`
blocks of a value the task copies or ends, and of what it captures, count as
functions it calls:

<!-- doctest-expect-error: E0380 -->
```iron
var served = 0

func count_one() {
    served = served + 1
}

func handle() {
    count_one()
}

//iron:borrow
func main() {
    val t = spawn("worker") {
        handle()
        return 0
    }
    handle()
    await t
}
```

The message names the call, the global and the function: ``task `worker`
calls `handle`, which writes the global `served` (in `count_one`) without
a lock``. A call to a function declared with `globals(w)`, which names no
global, is reported as a write of some global. A method called on a global
writes it when it assigns a field of its receiver, grows a list of it or
stores an argument in it, and so does a function that is given the address
of the global and assigns through it.

A function the task names as a value counts as called by the task: one
it gives to a callee (`run(count_one)`) and one it binds (`val f =
count_one`). A `val` of the function around the task that is bound to a
named function is that function, and one bound to a lambda is that
lambda, whose body then counts as the task's own. Any other function value is held to the rule that follows.

A task may call
any other function value only when its type is `threadsafe func`
(5.3.1): one read from a `var`, a field, a list element or a global, the
result of a call, a parameter of a lambda, and a parameter of the
function around the task. Nothing where the task is shows which function
such a value holds, so a plain `func` there is an error (`E0380`),
whatever the function does. The same holds for such a value the task
gives to a callee that calls what it is given, and for a function the
task calls that makes such a call itself or through what it calls
(`calls-unfollowed`, 6.9.9). The first thread may call any function
value.

<!-- doctest-expect-error: E0380 -->
```iron
var served = 0

func count_one() {
    served = served + 1
}

//iron:borrow
func serve(on_request: func() -> Void) {
    val t = spawn("worker") {
        on_request()
        return 0
    }
    served = served + 1
    await t
}

func main() {
    serve(count_one)
}
```

With `on_request: threadsafe func() -> Void` the task may make the call.
The value is then checked where it is made, for what it captures
(`E0840`: a closure given there may capture only values that are
thread-safe and immutable) and for what it does.

A `threadsafe func` may be run by any thread: a task calls one it cannot
follow, and so does foreign code (5.8). So a named function or a lambda
that is made one is held to what a task that calls it is held to. It may
not write a global without a lock, read one that some function writes,
call a `main-thread` function, or call a function value of a plain
`func` type that nothing shows the function of (`E0380`). The value is
made wherever a function or a lambda is given, stored, assigned or
returned as a `threadsafe func`: an argument, a declared `val` or `var`,
a field, an element of a list, a payload of an enum, a value sent on a
channel, a `return`. A `val` bound to a function or to a lambda is that
function there, and so is a global `val` of a plain function type. The
`drop` and `copy` blocks of what a closure captures count as well: they
run on whatever thread copies or ends the closure. A value whose type
already carries the promise (a parameter, a field, the result of a call)
was checked where it was made.

<!-- doctest-expect-error: E0380 -->
```iron
var served = 0

func count_one() {
    served = served + 1
}

//iron:borrow
func serve(on_request: threadsafe func() -> Void) {
    val t = spawn("worker") {
        on_request()
        return 0
    }
    served = served + 1
    await t
}

//iron:borrow
func main() {
    serve(count_one)
}
```

The message is ``a `threadsafe func` may run on any thread, and this one
is `count_one`, which writes the global `served` without a lock``, at
`count_one` in `main`. The rule does not ask which thread runs the
function: one that is made a `threadsafe func` and only ever called by
the first thread is rejected too. Such a function keeps its state in an
atomic, a `Mutex` or a channel, or is passed as a plain `func`. Like the
other rules of this section it applies where the checker is on: the
initializer of a global is checked when the checker is on for its file,
and a function marked `//iron:noborrow` that makes the value is its
author's word.

A global of a library that the program uses through the library's stub
has no declaration in the program, and the program sees none of the
library's functions. The stub names the globals each public function may
read and may write, and a task that calls a function which reads one is
reported as for a global that is written: ``task `w` calls `read_it`,
which reads the global `counter`, which its library may write without a
lock``. This holds also when no function of the library writes it, which
the stub does not say. A global the program declares with the same name
is another variable.

<!-- doctest-expect-error: E0380 -->
```iron
var hits = 0

//iron:borrow
func main() {
    val t = spawn("counter") {
        hits = hits + 1
        return 0
    }
    await t
}
```

```iron
val hits = Mutex(0)

//iron:borrow
func main() {
    val t = spawn("counter") {
        val guard = hits.lock()
        guard.set(guard.get() + 1)
        return 0
    }
    await t
    val guard = hits.lock()
    println("{guard.get()}")
}
```

```output
1
```

Some functions must run on the main thread: a library that owns a window
or a graphics context serves the thread that opened it. Such a function is
declared `main-thread` (6.9.9), every function that calls it outside a
closure or a task of its own is inferred to be the same, and a task, which
is never the main thread, may not call either (`E0380`):

<!-- doctest-expect-error: E0380 -->
```iron
import raylib

func frame() {
    Draw.rectangle(Int32(0), Int32(0), Int32(10), Int32(10), RED)
}

//iron:borrow
func main() {
    val t = spawn("renderer") {
        frame()
        return 0
    }
    await t
}
```

The message is ``task `renderer` calls `frame`, which must run on the main
thread (it calls `Draw.rectangle`)``. A lambda the task builds and hands back is not
a call by the task. The window, input and drawing functions of `raylib`
(9.13) are declared this way; its functions that work only on their
arguments (decoding and filtering an `Image`, the vector math) are not, and
a task may call them. Only the standard library declares a function
`main-thread`.

#### 6.9.9 Summaries

A call is never checked against the body of the function it calls. Each
function has a *summary* that says what it may do with the pointers it is
given, and the caller is checked against that:

| Item | Meaning |
|------|---------|
| `a>result`, `a>self`, `a>b` | a pointer carried by `a` may end up in the result, in the receiver, in parameter `b` |
| `&a>result`, `&a>self`, `&a>b`, `escapes(&a)` | the same for a pointer to `a` itself: the result points into the receiver or into a `var` argument, as `Mutex.lock()` does. For a pointer or a view parameter the plain form already says this |
| `escapes(a)` | `a` may be stored in a place that outlives the call, such as a global |
| `restructures(a)` | a list reached from `a` may gain, lose or move elements |
| `releases(a)` | the function replaces the whole `var` shared handle on return without keeping the old handle. B1 checks whether the caller held the last reference |
| `consumes(a)` | the call releases or takes ownership of the resource in `a` (including `self`). B2 reports a later use before reassignment (6.9.4) |
| `resets(a)` | the arena `a` may be reset, or the arena save point `a` may be restored |
| `restructures-shared(T)` | a list of `T` reached through a `shared` handle or a global may gain, lose or move elements |
| `globals(r: g h)`, `globals(w: g h)` | it may read, or write, the globals `g` and `h`, itself or through what it calls. Names are separated by spaces. A global that is a lock, a channel or an atomic is not listed |
| `globals(r)`, `globals(w)`, `globals(rw)` | it reads, writes, or reads and writes mutable globals it does not name. The thread rule follows only named globals, so name them when they are known; the standard library always does |
| `stale(a)` | it may leave in `a` a pointer to an element of a growable list, which is stale when the call returns |
| `task(a)`, `task(T)` | the parameter or a value of the type parameter reaches a task<!-- unreleased --> that may run after the function returns, or beside code the function does not show (6.9.8)<!-- /unreleased --> |
| `task-field(O.f)`, `task-interface(I)` | a value read from this field or of this interface type reaches a task |
| <!-- unreleased -->`task-reads(T)`, `task-writes(T)`, `task-locked(T)` | a task the function leaves running reads, writes, or uses under a lock of the caller or a global one, an object `T` that the caller may hold too (6.9.8)<!-- /unreleased --> |
| <!-- unreleased -->`result-reads(T)`, `result-writes(T)`, `result-locked(T)` | the same of the task whose handle is the result: an `await` of the result ends it<!-- /unreleased --> |
| <!-- unreleased -->`touches(r)`, `touches(w)` | of a `drop` or a `copy` block of a library: it reads, or writes, an object its value reaches through a handle (6.9.8)<!-- /unreleased --> |
| `writes(a)` | it may assign a field of what `a` is: of the receiver, of what a pointer parameter points to. Called on a global, it writes the global (6.9.8) |
<!-- unreleased -->
| `writes-shared(a)`, `writes-within(a)` | it may write the object the `shared` or `weak` handle `a` shares, or one that is reached from `a` through a handle in it. Given the handle of a global, it writes the global (6.9.8) |
| `hands(a>result)`, `hands(a.part>result)` | the handle it returns may be `a`, or one found in `a` |
| `hands-part(a>result)`, `hands-part(a>b)`, `hands-part(a>self.f)` | a handle that is `a`, or is found in `a`, may be found in what it returns, in `b`, or under the field `f` of the receiver, when it is done |
| `globals(c: g)`, `globals(o: g)`, `globals(h: g)` | it may write what the global `g` holds or shares without assigning `g` by name; the handle it returns may be the one of `g`; a handle of `g` may be found in what it returns or in a parameter |
| `into(self.a>result)`, `into(a.f>b.p)`, `into(global g>result)` | the result, or the field `p` of `b`, holds a pointer into the value the place of interface type named first has now: a use of it after the place took another value is E0376 |
| `reads(self.p)`, `reads-late(self.p)`, `passes(self.p)`, `sets(self.p)`, `leaves-stale(self.p)`, `leaves-stale(self.a>self.p)`, `stores(self.p)`, `shares(self.p)`, `takes(self.p)`, `returns(self.p)`, `outlives(self.p)` | what it does with the pointers an object it is given keeps, for an object that holds interface values too: it may read what the field `p` held before the call; it may use that after it replaced an interface value of the object; it may leave it in another place; it gives `p` another value on every path; `p` may hold a pointer older than the last such replacement, or than that of the value of `a`, when it returns; it may hold one the function stored; such a pointer may be in another place too; `p` may hold what another field or argument held; the result may hold what `p` holds; it may hold a pointer into a value outside the object that was replaced since |
| `revalues(self)`, `reads(self)` | it may replace an interface value of the object; it does none of these |
| `updates(a)` | a layer of the ml library in `a` may update the running statistics it keeps |
| `locked(a)`, `locked-writes(a)`; `unlocked(a)`, `unlocked-writes(a)`; `open(a)`, `open-writes(a)` | it uses, or changes, tensors that `a` keeps in a lock: under the lock; after they left it, or came out of a channel; and those `a` has beside the lock |
| `hands-locked(a>b)`, `hands-locked(a>result)` | a tensor from `a` may be put in a lock or a channel of `b`, or taken out of one and returned |
| `runs(a)`, `adds-gradients(a)`, `gradient(a)`; `runs-locked(a)`, `adds-gradients-locked(a)`, `gradient-locked(a)` | it may run a function value or a layer in `a`; `backward` may add to the gradients of the tensors `a` was computed from; it uses the gradient of a tensor in `a`; `-locked`: under a lock of `a` |
| `writes-now(a)`, `uses-now(a)` | of a function that returns a function value: it changes, or uses, a tensor of `a` itself, not only when that value is run |
| `hands-graph(a>b)`, `hands-graph(a>result)` | `backward` of what `b`, or the result, holds may add to the gradients of the tensors in `a` |
| `hands-run(a>b)`, `hands-caught(a>b)`, and both with `-locked` | a function value found in `b` (or in `result`) may change a tensor of `a` when it is run, or use one; `-locked`: under the lock of `a` |
| `gains(a)`, `result-gains`, `result-writes-given`, `result-tangled` | `a`, or the result, may have a function value or a layer that changes a tensor of its own when it is run; one that changes a tensor it is given; one tensor both in a lock and beside it |
| `beside(a>b)`, `apart(a)`, `reads-given(a)`, `reads-given-each(a)` | it uses `a` in one thread while another uses `b`; what `a` has in a lock while another uses what it has beside the lock; what it gives the function `a` while another thread uses it; each element of a list given to the function `a` on a thread of its own. The call is refused when the two are one tensor and one side changes it |
| `locks-apart(a)`; `locks-tangled(a)`, `result-locks-tangled`; `relocks(a)` | it uses what two locks of `a` hold at once, each under its own, and the call is refused when the two hold one tensor; it puts one tensor in two locks of `a`, or of the result; it puts another lock in the place of one of `a` |
| `put-apart(a)` | it puts `a` in one of two locks that two threads use at once, each under its own. The call is refused when what is given for the other one is the same tensor |
| `keeps-made(a)`, `sends-twice(a)`, `sends-each(a)`, `uses-sent(a)`, `writes-sent(a)` | it puts a tensor that it made in a lock of `a`, or sends it on the channel `a`, and hands it to another place too; it sends one tensor on `a` more than once; it does when a list that it is given has one tensor twice; it uses, or changes, a tensor after it sent it on `a` |
| `hands-gives(a>b)`, `hands-gives-graph(a>b)`, `hands-adds(a>b)`, `hands-takes(a>b)` | a function value found in `b` (or in `result`) does this when it is run: it returns a tensor of `a`, or one computed from it; it runs `backward` of one; it puts the tensors that it is given in a lock or a channel of `a` |
| `gives-run(f)`, `uses-run(f)`, `writes-run(f)`, `runs-field(a.f)` | what a function value in `f` returns when it is run may be in the result; is used; is changed. Of an object `a` it runs the function values in the field `f` alone |
| `tensors-move(g>h)` | a tensor is taken out of the lock or the channel of the global `g` and put in that of the global `h` |
| `tensors(g: ..)` | the words above for the tensors behind the global `g`; and `gets>i`, `gets-run>i`, `gets-caught>i`: the argument `i`, a function value that changes a tensor of it or one that uses a tensor of it is put in `g` |
<!-- /unreleased -->
| `result>a` | the result stands for `a`: what is later stored in the result is stored in `a` too. A lock guard and its lock: `Mutex.lock()` is `self>result, result>self` |
| `replaces(a>b)` | beside `a>b`: what `b` held before the call is gone when it returns, without having been read, and `b` holds what `a` carries. A setter of the only field that can hold a pointer, which the compiler finds for itself when the assignment is the last thing the method does on every path; `MutexGuard.set` is `value>self, replaces(value>self)`. A local it is called on stops borrowing from what it was given before |
| `calls(f)`, `calls(f: a b)` | it may call `f` in any parameter position and use `a` and `b` afterwards. These later uses are recorded for the first 64 slots, counting the receiver. |
| `globals(guarded)` | it reaches a global that is a lock, a channel or an atomic |
| `calls-unfollowed` | it calls, itself or through what it calls, a function value of a plain `func` type that is not one of its parameters, not a named function and not a lambda: one held by a field, a global, a list element, a `var` or the result of a call. A task may not call it (6.9.8) |
| `detaches` | it starts a task that may still be running when it returns (below) |
| `main-thread` | it must run on the main thread: a task may not call it (6.9.8) |
| `none` | the default: it uses its arguments during the call and keeps nothing |

Parameters are referred to by name, with `self` for the receiver and
`result` for the returned value.

A function `detaches` when a task it starts may outlive the call: a spawn
statement (it has no handle), or a spawn bound to a `val` whose task is
not awaited on every way out. The task counts as awaited when all of
these hold:

- on every way out of the body the spawn is written in (its end and each
  `return`), an `await` of the handle has run since the spawn last ran;
  deferred statements count where they run;
- that `await` is in the same body as the spawn: the function's, a
  lambda's or a task's. An `await` inside a closure runs at a time the
  checker does not follow and does not count;
- the handle is used for nothing but `await`. `take()`, passing the
  handle to a function, copying it, storing it, returning it or naming it
  in a closure hands the task on, and the function `detaches`;
- the spawn is not reached again while the task of an earlier turn may
  still run. A loop that skips the `await` with `continue` leaves that
  task with no handle, and no later `await` ends it.

A `var` handle always makes the function `detaches`. A spawn inside a
lambda or a task is judged within that body. A call that ends the program
(`OS.exit`, an `assert` that fails) is taken as a call that returns: the
checker does not rely on the program stopping there. A call to a function
that `detaches` makes its caller `detaches` too. Two cases are correct but
still count as detaching: a handle passed to a function that awaits it,
and a handle moved into a list with `take()` and awaited from there.<!-- unreleased -->
A handle that ends in the function without an `await` counts as detaching
too, though its end waits for the task (7.1).<!-- /unreleased -->

```iron
func both(c: Bool) -> Int {
    val t = spawn("worker") {
        return 1
    }
    if c {
        return await t
    }
    return await t + 1
}

func main() {
    println("{both(true)}")
}
```

```output
1
```

`both` does not detach. Without the first `await`, the early `return`
would leave the task running, and `both` would detach.

The summary of a function with an Iron body is **inferred** from the body,
whatever its stamp, for the whole program at once: callees before callers,
and functions that call each other until nothing changes. A call through an
interface uses what any of its implementors may do. A named function passed
as a value (`apply(refill)`) may be called by whoever receives it, so what
it does to globals, to shared lists and to tasks is in the summary of the
function that passes it. A list of a global or behind a `shared` handle,
passed to a function that `restructures` it, makes the caller
`restructures-shared` of its element type. Nothing is written in the
source; `--report-borrow` shows what was inferred. A package can commit the
summaries of its public functions as contracts, so that a call from
another package is checked against the contract rather than the body
(6.9.17).

A function with no Iron body (an `extern func`, a function of the runtime,
a declaration of a library stub) cannot be analyzed, so the checker assumes
`none` about it, unless a summary is declared for it. Only two places
declare one, with `//iron:summary` above the declaration, as items
separated by commas:

- the standard library, for its functions that are implemented in the
  runtime;
- a library stub, which carries the summaries its build inferred (6.9.11).

```text
//iron:summary self>result, result>self
func Mutex.lock[T]() -> MutexGuard[T] {}
```

Anywhere else, above a program's own `extern func` included, the hint is
an error (`E0382`): summaries are inferred for Iron code and declared only
by the standard library. A program reaches C only from a function marked
`//iron:noborrow` (6.9.3), whose summary is inferred from its body like any
other, with the `extern func` taken as `none`. That function's author
answers for what the C code does with what it is given;
`--report-borrow=json` marks each `extern func` that takes or returns a
pointer, a view or a function as `"summary": "assumed"` (6.9.2), and the
run-time checks stay in place.

<!-- doctest-expect-error: E0382 -->
```iron
//iron:summary name>result
extern func getenv(name: String) -> String

//iron:noborrow
func home() -> String {
    return getenv("HOME")
}

func main() {
    println(home())
}
```

The message is `` `//iron:summary` on `getenv`: summaries are inferred for
Iron code and declared only by the standard library ``.

In the standard library, several `//iron:summary` lines above one
declaration add up. A declared summary is trusted, not checked against the
foreign code. A malformed item, a name that is not a parameter, `self` on
a function with no receiver, `result` on a function that returns nothing,
and the hint above anything that is not a function without an Iron body (a
function with a body has its summary inferred; an interface method takes
those of its implementors) are errors (`E0382`), whatever the borrow-check
setting.

The functions of the standard library that are implemented in the runtime
declare their summaries this way, so `Mutex.lock()`, `Box.new()`,
`Arena.reset()` and `map`, `filter` and `reduce` on a list are known to the
checker: a pointer put in a `Mutex`, an `RWLock`, a `Box` or a `Channel`
is followed into it and out again (also when one guard stores it and a
later guard of the same lock reads it), and the list that `map` or `filter`
returns carries what the elements and the closure carry. The built-in methods of lists, maps, sets, views, `String` and
`StringBuilder` have no declaration; the compiler holds their summaries
itself. A library's stub carries the summaries its build inferred (6.9.11).

#### 6.9.10 Fully verified, and `strict`

A stamp speaks for one body. A function is *fully verified* when it is
verified and so is every Iron function it can reach through calls, or
vouched; a function with no Iron body is outside the claim. A call reaches:

- the function, method or `init` it names;
- through an interface, the method of every type that implements it;
- through a function value, every function whose value is taken somewhere
  in the program and every function that writes a lambda, with the same
  number of parameters.

<!-- unreleased -->
Code with no Iron body in the build (`map` and the other list methods, C, a
library read from its stub) is taken to call the functions it is given: the
one an argument names, or, when the argument is a variable, a field or a
value that holds a function, any function whose value is taken, with the
same number of parameters. The receiver counts as an argument. Code that
only stores the value, such as `push` on a list of functions, calls
nothing.

```text
error[E0381]: `map` may call `bad_read`, which is given to it here and is not verified
```

A function that takes the value of another one without calling it is not
fully verified when that one is not, as if it had written the call in a
lambda. That is no `E0381`: strict reports calls. A function that names a
global which holds a function takes the value of every function the global
may hold: those of its initializer and, when some function gives the global
another value or its type leads through a handle or a pointer, any function
whose value is taken, with the same number of parameters. A call through a
global of a library that may hold a function that is not verified is
`E0381`:

```text
error[E0381]: the function value called here may be one the library's global `G` holds, which can reach code that is not verified
```

The other way round, a function that names a global of a library which can
change gives it every function whose value is taken, with the same number of
parameters: the library may run what it finds there. When one of them is not
verified, that is `E0381` too.
<!-- /unreleased -->

Calls the compiler inserts count as well: `to_string()` in an
interpolation, a deferred call, the `drop` block of a value whose scope
ends or that is overwritten, the `copy` block of a value that is copied,
and `hash` and `equals` of the key of a `Map` or a `Set`. For the last
three there is no call in the source, so a function is taken to reach the
blocks of every type one of its expressions has, looking through fields,
elements, payloads and `shared` and `weak` handles. That may be more than
what runs, never less. A pointer is not looked through: a `*T` or a
`*unchecked T`, alone or held in a field, an element or a payload, runs no
block of the `T` it points to. What is read out or overwritten through the
pointer is an expression with a type of its own, and counts as such. The
error is reported at the first such expression:

```text
error[E0381]: the compiler runs `Res.drop` for a value used here, and it can reach `bad_read`, which is not verified
```

A stub has no bodies, so for a type that comes from a library the stub
states the stamp of each of these blocks above the type (6.9.11), and that
is what the consumer's build goes by:

```text
error[E0381]: the compiler runs `Res.drop` of a library type for a value used here, and it can reach code that is not verified
```

With `"strict"`, a call in the package's own code that can reach a function
that is not verified is an error at the call (`E0381`). The message names
the function called and the unverified function it reaches, with that
function's first failure:

```text
error[E0381]: `bad_read` is not verified, and this function is checked as strict
```

<!-- unreleased -->
A call that uses a part of an interface value where it is (3.9) stops the
program when code it runs replaces that value. Where the borrow checker
sees that it does, the call is an error (`E0377`, 6.9.7). Where it can show
neither that nor the opposite, because the call runs a function value or
writes the same field of an object that may be this one, `"on"` accepts the
call, the function around it is not fully verified, and `"strict"` reports
it:

```text
error[E0381]: this call uses `self.shape.e`, a part of the interface value `self.shape`, and may run code that replaces `self.shape`
```

Make the call on a copy of the implementor in a local `var` and assign the
interface value from it, or run the function value after the call. A method that runs a function its caller
gives it is not reported itself: the caller is, unless the function it gives
is known and leaves the value alone. This is the one `E0381` that is about
the function's own body, so `//iron:noborrow` on the function takes it away.

One stop is left to the run-time check: a `drop` block that calls a function
value whose captured variable is already gone passes, and the program stops
with `destructor panicked` (6.4).
<!-- /unreleased -->

One mistake is reported once. A function that fails where the checker is
enforced has its own error, and its callers get none for it; and when a
strict function is reported, the strict functions that call it are not. So
`E0381` marks the calls that leave strict code for code that does not check
itself: a vendored package whose `borrow_check` is off, or a library whose
stub says so (6.9.11). `//iron:noborrow` vouches for a function's own body,
not for what it calls: the vouched function is not reported, but a strict
caller of it is when it can reach a function that is not verified. No
function of the standard library is unverified, so calls into it pass.

#### 6.9.11 Libraries

A `type = "lib"` package (section 10.2) is used through its `.iron-stub`,
which has no bodies, so the library's build writes there what the checker
found. The second line of the stub is `-- iron-stub-borrow: 8`, the version
of this format (a stub of format 2, which lacks only the items `writes`,
`result>a` and `replaces`, is still read, and so is one of format 4,
which lacks only the capabilities, one of format 6, which lacks only
the lists of changes described below, and one of format 7, which lacks only
their `lends` items). Above each public function and method stands
`//iron:stamp verified`, `//iron:stamp vouched` or
`//iron:stamp unverified`, and the `//iron:summary` that was inferred when
it is not the default. ` full` follows `verified` or `vouched` when the
function can reach no function that is not verified.

```text
//iron:stamp verified full
//iron:summary &self>result
pub func first() -> *Item {}
```

Above a public object stands one such line for each block the compiler
may run for a value of the type, named first: `drop`, `copy`, and `hash`
and `equals` when they are not public. The stamp of `drop` and of `copy`
speaks also for the blocks of the library's own types that the object
holds in its fields; a type the object only points to is not held.

```text
//iron:stamp drop verified full
pub object Res {
```

<!-- unreleased -->
Above a `pub` global that holds a function, itself or inside its value,
stands the stamp of its initializer (borrow format 15), with ` full` when
every function it may hold is fully verified (6.9.10):

```text
//iron:stamp verified full
pub val scale: func(Int) -> Int
```

In a stub of an older format nothing says so. Under `"strict"` a call of a
function such a global may hold is then `E0381`; rebuild the library.
<!-- /unreleased -->

An object of the stub declares, without bodies, each `init` of the
library's object (named ones too) and its `drop` and `copy` blocks. A
program that uses the stub calls them in the library: `Name(args)` runs the
library's `init`, and a value of the type runs the library's `drop` and
`copy` wherever the program drops or copies it, as it would with the
library's source in the build. An `init` without `pub` is declared so that
`Name(args)` is not taken for a field-wise construction; calling it from
the program is `E0320`, as from another file of the library's package
(section 5.10).

A method without `pub` that implements a method of an interface in the
object's `impl` list is declared too: the program checks the `impl` list
of every object of the stub, and calls the method through the interface.

The fields of an object are listed in the stub in order, for its layout,
each with `pub` where the library wrote it. A field without `pub` is
private to the library: reading or setting it from the program is `E0320`,
and so is the field-wise construction of an object that has one, as from
another file of the library's package (section 5.10). The source of the
stub itself (a generic function, a method of a generic object) reaches
them. The accessors of the `pub` fields of an object that is not generic
are declared in the stub as its methods are, and the library's archive
defines them; a program reads and sets such a field in place, and calls
the accessor only where it writes the call. Those of a generic object are
made for each instance. A stub written before fields kept their `pub`
lists every field as private: rebuild the library.

A summary states where borrows flow, not which places a function changes,
and the rule for operands in use (`E0377`, section 6.9.7) needs the second:
it reads it from a function's body, and a stub has none. So above each
function, method, `init`, `drop` and `copy` block and interface method of
the stub stands `//iron:changes`, with what the library's build found the
function to change, itself or through what it calls:

```text
//iron:stamp verified full
//iron:changes handle{Cell}{shared Cell}.s
pub func wipe(c: shared Cell) -> Int {
}
```

The line is `none`, `all`, or items separated by spaces:

| Item | The function changes |
|---|---|
| `self PATH` | a place under its receiver |
| `param(N) PATH` | a place under the argument of its parameter `N`, counted from 0 with the receiver |
| `global(NAME) PATH` | a place under a global of the library (`_` for a global of a library it uses) |
| `handle{T} PATH` | a place under some value of type `T` that a pointer or a handle refers to |
| `globals` | a global that has no name there |
| `runs(N)`, `runs` | whatever the function given for parameter `N`, or a function it keeps, changes |
| `calls(I.m)` | whatever the method `m` of the library's interface `I` changes in the types of the program that implement it<!-- unreleased -->; a program has none (`E0339`, below)<!-- /unreleased --> |
| `blocks` | whatever a `drop` or `copy` block of the program changes: the function copies or ends a value of an interface, a function type or a type parameter |

After the changes, and after `all` too, come the places the function lends
to a call of its own while a function it is given may run (section 6.9.7).
They are no changes:

| Item | While the function given for parameter `N` runs (`_`: any function it is given), the function holds |
|---|---|
| `lends(N)PLACE` | the value of `PLACE` |
| `lends_address(N)PLACE` | the address of `PLACE`, which a change of the list, map, optional or handle around it ends |

`PLACE` is `self PATH`, `param(M) PATH`, `global(NAME) PATH` or
`handle{T} PATH` as above (written without the space), or `any` for a
place the stub cannot write.

<!-- unreleased -->
Among them stand what the function holds of a list it is given a view of
while it makes a change, and the views it gives to a function it is given
(the last item of the rule in full, section 6.9.7; borrow format 10). A
place under `param(M)` with `M` a view parameter is a place of the list the
call gives a view of:

| Item | The function |
|---|---|
| `while=CHANGE held(o)PLACE` | lends the value of `PLACE` to a call of its own that makes `CHANGE`, an item of the first table |
| `while=CHANGE held(l)PLACE` | reads `PLACE` for an operation of its own, and a later operand of the operation makes `CHANGE` |
| `while=CHANGE held_address(o)PLACE`, `held_address(l)PLACE` | the same for the address of `PLACE` |
| `held(o)any` | may hold any place while it makes any change |
| `gives(N:S)PLACE` | calls the function given for parameter `N` with a view of `PLACE` as its argument `S` (`*` after the place: a view of something stored under it) |
| `gives(_)any` | gives some function it is given some view |
| `passes(N:S)param(M)` | calls the function given for parameter `N` with the function given for parameter `M` as its argument `S` (borrow format 12, as the next two) |
| `passes(N:S)any` | the same with a function that is not one of its parameters |
| `passes(_)any` | may call any function it is given with any other |

A stub of an older format states none of these: a function of it that has
a view parameter holds any place while it makes any change, and one that
is given a function of functions may call it with any other it is given.

Above `//iron:changes` may stand `//iron:clashes` (borrow format 11), with
what the rule on lists and views (section 6.9.7) reads from a body: the
loops, elements and views the function holds while it makes a change under
another name or runs a function it is given, and each place it changes.

```text
//iron:clashes for(owns,)param(0).pages%{String} while=global(book).pages:ro; does global(book).pages:ro; exact;
//iron:changes global(book){Book}.pages
pub func fwalk(var o: Book) {
}
```

A call is then judged as with the source of the library: `fwalk(book)` is
`E0377` with the checker on, since its loop runs over the list it changes,
and a call that gives a function a view of what it frees is `E0377` on every
build. A global of another library, private or not, is written with the
library that owns it, `extern(NAME)in(PACKAGE)` (borrow format 16), so the
rule also holds where the view and the change come through different stubs.
The form of the items belongs to the compiler and changes with the format.
A line that cannot be read is an error (`E0382`). A stub of an older format
has no such line, and those calls are not reported: rebuild the library.
<!-- /unreleased -->

`PATH` is the steps from there to the place, each after the type of the
value it is taken from: `{T}.field`, `{T}[]` for an element; a place that
is reached with no step is written `{T}`, its own type. The types these
lines name are the parameters of a function without `pub` at the end of the
stub, `__iron_changes_types_<package>`, which the program's build resolves
like any declaration; nothing calls it and no code is made for it. A
private type named only there is declared in the stub like the others.

After the steps of a place may stand `*`, when the function may change
anything under the place, and `+`, when the place is a list that the
function only adds to (`push`, `insert`), which releases no element of it.
A line that starts with `all` goes on with the items above for what the
function changes far from what a call gives it: through a pointer or a
handle it kept, in a global of the library, by running a function it kept
(`runs`), in the methods and blocks of the program (`calls`, `blocks`). A
global whose types the stub cannot write is `global(NAME){}*`. `unlisted`
after them says that the function changes more of that kind than the line
lists; without it, a function whose line is `all` changes what it is
given, what the items name, and nothing else. A stub written before these
items (borrow format 8 and older) says `all` alone, which is read as
`all unlisted`: rebuild the library.

What the `drop` and `copy` blocks of the library change, those of its
private types included, is stated once more at the start of the stub, above
a function without `pub` named `__iron_changes_blocks_<package>`: a program
may hold a value of a private type behind an interface or inside a function
value, and end it. Nothing calls that function either.

A program that uses the stub is then rejected where the same program with
the library's source in its build is. A function or block of a stub with no
such line, or one that cannot be read, or one whose list the library's
build could not write in this form (`all`: more than 64 places, or a type
the stub cannot name, such as a type of another package or an instance of a
generic type), counts as changing anything: every operand in use across a
call of it is `E0377`. This is so for every function of a stub older than
format 7; building the library again writes the lines. A function of such a
stub, of a stub of format 7, or with a list that cannot be read also counts
as lending any place while it runs a function it is given: a lambda or a
named function given to it may then change no place that a reference
reaches. For `calls(I.m)`,
an implementation in the program that changes its receiver or a `var`
parameter also counts as changing anything, since the stub does not say
which value the library calls it on.

The stub declares each `pub` global of the library with its type and
without its initializer, `pub val limit: Int` or `pub var counter: Int`:
it is the global of the library's archive, which a program that uses the
stub reads and, for a `var`, writes. Only a `val` whose initializer is an
integer constant keeps its value (`pub val N: Int = 4`), so that the
program can name it as the size of a fixed array (section 2.3). Each name
of a destructuring `pub val (a, b) = expr` is declared by itself. A private
global is not declared, and naming it is `E0200`. The stub ends with
`func __iron_library_init_<package>() {}`, which nothing calls by that
name: a program that uses the stub runs the library's initialization
before its own globals are initialized, and that runs the initializers of
all the library's globals, the private ones included, once (section 5.7).

For the checker a global of a stub is a global like the program's own. The
stub says which globals a function writes and not what it does to each, so
a function that writes a global the stub declares counts as replacing it:
calling it in a `for` loop over that global, or over a list inside it, is
`E0377`, also when the function only writes an element, which the same
program with the library's source accepts. A `pub var` of a library counts
as written without a lock whatever the program does with it, so a task
that reads it is `E0380`; so does a `pub val` that holds a handle, a
pointer, a function or an interface value at any depth.

The stub also declares, without `pub`, each private object, enum and
interface of the library that what it prints names: the type of a field
(private fields are listed for the layout), of a parameter, a result or a
payload, an `impl` list, a generic bound, the source of a generic function
or object; each private object that implements an interface the stub
declares; and, in turn, the private types those name. They are private to
the stub: naming one from another file is `E0320`, as between the files of
a package (section 5.10), and a program that declares a type of the same
name is `E0201`. <!-- released: A value of one can still be held and given back
(`val l = make()`, `take(l)`). --><!-- unreleased -->A public signature cannot name a private type.
The library build reports `E0320` for a parameter or result, including
those of a method, initializer or interface, a generic bound, a public
field, an enum payload or a public global, even when the type of the
global is inferred. A private field or a function body may use one.<!-- /unreleased --> Above a private object stand the stamps of
its blocks, as above a public one.

The source of a generic function, and of the methods of a generic object,
is in the stub whole, since the program that uses the stub instantiates
them. What that source calls is declared in the stub as well, without
`pub` unless the library wrote it: a private function by its signature
(the library's archive defines it, as it does a public one), a private
generic function by its whole source, an `extern func` as the library
declares it, and a private method inside its object; and, in turn, what
those name. These are private to the stub in the same way: calling one
from another file is `E0320`, and a function of the program with the name
of one is `E0201`. A name is taken from the text, so a private function
named like a parameter or a field of what the stub prints is declared too.
<!-- unreleased -->
A private global that such a body reads or writes is declared without
`pub`. The body uses the binding in the library's archive. A change the
body makes to it is visible to the library and to every other instance.
A private integer constant used as an array size keeps its value in the
stub. Naming one of these bindings from the program is `E0320`.
<!-- /unreleased -->
<!-- released:
A private global that such a source reads or writes is not declared: a
program that instantiates the source gets `E0200`.
-->

A value of an interface, and a list of them, is stored the same way in the
library and in a program that uses its stub, whatever the code of either
does: over every object the stub declares for the interface, the private
ones included, whether or not anything constructs it. That is why the
private implementors are declared. A list of an interface of a library
therefore always keeps whole objects and the position of each element; a
`layout:` hint on such a list has no effect, in the library or in the
program.<!-- unreleased --> The library was built with the implementors it declares, so a
type of the program cannot be another one: `impl I`, on an object or in a
patch, is `E0339` where `I` is an interface of the stub. Implement it in the
library, or give the library a function that calls the method. An instance
the program makes of a generic object of the library (`Wrap[String]`) is such
a type too: it has the methods and satisfies a bound `[T: I]`, and it does
not convert to `I`.

The stub includes the public methods, static functions and initializers a
patch adds to an object the library declares. A private initializer stays
private, so a program cannot bypass it by setting the fields itself. A
patch of a type the library imports adds no members to the stub.

An object of the stub declares every method of the interfaces in its `impl`
list: the ones the object writes, the ones a `patch object` of the library
gives it, and its copies of the default methods. The archive defines them. An
instance the program makes of a generic object gets its copies of the default
methods from the program.<!-- /unreleased -->

A program that uses the stub checks its calls into the library against
those summaries, as it does calls into its own code, and reports each
library function with the stamp the library's build gave it. Under
`"strict"` a function of a stub is a source of `E0381` when its stamp is
`unverified`, and also when it is `verified` or `vouched` without ` full`:
nothing in the consumer's build can report what the library let through.

A stub with no such lines (one written by an older compiler) is used as
before: its functions are `foreign` and get the default summary. So is a
stub that states a newer format than the compiler reads, with one warning
(`W0617`). A stub of format 1 has stamps and summaries but says nothing of
the blocks of its types. Its functions are used as stated; under
`"strict"`, a value that holds one of its types is an `E0381`, because
nothing says the blocks are verified:

```text
error[E0381]: a value used here holds the library type `Clean`, whose stub does not say whether its `drop`, `copy`, `hash` and `equals` are verified
```

Each public function and method also has the `//iron:caps` of what it
may use (section 5.11), `none` included, and a public object whose blocks
use a capability has `//iron:caps blocks LIST`; `blocks` is accepted only in
a stub. A stub of an earlier format states no capabilities: each of its
functions and types has them all.<!-- unreleased --> Above
`__iron_library_init_NAME`, `//iron:caps` lists what the initializers of
the library's globals may use, including the initialization of libraries
it uses in turn. A library whose initialization needs no capability
states `//iron:caps none`.<!-- /unreleased -->

The compiler writes `//iron:stamp` and `//iron:changes`; `//iron:stamp`
anywhere but above a function, a method<!-- unreleased -->, a global<!-- /unreleased --> or an object of a stub, or with
another value, and `//iron:changes` anywhere but above a function or a
method of a stub, is an error (`E0382`).<!-- unreleased --> So is
`//iron:clashes` anywhere else.<!-- /unreleased -->

A change to a public function's stamp, summary or list of changes changes
the stub, so it is a change to the library's interface: code that the old
stub let through may be rejected against the new one. A library that keeps
`iron.borrow` (6.9.17) sees a change of stamp or summary in the diff of
that file, which states the same stamps and summaries as its stub; it does
not state the lists of changes<!-- unreleased -->, nor the stamps of globals<!-- /unreleased -->.

#### 6.9.12 What the checker does not follow

A `verified` stamp means the rules above found nothing in the function's
body. It is not a proof about the program, for these reasons:

- **Foreign and vouched code is trusted.** C code is outside every
  guarantee, a declared summary is taken at its word, and so is the body of
  a `//iron:noborrow` function.
- **Some flows are not followed yet.**
  - For operands in use (section 6.9.7): a function that lends a place
    behind `self`, a `var` parameter, a pointer or a handle to a call that
    runs a function value it did not receive as a parameter (one kept in a
    field, an element or a `var`, or returned by a call) or that is its
    parameter after it went through such a place, when that function
    value changes the place, and a function kept in a field behind `self` or
    a handle that replaces the field while it runs. Such a call is accepted;
    the compiled code keeps the operand, so it does not read freed memory
    ("Operands kept in compiled code").
  - A pointer to an element of a growable list that a function without a
    body leaves in storage of its caller, unless its declared summary says
    `stale(a)`.
  - A pointer into a `shared` object whose handles may live outside the
    function or whose last local holder is uncertain (section 6.9.5).
    A sole handle in the single handle field of a local is also followed.
  - A function value whose function the code that runs it cannot see: one
    read from a `var`, a field, a list element or a global, the result of
    a call, a parameter of a lambda. A loop
    over a list is accepted when such a value changes the list, and stops
    at the list's run-time check. When it replaces an element instead,
    the loop variable read after the call is
    `E0377` for a loop over a global or over a local that a closure
    shares (6.9.7). For a loop
    over a list behind `self`, a `var` parameter, a pointer or a handle
    the program is accepted, and the compiled code keeps the loop
    variable for the round (6.9.7, "The loop variable kept in compiled
    code"): it reads no freed memory.
    <!-- unreleased -->
    Under a `for` loop a value of these kinds is held to each function the
    code shows it may be (6.9.7). What is left is one that no code shows: a
    function another call kept, one read from a global `var`, one a library
    returns, and a lambda given to a function value that the caller chose.
    <!-- /unreleased -->
    <!-- unreleased -->
    A view that is read after such a value ran is `E0377` when it is a
    view of a global, of something behind a `shared` handle or of a local
    that a closure captured (6.9.7), and such a value that is given a
    function is taken to hold a view of those while it runs it; not
    followed for a view: a `shared` handle that a callee reads out of a
    field of what it was given, and such a value, or a lambda, that is
    given handles and no function and holds a view of what lies behind
    one while it changes what lies behind another (6.9.7).
    A pointer to an element of a list that is given to such a value is
    followed only into its result: when the value changes the list the
    program stops at the list's run-time check, and when it keeps the
    pointer, at the read of the stale pointer.
    <!-- /unreleased -->
    A task may call one only when its type
    is `threadsafe func`, which is checked where the value is made for
    what the function does (6.9.8).
  - A view that is not named by one list (6.9.7): a `var` view that is
    assigned and the result of a function value. A loop over one holds no
    element: an element that a function replaces under the loop is
    accepted, and the loop variable is read after its memory was freed.
    (The view itself is held, so a list that is added to or replaced is
    reported.)
  - A second name of an object that is not a followed copy of a handle
    (6.9.7): a local copy of a global `var` handle when a statement after
    it in its block may assign the global, awaits a task, or mentions the
    copy in a lambda, a task or a `defer`; a global `val` that copies a
    global `var`; a handle read out of a field or an element. A loop over
    the list behind one name is accepted when the list is changed through
    the other, and stops at the list's run-time check.<!-- unreleased --> The
    local copy is followed up to the assignment and in a lambda that runs at
    the call; not across an `await`, in a task or in a `defer`.<!-- /unreleased -->
<!-- unreleased -->
  - A second name of an object that is a pointer (6.9.7), when the pointer is
    a `var` that is assigned, was bound under a handle that is a `var`, is
    read out of a field (but for one of a local `val`), or is the result of a
    function value or of a library function. A loop over a list behind it is
    accepted when the list is changed under the name of the object, and stops
    at the list's run-time check.
<!-- /unreleased -->
  - What a closure does when it runs later: one that a callee keeps, one
    reached through a field or a parameter, one that a callee passes on to
    another function before it is called. Only a lambda written at the
    call, or held by a `val` or by a `var` that is never assigned again
    and only called, is followed, and of what it does only arena
    resets and restores, and the assignment of an interface variable.
  - A call-scoped pointer into a narrowed variable stored through an unknown
    setter or a destination alias.
  - A pointer to a captured `val` taken inside a lambda and kept in a local
    of the function around it, and a pointer to a captured `var` used
    after its cell is gone when a closure that shares the cell is kept
    past the `var`'s block, in a local that ends before the function
    does.
  - A value with a `drop` block reached through a `shared` handle, a pointer
    or a generic container, destroyed after a local it points to. One held
    by value in a field, a tuple or a list is followed.
  - A task handle in an element of a list whose index is anything else
    than `+`, `-`, `*` and `/` of integer literals, local bindings and
    fields of local values, and calls of integer functions whose body is
    such a formula; a handle that a function ends in what it is given
    only on some of its paths, at an index that is neither a literal nor
    one of its value parameters, in a parameter that a closure of it
    mentions or whose value it hands on, or in a function without a body;
    and a lambda kept by a function value
    or by a function without a body or a declared summary.
  - State a C library keeps for all its callers without a lock, when it is
    not tied to the main thread: for example, raylib's random number generator
    and its process-wide settings.
    Two threads that use one of these at once race, and the checker says
    nothing: a lone task that uses one is correct, and no lock the program
    could take is visible to the checker. `main-thread` covers the window,
    input and drawing functions. Tasks may play or stop audio and register
    callbacks after the device is initialized. The program coordinates device
    shutdown and the lifetime of each sound, stream and callback environment.
    Text formatting and conversion, path queries, file digests and the data,
    image, wave and mesh code exporters use per-call storage.
  - In the thread rule, an atomic that orders accesses in any other shape
    than the publication of 6.9.8: a flag stored with a value that changes
    from turn to turn (`flag.set(i + 1)`), a flag reused by several tasks,
    `swap`, `add` or `compare_and_set` on the flag, a wait written as `if`
    that does not leave the `if`'s block (an access inside the block),
    and a task that reaches the object through a method or a field that
    holds a handle. Such a program is rejected though it may be correct;
    vouch for it with `//iron:noborrow`.
  - In the thread rule, a lock held in a field of what a call is given is
    not counted as reached by the call. (What a function does with a lock
    it is given is checked in that function: a handle it takes from a
    guard cannot outlive the guard, 6.9.8. A function compiled without
    the borrow checker is not held to that.)
  - In the thread rule, a lock reached through a handle that has no
    name: one received from a channel, read from a list or a `var` field,
    or made from a `weak` handle (`w.shared()`). Its guards are not known
    to be those of the lock another thread names, so two accesses that
    one lock does order are rejected when the object in it can be
    written; give both threads a `val` handle to the lock (6.9.8).
  - In the thread rule, a lock the program takes by convention around an
    object that is not inside it (`val g = STATE.lock()` and then a write
    of an unrelated `shared` object). The checker sees the write and no
    lock that orders it, and rejects a correct program; put the object in
    the lock (`Mutex(state)`), which guards everything the object reaches
    (6.9.8).
  - In the thread rule, a task handle given to a function that awaits it
    (`join(t.take())`). For the function that started the task a handle
    passed on is a task left running, so the window of the task stays
    open; `await` the task where it is started.
  - In the thread rule, two threads that use different fields of one
    object (`o.a` in the task and `o.b` beside it, or the tasks of a loop
    that each write a field of their own). A use is a use of the object,
    not of one field; give each thread its own object.
  - In the thread rule, a write of a global made through a pointer to it
    that was first stored somewhere (a field, a list, a local of another
    function). A method that assigns a field of its receiver, grows a list
    of it or stores an argument in it is followed, and so is a function
    given `global`.
- **Objects are told apart by type, not by identity,** once a handle is
  reached through a field, an element or a call, unless the local it is
  reached from holds a private object (6.9.8). Correct programs are
  rejected for it when an aggregate is built from a handle that is named
  again, is given a handle after it is built, has a handle read out of
  it, or is passed to a method or function that takes or returns a
  handle: the checker then no longer knows what it reaches. The same
  uses are rejected on what a lock holds when that reaches further
  objects.
- **There is no "shared or mutable" rule.** Two pointers to the same
  storage may both write it. In Iron that cannot make either dangle; the
  writes that can are the list changes of 6.9.7.

The repository's own fixtures give a measure. Of the 174 test programs
written to show a memory error at run time, the checker rejects 154
at compile time: 46 dangling pointers, 49 stale pointers, 49 lists changed
while borrowed, 2 data races, and 8 values replaced or reset while one of
their methods runs. It accepts the other 20, which stop at their run-time
check: 17 lists changed while borrowed, 2 values replaced while one of
their methods runs and 1 stale pointer. That counts these fixtures, not
the flows listed above.

The run-time checks cover what the checker does not: the dangling and
stale pointer checks of section 6.4, the list pin of sections 4.6 and 6.8,
the arena checks of section 6.6. They stay in every build unless a
release build drops them as 6.9.16 describes, which no rule allows yet.

Where the checker rejects code that is in fact correct, restructure it as
the message suggests, or mark the function `//iron:noborrow` and keep the
run-time checks as the safety net for it.

#### 6.9.13 Run-time checks in verified code

The run-time checks catch the mistakes the rules rule out. So a check
that stops a program in code that is verified all the way down is a
mistake of the checker, or one of the cases 6.9.12 lists. A build can say
so when it happens: `iron build --borrow-audit` and `iron run
--borrow-audit` (or the environment variable `IRON_BORROW_AUDIT=1` for
every build), and every build `iron test` makes, put the stamp of each
function into the program. Then a dangling or stale pointer, a double
`free`, a list changed while borrowed, a value or an interface variable
replaced while one of its methods runs, an arena restored to a stale save
point, or a task handle awaited twice also names the function it stopped
in, with its stamp:

```text
iron: stale pointer dereference
  deref site: src/main.iron:25
  function: scenario [verified, fully verified]
  borrow audit: rule B1/B2 broken in verified code: every function this run
  can reach is verified, so this is a borrow checker bug unless manual
  6.9.12 lists the case; please report it with this program
```

The last lines appear when the program's `main` (in a test build, the test
that ran) and every global initializer are fully verified (6.9.10) and the
check did not fire in a vouched function. With `IRON_PANIC_FORMAT=json`
the same facts follow the panic as one more line,
`{"borrow_audit": {"function": ..., "stamp": ..., "fully_verified": ...,
"rule": ..., "checker_bug": ...}}`. `iron test` counts the tests that
stopped this way after its totals. The table is read only when a check
stops the program, so a run that passes the checks does the same with
it; a `--release` build never carries it.

#### 6.9.14 Diagnostics for tools: `--format=json`

<!-- unreleased -->
`--format=json`, accepted by `iron check`, `iron build` and `iron test`,
prints each diagnostic as a JSON object on a line of its own, for editors
and coding agents. Section 10.7 has the format. A borrow-check error also
has:
<!-- /unreleased -->
<!-- released:
`iron check --format=json` prints the diagnostics on standard output as one
JSON document instead of the text form, for editors and coding agents. Each
diagnostic has its `severity`, its `code`, its `message` and `span`, and the
`label`, `related` location, `note` and `help` of the text form. A
borrow-check error also has:
-->

- `rule`, the rule it breaks (`B1` to `B5`, `B7`), and `function`, the
  function it is in;
- `path`, the loan path as spans: the binding that carries the loan
  (`creation`, whose label names the place as `--why` does, `t.p`, or says
  that the checker follows the binding as a whole),
  the storage it borrows from (`origin`), the event that ended that storage
  (`end`), and the later use (`use`), as far as they apply. For a list
  changed while it is iterated (6.9.7) the loan is the loop or the call that
  holds the list, and the change is the event that ends it;
- <!-- unreleased -->`fix` and `other_fixes`, the best edit known to make the error go away and the
  others<!-- /unreleased --><!-- released: `fixes`, the edits known to make the error go away-->. Every fix is applied
  to the file in memory and the whole program is checked again, types
  included, so the functions whose results depend on the edited one's
  summary are checked too. A fix is listed only when the error is gone, no
  other error appears and no function that was verified becomes unverified.
  The fixes are sorted by `cost`: an edit that copies nothing first, then a
  copy of one element or a change in when something runs (a call computed
  earlier, a task awaited earlier), then a copy of a list (more when the
  copy is made in a loop), and marking the function `//iron:noborrow` (the
  raw memory of 6.9.3 only) last. Of two fixes of the same cost, one that
  keeps the program's behaviour comes first. Each fix has a `kind` (`move`,
  `remove`, `scope`, `copy`, `bind`, `await`, `vouch`), a `title`, an
  `effect` that says what it changes ("copies `xs` once each time the loop
  starts"), its `behaviour` and `order` (below), and its `edits`.

A fix's `behaviour` says what it does to what the program can be seen to do
(7.5.1):

| `behaviour` | Meaning |
|-------------|---------|
| `keeps-behaviour` | The checker proved that the program prints, reads, stops and synchronizes as before, in the same order. The one difference allowed is the run-time check the error is about (6.9.13): the program before the fix may stop at it, and the fixed one runs past it. |
| `changes-effect-order` | Some of the program's effects may run in another order. `order` names them: ``"`println(x)` (io) now runs after `log.flush()` (io)"``. |
| `vouch` | The fix marks the function `//iron:noborrow`: the checker no longer checks it. |

`order` is `null` unless the label is `changes-effect-order`. The checker
proves a fix keeps the behaviour from the code the fix runs at another time
(the statement it moves, the expression it computes earlier) and the code
that one is moved past:

- Neither side may synchronize with another thread: `spawn`, `await`, a
  parallel `for`, a method of `Channel`, `Mutex`, `RWLock`, an atomic or a
  `Pool`, or a lock's guard, whose end releases the lock. Awaiting a task
  earlier, or later, always changes the order of the task's effects.
- Neither side may write a binding the other reads; a closure called on one
  side may read any binding it captured, and a pointer used on one side may
  point into a value the other side overwrites in place.
- One of the two sides must do nothing observable: no capability (5.11)
  used by it or by what it calls, or by the `drop` and `copy` blocks it
  runs; no run-time check that may stop the program (an index, an integer
  `/`, `%`, `<<` or `>>` by a value that is not a literal, a call to a
  function whose body has one), no call to code whose effects are not known
  (a function value, an interface method), no `while` loop, and no write
  to a global or through a pointer, a `shared` handle or a `heap` value.

A copy (`copy`, `bind`) keeps the behaviour when the `copy` blocks of what
it copies use no capability and the call it is given to does not change it
(a method that is not `readonly` or `pure` called on it, a `var` parameter):
otherwise the call changes the copy, not the original. Removing a `free`
that a `defer free` repeats keeps the behaviour. Lifting a block's
statements into the enclosing block keeps it when the `drop` of none of its
locals, and none of its deferred statements, has an effect.

The candidates come from the events of the path, not from a list of known
programs. When two events sit in different statements of one block, the
checker tries running the earlier statement after the later one, the later
one before the earlier one, a `free`, a call or an assignment at the end of
the block, and computing the call or `await` that makes the use into a
local before the event that ends the loan (`val done = await t` before the
line that races with the task). A statement is only moved past statements
that do not read what it writes, and the other way around. A task the path
runs through is awaited before the code that races with it, or, when the
function never awaits it, at the end of its block. A `free` that repeats a
`defer free` is removed, a binding is declared before the one that borrows
from it, an element lent to one call is taken into a local first, and a
function marked `//iron:borrow` that uses raw memory may be marked
`//iron:noborrow` instead. At most eight candidates are checked for one
error, the cheapest first, and at most three fixes are listed, since each
check analyzes the whole program again. Only `--format=json`, `--emit-witness`
and the language server look for fixes; a plain `iron check` does not.

Lines and columns are 1-based and count bytes; the end of a span or an edit
is exclusive, and an insertion has its end equal to its start. The <!-- unreleased -->last line
has<!-- /unreleased --><!-- released: document
ends with--> the error and warning counts and `fixes`, how many candidate
fixes were tried, how many passed, and how many of those keep the
program's behaviour (`keeps_behaviour`).

```json
{"severity": "error", "code": "E0376", "rule": "B1", "function": "main",
 "message": "`late` is used after its arena was restored to `mark`, a save point taken before its storage was allocated",
 "span": {"file": "main.iron", "line": 14, "col": 24, "end_line": 14, "end_col": 28},
 "path": [
   {"role": "creation", "span": {"line": 12, ...}, "label": "`late` takes the borrow here"},
   {"role": "origin", "span": {"line": 11, ...}, "label": "`mark` is declared here"},
   {"role": "end", "span": {"line": 13, ...}, "label": "restored to `mark` here"},
   {"role": "use", "span": {"line": 14, ...}, "label": null}],
 "fixes": [
   {"kind": "move", "title": "Move `a.restore(mark)` after line 14", "cost": 0,
    "effect": "`a.restore(mark)` runs after the use on line 14 instead of before it",
    "behaviour": "keeps-behaviour", "order": null,
    "edits": [
      {"file": "main.iron", "line": 13, "col": 1, "end_line": 14, "end_col": 1, "new_text": ""},
      {"file": "main.iron", "line": 15, "col": 1, "end_line": 15, "end_col": 1,
       "new_text": "    a.restore(mark)\n"}]}]}
```

The language server offers the same fixes as quick fixes on the error, in
the same order, each title ending with its label (`[keeps-behaviour]`,
`[changes-effect-order: ...]` with the effects named, `[vouch]`). The first
fix is preferred, so an editor may apply it on its own, only when it keeps
the program's behaviour. `--emit-witness` prints the label after each fix
and, for a fix that changes the order, an `order:` line.

#### 6.9.15 Asking the checker why: `--why` and `--why-summary`

`iron check --why=<file>:<line>[:<col>]` lists the loans live right after
that line, in the function that holds it. With a column, the answer is for
the expression under it: the loans live right after the innermost call
(or construction) that holds the column, or failing that the innermost
statement, in the function or closure the column is in; so on
`val n = peek(a) + keep(h, a)` the column of `peek` asks about the state
before `keep` runs and the column of `keep` the state after it. For each
loan it says what holds it, the carrier: a `binding`, a `field` of a local
object, a `closure` that captured it or a `task` handle, named by the
place the checker follows: `t.p` for a field of a local object, and `h.p`
too when `p` is the only field of `h` that can hold a pointer (a nested
one is `h.inner.p`, a tuple's element `pair.1`). A value that can hold
pointers in more than one place the checker does not tell apart (the
elements of a list, an object with more fields of that kind than the
checker gives rows to) is named by its binding and marked as followed as
a whole (`whole` in JSON): the loan is in one of its fields or elements,
not necessarily all. Then what it borrows from, each origin with its kind (`local`, `heap`,
`arena value`, `save point`, `parameter`, `caller` for what a parameter's
caller passed, `element`, `shared`); the statement that last gave the
carrier its loans; when the loan came back through a call, the callee and
what its summary says, with the callee's line that makes it so; and why it
is still live: a later read (`use`), a deferred statement that reads it
(`defer`), or the `drop` block of its type, which runs when its block ends
(`drop`). The diagnostics on that line follow, with their loan path. A
loan that nothing reads after the line is over and is not listed.

```text
$ iron check --why=src/loans.iron:21
loans.iron:21, in `main`: 1 live loan after this line
  binding `best` (line 21) borrows from local `base`, local `other`
    since line 21, through `pick`: `pick` returns a value that borrows from `b`, loans.iron:14
    live: read again at line 23
```

`iron check --why-summary=<func>` explains the summary of a function
(`f`, `T.m`), fact by fact: for each one the statement of the body that
adds it, and when that statement is a call that adds it through the
callee's own summary, the same for the callee, indented one step further,
down to the statement that does it. Here `pick(a, b)` returns
`stronger(b, a)`, and `stronger` returns either of its parameters.

```text
$ iron check --why-summary=pick
`pick`: a>result, b>result
  a>result: loans.iron:14
    b>result in `stronger`: loans.iron:10
  b>result: loans.iron:14
    a>result in `stronger`: loans.iron:8
```

With `--format=json` both print one JSON object (`loans` with `carrier`,
`name`, `whole`, `decl`, `created`, `origins`, `live`, `live_at` and `through`;
`items` with `param`, `fact`, `text`, `function`, `at` and `depth`). A summary
is kept per parameter (6.9.9), so `--why-summary` names parameters, never
their fields. Both
use the borrow results stored for the package (section 10.4): only the
function asked about is analyzed again.

In the editor, hovering a borrow-check error shows its loan path and the
loans live after its line, and the language server answers the commands
`iron.borrowWhy` (arguments: the document URI, the 0-based line and,
optionally, the 0-based character of the cursor in the position encoding
the client negotiated, which picks the expression under it as a column
does) and
`iron.borrowWhySummary` (the URI, the function name) with the same JSON.
The server keeps the analysis the last command was answered from, with
the exact text it analyzed (the document, the other files of its package
and the standard-library prelude): while that text is unchanged, a command
analyzes again only the function asked about. On the 3,000-line
`apps/inventory` package an answer takes about 5 ms that way, and `iron
check --why` with the package's stored results about 70 ms.

#### 6.9.16 Dropping run-time checks: `elide_checks`

A run-time check that the checker has proven cannot fail costs time and
catches nothing. A package can ask a release build to drop such checks:

| Switch | Where | Effect |
|--------|-------|--------|
| `elide_checks = "off" \| "on"` | `[package]` in `iron.toml` | the package's default; `"off"` when absent |
| `--elide-checks`, `--no-elide-checks` | the command line of `iron build`, `run` and `test` | replaces the manifest for this invocation; the last one wins |

Another value of `elide_checks` stops the build (`E0373`). The setting
acts only in a release build (`--release`). A debug build (`--debug`,
`--debug-build`), an unoptimized build (`--no-optimize`), a test build
(`iron test`, `--test`) and a library (`type = "lib"`, whose callers are
compiled in another build) keep every check whatever it says, so a mistake
of the checker still shows up as a panic in testing, named by the
borrow audit (6.9.13).

A check is dropped only when all of the following hold:

1. **The function is fully verified, in this build.** The function the
   check is in is verified, and every function it can reach is verified
   (6.9.10). Its result was computed by this build: a build that may drop
   checks does not read the stored borrow-check results (10.4), and a
   library function is known only through its stub, so it never counts.
   Lambdas, `spawn` bodies and parallel `for` bodies keep their checks.
2. **The rule behind the check is eligible.** Each check stands for one or
   more rules, and each rule has an eligibility flag kept in the compiler.
   A rule becomes eligible only when it has no open gap (6.9.12), a
   reference model of the rules agrees with the checker on the fuzz
   corpus, and the run-time checks have caught no function the checker
   verified over an agreed fuzzing history. A rule whose gap is reopened
   becomes ineligible again.
3. **No value comes from outside the claim.** Nothing the function can
   reach is vouched (`//iron:noborrow`), a function of a library, or a
   function without an Iron body that takes or returns a pointer, a
   handle, a list, a map, a set, a function, an interface value or a value
   of a generic type, or that declares a summary (a declared summary is
   taken on trust, not checked). And nothing the function is given comes
   from such code: when a function that can reach it calls it, or its
   value is taken, its parameters and receiver hold only values of plain
   types (numbers, `Bool`, `String`, and objects, enums, tuples and
   nullables of them); and no global it reads may be written by such
   code.
4. **No task can reach it.** A function that starts a task (`spawn`, a
   parallel `for`), or that can reach one that does, keeps every check
   until the gaps of the thread rule (B7) are closed.

| Check | Rules behind it |
|-------|-----------------|
| `pointer`: a dereference through a checked pointer (6.4) | B1, B2, B4 |
| `heap`: a field of a `heap` value (6.2) | B1, B2 |
| `arena`: a field of an arena value (6.6) | B1 |
| `loop-pin`: the pin of a list a `for` loop iterates (4.6, 6.8) | B3 |
| `receiver-pin`: a receiver's storage held for a call that may free it | B1, B2 |
| `interface-pin`: an interface value held while one of its methods runs | B3 |

Everything else stays: bounds checks and the other panics that are not
about memory, the pin of a list element or a `var` argument lent to a call,
the retain of a `shared` receiver, and the layout of pointers, which keep
their generation whatever is dropped.

**No rule is eligible yet**, so no build drops a check. `iron check
--report-borrow` prints the table of the rules, each with what keeps it
from being eligible (6.9.2):

```text
elision: 0 of 7 rules eligible to drop run-time checks (elide_checks)
  B1 not eligible  a loan does not outlive its origin: open gaps (#1110): ...
  B2 not eligible  a consumed binding is dead: open gaps (#1110): ...
  B3 not eligible  no structural change while borrowed: open gaps (#1110): ...
  B4 not eligible  long-lived places hold only static loans: open gaps: ...
  B5 not eligible  raw memory stays in vouched functions: no open gap; waits for ...
  B6 not eligible  initialization: no run-time check stands for it: ...
  B7 not eligible  threads: open gaps (#1110): ...
```

`iron build --report-elided` (also `iron run`) lists, on standard error,
the checks a build dropped, one line per function with the count of each
kind of check and the rules behind it, and for the package's own functions
whose checks stayed, why: a condition above that fails, or that no rule
their checks stand for is eligible. A last line gives the totals, or says
why the build dropped nothing (the setting is off, the build is not a
release build).

```text
kept    total  src/main.iron:10  pointer [B1 B2 B4] 1: no rule its checks stand for is eligible
kept    main   src/main.iron:14  pointer [B1 B2 B4] 1, heap [B1 B2] 1: no rule its checks stand for is eligible
note: --report-elided: 0 checks dropped in 0 functions, 3 kept in 2 functions; no rule is eligible (iron check --report-borrow)
```

A program built with checks dropped behaves as the same program built
with every check, as long as the claims above hold: the checks it drops
would not have failed, and a check that cannot fail is not observable
(section 7.5.1). If one of them were wrong, the program would not
stop with the check's message where it should, and would go on with memory
that is gone. That is the trade the setting makes, and why it is off by
default and narrow.
#### 6.9.19 A failing run for a rejection: `--emit-witness`

Every borrow-check error carries its loan path (6.9.14), which is the
static witness: the steps by which the program would go wrong.
`iron check --emit-witness` also tries to show that it does. It builds the
program (a file, or in a package the package as `iron check` packs it)
with the borrow check off (its `//iron:borrow` hints
blanked out) and the borrow audit on (6.9.13), runs it with its run-time
checks, and reads which check stopped it, in which function and for which
rule. A borrow-check error of that rule in that function is then
confirmed: the program really fails. The check often fires where the
pointer is read rather than where the checker blames it, so a stop of the
same rule in a function on the same chain of calls (a callee or a caller,
four calls deep at most) or in the `drop` block of a type the function
names confirms it too. A run stops at its first failing check, so it
confirms one error at most. A panic of another kind, an exit code or a run
that does not stop confirms nothing.

The first run starts at `main`. An error in another function that this
run does not confirm gets runs of its own: each test that calls the
function (`test "name" { ... }`, run alone in a test build), then a
harness, a `main` added to the function's file (the program's own `main`
is renamed) that calls the function once. The harness builds the
arguments and the receiver from the parameter types where that is simple:
`1` for an integer, `1.0` for a float, `true`, `"witness"`, `null` for a
nullable, an empty list, an object built with its `init` or from its
fields from such values, a local for a pointer or a `var` parameter. A
generic function, an `init`, a `drop`, a parameter of a function, enum,
container, fixed array or unchecked pointer type stops it. For these runs
the check must stop in the function or in one it calls: the test or the
harness that calls it is never where the failure is. An error with no
run at all says "not reachable" and why.

```text
$ iron check --emit-witness loan_call_result.iron
error[E0376]: `best` is used after `challenger`, which it borrows from, went out of scope
...
witness: E0376 at loan_call_result.iron:22 is confirmed: the run from main stops with `iron: dangling stack pointer to frame` (a B1 check in `main`)
$ iron check --emit-witness
...
witness: E0375 at src/buffers.iron:31 is confirmed: the run from a harness that calls `unused` stops with `iron: stale pointer dereference` (a B1/B2 check in `unused`)
```

An error without a confirmed witness says so, and that the rejection may
be conservative: the checker could not see that the program is correct.
The verified fixes follow (6.9.14), and the last option, marking the
function `//iron:noborrow` and keeping the run-time checks as its safety
net (6.9.3). With `--format=json` each borrow-check error has a `witness`
object: `{"status": "confirmed", "panic", "function", "rule", "via",
"fixture"}` (`function` is where the check stopped, `via` where the run
started: `main`, `test "name"` or ``a harness that calls `f` ``) or
`{"status": "none", "reason", "via", "note"}` (`via` null when no run was
made), with `stopped` (`panic`, `function`, `rule`) when a check of
another rule or chain stopped the run, and, when a run was made,
`exit_code` and `timed_out`. The build may take 120 seconds and each run
20 (`IRON_WITNESS_BUILD_SECONDS` and `IRON_WITNESS_RUN_SECONDS` change
them); `timed_out` is true when a build or a run was killed at its limit,
which says nothing about the rejection, and the reason says so.

```text
witness: none for E0375 at consume_double_free.iron:10 (the run from main did not stop at a run-time check (it exited with code 134)): the rejection may be conservative
  fix: Remove the second `free buf` on line 10
  or mark `main` with //iron:noborrow and keep the run-time checks as its safety net
```

Of the 621 traps of `tests/compile_fail/borrow`, 63 have a confirmed
witness on record; their runnable programs are stored in its `witness/` directory.

`--emit-witness=DIR` stores each confirmed error of a single file run
from `main` or a harness as a fixture: `DIR/<name>.iron` and
`DIR/<name>.expected` (the error, as `tests/compile_fail` expects it), and
the runnable sibling `DIR/witness/<name>.iron`, the program that stopped
(without the hints, with the harness) and an `@expect-panic:` marker
naming the check that stops it.<!-- unreleased --> Run it with
`--borrow-check=off`: the checker rejects it, as it did the original.<!-- /unreleased --> The witness runs work on Linux, macOS and
Windows.

#### 6.9.17 Contracts

Summaries are inferred for the whole program (6.9.9), so an edit inside
one function can change its summary and make a caller elsewhere fail. A
package can fix what its public functions promise instead: `iron check
--update-contracts` writes `iron.borrow` next to `iron.toml`, the
*contract* of every public function, method and `init` of the package,
and the file is committed with the code. Nobody writes it by hand.

```text
# Borrow-check contracts of the public functions of this package (manual 6.9.17).
# Written by `iron check --update-contracts`: commit it with the code, do not edit it.
format 9
rules 156

Slot.init() verified full
Slot.set(x: *P) verified full: writes(self), x>self, replaces(x>self)
stronger(a: *P, b: *P) verified full: a>result, b>result
```

Each line is one function, named with its parameters after the receiver,
then its stamp and, after `:`, its summary when it is not the default: the
words of `//iron:stamp` and the items of `//iron:summary` in a library
stub (6.9.11), sorted by name. `format` is the stub format whose syntax it
uses and `rules` the version of the checker's rules that wrote it. A
generic function, a `drop` or `copy` block, the accessors of a `pub`
field and a private function have no contract: they stay inferred.

With the file there:

- A call into a public function from another package reads the
  function's contract instead of its inferred summary. Another package is
  a vendored package (section 10.3) that keeps its own `iron.borrow`, or
  the package that vendors it. With `contracts = "files"` under `[borrow]`
  in `iron.toml`, a call from another file of the same package reads the
  contract too; by default calls within a package read the bodies, as
  before. A call through an interface reads the join of the
  implementations (6.9.9), as before.
- A body whose inferred summary goes beyond its contract, or whose stamp
  is below it (`unverified` where the contract says `verified`, no ` full`
  where it says ` full`), is an error at that function (`E0390`), naming
  what it now does more and the line it comes from, under every command.
  Its callers are not reported: they are still checked against the
  contract. A `replaces(a>b)` the contract states and the body no longer
  does counts as going beyond it, since a caller relies on it to forget
  what `b` held.

  ```text
  error[E0390]: `Slot.set` does more with what it is given than its contract says: writes(self), x>self
    --> src/shapes.iron:10:9
     |
  10 |     pub func set(x: *P) {
     |         ^ its contract is line 8 of `iron.borrow`
  11 |         self.p = x
     |         - `x>self` comes from here
  ```

  Running `iron check --update-contracts` accepts the change: the
  contract grows, and the callers that no longer pass are reported where
  they call it.
- A contract that states more than the body does, a public function
  without a contract, a contract for no public function, and a file
  written by other rules or another format make the file out of date:
  each difference is a note, and the file an error under `iron check`
  (`E0391`) and a warning under `iron build`, `run` and `test` (`W0625`).
  A file of other rules is not used at all: an update of the compiler
  that changes the rules asks for `--update-contracts` once. A line the
  compiler does not write is always `E0391`.

Without the file nothing changes, and nothing requires one: a package
opts in by writing it. The language server and `ironc` on a single file
read no contract file, and `iron test` does not check it. The diff of
`iron.borrow` in a review is the change to what the package's public
functions promise: a new `x>self`, a stamp that lost ` full`, a function
that became `vouched`.

A contract fixes only what the text of a summary states. A few facts the
checker reads off a body and cannot state in a summary, such as which
element a function takes out of a list it is given, are still the body's;
so is what B3 reads of the lists a callee changes (6.9.7). A library
consumed through its stub is checked against the stub, which carries the
same lines (6.9.11).

#### 6.9.18 Ratchets and reasons

Three settings of the `[borrow]` table in `iron.toml` make sure the
verified part of a package only grows, and that every escape hatch is
deliberate and visible:

```toml
[borrow]
vouch_reasons = true        # or "issue"
min_verified = 212
min_fully_verified = 180
```

- **Reasons on vouches.** With `vouch_reasons = true` every
  `//iron:noborrow` of the package's own code says why the checker cannot
  verify the code, `//iron:noborrow: <reason>`; with `"issue"` the reason
  also names the issue that tracks it, `#123` or a link. A vouch without
  one is `E0393`, under every command. `--report-borrow` lists each vouch
  with its reason (6.9.2).

  ```text
  error[E0393]: `//iron:noborrow` on `grow` gives no reason: this package asks every vouch to say why the checker cannot verify the code
    --> src/main.iron:1:1
      1 | //iron:noborrow
        | ^
      2 | func grow(var xs: [Int]) {
        = help: write `//iron:noborrow: <why the checker cannot verify it>`
  ```

- **The ratchet.** `min_verified` and `min_fully_verified` are the least
  numbers of verified and fully verified functions (6.9.10) of the
  package's own code. Under `iron check`, fewer is `E0392` at the setting,
  and more is a note offering `iron check --update-ratchet`, which writes
  the current numbers into `iron.toml` (adding the settings when they are
  not there) and never lowers one. The count holds whatever the
  enforcement, so code with the checker off cannot lose a stamp unseen;
  lowering a number is a change to `iron.toml` a reviewer sees.
- **Unneeded vouches.** Under the ratchet a `//iron:noborrow` on code the
  checker finds nothing in is `E0394`: removed, the code would count as
  verified. A vouch on an object is needed when one of the methods it
  covers has a finding.

A vouch written since the base revision of `"changed"` (6.9.1), or of
`--borrow-base`, is a note under `iron check`, with its reason, so that a
reviewer sees each new one; `--report-borrow` marks it `new`.

## 7. Concurrency

Section 7.5 says which effects of one thread another thread sees, and in
which order.

### 7.1 `spawn` and `await`

`spawn("name") { body }` runs the body concurrently and evaluates to a
handle of type `Task[T]`, where `T` is the type of the returned value.
`await handle` blocks until the task finishes and yields that value.
A body that returns nothing (no `return`, or only bare `return`s) gives a
`Task[Void]`: `await` of it waits for the task and has no value, so it is
written as a statement of its own, like a call of a function that returns
nothing (`E0388` when it is used as a value, section 2.1.1).<!-- unreleased --> A task
that returns a `Result` and is never awaited warns (`W0620`, section
4.12): its failure is lost.<!-- /unreleased --> `Task[Void]`
is written wherever a handle type is: a binding, a parameter, a result, a
field, a `[Task[Void]]` list.
A body that returns a value returns one on every path: a bare `return`
beside a `return value` is `E0215`, and a body that can reach its end
after a `return value` is `E0293`, as for a function with a result type.
A handle can be awaited once (`E0325`). Its `take()` method transfers the
right to await to a new handle. This lets a function return a handle or
store it in a field or a list. For example, `jobs.push(h.take())` moves a
handle into a `[Task[Int]]` list and `await jobs.pop()` collects its result.
Handles in a list or in fields are separate handles: `await jobs[0]` and
`await jobs[1]` await two tasks, and so does `await jobs[i]` in a loop
whose `i` is the variable of a `range` loop, or a local `Int` that is only
increased by a small constant (`i += 1`) between awaits. Where the compiler
cannot tell two elements apart it treats them as the same handle: a
computed index, two index variables, an index that a `break`, a `continue`
or a `defer` may leave unchanged, or a list that something else can
reorder in between (a global, a list behind a `shared` handle or a pointer, a
list a closure mentions, or a parameter once any function has been
called).
<!-- unreleased -->A handle that ends without having been awaited waits for its task and
discards the result ("The end of a handle", below).<!-- /unreleased --><!-- released: Dropping the last handle lets the task finish and discards its result. --> A spawn expression may only appear as
the initializer of a `val` or `var`, or as a statement (its result is then
discarded and the task is never awaited)<!-- unreleased -->: nothing waits for it, as nothing
waits for the task of `val _ = spawn(...)`<!-- /unreleased -->. A bound spawn (`val h = spawn`)
runs on a new operating system thread. A spawn statement is a task for the
runtime's worker pool, a fixed set of one thread per CPU core but one (the
environment variable `IRON_WORKERS` sets another size): a
task that blocks (on a socket, a sleep or a database call) holds a worker
until it returns, and tasks beyond the pool's size wait their turn. Run
long-lived loops as bound spawns, and see `Http.poller` (networking guide)
for servers that keep many idle connections. The body may read `val` bindings of the enclosing
function and use `Mutex`, `Channel` and `shared` values; a list captured by a
spawn must be awaited in the same block (`E0328`), and so must a `nocopy`
value (or a value holding one), which the thread borrows from its binding
without copying or dropping it (`E0286`, 6.7). For a `nocopy` value the
await must be sure: a later statement of the same block that always runs,
with no `return`, `break` or `continue` before it that could leave the
block<!-- unreleased -->, and one that names the binding of the spawn (an `await` of another
task bound to the same name in a nested block does not count, and a `var`
handle counts only when the rest of the block does nothing with it but
`await` it, since an assignment could give it another task)<!-- /unreleased -->; to hand one to a thread that may outlive the block, make it `shared`
(and guard it with a `Mutex` when both threads use it). A thread that
writes a captured `var`, or an object through a captured binding, races
with the code that started it unless that code reads it only after the
`await` (section 7.5): the write warns (`W0604`), and in a borrow-checked
function a racing one is an error (`E0379`, 6.9.8). A thread keeps what
it captured alive until it finishes, even when the block that declared it
ends first<!-- unreleased --> (possible for a task without a handle, or one whose handle moved
on)<!-- /unreleased --><!-- released: (always possible for a spawn that is never awaited) -->: it holds its
own reference to each captured `Mutex`, `Channel`, `RWLock`, `Arena`, `shared`
value and `var`, borrows a captured list or `nocopy` value (which is why
such a spawn must be awaited), and keeps its own copy of the other values. A
checked pointer a thread reads is checked like on the thread that took it
(section 6.4): a pointer to a local of a function that has returned
dangles. A thread that is still running when the program ends is stopped
with it. When the system refuses a new thread (a limit on the
number of threads, no memory for its stack), the program stops with
"cannot start a thread", the system's reason and error number, and the
name of the task or of the pool; a program cannot ask for a thread and be
told no. The program's global bindings are released when `main` returns
only if no thread and no pool job is still running or queued then:
otherwise they stay as they are until the process ends, because such a
thread may read them up to that moment, and the `drop` block of a global
object does not run. A program that needs its globals dropped waits for
what it started before `main` returns: it awaits the handle, or lets the
`Pool` end. A thread that has sent its last message on a channel may
still be finishing when `main` receives it, so a channel alone does not
make the release certain. The jobs of a `Pool` that is itself a global
are waited for when `main` returns, before any global is released, as
the end of that pool would wait for them; they are not when a thread or
a job of the default pool is still running, which ends the program
without the release.

`Pool(name, workers)` creates a named, fixed-size worker pool. The worker
count must be a positive integer. A pool owns its workers and cannot be
copied. Its destructor waits for submitted jobs before joining the workers.
Both a spawn statement and a bound spawn accept a pool as their second
argument, for example `val h = spawn("fetch", io) { return fetch() }`.
A blocked task occupies one of the pool's workers until it can resume.
<!-- unreleased -->A `TaskGroup` can stand in the same place: its tasks run on threads of their
own and can be asked to stop (section 7.6).<!-- /unreleased -->
<!-- unreleased -->

**The end of a handle.** A task never outlives its handle. Where the life of
a `Task` ends and nobody has awaited it, the program waits there until the
task has finished, then drops its result. It does not matter what held the
handle: a local when its block ends, by `return`, `try`, `break` or
`continue` as well; a field, an element of a list or map, an optional, an
enum payload, with the value that holds it; an object behind `shared`
handles, with the last of them; a place that is assigned, for the handle it
held before; `clear()`, `pop()` or `remove()` of a list whose result is not
used; a call that returns a handle and stands as a statement. A handle that
was awaited or moved with `take()` waits for nothing: the wait is where the
handle it was moved to ends.

```iron
func work(n: Int) -> Int {
    println("working")
    return n
}

func book(ok: Bool) -> Int {
    val t = spawn("work") { return work(1) }
    if not ok { return -1 }     -- waits for the task here
    return await t
}

func main() {
    println("{book(false)}")
}
```

```output
working
-1
```

So a `val t = spawn(...)` in the body of a loop that is never awaited runs
the turns one after another. To start a task nobody waits for, write the
`spawn` as a statement.

Nothing waits in these cases:

- a `spawn` statement and `val _ = spawn(...)`, which have no handle (the
  second still runs on a thread of its own, as a bound spawn does). A handle
  that a call returns is one: `val _ = start()` holds it to the end of the
  block and waits there;
- a global that holds a handle when `main` returns. Globals end with the
  program, and the end of the program stops the tasks that still run, as
  described above. Assigning such a global while the program runs does wait
  for the task it held;
- a panic, or `OS.exit`: the program ends at once;
- a task that ends its own handle (it sets to `null` the shared field its
  handle is in). It cannot wait for itself, and goes on without a handle.

**A handle can wait for ever.** The task has to be able to finish at the
place where its handle ends. Two shapes hang:

<!-- doctest-skip: Both functions hang. tests/integration/task_handle_end_hangs.sh runs such programs with a time limit. -->
```iron
func total(m: Mutex[Int]) -> Int {
    val g = m.lock()
    val t = spawn("add") {
        val h = m.lock()        -- waits for g
        h.set(h.get() + 1)
    }
    return g.get()              -- hangs: t ends before g, and waits for the task
}

func ask(ok: Bool) -> Int {
    val replies = Channel[Int](1)
    val t = spawn("answer") { return replies.recv() * 2 }
    if not ok { return -1 }     -- hangs: the task waits for a send that never comes
    replies.send(21)
    return await t
}
```

In the first, locals end in reverse order of declaration (section 7.5), so
the handle ends while the guard still holds the lock. The order is the same
for every local, so that a task can use what was declared before its handle. Declare the handle
before the guard, or give the guard a block of its own that ends before the
handle does. In the second, send on every way out (a `defer` runs before the
locals end), or start the task after the last early `return`. The compiler
does not report either shape.
<!-- /unreleased -->

```iron
func sum_to(n: Int) -> Int {
    var total = 0
    for i in range(n) {
        total += i
    }
    return total
}

func main() {
    val a = spawn("a") {
        return sum_to(10)
    }
    val b = spawn("b") {
        return sum_to(100)
    }
    val ra = await a
    val rb = await b
    println("{ra} {rb}")
}
```

```output
45 4950
```

### 7.2 `Channel[T]`

`Channel[T](capacity)` creates a bounded queue of `T`; the element type
is written as the type argument (`val ch = Channel[Int](4)`), since no
argument carries it. `T` may be any type, a function type included, so a
channel can carry closures between tasks (`Channel[func(Int) -> Int](4)`)
and `shared` handles (`Channel[shared Job](8)`).
The capacity is at least 1 and at most 2147483647: any other is a mistake
of the program and a panic, "Channel with a capacity below 1" or "Channel
with a capacity above 2147483647", which names the line of the call and
the capacity given.
`ch.send(v)` blocks while the channel is full and `ch.recv()` blocks while
it is empty. Channels are `nocopy` and <!-- unreleased -->are released<!-- /unreleased --><!-- released: are closed --> when their
owner goes out of scope; there is <!-- unreleased -->a<!-- /unreleased --><!-- released: no explicit close and no --> non-blocking
receive.<!-- unreleased --> `ch.recv_timeout(ms: Int) -> T?` takes the oldest item,
waiting up to `ms` milliseconds. Zero or less checks the queue without waiting.
It gives `null` on timeout or when the channel is closed and empty. To send
an optional value, wrap it in an object or an enum so that a timeout and a
message are distinct (`E0220`).
In a task that can be asked to stop, `ch.recv_or_stop()` and
`ch.send_or_stop(v)` end the wait when it is (section 7.6).<!-- /unreleased --> A channel owns the items it holds as a map owns its values
(section 9.10): `send` takes its argument like `put` (a list, map or set
binding, or an object holding one, is `E0328`: send `xs.copy()` or
`xs.take()`), `recv` moves the item out, and items still queued when the
channel goes away are dropped.

<!-- unreleased -->
**The end of the items.** `ch.close()` says that no more items come, and
`ch.next()` reads to that end: it waits as `recv` does and gives a `T?`, which
is `null` once the channel is closed and every item that was queued has been
received, and stays `null`.

```iron
func main() {
    val jobs = Channel[Int](4)
    var workers: [Task[Int]] = []
    for i in range(3) {
        val w = spawn("worker") {
            var sum = 0
            while true {
                val job = jobs.next()        -- Int?: null when no more come
                if job == null { break }
                sum += job
            }
            return sum
        }
        workers.push(w.take())
    }
    for i in range(10) { jobs.send(i) }
    jobs.close()
    var total = 0
    while workers.len() > 0 { total += await workers.pop() }
    println("{total}")
}
```

```output
45
```

| On a closed channel | |
|---|---|
| `ch.send(v)` | stops the program: `send on a closed channel`, with the line of the call. So does a `send` that is waiting for room when the channel is closed: its value would be lost |
| `ch.recv()` | gives the items still queued, in order. With none left, also when it is waiting for one, it stops the program: `recv on a closed channel that is empty` |
| `ch.recv_timeout(ms) -> T?` | takes an item if one remains, otherwise gives `null` immediately |
| `ch.next() -> T?` | gives the items still queued, in order, and then `null` |
| `ch.recv_or_stop() -> T?` | the same, and `null` at once in a task that was asked to stop (7.6); `Tasks.cancelled()` tells which it was |
| `ch.send_or_stop(v) -> Bool` | gives `false`, also when it is waiting for room, and the value is dropped |
| `ch.close()` | does nothing |

Closing wakes everybody who waits on the channel. Any task that has the channel
may close it, and the channel is not consumed; a channel cannot be opened
again. Close it when nobody sends any more: the only task that sends does it
when it is done, and where several send, the code that awaits them all.
`next` does not end for a task that is asked to stop: use `recv_or_stop` there.
A channel whose element type is optional has no `next` (`E0220`): a `null` item
and the end would look the same. A channel need not be closed to be released.
<!-- /unreleased -->

### 7.3 `Mutex[T]` and `RWLock[T]`

`Mutex(value)` wraps a value in a lock; `m.lock()` returns a
`MutexGuard[T]` that holds the lock until the guard's scope ends, with
`g.get()` and `g.set(v)` to read and write the protected value. `RWLock(value)` is the
reader-writer variant: `l.read()` returns an `RWReadGuard[T]` with `get()`,
and `l.write()` an `RWWriteGuard[T]` with `get()` and `set(v)`. All of
these are `nocopy`. A lock owns its value: `Mutex(v)`, `RWLock(v)` and
`set(v)` take their argument as `Map.put` does (a list, map or set binding,
or an object holding one, is `E0328`), `get()` hands out a copy the caller
owns, `set` drops the value it replaces, and the value is dropped with the
lock.<!-- unreleased --> A value that is or holds a `nocopy` part, or keeps one in a list, a
map or a set it owns (6.7), has no copy, so `get()` on a guard of its lock
is `E0286`: a `Mutex[Map[Int, Session]]` of `nocopy` sessions cannot be
read through its guard. Keep `shared` handles in what the lock holds
(`Mutex[Map[Int, shared Session]]`: `get()` copies the map and its
handles), or give each `nocopy` value a lock of its own.<!-- /unreleased -->

A named guard releases its lock when its binding leaves scope. An unnamed
mutex, read or write guard lives through the full expression that borrows
or discards it. Temporary `Mutex`, `RWLock`, `Box`, `Channel`, `FileHandle`
and `StringBuilder` values follow the same rule. These temporaries are
destroyed in reverse creation order. For example, the guard in
`println("{m.lock().get()}")` lasts through the call to `println`. In an
`if` or `while` condition or a `match` subject, cleanup runs before control
enters the selected body, on every evaluation. A `return` computes its
value before releasing temporaries.

**A guard is held only by a local, a parameter or a temporary** (`E0386`).
Its lock is released where that binding or temporary ends, and nothing
else releases it. So a guard is not kept in a field, a list or map
element, a tuple, an optional, an enum payload, a channel, another lock or
a global, and a function does not return one: each of these is an error
where the type is written or the value is made. A function that needs a
guard takes it as a parameter, which borrows it (6.7), or is given the
lock and takes the guard itself.

**A lock is not reentrant** (`E0387`). Taking a lock while the same code
still holds a guard of it would wait forever, so it is an error where the
compiler sees both: the lock is taken while a guard of it held by a local
`val` is in scope, or twice among the unnamed guards of one full
expression (`m.lock().set(m.lock().get() + 1)`, two interpolations of one
`println`). The lock must be named the same way at both places: by a
`val`, a parameter or a chain of `val` fields of one. Two read guards of
one `RWLock` are allowed; a write guard with any other guard of the lock
is not. A closure, a task and a `defer` written while the guard is held
run at another time and are not counted. What the compiler does not see
(a function called while the guard is held that takes the same lock, a
lock reached under two names) stops the program when it runs, as
described below.

<!-- doctest-expect-error: E0387 -->
```iron
func main() {
    val counter = Mutex(0)
    counter.lock().set(counter.lock().get() + 1)
}
```

```iron
func main() {
    val counter = Mutex(0)
    val g = counter.lock()
    g.set(g.get() + 1)
    println("{g.get()}")
}
```

```output
1
```

At run time, a thread that takes a `Mutex`, or an `RWLock` it
holds for writing, again while it still holds it (through a function it
calls, or under another name) would wait for itself; the program panics
instead, with `Mutex lock already held by this thread` (or
`RWLock read lock ...`, `RWLock write lock ...`).

<!-- unreleased -->
**The order of locks, checked by rank (a prototype).** Two threads that take
the same two locks in opposite orders can each wait for the other for ever,
and most runs of such a program do not. A lock may be given a rank, an `Int`,
as a second argument: `Mutex(value, rank)`, `RWLock(value, rank)`. A thread
that holds ranked locks may then take only a lock whose rank is lower than
the rank of each of them. Taking one of an equal or a higher rank stops the
program before it waits, and names both places:

```text
iron: Mutex lock of rank 2 taken while this thread holds a lock of rank 1
  site: app.iron:9
  held: Mutex lock of rank 1, taken at app.iron:8
  help: a thread that holds a ranked lock may take only locks of a lower rank
```

```iron
val accounts = Mutex(100, 2)
val journal = Mutex(0, 1)

func main() {
    val a = accounts.lock()
    val j = journal.lock()      -- rank 1 under rank 2: in order
    j.set(a.get())
    println("{j.get()}")
}
```

```output
100
```

- A lock without a rank is not checked and does not count for the others, so
  ranks can be added to a few locks at a time.
- A guard counts from the `lock()`, `read()` or `write()` that made it until
  it releases the lock. Two read guards of one `RWLock` are allowed; a write
  guard taken under a read guard of the same lock is an equal rank and stops
  the program.
- The locks counted are those of the thread. A task that waits for another
  task of its pool may run that one itself, on its own thread, and the locks
  it holds then count for both: the first cannot let go of them before the
  second is done. When another thread runs the second task they do not.
- The check is in every build but a `--release` one. A release build
  evaluates the rank, as any argument, and checks nothing.
- It reports an order that a run took. A program that runs without a report
  has not been shown to be free of deadlocks: another run may take another
  path, and tasks can wait for each other through locks without a rank,
  through a channel or through `await`, which have no rank.
<!-- /unreleased -->

```iron
func main() {
    val ch = Channel[Int](4)
    val producer = spawn("producer") {
        for i in range(3) {
            ch.send(i * 10)
        }
        return 0
    }
    var got = 0
    for i in range(3) {
        val x: Int = ch.recv()
        got += x
    }
    await producer
    println("{got}")

    val counter = Mutex(0)
    val worker = spawn("worker") {
        for i in range(100) {
            val g = counter.lock()
            val cur: Int = g.get()
            g.set(cur + 1)
        }
        return 0
    }
    for i in range(100) {
        val g = counter.lock()
        val cur: Int = g.get()
        g.set(cur + 1)
    }
    await worker
    val final_guard = counter.lock()
    val total: Int = final_guard.get()
    println("{total}")

    val settings = RWLock(5)
    val reader = settings.read()
    val seen: Int = reader.get()
    println("{seen}")
}
```

```output
30
200
5
```

A channel of closures hands work to another task; each closure keeps what
it captured alive until it has run:

```iron
func main() {
    val jobs = Channel[func(Int) -> Int](4)
    val base = 100
    val producer = spawn("producer") {
        for i in range(3) {
            val k = i * 10
            jobs.send(func(x: Int) -> Int { return x + k + base })
        }
        return 0
    }
    var total = 0
    for i in range(3) {
        val job: func(Int) -> Int = jobs.recv()
        total += job(i)
    }
    await producer
    println("{total}")
}
```

```output
333
```

### 7.4 Parallel `for`

`for x in xs parallel { ... }` runs the iterations of the loop on several
threads and waits for all of them. A bare `return` finishes one iteration.
Returning a value from an iteration is an error (`E0215`). The body must
not write bindings of the enclosing scope (`E0208`); use a `Mutex` to accumulate.
A write is an
assignment to the binding or to a part of it, a call of a method that
may change it, and giving it or a part of it to a `var` parameter,
whatever the callee does with it; the call counts wherever it stands in
the body, a condition, an argument, the target of an assignment and a
`defer` included. Taking a writable view of it is a write too, whatever
the iteration then does with the view: `xs.view_mut()` is the means to
write any element of `xs`, and the place written through it names the
view, not the list (`xs.view_mut()[0] = i`, `val v = xs.view_mut()`, a
function given the view). So are `spare(n)`, `commit(n)` and `free()` of
a list, every operation of a `StringBuilder` but `len()` and `bytes()`,
and `take()` of a map or a set. Read an outer list through `view()`.<!-- unreleased -->
A closure made outside the body is one closure for every iteration, and
what it changes is held to the same: when it, a closure in it or one it runs
changes a captured `var` in one of these ways, the body may not call it or
give it to a call, whatever name it has there: a second name, a `var` it was
assigned to, an element of a list or a map, the result of a function. A
function whose parallel `for` runs a parameter may not be given one
(`each(func(k: Int) { total += k })`), and the error is at that call. State
the closure or the iteration declares itself is its own.<!-- /unreleased --> A method
that may change it is one that is not `readonly` or `pure`, called on
the binding or on a part of it: on the object a `shared` handle shares
(`ledger.add(i)` with `val ledger = shared Ledger()` changes the one
object every iteration reaches), on an interface value, and named
through its type (`Tally.bump(count)`). These three are not reported
when the iterations run one at a time: the first statement of the body
takes a lock declared outside the loop (`val g = l.lock()`, or `write()`
of an `RWLock`), `g` is used by `get()` and `set()` only, and the body
has no `spawn` and no `defer`. The iterations are threads
that run at the same time, so the thread rule compares them with each
other as well (6.9.8, "The turns of a parallel `for`"), in every build:
a function that is given the handle and writes the object, a copy of the
handle made in the iteration, a handle read from a field or an element
and a task the iteration starts are `E0379` with no `//iron:borrow` and
no `--borrow-check`. So is what an iteration does to a global through a
function it runs (`E0380`): `bump()` where `bump` writes a global, and
`G[i] = peek()` where `peek` reads the list `G`. A parallel `for` is held to all of this wherever it
is written: in a lambda, in the body of a task, in a `defer` and in the
value of a global too.
With `i` the
loop variable, `xs[i]` is the iteration's own element: it may be
assigned, changed by a method and given to a `var` parameter. `range(n)` and lists
may be iterated in parallel; a list is iterated through a binding
(`for x in xs parallel`), not a list expression. A parallel body cannot
capture a `nocopy` value (`E0286`): share it as `shared` and guard it with a
`Mutex`, since several worker threads may use it. The `parallel(io)` form runs the loop on the named `Pool` bound to `io`.

```iron
func main() {
    val total = Mutex(0)
    for i in range(8) parallel {
        val g = total.lock()
        val cur: Int = g.get()
        g.set(cur + i)
    }
    val g = total.lock()
    val sum: Int = g.get()
    println("{sum}")
}
```

```output
28
```

Every other iteration writes its own element at the same time, so a body
that writes `xs[i]` may use `xs` as `xs[i]` and by `len()`, and in no
other way (`E0208`): an index that is not the loop variable alone
(`xs[0]`, `xs[i - 1]`, `xs[j]`), a loop over `xs`, and `xs` or the value
that holds it given to a call may all reach an element that another
iteration is writing. What is apart from the list may be used: another
list, another field of the object that holds it (`b.ys[0]` beside
`b.xs[i] = ...`), and another row named by a literal (`g[1][i]` and
`g[2][0]` beside `g[0][i] = ...`).<!-- unreleased -->
A list that a map holds is a list like any other: a body that changes
`m.get(k)[i]` may not read `m.get(k)[0]`, and may use the value of
another key when both keys are literals (`m.get(1)[0]` beside
`m.get(0)[i]`), `m.len()`, `m.has(k)` and `m.keys()`.<!-- /unreleased --> The rule reads the body alone, so it
also rejects a read of an element that no iteration happens to write.
The loop variable is the loop's: a binding of the same name declared in
the body is another binding, and a body that assigns the loop variable
has no element of its own. A parallel `for` in the body is run by every
iteration, so the element it writes must be indexed by the outer loop
variable too (`g[i][j]`). The variable of a `for` over the list that is
around the parallel loop (`for row in g`) is an element of the list in
place, under another name: the body may use it as it may use that
element (`row[i]`, `row.len()`), and not to reach what another iteration
writes (`row[0]`). A number or a Bool is read into the variable when its
turn starts and may be used freely. Under the thread rule the same holds through a
second binding of a `shared` object that holds the list (6.9.8). A
checked pointer taken before the loop would be one more name of the
list, and under the thread rule a parallel `for` may not capture one at
all (6.9.8, "Pointers and views").<!-- unreleased --> That is an error of every build (`E0379`).

The list is held to this under every name the program gives it, in every
build. A handle bound to another handle (`val k = h`), an alternative of
an `if`, a view kept in a `val` and what a function returns a view of are
the list they were made from. A closure made before the loop reaches what
its body reaches (`val rd = func() -> Int { return b.xs[0] }`, then
`b.xs[i] = rd()`), and so does a function a turn calls, by its name,
through a parameter (`apply(rd)`), or as a function value: a value that
does not show its function may be any function or closure of that type
that the program stores in a value. A turn runs the methods it calls, for
an interface those of every type that implements it, and the `init` of
what it constructs. Two handles to one type may hold one
object unless one of them holds a new object that nothing else holds.

A writable view taken outside the loop is a name of the list too. With
`v` a `ViewMut`, a turn may read any element of `v` when no turn writes
one, and otherwise it writes and reads `v[i]` alone; it may not give `v`
to a function that can write through it, to a method that is not
`readonly`, or to a task. A slice that starts where the turn says
(`v.slice(i * w, i * w + w)`) is accepted without a look at whether two slices
overlap: only the borrow checker reports it, as a captured `ViewMut`
(6.9.8).<!-- /unreleased -->

Two names of a function are one value when its caller gives it the same
value for both. A method whose parallel `for` writes `self.xs[i]` and
reads `o.xs[0]` is right for two objects, and `b.run(b)` makes them one:
that call is `E0208`. A call is held to this for the receiver, for every
argument and for a global the function names (`fill(b.xs, b)`,
`b.run(b.xs)`, `g.run()` where `run` reads the global `g`), and through
the functions that hand them on. Only memory that the two names really
share counts. A parameter that is not `var`, like the receiver of a
`readonly` or `pure` method, has its own copy of the fields of the value
and of a fixed array or a bounded vector in them, taken when the call is
made, and shares the elements of a list and what lies behind a handle; a
value that is or holds a `nocopy` value is never copied. A copy of the
element the turns write is that element unless it is plain data (numbers
and Bools, and objects, fixed arrays, tuples, optionals and enums made
of them alone): a string or a list in the copy is the one the element
owns. So
`b.run(b)` is accepted when `xs` is a `[Int; 8]` and the parameter is not
`var`, and rejected when `xs` is a list or the parameter is `var`. Give
the call a copy (`b.run(b.copy())`) for the value it only reads.

When an iteration needs the element of another iteration, the loop is
not parallel: the result would depend on which iteration ran first.
Write a plain `for`:

```iron
func main() {
    var xs = [1, 0, 0, 0, 0]
    for i in range(5) {
        if i > 0 {
            xs[i] = xs[i - 1] * 2
        }
    }
    println("{xs[4]}")
}
```

```output
16
```

For an element that no iteration writes, take a copy before the loop:

```iron
func main() {
    var xs = [10, 1, 2, 3, 4]
    val first = xs[0]
    for i in range(5) parallel {
        if i != 0 {
            xs[i] = xs[i] - first
        }
    }
    println("{xs[1]} {xs[4]}")
}
```

```output
-9 -6
```


### 7.5 Order of execution

This section is the one place that says in which order a program's
effects happen. Iron's optimizer, the C compiler, the dropping of run-time
checks (`elide_checks`, 6.9.16), the borrow checker (6.9) and the fixes it
offers (6.9.14) all rely on it.

#### 7.5.1 Within one thread: as if in program order

A thread may be executed in any order that has the same *observable
behaviour* as running it in program order. The observable behaviour of a
program is:

- its input and output: standard input, output and error, files and
  directories, the environment, processes, the network, the window and
  devices;
- where it stops: a run-time check that fails (6.2 to 6.8), `assert`,
  `assert_eq`, `assert_ne` and `OS.exit`, including which of them stops the
  program first and what it printed before, and its exit status;
- calls into foreign code (`extern func`, 5.8);
- reading a clock and drawing random numbers;
- starting a task and every synchronizing operation of 7.5.2;
- what another thread can see: a write to memory that another thread
  reads after a synchronizing operation.

The capabilities of 5.11 (`io`, `net`, `spawn`, `time`, `random`, `ffi`,
`panic`) name these effects for each function; a run-time check is
observable too, although no capability counts it. Everything else is not
observable: computation, allocation, reads and writes of memory no other
thread sees, and how long anything takes. The optimizer may compute
values earlier or later, merge them or leave them out, and may remove a
run-time check it proves cannot fail, but it moves no observable effect
past another, and no run-time check past another check or an effect.
The fixes the borrow checker offers are labelled by the same rules: a fix
labelled `keeps-behaviour` leaves the observable behaviour as it was,
apart from the check the error is about (6.9.14).

*Program order* is the order of the statements, and within a statement:

- the operands of a binary operator from left to right (`and` and `or`
  evaluate the right operand only when it decides the result);
- a call's arguments from left to right, then the call; a method call's
  receiver first, then its arguments; the arguments of a construction
  (`T(a, b)`), the elements of a list or tuple literal and the parts of a
  string interpolation from left to right;
- `xs[i]`: the list, then the index, then the bounds check;
- `place = value`: the value first, then the expressions inside the place
  (the receiver, the index), then the store; `place op= value`: the place's
  expressions first, once, then the value;<!-- unreleased --> an
  index of the place, and a handle, a pointer or a view it is reached
  through, keeps the value it had before `value` ran, so the element or the
  object that is read is the one that is written (`xs[n] += next()` where
  `next` changes `n`);<!-- /unreleased -->
- `return e`: `e` first, then the exit of each block it leaves.

When a block exits (falling off its end, `return`, `break`, `continue`) its
deferred statements run in reverse order of registration, each evaluating
its expressions when it runs, not when it was registered; then its locals
are destroyed in reverse order of declaration, running their `drop` blocks
(6.7); an inner block exits before the block around it. The temporaries of
a full expression are destroyed when it ends, in reverse order of creation
(7.3).

```iron
func tag(s: String, v: Int) -> Int {
    println(s)
    return v
}

func pair(a: Int, b: Int) -> Int {
    return a * 10 + b
}

func main() {
    println("{pair(tag("first", 1), tag("second", 2))}")
    var xs = [0, 0]
    xs[tag("place", 1)] = tag("value", 7)
    xs[tag("compound place", 0)] += tag("compound value", 3)
    println("{xs[0]} {xs[1]}")
    var i = 0
    while i < 2 {
        defer println("deferred sees {i}")
        i += 1
    }
}
```

```output
first
second
12
value
place
compound place
compound value
3 7
deferred sees 1
deferred sees 2
```

**Stopping.** A run-time check that fails, an assertion that fails or a
panic on any thread stops the whole program at once: the standard output
written so far is flushed, the message goes to standard error and the
process aborts (exit status 134 on Linux and macOS). Deferred statements, `drop` blocks and other
tasks do not run after it. `OS.exit(code)` flushes standard output and
ends the process with `code`, also without running them (9.6.1). Of two
checks that can fail, the one that comes first in program order stops the
program, at every optimization level: `val q = a / z` followed by
`val v = xs[i]` reports the division when both would fail.

#### 7.5.2 Between threads: happens-before

Threads are ordered only where they synchronize. An operation *happens
before* another when it comes first in one thread's program order, when a
synchronizing edge below links them, or through a chain of the two. A read
sees the last write to the same place that happens before it. The edges:

| Edge | Guarantee |
|------|-----------|
| `spawn` | everything before the `spawn` (or the parallel `for`) happens before the first statement of the task's body; for a spawn statement on a pool (7.1) as for a bound spawn |
| `await` | everything the task's body did happens before `await` returns; every iteration of a parallel `for` happens before the statement after the loop |
| `Channel` | a `send` happens before the `recv` that takes its value; the values of one sender arrive in the order it sent them; when the channel is full, the `recv` that makes room happens before the waiting `send` returns<!-- unreleased -->. A `recv_timeout` that takes an item orders the same operations as `recv`. A timeout orders nothing. The `close` that closes the channel happens before a `next`, `recv_timeout` or `recv_or_stop` that gives `null` because no more items come<!-- /unreleased --> |
| `Mutex` | releasing a guard (when it leaves scope, 7.3) happens before the next `lock()` of the same mutex returns |
| `RWLock` | releasing a write guard happens before every later `read()` or `write()` returns; releasing a read guard happens before a later `write()` returns |
| `AtomicInt`, `AtomicBool` | every operation is sequentially consistent: all of them take place in one order that every thread sees, and a store happens before each load that reads its value, so what the storing thread did before it is seen after the load |
| `shared`, `weak` | the release of the last strong handle, which runs the `drop` block, happens after everything every holder did with the object |
| program end | `main` returning ends the program; a task still running is stopped where it is, and the globals are then not released (7.1) |

A lock, a channel or an atomic reached through a `shared` or `weak`
handle is the same object, and these edges are those of the object,
whichever handle each thread names it by.

A `threadsafe` promise (5.3.1) is a check on types and adds no
synchronization. A single `print` or `println` call writes its text, and
`println` its line break, without output of another thread in between;
the order of two threads' lines is the order their calls happen in. A line
of `log` (9.7) is the same.

```iron
object Cell {
    var v: Int
    init(v: Int) {
        self.v = v
    }
}

func main() {
    val ch = Channel[shared Cell](2)
    val t = spawn("producer") {
        for i in range(3) {
            val c = shared Cell(0)
            c.v = i * 10
            ch.send(c)
        }
        return 0
    }
    for i in range(3) {
        val c: shared Cell = ch.recv()
        println("{c.v}")
    }
    await t
}
```

```output
0
10
20
```

#### 7.5.3 Data races

Two accesses to the same place from different threads, at least one of
them a write, that no happens-before edge orders are a *data race*. In a
borrow-checked function (6.9.1) the thread rule B7 rejects them: a task
that writes a captured `var` or a writable `shared` object while the code
that started it may use it (`E0379`), and a task that writes a global, or
reads one that a function writes, without a lock (`E0380`) (6.9.8).
Elsewhere a task that writes a captured binding, or an object through
one, warns (`W0604`), and the compiler does not look further. What a racing program does is not
defined: a read may see an older or a newer value, or, for a value larger
than a machine word (a string, a list, an object with several fields),
part of each; a loop may never see a change another thread makes; and a
string, list or `shared` count written by two threads at once may be left
broken, after which the program may crash. The run-time checks do not
detect races (6.4). Share values through a channel, a lock or an atomic
type instead.

<!-- unreleased -->
### 7.6 `TaskGroup`: tasks that can be asked to stop

A `TaskGroup` holds tasks that belong together. `spawn("name", g) { ... }`
starts one in the group `g`; everything section 7.1 says of a bound spawn
holds for it. The end of the group waits for every task started in it, also
for those started by a `spawn` statement, which have no handle. No import is
needed, and no other kind of task can be asked to stop.

| Call | What it does |
|---|---|
| `TaskGroup()` | a new group. It is `nocopy`: pass it to a function, or keep it in an object |
| `g.cancel()` | asks every task of the group to stop, and does not wait |
| `g.await_within(ms, task) -> T` | `await task`, and after `ms` milliseconds asks that task, and no other, to stop. Still waits, and gives the task's own answer |
| `g.all(tasks) -> [T]` | takes a `[Task[T]]`, gives every answer in the order of the list. Where `T` is a `Result`, the first `Err` asks the others of the list to stop |
| `g.race(tasks) -> [T]` | the first task to finish wins, also with an `Err`; the others are asked to stop. Gives every answer: the winner's first, then the others in the order of the list |
| `Tasks.cancelled() -> Bool` | was the task that runs this asked to stop? |

**To ask is not to stop.** A task that is asked goes on until it returns. It
is never ended in the middle, so what it opened is closed, its `defer`s and
`drop` blocks run, and an order it was sending is either sent or not. Whoever
asks also waits: after `await_within`, `all` or `race` none of the tasks they
were given is running, and after the end of a group none of the group is. So
a time limit is not a promise about time: a task that is slow to look makes
`await_within` take longer than `ms`.

**No answer is thrown away.** A task may have done its work a moment before it
was asked. Its answer is then its `Ok`, and that is what these calls give.
`race` gives the losers' answers too, because two brokers may both have filled
the order:

```iron
import time

enum OrderError { Cancelled, Rejected(String) }

-- Stands for a broker that takes `ms` milliseconds to look at an order.
func place(broker: String, ms: Int) -> Result[String, OrderError] {
    Time.sleep(ms)                 -- ends at once when this task is asked to stop
    if Tasks.cancelled() { return Result.Err(OrderError.Cancelled) }
    return Result.Ok("filled by {broker}")      -- from here on the order is out
}

func text(r: Result[String, OrderError]) -> String {
    return match r {
        Result.Ok(answer) -> answer
        Result.Err(e) -> match e {
            OrderError.Cancelled -> "not sent"
            OrderError.Rejected(why) -> "rejected: {why}"
        }
    }
}

func main() {
    val g = TaskGroup()
    val order = spawn("order", g) { return place("primary", 60000) }
    println("limit: {text(g.await_within(20, order))}")

    val a = spawn("primary", g) { return place("primary", 60000) }
    val b = spawn("backup", g) { return place("backup", 0) }
    val answers = g.race([a.take(), b.take()])
    println("race: {text(answers[0])}, and the other: {text(answers[1])}")
}
```

```output
limit: not sent
race: filled by backup, and the other: not sent
```

An answer that is a `Result` and is not used warns (`W0620`, section 4.12),
for these calls as for an `await`; `val _ = g.race(...)` drops the answers on
purpose. A handle given to `await_within`, `all` or `race` is awaited by it:
awaiting it again is `E0325`, or stops the program where the compiler does
not see it. A task that was not started in the group stops the program with
`TaskGroup.race was given a task that was not started in that group`.

For the checks of the compiler a task of a group is a task like another: what
it may capture (`E0328`, `E0286`, `E0369`) and share (`E0379`, `E0380`) is what
section 7.1 and 6.9.8 say. Only an `await` in the same block lets a task borrow a
list or write a `var` of its block. The end of the group and these three calls
wait too, but the checks do not count them, so `await` the handle where the task
borrows, or give it a copy. The three calls take tasks that return a value: a
task that returns nothing (`Task[Void]`) is `E0388` there; let it return whether
it finished.

**What a task notices.** `Tasks.cancelled()` is for a loop that computes. These
waits end when the task is asked, and end at once in a task that was asked
before:

| Wait | In a task that is asked to stop |
|---|---|
| `Time.sleep(ms)`, `Time.sleep_ns(ns)` | returns early |
| `ch.recv_or_stop() -> T?` | gives `null`, also when messages are queued: they stay in the channel. Otherwise it is `next` (7.2). Not for a channel whose element type is optional (`E0220`), where `null` could be a message |
| `ch.send_or_stop(v) -> Bool` | gives up where it would have to wait for room, and says whether it sent. With room it sends, unless the channel is closed (7.2). When it gives `false` the value is dropped |
| a socket, HTTP, a WebSocket, MySQL | `Err` with the case `Cancelled` of its error enum. A call made after the task was asked sends nothing and takes nothing; one under way ends at its next wait, within about ten milliseconds. `Cancelled` says what is known: the bytes written, the phase of the request, whether the statement can have reached the server ([networking](networking.md), [MySQL](mysql.md)) |

Everything else goes on until it is done, and only then does the task notice:

| Wait | In a task that is asked to stop |
|---|---|
| `ch.recv()`, `ch.next()`, `ch.send(v)` | keeps waiting, however long. Whoever asked waits too: a task that may be asked to stop uses the two methods above |
| `m.lock()`, `rw.read()`, `rw.write()` | keeps waiting: there would be no guard to give |
| `await` of another task, the end of a handle, a `Pool` or a group, a parallel `for` | keeps waiting |
| `Net.tcp_listen`, `Net.udp_bind` and `Net.tcp_dial` while the system looks up a name; files; a child process | keeps waiting |

```iron
func main() {
    val orders = Channel[Int](8)
    val g = TaskGroup()
    val worker = spawn("worker", g) {
        var placed = 0
        while true {
            val order = orders.recv_or_stop()     -- Int?: null when asked to stop
            if order == null { break }
            placed += 1
        }
        return placed
    }
    g.cancel()
    orders.send(7)                                -- nobody takes it any more
    val placed = await worker
    println("{placed <= 1}")
}
```

```output
true
```

**How far a request goes.** It is for good: nothing takes it back. A task
started in a group after `g.cancel()` starts as asked. Asking a task also asks
the groups that task opened, and so the tasks of those; a group a task opens
after it was asked starts as asked. A task started with a plain `spawn`, or
in a `Pool`, is in no group, also when the task that starts it is: nothing asks
it to stop. `Tasks.cancelled()` is `false` there and in `main`, and the waits
above are the ordinary ones. A turn of a parallel `for` answers for the task
the loop is written in.

**The end of a group** waits and does not ask. Leaving a function early, with
`return` or `try`, waits for the tasks as they are: call `g.cancel()` first, or
in a `defer`, where they should stop. Two groups or a group and a handle end in
reverse order of declaration, as other locals do. A panic, in a task or
outside, and `OS.exit` end the program at once and wait for nothing; so does
the end of `main` for a group that is a global. A task that ends its own group
(it holds the last `shared` handle of the object the group is in) does not wait
for itself.

`g.cancel()` happens before a `Tasks.cancelled()` that gives `true` returns,
and before a wait returns that ended because of it (7.5.2). What a task did
happens before `await_within`, `all` or `race` returns.

Every system runs this the same way. `IRON_SCHEDULE` schedules a group, the
request and the waits above except those for the network, which it refuses for
any program.
<!-- /unreleased -->

---

## 8. Compile-time evaluation

`comptime expr` evaluates `expr` while compiling and replaces it with the
resulting constant. The evaluator handles integer, float and boolean
literals and arithmetic (`+ - * / %`, comparisons, `==` and `!=`, unary
`-` and `not`), the bitwise operators and shifts (`& | ^ ~ << >>`), the
numeric conversions (`UInt64(x)`, `Int8(x)`, `Float(n)`, ...), string
literals, list literals and indexing, object
construction, the built-ins `len`, `range`, `fill` and `read_file(path)`
(which reads a file relative to the source file and yields its contents),
and calls to top-level functions whose bodies use only `val`, `var`,
assignment, `if`, <!-- unreleased -->`match` over an integer or an enum, <!-- /unreleased -->`while`, `for` and `return` over those values.<!-- unreleased -->
A function can construct an enum, pass it to another function and match
it as a statement or for a value. Only the selected arm runs. An enum
cannot be kept in the final constant (`E0231`).<!-- /unreleased --> The
evaluation computes what the same call computes at run time: integer
arithmetic wraps at the width of its type<!-- unreleased --> (an overflow is an error,
`E0232`, in a build with `--check-overflow`)<!-- /unreleased -->, unsigned values compare and
divide as unsigned, a shift by the width or more gives 0 (or the sign for
`>>` of a signed value), a float converted to an integer saturates, and
`fill` makes independent copies. An object is
built at compile time only when it has no `init` (positional
construction). Method calls<!-- unreleased --> (except `wrapping_add` and its like,
section 3.2.1)<!-- /unreleased -->, field access, string concatenation,
interpolation, reading a global, `break` and `continue`, lambdas, <!-- released: `match`,
enum values, --> tuples (literals and destructuring), and `heap` or `shared`
allocation are not available at compile time (`E0231`). The result is
kept as a constant only when it is a number, a boolean, a string, or a list
or object built from such values: a result that is or holds an optional (a call to a
function returning `Int?`, a list of type `[Int?]`, an object field of type
`Int?`) is `E0231`, while an optional binding may hold a constant (`val o:
Int? = comptime 1`). An error while evaluating, such as an integer division by
zero, a shift by a negative count or an index out of range, is `E0232` (a float divided by zero is an
infinity or NaN, as at run time, and `%` on floats is the exact remainder
`fmod` with the sign of the dividend: `5.5 % 2.0` is `1.5`, `-5.5 % 2.0`
is `-1.5`, and a zero divisor gives NaN). Evaluation is limited to one million
steps and to calls nested 256 deep (`E0230`). The result is typically
bound to a global `val`. A `comptime` expression that sizes a fixed array
or bounded vector (`[Int; N]` with `val N = comptime f(3)`, or `[Int;
comptime f(3)]`) is evaluated while that type is checked, before the other
compile-time evaluations; it must produce an `Int`, and does not read
files.

```iron
val TABLE_SIZE = comptime (64 * 4)
val FACTORIAL_5 = comptime fact(5)
val SQUARES = comptime squares(4)

func fact(n: Int) -> Int {
    var acc = 1
    for i in range(n) {
        acc = acc * (i + 1)
    }
    return acc
}

func squares(n: Int) -> [Int] {
    var out = fill(n, 0)
    var i = 0
    while i < n {
        out[i] = i * i
        i += 1
    }
    return out
}

func main() {
    println("{TABLE_SIZE} {FACTORIAL_5} {SQUARES[3]} {len(SQUARES)}")
}
```

```output
256 120 9 4
```

### 8.1 Compile-time field reflection

Field reflection is a source expansion facility. It runs after a generic
function is materialized or an interface default is copied to an implementing
object, while the reflected object type is concrete. The resulting program
contains ordinary field accesses and literals. There is no run-time type or
field descriptor.

`comptime for f in fields(T)` visits the fields of object `T` in declaration
order. `T` may be `Self`, a type parameter that has become concrete, or a
concrete object type. Inside the loop, the field descriptor has these
compile-time properties:

| Form | Compile-time value |
|---|---|
| `f.name` | declared field name as a `String` |
| `f.index` | zero-based declaration index as an `Int` |
| `f.type` | declared type, usable in a type position or `comptime match` |
| `f.is_var` | whether the field was declared `var` |
| `f.is_nullable` | whether the declared type is nullable |
| `f.is_pub` | whether the field is public |
| `f.visibility` | `"public"` or `"private"` |
| `f.doc` | the field's documentation (section 1.2) as a `String`, or `null` |
| `f.tag(name)` | the value of the field's `//name:value` directive as a `String`, or `null` |

`name` must be a string literal. A directive belongs to the field when it is
on its own line in the comment run directly above the field, or at the end of
the field's line; `//json:` gives `""`, and when a key is written more than
once the first value is used. The compiler gives directive keys no meaning of
its own: each library reads and validates its own. The object-level forms are
`typeinfo(T).doc` and `typeinfo(T).tag(name)`, read from the comments above
the object declaration.

```iron
interface Columns {
    readonly func columns() -> String {
        var out = ""
        comptime for f in fields(Self) {
            comptime if f.tag("db") != "skip" {
                comptime if f.tag("db") == null {
                    out = out + f.name + ";"
                } else {
                    out = out + f.tag("db") + ";"
                }
            }
        }
        return out
    }
}

object Row impl Columns {
    // The primary key.
    val id: Int          //db:row_id
    val name: String
    val secret: String   //db:skip
}

func main() {
    println(Row(1, "a", "s").columns())
}
```

```output
row_id;name;
```

Field metadata can be passed to an object or enum constructor, including
inside `heap` and `shared` allocations. If a reflected field holds a task
handle, `await value.(f)` waits for that field's task.

`value.(f)` becomes a direct access to that field. It may appear on either
side of assignment when the field and value are writable. A default method
in an interface may read private fields after an object opts in with `impl`.
The fields the standard library keeps to itself are the exception: a
program's reflection loop that reaches one is `E0320` (section 5.10).
The body of a reflection loop is code of the file the loop is written in,
whatever file declares the reflected type: a name or a member written in it
is visible or `E0320` exactly as outside the loop (section 5.10).

```iron
interface Describe {
    readonly func describe() -> String {
        var out = ""
        comptime for f in fields(Self) {
            out = out + f.name + "="
            comptime match f.type {
                Int -> { out = out + self.(f).to_string() }
                String -> { out = out + self.(f) }
                E? -> { out = out + "nullable" }
                else -> comptime error("Describe does not support this field")
            }
            out = out + ";"
        }
        return out
    }
}

object User impl Describe {
    val id: Int
    val name: String
}
```

`comptime if` selects a branch from compile-time field metadata. An unselected
branch is removed before name resolution and type checking. `comptime match`
does the same for a type. It accepts exact named types, nullable patterns such
as `E?`, list patterns such as `[E]`, constructed type patterns such as
`Map[K, V]`, and an interface name implemented by the subject type. Pattern
identifiers bind types for use in the selected body. If no arm applies and
there is no `else`, the compiler reports `E0360`. `comptime error(message)`
reports `E0232` only when its containing branch is selected.

`Fields[T]()` supports construction by reflected assignment in an opted-in
interface default. If `T` has a zero-argument `init`, construction calls it so
its defaults are preserved. Otherwise the compiler constructs the object
field by field. `b.(f) = value` marks a field present, `b.missing()` returns
the first missing non-nullable field name as `String?`, and `b.build()` returns
the completed `T`. Nullable fields are not required.<!-- unreleased --> A field may be of an
enum type or a `Map`. The method may return `Result[Self, E]`; an object that
holds a list or a `Map` is then moved into the result,
`Result.Ok(b.build().take())`.<!-- /unreleased -->

Reflection forms are compile-time-only. Using one where no concrete reflected
type is available is `E0357`; reflecting a non-object is `E0358`; a condition
that is not a reflection constant is `E0359`; and a type that cannot be safely
initialized for `Fields[T]` is `E0361`. Enums and reflection over generic
object declarations are not part of this stage.

---

## 9. The standard library

The standard library is a set of Iron declarations (in `src/stdlib/`)
whose bodies are provided by the C runtime. Modules marked *import* must be
imported by name (section 5.9); the rest is always available. Functions on a
module object are called as `Module.function(args)`; methods are called on
values. A module function may be generic, like a top-level function
(section 5.2): its type arguments are inferred from the arguments, as in
`Json.encode_list(points)` (`func Json.encode_list[T: JsonEncodable](xs:
[T]) -> String`).<!-- unreleased --> Where the arguments do not say them, they are written
at the call, as in `Json.decode[Order](text)`. The same holds for a static
method of a program's own type.<!-- /unreleased -->

The library's helper functions, tables, `extern` declarations and the
fields that hold a runtime handle are private to it (section 5.10).

### 9.1 Built-in functions

These are available everywhere without an import.

| Function | Description |
|---|---|
| `println(s: String)` | writes `s` and a newline to standard output |
| `print(s: String)` | writes `s` without a newline |
| `len(x) -> Int` | number of elements of a list, array or vector, or characters of a string |
| `range(n: Int)` | the sequence `0 .. n-1`, only valid as the iterable of `for` |
| `fill(n: Int, v: T) -> [T]` | a list of `n` copies of `v`; panics when `n` is negative |
| `min(a: Int, b: Int) -> Int`, `max(a: Int, b: Int) -> Int` | smaller or larger of two integers |
| `clamp(x: Int, lo: Int, hi: Int) -> Int` | `x` limited to `[lo, hi]` |
| `abs(x: Int) -> Int` | absolute value |
| `assert(cond: Bool)`, `assert(cond: Bool, msg: String)` | abort with `msg` (or the source location) when `cond` is false |
| `assert_eq(actual, expected)`, `assert_ne(a, b)` | abort, naming the source line and both values, unless `actual == expected` (`a != b`); a statement, for values that compare with `==` and have a text form |
| `read_file(path: String) -> String` | file contents; meant for `comptime` (section 8), which reads the file while compiling. Called outside `comptime` it reads the file when the program runs and panics when the file cannot be read: use `IO.read_file` there (section 9.5) |

<!-- unreleased -->
A direct call to `assert(cond, msg)` evaluates `cond` once. It evaluates
`msg` only if the condition is false. This includes calls inside
interpolated text. Put work that must always run before the assertion.
<!-- /unreleased -->

`print` and `println` take exactly one `String`; interpolate other values.
`min`, `max`, `clamp` and `abs` are `Int` only (use `Math` for floats).

```iron
func main() {
    println("{min(3, 9)} {max(3, 9)} {clamp(15, 0, 10)} {abs(-4)}")
    print("no newline, ")
    println("then one")
    assert(len("abc") == 3, "len counts characters")
}
```

```output
3 9 10 4
no newline, then one
```

#### 9.1.1 `Result` and how the library reports failure

[Handling failure](handling-failure.md) teaches `Result`, `try` and
`match` together, with a complete program; this section is the reference
for `Result`.

The standard library reports what goes wrong in one of three ways, and
which one tells the caller what kind of thing happened:

| What happened | How it is reported | Example |
|---|---|---|
| Nothing is there, and that is an ordinary outcome | `T?`: the value or `null` | `IO.read_line()` at the end of the input, `OS.env(name)` for a variable that is not set |
| The operation failed, for a reason the caller may need | `Result[T, E]`: `Ok(value)` or `Err(error)` | `"12x".to_int()`, `IO.read_file(path)` |
| The program broke one of its own invariants | a panic: the program stops with the source line | an index out of range, `pop()` on an empty list, an integer division by zero |

Two things follow, and the converted modules hold to them. No operation
reports failure as a value that is also a valid success: a text that is
not a number does not parse as `0`, and a file that cannot be read does
not read as `""`. And no result lets the value be read without the
failure having been looked at: there is no record with a `data` field next
to an `error` field. A fallback is asked for by name, `s.to_int_or(0)`,
`r.value_or(0)`, so that it shows where the program reads.

<!-- unreleased -->
The module that reports an error also has the text of it:
`describe(error) -> String` gives one line for a log or a message to a
person, `IO.describe(e)` for an `IOError` and `Http.describe(e)` for an
`HttpError`. `"{e}"` prints the name of the variant alone.

| Error | Text |
|---|---|
| `IOError`, `ReplaceError` | `IO.describe`, `IO.describe_replace` |
| `NetError`, `TlsError`, `HttpError`, `WebSocketError` | `Net.describe`, `Tls.describe`, `Http.describe`, `WebSocket.describe` |
| `UrlError`, `TimeError`, `CryptoError`, `BinaryError`, `DecimalError` | `Url.describe`, `Time.describe`, `Crypto.describe`, `Binary.describe`, `Decimal.describe` |
| `DecodeError` | `Hex.describe`, `Base64.describe` |
| `CholeskyError`, `RandomStateError` | `Math.describe_cholesky`, `Math.describe_random_state` |
| `MysqlError`, `MysqlReadError` | `Mysql.describe`, `Mysql.describe_read` |
| `JsonError`, `JsonDecodeError` | `Json.describe`, `Json.describe_decode` |
| `CsvError`, `DbError`, `CompressError`, `RegexError`, `ImageError`, `RaylibError` | `Csv.describe`, `Database.describe`, `Compress.describe`, `Regex.describe`, `Bitmap.describe`, `Raylib.describe` |
<!-- /unreleased -->

`Result` is declared for every program, without an import:

```text
enum Result[T, E] {
    Ok(T),
    Err(E),
}
```

`E` is an enum of the module that says which failure it was and keeps what
is known about it: `ParseError` has the position of the character that is
not part of the number, and `IOError` has the path and, for a failure the
library has no name for, the system's error number and message. A function
that only succeeds or fails returns `Result[Void, E]`, whose `Ok` carries
nothing (section 2.1.1).

A `Result` is taken apart with `match` (section 4.7), which must cover both
variants. Four methods cover the common cases without one:

| Method | Description |
|---|---|
| `r.is_ok() -> Bool`, `r.is_err() -> Bool` | which variant it is |
| `r.value_or(default: T) -> T` | the value, or `default` when it is an `Err` |
| `r.expect(message: String) -> T` | the value; on an `Err` the program stops with `message`. On a `Result[Void, E]` it is a statement |

`value_or` and `expect` return a copy of the value, as `get_or` of a map
does, and the `Result` keeps its own. They are therefore not available
for a value that is never copied implicitly: one that owns a list, a map
or a set, or holds an interface value (`E0328`), or a `nocopy` value such
as a `LineReader` (`E0286`). Such a value is used in the `Ok` arm of a
`match`, which lends it; `.copy()` there makes a second owner. `expect`
on a `Result` that nothing else owns (the result of a call, of an `await`
or of a `try`, as in `LineReader.open(path).expect("the log opens")`)
copies nothing: the value moves out of the `Result`, which ends there, so
it is available for every type; only a `Result` kept in a binding, a
field or an element goes on owning its value. A value match moves the
payload of such a `Result` the same way (section 4.7.1). A
`Result` whose value or error is or holds an interface value is itself
never copied implicitly, like any enum with such a payload (section 6.8):
`val r2 = r` is `E0328`, and `r.copy()` copies it. `value_or`
has no meaning on a `Result[Void, E]` (`E0388`). A `Result` has no other
methods (`E0220`), and no other enum has any (section 5.6).

`expect` is for a failure that would mean the program itself is wrong (a
constant that must parse, a file the program wrote a line earlier). For
anything that comes from outside, `match` and decide.

```iron
enum OrderError {
    BadQuantity(String, ParseError),
    TooLarge(Int),
}

func quantity(text: String) -> Result[Int, OrderError] {
    match text.to_int() {
        Result.Ok(n) -> {
            if n > 1000 { return Result.Err(OrderError.TooLarge(n)) }
            return Result.Ok(n)
        }
        Result.Err(why) -> return Result.Err(OrderError.BadQuantity(text, why))
    }
    return Result.Ok(0)
}

func show(text: String) {
    match quantity(text) {
        Result.Ok(n) -> println("{n} lots")
        Result.Err(e) -> {
            match e {
                OrderError.TooLarge(n) -> println("{n} is over the limit")
                OrderError.BadQuantity(what, why) -> {
                    match why {
                        ParseError.Empty -> println("no quantity")
                        ParseError.Invalid(at) -> println("'{what}' is not a number at character {at}")
                        ParseError.OutOfRange -> println("'{what}' does not fit in an Int")
                    }
                }
            }
        }
    }
}

func main() {
    show("250")
    show("2500")
    show("25o")
    show("")
    show("99999999999999999999")
    val known = "64".to_int().expect("64 is a number")
    val r = "7".to_int()
    println("{known} {r.is_ok()} {r.value_or(0)} {"x".to_int().value_or(-1)} {"x".to_int_or(-1)}")
}
```

```output
250 lots
2500 is over the limit
'25o' is not a number at character 2
no quantity
'99999999999999999999' does not fit in an Int
64 true 7 -1 -1
```

An error is passed to the caller as it is with `try` (section 9.1.2), and
by returning it from the `Err` arm, as `quantity` does, when the caller is
given a different error than the one received; with a `match` that gives a
value (section 4.7.1) the `Ok` arm gives the number and the rest of the
function is not nested. A `Result` that a statement ignores
(`IO.<!-- unreleased -->remove<!-- /unreleased --><!-- released: delete_file -->(path)` on a line of its own) warns (`W0620`, section
4.12); `val _ = IO.<!-- unreleased -->remove<!-- /unreleased --><!-- released: delete_file -->(path)` ignores it on purpose.
[Handling failure](handling-failure.md) shows each form and when to use
it.

**Rule for library authors.** A function of a library (the standard
library's modules, and any package meant for others) follows the table
above. Return `T?` only when absence is the single thing that can go wrong
and is not an error of the caller. Return `Result[T, E]` when the caller
can do something different depending on the failure, with one error enum
per module, a variant per failure a caller would tell apart, the facts the
function has at the point of failure in the variant's payload (a path, a
position, a system error number and message), and an `Other` variant
rather than a guess when the system reports something the module has no
name for. Do not use an integer code, an empty string, an empty list,
`-1` or a `Bool` for failure, and do not return a record whose data can
be read without its error. Panic only for a misuse the caller could have
ruled out before the call. When a fallback is useful, offer it as a
second function named `<name>_or` that takes the fallback as its last
argument.

The modules that follow this convention today are the prelude (`Result`,
number parsing) and `io`. The others report failure as they did before,
each as its own section describes, and are converted one module at a
time; [the failure convention](failure-convention.md) lists every
operation of the library that can fail, with how it reports failure now
and how it will.

#### 9.1.2 `try`

`try e`, for an `e` of type `Result[T, E]`, is the value of the `Ok`. When
`e` is an `Err`, the function returns that `Err` to its caller at once:
the bindings in scope are dropped and the `defer` blocks run, innermost
first, exactly as for a `return` written at that point. It replaces the
`match` whose `Err` arm is `return Result.Err(e)`. This section is the
reference; [Handling failure](handling-failure.md) shows where `try`
belongs in a program, next to `Result` and `match`.

```iron
enum ConfigError {
    Missing(String),
    NotANumber(String),
}

func field(text: String, name: String) -> Result[String, ConfigError] {
    for line in text.split("\n") {
        val parts = line.split("=")
        if parts.len() == 2 and parts[0] == name { return Result.Ok(parts[1]) }
    }
    return Result.Err(ConfigError.Missing(name))
}

func number(text: String, name: String) -> Result[Int, ConfigError] {
    val raw = try field(text, name)
    match raw.to_int() {
        Result.Ok(n) -> return Result.Ok(n)
        Result.Err(why) -> return Result.Err(ConfigError.NotANumber(raw))
    }
    return Result.Ok(0)
}

func check(text: String) -> Result[Void, ConfigError] {
    if (try number(text, "port")) > 65535 {
        return Result.Err(ConfigError.NotANumber("port"))
    }
    return Result.Ok()
}

func area(text: String) -> Result[Int, ConfigError] {
    try check(text)
    return Result.Ok(try number(text, "width") * try number(text, "height"))
}

func show(r: Result[Int, ConfigError]) {
    match r {
        Result.Ok(n) -> println("area {n}")
        Result.Err(e) -> {
            match e {
                ConfigError.Missing(name) -> println("no '{name}'")
                ConfigError.NotANumber(what) -> println("'{what}' is not a number")
            }
        }
    }
}

func main() {
    show(area("port=80\nwidth=3\nheight=4"))
    show(area("port=80\nwidth=3"))
    show(area("port=80\nwidth=3\nheight=tall"))
    show(area("width=3\nheight=4"))
}
```

```output
area 12
no 'height'
'tall' is not a number
no 'port'
```

**Where it may stand.** `try` is allowed in a function, a method or a
lambda whose result type is a `Result` with the same error type `E`; the
value type may differ (`area` returns an `Int` and tries a
`Result[Void, ConfigError]`). The error is returned as it is, with no
conversion: when the two error types differ the program is rejected
(`E0343`, which names both), and the `Err` arm of a `match` builds the
caller's error from the one received, as `number` does for a
`ParseError`. Elsewhere there is nowhere to return the error to, and
`try` is `E0342`:

- in a function that does not return a `Result`;
- in `main`, which has no caller: `match` on the `Result`, or stop the
  program with `expect(message)`;
- in a lambda that does not itself return a `Result`: `try` returns from
  the innermost function, which is the lambda, never from the function
  the lambda is written in;
- in a `spawn` body and in the body of a `parallel for`: the task returns
  the `Result` (`spawn("load") { return load(path) }`) and the function
  that awaits it writes `try await handle`;
- in an `init`, `drop` or `copy` body and in the initializer of a global.

In a `defer` body it is `E0344`, as `return` is `E0336`. It is not
available at compile time (`E0231`). `try` takes a `Result` only: on
anything else it is `E0340`, and on an optional it is `E0341`, because a
missing value is not an error; test it (`if x != null`) or return early
(`if x == null { return ... }`).

**How it reads.** `try` is a prefix operator with the precedence of `-`
and `not` (section 3): it takes the calls, fields and indexes that follow
it and stops at a binary operator.

| Written | Means |
|---|---|
| `try a.b().c()` | `try (a.b().c())`: the whole chain must be a `Result` |
| `(try f()).len()` | a method of the value of the `Ok` needs the parentheses |
| `try f() + 1` | `(try f()) + 1` |
| `try f() * try g()` | both are tried, `f` first |
| `try await h` | the `Result` a task returned |
| `try try f()` | for a `Result[Result[T, E], E]` |

`try` on a `Result[Void, E]` has no value and is a statement of its own
(`try check(text)`); using it as a value is `E0388`.

**Ownership.** The value moves out of the `Result` that `try` is given, so
`try` works for a value that is never copied implicitly (a list, a map, an
interface value, a `nocopy` value such as a `LineReader`), which
`value_or` and `expect` do not. This holds for a `Result` that the
expression makes, such as the result of a call. `try r` on a binding, a
field or an element `r` leaves `r` as it is and gives a copy of its value,
and is rejected like any other implicit copy when the value is not copied
implicitly (`E0328`, `E0286`): write `try r.take()` or `try r.copy()`.

**Order of evaluation.** The operands of a statement are evaluated from
left to right, and a `try` returns before anything to its right is
evaluated: in `f(a(), try b(), c())`, `a` and `b` are called, and `c`
only when `b` gave an `Ok`; what `a` returned is dropped on the early
return. A number or a Boolean read to the left of a `try` has the value
it had when it was read. A string, a list, a map or an object to the left
of a `try` is read where it is used, after the tried call, so the
statement is refused (`E0347`, when the program is built) unless it reads
the same value there: a literal, a `val`, a parameter, a global `val`, a
local `var` that no closure or pointer shares and that the rest of the
statement does not name, or a value built from these. A field or an
element is not one of them, because the tried call could reach it through
a handle or a pointer; the receiver of a method call and the list of an
index are places, read when the call or the read runs. The help says what
to do: bind the operand, or the value of the `try`, to a `val` first.

```iron
object Order {
    val symbol: String
    val quantity: Int
}

func price(o: Order) -> Result[Float, String] {
    if o.quantity <= 0 { return Result.Err("{o.symbol}: no quantity") }
    return Result.Ok(101.5)
}

func label(symbol: String, price: Float) -> String {
    return "{symbol} at {price}"
}

func describe(o: Order) -> Result[String, String] {
    val p = try price(o)          -- label(o.symbol, try price(o)) is E0347
    return Result.Ok(label(o.symbol, p))
}

func main() {
    match describe(Order("ES", 2)) {
        Result.Ok(text) -> println(text)
        Result.Err(why) -> println(why)
    }
    match describe(Order("NQ", 0)) {
        Result.Ok(text) -> println(text)
        Result.Err(why) -> println(why)
    }
}
```

```output
ES at 101.5
NQ: no quantity
```

A `try` written before a `match` that gives a value in the same statement
is `E0399` (section 4.7.1): the match is evaluated first. The other way
round, and a `try` in an arm or as the subject, are fine.

**Positions not available yet.** A few more positions are rejected when
the program is built (`E0347`), with the help to bind the value first
(`val x = try f()` on a line of its own): a `try` in the value of an
assignment whose target runs code (`xs[next()] = try f()`), a `try` after
a `heap` or arena allocation, a slice or a lambda that captures in the
same call or operator, and a `try` in the subject of a `match` or `for`
that borrows from a map. With the borrow checker on, `try` on a `Result`
that can hold a pointer, a function value or an interface value is
rejected for now (`E0376`): `match` on it instead.

### 9.2 `String` methods

All string methods are `readonly`; indexes count characters from 0.
`index_of` and `rindex_of` return an `Int?`: the position, or `null` when
the text does not occur. A position outside the string is a panic, as on a
list (section 9.3), and never a shorter or empty text: `char_at(i)` and
`s[i]` need `0 <= i < len()` and `byte_at(i)` needs `0 <= i < byte_len()`
("index out of bounds", with the line, the index and the length);
`substring(start, end)` and `s[a..b]` need `0 <= start <= end <= len()`,
`s[a..]` needs `0 <= a <= len()` and `byte_slice(start, end)` needs
`0 <= start <= end <= byte_len()` ("range out of bounds", with the line,
the range and the length). An empty range is allowed at every position,
the end included: `"hello".substring(5, 5)` is `""`, and
`"hello".substring(3, 10)` is a panic. `byte_at_or(i, default)` gives
`default` for an `i` outside the string: it is what a scanner that looks
one byte past its input asks for. `repeat(n)` gives `""` for `n == 0` and
panics for a negative `n` ("repeat with a negative count").
`to_int()` and `to_float()` return a `Result` (section 9.1.1): the number,
or a `ParseError` that says why the text is not one. They accept ASCII
whitespace around the number (`" 42\n".to_int()` is `Ok(42)`) and nothing
else that is not part of it. `to_int` reads an optional sign and decimal
digits; `to_float` reads an optional sign, digits with an optional
fraction or a fraction alone (`".5"`, `"5."`) and an optional exponent
(`"1e3"`), or one of the three words a `Float` prints as, in exactly
that spelling: `"inf"`, `"-inf"` and `"NaN"`. Nothing else is a number (no
hexadecimal, `"+inf"`, `"infinity"`, `"nan"` or `"Inf"`). So the text of
every `Float` reads back as the same value, negative zero (`"-0"`)
included; a NaN reads back as a NaN. A program that reads a number from
a file and needs an ordinary one tests `x.is_finite()` before its range:
every comparison with NaN is false, so `x <= 0.0` alone lets `"NaN"`
through.

| `ParseError` | When |
|---|---|
| `Empty` | the text is empty or only whitespace |
| `Invalid(position)` | the character at `position` (characters from 0, as for `char_at`) cannot be part of the number: `"3x"` is `Invalid(1)`, `"4 2"` is `Invalid(2)`, `"1.5".to_int()` is `Invalid(1)`. A number that stops too early has the position just past the end: `"-"` is `Invalid(1)`, `"1e"` is `Invalid(2)` |
| `OutOfRange` | the text is a number the type cannot hold: an `Int` outside 64 bits (`"9223372036854775808"`), a `Float` past the largest `Float` (`"1e309"`). A `Float` too small to tell from zero is `Ok(0.0)`, rounded as every digit past the precision is |

`to_int_or(default)` and `to_float_or(default)` give `default` for every
text that is not a number of the type, for the places where a fallback is
what the program means. `upper()` and `lower()` apply the simple Unicode case mapping
(one character to one character); a character whose case form is several
characters (`ß`) keeps its case. With an empty pattern, `split("")` gives
the characters, `replace("", x)` returns the string unchanged and
`count("")` is `0`. `pad_left` and `pad_right` pad with the first
character of `ch`, or with spaces when `ch` is empty.
`String.from_byte(b)` is the one-byte string for `b` in `0..255`; any
other value is a panic ("from_byte of a value that is not a byte").

| Method | Description |
|---|---|
| `len() -> Int`, `byte_len() -> Int` | characters, bytes |
| `upper() -> String`, `lower() -> String`, `trim() -> String` | case and whitespace |
| `contains(sub) -> Bool`, `starts_with(p) -> Bool`, `ends_with(s) -> Bool` | tests |
| `index_of(sub) -> Int?`, `rindex_of(sub) -> Int?`, `count(sub) -> Int` | search: the first or last position, or `null`; the number of occurrences |
| `split(sep: String) -> [String]`, `chars() -> [String]` | split into parts or characters |
| `join(parts: [String]) -> String` | join `parts` with the receiver as separator |
| `replace(old, new) -> String`, `repeat(n) -> String` | rewriting |
| `substring(start, end) -> String`, `char_at(i) -> String` | slices (end exclusive) |
| `pad_left(width, ch) -> String`, `pad_right(width, ch) -> String` | padding |
| `to_int() -> Result[Int, ParseError]`, `to_float() -> Result[Float, ParseError]` | parsing: the number, or why the text is not one |
| `to_int_or(default: Int) -> Int`, `to_float_or(default: Float) -> Float` | parsing with a fallback |
| `byte_at(i) -> Int`, `byte_at_or(i, default: Int) -> Int`, `String.from_byte(b: Int) -> String` | byte access |
| `byte_slice(start, end) -> String` | bytes `[start, end)`, checked like `substring` (for binary data) |
| `bytes() -> Bytes`, `String.from_utf8(bytes) -> String?` | the bytes as a borrowed view; a `String` copied from valid UTF-8 bytes, or `null` (section 2.3.1) |
| `release()` | does nothing (kept for source compatibility) |

`Int`, `Int32` and `Float` have a `to_string() -> String` method, and
every integer type has the checked conversions `to_int32()`,
`to_int32_or(default)` and the same for the other integer types (section
2.9). `s[i]`
is `s.char_at(i)` and `s[a..b]` is `s.substring(a, b)`; `s[a..]` is
`s.substring(a, s.len())`.

`to_string()` gives the text interpolation gives (`"-0"` for negative
zero). A `Float` also has:

| Method | Description |
|---|---|
| `to_fixed(decimals: Int) -> String` | the value with exactly `decimals` digits after the point, and no point for `0`: `2.5.to_fixed(2)` is `"2.50"`, `1234.5678.to_fixed(0)` is `"1235"` |
| `is_nan() -> Bool`, `is_finite() -> Bool` | whether the value is NaN; whether it is neither NaN nor an infinity |

`to_fixed` rounds correctly: the result is the decimal nearest to the
exact value of the `Float`, and a value exactly half way between two
decimals goes to the even one. `0.125.to_fixed(2)` is `"0.12"` and
`0.375.to_fixed(2)` is `"0.38"`; `1.005.to_fixed(2)` is `"1.00"`, because
the `Float` nearest to 1.005 is slightly below it. The text is the same on
every platform. The sign is kept when every digit is zero
(`(-0.001).to_fixed(2)` is `"-0.00"`), NaN and the infinities give `"NaN"`,
`"inf"` and `"-inf"`, and a negative `decimals` is a panic ("to_fixed with
a negative number of decimals"). Pad the result for a column:
`price.to_fixed(2).pad_left(10, " ")`. For a `Float32`, convert first:
`Float(x).to_fixed(2)`.

```iron
func main() {
    val price = 1234.5678
    val zero = 0.0
    println("{price.to_fixed(2)} {price.to_fixed(0)} {0.125.to_fixed(2)} {1.005.to_fixed(2)}")
    println("[{price.to_fixed(1).pad_left(10, " ")}] {-zero} {1.0 / zero}")
    println("{"NaN".to_float_or(0.0).is_nan()} {"inf".to_float_or(0.0).is_finite()} {"-0".to_float_or(1.0)}")
}
```

```output
1234.57 1235 0.12 1.00
[    1234.6] -0 inf
true false -0
```


#### 9.2.1 Scalar bit and overflow operations

Every integer type has `leading_zeros()`, `trailing_zeros()` (both return
the bit width for zero), `count_ones()`, `clear_lowest_bit()`,
`lowest_bit()`, `rotate_left(k)`, `rotate_right(k)`, `byte_swap()` and
`prefix_xor()`. Rotations reduce `k` modulo the width, including negative
counts. Arithmetic methods return wrapped results together with a flag:

```text
a.add_overflow(b) -> (T, Bool)
a.sub_overflow(b) -> (T, Bool)
a.mul_overflow(b) -> (T, Bool)
a.add_carry(b, carry: Bool) -> (T, Bool)
```

`mul_wide` returns the full product as `(high: T, low: U)`, where `U` is
the unsigned type of the same width; `mul_high` returns only the high half.
They are available on all integer widths. Signed integers have
`to_bits() -> U` and `T.from_bits(U)`. `Float` and `Float64` use `UInt64`,
and `Float32` uses `UInt32`, with the same `to_bits` and `from_bits` names.
These are bit casts, not numeric conversions.
<!-- unreleased -->
`wrapping_add(b)`, `wrapping_sub(b)`, `wrapping_mul(b)` and
`wrapping_neg()` return the wrapped result alone, also in a build that
stops on overflow (section 3.2.1).
<!-- /unreleased -->

```iron
func main() {
    val s = "Hello, Wörld"
    println("{s.len()} {s.byte_len()} {s.upper()} {s.index_of("o")} {s.rindex_of("o")}")
    println("{s.substring(7, 12)} {s.char_at(8)} {s.count("l")} {s.replace("l", "L")}")
    val parts = "a,b,,c".split(",")
    println("{parts.len()} {parts[2].len()} {",".join(["x", "y"])}")
    println("[{"  x ".trim()}] {"ab".repeat(3)} {"7".pad_left(3, "0")} {"7".pad_right(3, "-")}")
    println("{s.byte_at(0)} {String.from_byte(65)} {"abc".chars()[1]} {s[0]} {s[0..5]}")
}
```

```output
12 13 HELLO, WÖRLD 4 4
Wörld ö 3 HeLLo, WörLd
4 0 x,y
[x] ababab 007 7--
72 A b H Hello
```

### 9.3 List methods

Methods on `[T]` (and, where noted, on fixed arrays, bounded vectors and
`shared [T]`). Mutating methods need a `var` list.

| Method | Description |
|---|---|
| `len() -> Int` | number of elements (also `len(xs)`) |
| `push(v: T)`, `pop() -> T` | append, remove and return the last element |
| `insert(i: Int, v: T)`, `remove(i: Int) -> T` | insert before / remove at index |
| `get(i: Int) -> T`, `set(i: Int, v: T)` | checked element access (same as `xs[i]`) |
| `get_unchecked(i: Int) -> T`, `set_unchecked(i: Int, v: T)` | access without the bounds check |
| `clear()`, `reverse()`, `sort()` | in place; `sort` orders `Int`, `Float` and `String` ascending (NaN after every number, strings in code point order) |
| `contains(v: T) -> Bool` | membership |
| `copy() -> [T]`, `take() -> [T]` | independent copy; move the contents out |
| `map(f: func(T) -> U) -> [U]` | transform |
| `filter(f: func(T) -> Bool) -> [T]` | keep matching elements |
| `reduce(init: U, f: func(U, T) -> U) -> U` | fold |
| `forEach(f: func(T) -> Void)` | call `f` on each element |
| `sum() -> T` | sum of an `[Int]` or `[Float]` |
| `view() -> View[T]`, `view_mut() -> ViewMut[T]` | borrow the elements; the mutable form needs a `var` list |
| `spare(n) -> ViewMut[T]`, `commit(k)` | reserve and zero `n` scalar elements, then append the first `k` written elements (`k <= n`) |
<!-- unreleased -->

`xs.sort_by(key)` sorts a dynamic list in place. It calls `key` once per
element in list order. The function takes an element and returns an `Int`,
`Float` or `String`. The keys are ordered as for `sort()`, and the sort is
stable. Equal keys keep their original order, including equal timestamps,
positive and negative zero, and NaNs. For example,
`bars.sort_by(func(b: Bar) -> Int { return b.ts })` puts the earliest bars
first, keeping file order within a timestamp.
<!-- /unreleased -->

A slice `xs[a..b]` must lie within the list with `a <= b`; anything else
is an index out of bounds panic, like `xs[i]`. `contains` compares with
`==`, so a list never contains NaN.

`pop()` on an empty list panics ("pop from an empty list"), and `get`,
`set`, `remove`, `insert` and `xs[i]` with an index out of range panic
("index out of bounds"), naming the Iron line of the call; this holds for
every element type, lists of interface values included.

The arguments of `map`, `filter`, `reduce` and `forEach` are checked
against these signatures like the arguments of any call, with `T` the
list's element type (`E0217`): a function passed to `map` on an `[Int]`
takes an `Int`, not a `String`, an `Int8` or an `Int?`, and one passed to
`forEach` returns nothing. A lambda may leave out the types the signature
gives it (section 3.7). `reduce`'s `U` is the accumulator type the
function writes, or the init's type when the function leaves it out; an
integer literal init takes the written type
(`reduce(0, func(acc: Int64, x: Int) -> Int64 { ... })`). The
accumulator starts as a copy of the init and each step ends the
accumulator it replaces, so its type must be one that can be copied: an
accumulator that is or holds a `nocopy` value (a `Mutex`, an `RWLock`, a
`Channel`, a `nocopy` object, a list of them) is `E0286`. Fold into a
value that can be copied and build the `nocopy` value from the
result.<!-- unreleased --> A temporary init (a call, a constructor, a
literal) is not copied: it becomes the accumulator, as in
`var acc = init`, so its `drop` block runs once, when the first step
replaces it or, over an empty list, where the result ends.<!-- /unreleased --> `map` cannot
produce tuples (a list cannot hold them, E0202). A chain of these calls may be fused into one loop (section
9.3.2); that never changes what the program does.

```iron
func main() {
    val ys = [1, 2, 3, 4, 5]
    val squares = ys.map(func(x: Int) -> Int { return x * x })
    val evens = ys.filter(func(x: Int) -> Bool { return x % 2 == 0 })
    val total = ys.reduce(0, func(acc: Int, x: Int) -> Int { return acc + x })
    val labels = ys.map(func(x: Int) -> String { return "n{x}" })
    println("{squares[4]} {evens.len()} {total} {ys.sum()} {labels[0]}")
    ys.forEach(func(x: Int) { print("{x},") })
    println("")
    var xs = [5, 6, 7, 8]
    xs.set(1, 60)
    val removed = xs.remove(0)
    xs.reverse()
    val popped = xs.pop()
    println("{removed} {popped} {xs.get(0)} {xs.len()}")
    var words = ["b", "c", "a"]
    words.sort()
    println("{words[0]}{words[1]}{words[2]}")
}
```

```output
25 2 15 15 n1
1,2,3,4,5,
5 60 8 2
abc
```

#### 9.3.1 `StringBuilder`

`StringBuilder` is a `nocopy` byte builder. `new()` starts empty and
`with_capacity(n)` reserves bytes. `push_byte`, `push_bytes`, `push_str`,
`push_int` and `push_uint` append without temporary Strings. `reserve(n)`
makes room for the next `n` bytes. `spare(n) -> ViewMut[UInt8]` returns
zeroed writable bytes after the current end; after writing them,
`commit(k)` appends the first `k` (`k <= n`). `bytes()` borrows the built
prefix, `len()` reports its byte length, `clear()` keeps the allocation,
and `finish()` moves the buffer into a String and leaves the builder empty.

```iron
func main() {
    var out = StringBuilder.with_capacity(32)
    out.push_str("count=")
    out.push_int(12)
    val tail = out.spare(1)
    tail[0] = UInt8(33)
    out.commit(1)
    println(out.finish())
}
```

```output
count=12!
```

#### 9.3.2 Loop fusion

`map`, `filter`, `reduce`, `forEach` and `sum` each run one loop over their
list, and `map` and `filter` allocate the list they return. Written as a
chain, `xs.map(f).filter(g).sum()` is three loops and two intermediate
lists. The optimizer may *fuse* such a chain into one loop that takes one
element of `xs` through every stage before it reads the next, and builds
no intermediate list.

The fused loop calls the callbacks in a different order (`f`, `g`, `f`,
`g`, ... instead of every `f` and then every `g`). Fusion is therefore done
only where no program can tell the difference. All of the following must
hold; where one does not, the calls run as written.

**The stages.** A chain is two or more of the five methods, each called on
the result of the one before. `map` and `filter` may be anywhere; `reduce`,
`sum` and `forEach` return no list and can only be last. Any other method
(`copy`, `len`, a slice, an index, ...) is not a stage: the chain ends
before it and a new one may start after it. A chain is split wherever a
rule below fails, and each part of two or more stages is fused on its own.
A stage that keeps its element for each call (section 6.9.7: over a list
another name can reach, whose elements are lists, maps, sets, interface
values, or enums and objects that own one) runs as a loop of its own. It
is not a stage of a chain: a chain may start with the list it returns,
and `--warn-fusion-break` prints no note for it.

**The callbacks.** Each callback must be a named function or a lambda the
compiler can see at the call: written there, or a `val` bound to one. A
callback received as a parameter, read from a field or stored in a `var`
is unknown. A lambda may capture `val` bindings (it gets a copy); one that
captures a `var` shares it with the enclosing function and is not fused.
The body, and the body of every function it calls, must be proven free of
effects and of anything that can panic. What is allowed is:

- arithmetic, comparison, logic and bit operations on numbers and `Bool`,
  and conversions between numeric types;
- integer `/` and `%` by a constant other than zero, and shifts by a
  constant count (float division never panics);
- `if`, `while`, `match`, local `val` and `var`, `return`;
- reading a field of an object, tuple or enum value held directly, and
  constructing an object or tuple;
<!-- unreleased -->
- making an object with an `init` whose body passes: there, assigning a
  field of the new object is allowed when the field is a number, `Bool`, a
  plain enum, or an optional, tuple or object made only of those (an `init`
  that also prints, writes a global or can panic does not pass);
<!-- /unreleased -->
- reading a global;
- calling a function or method of the program that itself passes, generic
  or not. A recursive function does not pass.

Everything else keeps the stage out of a fused loop: any I/O, writing a
global, a field, a list element or through a pointer, a `var` parameter,
indexing a list, integer division or modulo by a value that is not a
constant, a shift by a count that is not a constant, anything that builds
a String or a list, allocation, reading through a shared, heap or pointer
value, optionals, closures, tasks, and every function implemented outside
Iron (the String and list methods among them).

**The values between stages.** The values one stage hands to the next must
be numbers, `Bool`, or objects made only of those with no `copy` or `drop`
hook and not `nocopy`. So must the accumulator of a `reduce`. A `map` that
produces Strings, lists, shared handles, optionals, enums or objects that own
any of them really builds its list, and every such value is created,
copied and dropped exactly as written. The stage that reads that list may
start a new chain. The source list of a chain may hold anything; it is
read in place.

**The source.** A list of an interface type is never read by a fused loop
(it keeps its elements per implementing type, and a loop over it must
still visit them in list order). Every other list can be: a binding, a
parameter, a global, a literal or call result (kept alive until the loop
is done), a `shared [T]`, a fixed-size array, a bounded vector, a slice, a
list of either layout. A `map` or `filter` at the end of a chain makes a
list of the layout its type asks for.

**Bindings.** The stages need not be in one expression. `val a = xs.map(f)`
followed by `a.filter(g).sum()` is one chain when `a` has no other reader
and nothing but argument setup stands between the two calls: constants,
arithmetic, building the callbacks, constructing an object<!-- unreleased -->, calling a
function that passes the rule for callbacks (`reduce(Ticks(0), g)`, where
the `init` of `Ticks` only stores its argument)<!-- /unreleased -->. Any <!-- unreleased -->other <!-- /unreleased -->call or
other statement in between could change what the earlier stage reads (the
source list, a global), so it ends the chain there, as does a branch or a
loop between the two calls. The arguments of a later stage count as "in
between": in `xs.map(f).reduce(next_id(), g)` the call of `next_id` runs
after `map` has finished, as written.

**What a fused loop does.** It visits the source in list order. For each
element it applies the stages in order: `map` replaces the value, `filter`
drops the element when its callback returns false, `reduce` updates the
accumulator (starting from its first argument), `sum` adds to a total that
starts at zero, `forEach` calls its callback. A `map` or `filter` in last
position appends to the new list. An empty source calls nothing: the
result is zero, the initial value of `reduce`, or an empty list. The loop
runs where the last stage is written, once each time that point is
reached.

Fusion is local to one function body and to the stages that pass; a
pipeline inside a callback is a list method call like any other (the outer
stage is not fused, the inner pipeline is, on its own). It adds and removes
no synchronization: a pipeline in a `spawn` or `parallel` body is fused by
the same rules. Only an optimizing build fuses: with `--no-optimize` or
`--debug` every call runs as written, so the two builds of a program must
print the same, and that is how the test suite checks fusion.

`iron build --warn-fusion-break` prints, for every list method call that
was left out of a fused loop, the rule that stopped it:

```text
note: --warn-fusion-break: main.iron:12: .map() is not fused: its callback calls 'println', whose effects the compiler cannot rule out
note: --warn-fusion-break: main.iron:20: .sum() is not fused with the .map() before it: the intermediate list has another reader
```

```iron
var calls = 0

//iron:fusible
func double(x: Int) -> Int {
    return x * 2
}

func counted(x: Int) -> Int {
    calls += 1
    return x + 1
}

func main() {
    val xs = [1, 2, 3, 4]
    // one loop, no intermediate list
    println("{xs.map(double).filter(func(x: Int) -> Bool { return x > 2 }).sum()}")
    // counted writes a global: map runs first, then filter and sum in one loop
    println("{xs.map(counted).filter(func(x: Int) -> Bool { return x > calls }).sum()}")
}
```

```output
18
5
```

### 9.4 `math` (import)

`Math` has the constants `Math.PI`, `Math.TAU` and `Math.E` and the
functions `sin`, `cos`, `tan`, `asin`, `acos`, `sqrt`, `floor`, `ceil`,
`round`, `log`, `log2`, `exp` (all `(x: Float) -> Float`), `atan2(y, x)`,
`pow(base, exp)`, `hypot(a, b)`, `lerp(a, b, t)` (`Float` arguments and
results), `sign(x: Float) -> Int`, `random() -> Float` in `[0, 1)`,
`random_float(min, max) -> Float` in `[min, max]`, `random_int(min: Int, max: Int) -> Int`
(inclusive at both ends, over any range including all of `Int`) and `seed(n: Int)`. A range of one value (`max == min`) gives that value.
A reversed range is a mistake of the program and a panic, never a draw:
`random_int` with `max < min` stops with "random_int with max below min",
`random_float` with `max < min` with "random_float with max below min", and
`random_float` with a bound that is NaN or infinite with "random_float
with a bound that is not a finite number"; each names the line of the call
and both bounds. The other functions are the platform C
library's: `round` rounds halfway cases away from zero, a result outside a
function's domain is NaN (`sqrt(-1.0)`), and `sign(NaN)` is `0`. After
`seed(n)` the sequence is the same on every run.

```iron
import math

func main() {
    println("{Math.PI > 3.14} {Math.floor(2.7)} {Math.pow(2.0, 10.0)} {Math.sign(-2.5)}")
    Math.seed(42)
    val r = Math.random()
    println("{r >= 0.0 and r < 1.0} {Math.random_int(3, 3)} {Math.hypot(3.0, 4.0)}")
}
```

```output
true 2 1024 -1
true 3 5
```

<!-- unreleased -->
`Math.select_kth(xs: ViewMut[Int], k: Int) -> Int` finds the element that a
full sort would put at index `k`, 0 for the smallest, without sorting. It
works in place on a writable view: `scores.view_mut()` for a whole list,
`scores.view_mut().slice(a, b)` for a part of one, with `k` counted from
the start of the part. Afterwards `xs[k]` is the element it returns, no
element before it is larger and no element after it is smaller. Any
element of the view may move, and the order on each side of `k` is not
specified; elements outside the view stay where they are. The same input
always gives the same result and the same arrangement. To keep the
original order, select from a copy.

The result is an element of the data and never a value between two of
them, as an interpolated percentile is. `k` outside `0 ..< xs.len()` is an
index out of bounds panic, as for `xs[k]`, and so is every `k` of an empty
view; nothing has moved then. The work grows with the length of the view on
ordinary input, and with `n log n` at worst.

```iron
import math

func main() {
    var scores = [3, 10, 1, 7, 5, 9, 2, 8, 6, 4]
    -- The score at index floor(0.9 n) of the sorted scores.
    val k = Int(Math.floor(0.9 * Float(scores.len())))
    val threshold = Math.select_kth(scores.view_mut(), k)
    println("index {k}: {threshold}")
    -- The second smallest of the first four; the last two do not move.
    var part = [9, 1, 5, 3, 0, 7]
    println("{Math.select_kth(part.view_mut().slice(0, 4), 1)} {part[4]} {part[5]}")
}
```

```output
index 9: 10
3 0 7
```
<!-- /unreleased -->

<!-- unreleased -->
#### 9.4.1 Sums, dot products and a positive-definite solve

A sum of floats depends on the order of the additions, since each one is
rounded. These functions say which order they use, so that the same input
gives the same bits on every run and with any number of threads, on one
target with one toolchain. Nothing is promised about equal bits on
different processors or from different versions of the compiler.

**The reference order.** `Math.sum(xs: View[Float]) -> Float` starts from
`0.0` and adds `xs[0]`, then `xs[1]`, and so on to the end.
`Math.dot(a: View[Float], b: View[Float]) -> Float` starts from `0.0` and
adds `a[0] * b[0]`, then `a[1] * b[1]`, and so on; each product is rounded
before it is added.

**The parallel order.** `Math.parallel_sum(xs: [Float], workers: Pool) ->
Float` and `Math.parallel_dot(a: [Float], b: [Float], workers: Pool) ->
Float` use the threads of a pool of the caller (section 7.1). The elements
are cut into parts of 4096 from the start, the last part being what is
left. Each part is summed in the reference order. Then the first result is
added to the second, the third to the fourth and so on, a last one without
a neighbour going up as it is, and this is repeated until one number is
left. The parts depend on the length alone, so the result is the same with
one thread as with many. It is a different order from the reference order,
and for more than 4096 elements the two may differ in the last bits: a
program picks one and stays with it.

`dot` and `parallel_dot` of two inputs of different lengths are a panic. A
NaN or an infinity in the input goes through as in any sum.

**The solve.** `Math.cholesky_solve(a: View[Float], b: View[Float]) ->
Result[[Float], CholeskyError]` gives the `x` of `a * x = b` for a
symmetric positive-definite matrix `a`, written row after row, with as many
rows and columns as `b` has elements. Only the diagonal and what lies below
it are read. The errors are:

- `CholeskyError.Dimensions(entries, n)`: `a` has `entries` elements, which
  is not `n * n` for the `n` elements of `b`;
- `CholeskyError.Pivot(row, value)`: the matrix is not positive definite.
  `row`, counted from 0, is the first whose pivot is not a finite number
  above zero, and `value` is that pivot. A NaN or an infinity in the part
  that is read ends here too.

A pivot that is positive and very small is accepted, although the solution
may then mean little: a program that fits on nearly dependent columns adds
its own ridge term to the diagonal. The factor is computed row by row and
each row from the left, `l[i][j] = (a[i][j] - l[i][0] * l[j][0] - l[i][1] *
l[j][1] - ...) / l[j][j]`, with the square root in place of the division on
the diagonal; then `l * y = b` is solved from the first row and `l' * x = y`
from the last, taking away the known terms in ascending order of their
index. Everything runs on the calling thread.

```iron
import math

func main() {
    -- Fit y = w0 + w1 * x on four points.
    val ones = [1.0, 1.0, 1.0, 1.0]
    val x = [0.0, 1.0, 2.0, 3.0]
    val y = [1.0, 3.0, 5.0, 7.0]
    val a = [Math.dot(ones, ones), Math.dot(ones, x),
             Math.dot(x, ones), Math.dot(x, x)]
    match Math.cholesky_solve(a, [Math.dot(ones, y), Math.dot(x, y)]) {
        Result.Ok(w) -> println("{w[0].to_fixed(6)} {w[1].to_fixed(6)}")
        Result.Err(e) -> println("no fit")
    }
    match Math.cholesky_solve([1.0, 2.0, 2.0, 1.0], [1.0, 1.0]) {
        Result.Ok(w) -> println("solved")
        Result.Err(e) -> {
            match e {
                CholeskyError.Dimensions(entries, n) -> println("{entries} entries for {n} equations")
                CholeskyError.Pivot(row, value) -> println("pivot {row} is {value}")
            }
        }
    }
    -- 10000 elements in parts of 4096: the same with any number of threads.
    val tenths = fill(10000, 0.1)
    val one = Pool("one", 1)
    val four = Pool("four", 4)
    println("{Math.parallel_sum(tenths, one) == Math.parallel_sum(tenths, four)}")
    println("{Math.sum([0.1, 0.2, 0.3])} {Math.parallel_dot(x, y, four)}")
}
```

```output
1.000000 2.000000
pivot 1 is -3
true
0.6000000000000001 34
```

#### 9.4.2 `RandomStream`

`Math.random` draws from one sequence per thread, so what a task draws
depends on which thread runs it. A `RandomStream` depends on nothing but
the numbers it is made from: `RandomStream.v1(seed: Int, trial: Int,
replication: Int)` is the stream of one replication of one trial. A task
makes the stream of the replication it works on, and draws the same
numbers whichever thread it runs on and whatever ran before. All three are
any `Int`. Two streams of one seed that differ in the trial or in the
replication share no part of their sequence.

| Method | Gives |
|---|---|
| `next_uint() -> UInt` | the next word: 64 random bits |
| `next_float() -> Float` | uniform in `[0, 1)`: the high 53 bits of one word, divided by 2^53 |
| `next_int(min: Int, max: Int) -> Int` | uniform over the integers from `min` to `max`, both included; `max` below `min` is a panic |
| `state() -> String` | the stream as a line of text |

A stream is an ordinary value: a copy of it draws the same numbers again.
Its draws are a computation, so they do not use the `random` capability
(section 5.11).

**A bounded draw** has no bias: every integer of the range is exactly as
likely as the others. With `n` integers in the range and `w` the next word,
the draw is `min + floor(w * n / 2^64)`. A word for which `w * n mod 2^64`
is less than `2^64 mod n` is passed over and the next one is taken, so a
draw takes one word, seldom more. A range of one value takes a word too.

**Save and restore.** `state()` gives `iron-random-1`, the seed, the trial,
the replication and the number of words drawn, separated by one space.
`RandomStream.restore(text: String) -> Result[RandomStream,
RandomStateError]` gives the stream that goes on from there. The error is
`RandomStateError.UnknownVersion(name)` for the state of a version this
library does not have, and `RandomStateError.Invalid` for a text that
`state()` does not give.

**The version is part of the promise.** The numbers of `v1` never change: a
different generator would be another constructor and another name in the
state. They are the same on every target, since they come from integer
arithmetic only. `v1` is Philox4x64-10 (Salmon, Moraes, Dror and Shaw,
*Parallel random numbers: as easy as 1, 2, 3*, 2011) with the key `(seed,
0)` and the counter `(block, replication, trial, 0)`, `block` counting up
from 0 and each block giving four words in order; negative numbers are
taken as their 64 bits. It is fit for simulation, not for secrets: those
come from `Crypto.random_bytes`. The first words of some streams:

| Seed, trial, replication | First three words |
|---|---|
| `0, 0, 0` | `0x16554D9ECA36314C`, `0xDB20FE9D672D0FDC`, `0xD7E772CEE186176B` |
| `1, 0, 0` | `0xCB7EA744CF19BB4C`, `0xA34EACBE1377D650`, `0xE8DBCE5EB7B8301F` |
| `42, 1, 0` | `0xC2A29154709DFC27`, `0x177DF75817305560`, `0xB60AF85CF8AB7046` |
| `42, 1, 1` | `0x778DDF6413FB5939`, `0xD57A554208C0619F`, `0xD0F59040B556330B` |
| `-1, 2, 3` | `0x5170A028259306FA`, `0x330778C80DFE8581`, `0x07E249C60164226E` |

```iron
import math

func main() {
    var s = RandomStream.v1(0, 0, 0)
    println("{s.next_uint()} {s.next_int(1, 6)} {s.next_float() < 1.0}")
    val saved = s.state()
    println(saved)
    match RandomStream.restore(saved) {
        Result.Ok(stream) -> {
            var again = stream
            println("{again.next_int(1, 1000000) == s.next_int(1, 1000000)}")
        }
        Result.Err(e) -> println("not a saved stream")
    }
    -- One stream for each replication, whichever thread runs it.
    var draws = fill(4, 0)
    for r in range(4) parallel {
        var stream = RandomStream.v1(42, 1, r)
        draws[r] = stream.next_int(1, 100)
    }
    println("{draws[0]} {draws[1]} {draws[2]} {draws[3]}")
}
```

```output
1609277786247541068 6 true
iron-random-1 0 0 0 3
true
77 47 74 66
```
<!-- /unreleased -->

### 9.5 `io` (import)

Files, directories, paths and the standard streams, as functions on `IO`.
Every operation that can fail returns a `Result` whose error is an
`IOError` (section 9.1.1): none reads an unreadable file as `""` or drops
a failed write.

| Function | Result |
|---|---|
| `read_file(path) -> Result[String, IOError]` | the whole file as one `String` with its exact bytes (text and binary files alike) |
| `read_file_max(path, max_bytes: Int) -> Result[String, IOError]` | the same, refusing a file that holds more than `max_bytes` (`TooLarge`) before its contents are in memory |
| `read_range(path, offset: Int, max_bytes: Int) -> Result[String, IOError]` | one piece of the file: at most `max_bytes` bytes from byte `offset` on; `""` at or past the end |
| `read_lines(path) -> Result[[String], IOError]` | the lines of the file, without their line endings (LF or CRLF) |
| `write_file(path, content) -> Result[Void, IOError]` | replaces the file's contents, creating the file when it does not exist |
| `append_file(path, content) -> Result[Void, IOError]` | adds to the end of the file, creating it when it does not exist |
| <!-- unreleased -->`replace_file(path, content) -> Result[ReplaceSync, ReplaceError]` | replaces the file so that a crash or a power failure leaves the old contents or the new, whole (section 9.5.2)<!-- /unreleased --> |
| `copy_file(src, dst, overwrite: Bool) -> Result[Int, IOError]` | copies a file; the value is the number of bytes copied. A failed copy leaves no destination |
| `move_file(src, dst, overwrite: Bool) -> Result[Void, IOError]` | moves a file; without `overwrite` a destination that another process creates meanwhile is never replaced, and a move to another file system publishes only a complete copy |
| `file_info(path) -> Result[FileInfo, IOError]` | `FileInfo { exists, is_file, is_dir: Bool, size, modified_unix: Int }`. A path that does not exist is `Ok` with `exists` false |
<!-- unreleased -->| `make_dir(path, parents: Bool) -> Result[Void, IOError]` | makes a directory. An existing directory succeeds. Set `parents` to true to make missing parent directories |<!-- /unreleased --><!-- released: | `create_dir(path) -> Result[Void, IOError]` | makes the directory; one that is already there is `Ok`, and the parent must exist | -->
<!-- unreleased -->| `remove(path) -> Result[Void, IOError]` | removes a file or empty directory. A missing path gives `NotFound` |<!-- /unreleased --><!-- released: | `delete_file(path) -> Result[Void, IOError]` | removes the file, or the empty directory; a missing one is `NotFound` | -->
<!-- unreleased -->| `list_dir(path) -> Result[[String], IOError]` | one name per entry except `.` and `..`, sorted by bytes. A newline in a name stays in that name |
| `remove_dir_all(path) -> Result[Void, IOError]` | removes the directory and its contents. The last path component must be a directory. Links inside are removed without following them. On failure some entries may already be gone |
| `write_atomic(path, content) -> Result[Void, IOError]` | writes a temporary file in the same directory, syncs it and renames it over the destination. Readers see the old or new file whole. For a directory sync and the outcome after a failure, use `replace_file` |<!-- /unreleased --><!-- released: | `list_files(dir) -> Result[String, IOError]` | the entries of a directory, one per line, in the order the system gives them | -->
| `file_exists(path) -> Bool`, `is_dir(path) -> Bool` | tests; a path that cannot be examined names nothing |
| `basename(path)`, `dirname(path)`, `extension(path)`, `join_path(a, b)` | path helpers (`extension` has no leading dot) |
| `read_line() -> String?` | one line from standard input without its line ending, or `null` when the input has ended |
| `write_stdout(s) -> Result[Void, IOError]`, `write_stderr(s) -> Result[Void, IOError]` | write all of `s` at once without buffering (lines from several threads do not interleave; println's buffer is flushed first). The error of a closed or broken stream has `"stdout"` or `"stderr"` as its path |

`IOError` is declared for every program. Each variant starts with the
path the operation was given; for a copy or a move it is the one of the
two paths that the failure is about.

| `IOError` | When |
|---|---|
| `NotFound(path)` | the file, or a directory on its path, does not exist |
| `PermissionDenied(path)` | the system refused access; also a read-only file system |
| `IsDirectory(path)` | the path is a directory where a file is needed (reading, writing or copying it) |
| `NotDirectory(path)` | a part of the path that must be a directory is a file (`"a.txt/b"`), or `<!-- unreleased -->list_dir<!-- /unreleased --><!-- released: list_files -->` of a file |
| `AlreadyExists(path)` | the destination exists (copy or move without `overwrite`), or `<!-- unreleased -->make_dir<!-- /unreleased --><!-- released: create_dir -->` names a file |
| `InvalidPath(path)` | the path names no file: it is empty, holds a zero byte or is too long; or the destination of a copy or move is its own source |
| `TooLarge(path, limit)` | the file holds more than `limit` bytes: the `max_bytes` of the read, or what a `String` can hold |
| `DiskFull(path, written)` | no space is left; `written` is the number of bytes that reached the file before the write stopped (0 for a copy, whose destination is removed) |
| `Closed(path)` | the operation was asked of a `FileHandle` that was closed (section 9.5.1) |
| <!-- unreleased -->`Changed(path)` | a mapped file has another size or time of modification than when it was mapped (section 9.5.3)<!-- /unreleased --> |
| <!-- unreleased -->`Unsupported(path)` | the file cannot be mapped, or its file system does not clone (section 9.5.3)<!-- /unreleased --> |
| `Other(path, code, message)` | any other failure: the system's error number and its message (a read or write the device refused, a directory that is not empty) |

A path that is empty or holds a zero byte names no file for every
function: the tests report `false`, and the prefix before the zero byte is
never used. The path helpers work on the bytes of the path with `/` as the
separator; `join_path("", b)` is `b`.

A read returns the whole file as one `String`, read until the file ends:
the size the system reports is not trusted, so a file that reports none
(`/proc` files, pipes) is read to its end, and a file that another process
appends to or cuts short while it is read gives the bytes that were there,
still within `max_bytes`. The file is held in memory once. A `String`
holds at most 4 GiB - 2 bytes (4,294,967,294): a larger file is
`TooLarge` with that limit, whatever `max_bytes` is, and making a longer
`String` in any other way (`+`, `repeat`, `join`, a `StringBuilder`) stops
the program. A file of that size, or one that does not fit in memory, is
read piece by piece with `read_range`.

`read_range(path, offset, max_bytes)` reads one piece of a file: the bytes
from byte `offset` on, at most `max_bytes` of them (and at most what a
`String` holds). It gives fewer when the file ends first and `Ok("")` at
or past the end, so a loop that adds the length of each piece to its
offset reads a file of any size in the memory of one piece, and a program
that knows where a record starts reads it without what comes before. A
piece is cut at a byte, wherever that falls: a program that reads lines
carries the unfinished last line over to the next piece. Each call opens
and closes the file, so nothing is kept between two calls: a file that
another process changes meanwhile is seen as it is at each call. A failure
is the `IOError` a whole read gives (never `TooLarge`); a file that cannot
be positioned (a pipe) read from an offset above 0 is `Other` with the
system's error. A negative `offset` or `max_bytes` is a mistake of the
program and stops it (`iron: IO.read_range with a negative offset`).
Pieces of a megabyte or more keep the cost of opening the file small; with
`append_file`, which adds to the end of a file, this is how a program
reads and writes more than memory holds.

<!-- unreleased -->
```iron
import io

-- The number of lines of a file of any size, read 16 bytes at a time
-- (a real program takes pieces of some megabytes).
func count_lines(path: String) -> Result[Int, IOError] {
    var lines = 0
    var offset = 0
    var unfinished = false
    while true {
        match IO.read_range(path, offset, 16) {
            Result.Ok(piece) -> {
                if piece.byte_len() == 0 { break }
                offset += piece.byte_len()
                lines += piece.count("\n")
                unfinished = not piece.ends_with("\n")
            }
            Result.Err(e) -> return Result.Err(e)
        }
    }
    if unfinished { lines += 1 }
    return Result.Ok(lines)
}

func main() {
    val path = "/tmp/iron_manual_read_range.txt"
    IO.write_file(path, "open 101.5\nhigh 103.0\nlow 99.25\nclose 102.0").expect("the file is written")
    println("{count_lines(path).value_or(-1)} lines")
    println("{IO.read_range(path, 11, 4).value_or("")} {IO.read_range(path, 1000, 4).value_or("?").byte_len()}")
    println("{IO.read_range("/tmp/iron_manual_missing_file", 0, 4).is_err()}")
    IO.remove(path).expect("the file is deleted")
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

-- The number of lines of a file of any size, read 16 bytes at a time
-- (a real program takes pieces of some megabytes).
func count_lines(path: String) -> Result[Int, IOError] {
    var lines = 0
    var offset = 0
    var unfinished = false
    while true {
        match IO.read_range(path, offset, 16) {
            Result.Ok(piece) -> {
                if piece.byte_len() == 0 { break }
                offset += piece.byte_len()
                lines += piece.count("\n")
                unfinished = not piece.ends_with("\n")
            }
            Result.Err(e) -> return Result.Err(e)
        }
    }
    if unfinished { lines += 1 }
    return Result.Ok(lines)
}

func main() {
    val path = "/tmp/iron_manual_read_range.txt"
    IO.write_file(path, "open 101.5\nhigh 103.0\nlow 99.25\nclose 102.0").expect("the file is written")
    println("{count_lines(path).value_or(-1)} lines")
    println("{IO.read_range(path, 11, 4).value_or("")} {IO.read_range(path, 1000, 4).value_or("?").byte_len()}")
    println("{IO.read_range("/tmp/iron_manual_missing_file", 0, 4).is_err()}")
    IO.delete_file(path).expect("the file is deleted")
}
```
-->

```output
4 lines
high 0
true
```

When a write fails, the file keeps the bytes that reached it, and what it
held before a `write_file` is gone.

<!-- unreleased -->
```iron
import io

func describe(e: IOError) -> String {
    match e {
        IOError.NotFound(path) -> return "{path} does not exist"
        IOError.TooLarge(path, limit) -> return "{path} holds more than {limit} bytes"
        IOError.IsDirectory(path) -> return "{path} is a directory"
        else -> return "another failure"
    }
    return ""
}

func size_of(path: String) -> String {
    match IO.read_file_max(path, 16) {
        Result.Ok(text) -> return "{text.byte_len()} bytes"
        Result.Err(e) -> return describe(e)
    }
    return ""
}

func main() {
    val path = "/tmp/iron_manual_io.txt"
    IO.write_file(path, "one\ntwo\n").expect("the file is written")
    println("{size_of(path)}, {size_of("/tmp/iron_manual_missing_file")}, {size_of("/tmp")}")
    IO.append_file(path, "three and more\n").expect("the file is appended to")
    println("{size_of(path)}")
    match IO.read_lines(path) {
        Result.Ok(lines) -> println("{lines.len()} lines, the second is {lines[1]}")
        Result.Err(e) -> println(describe(e))
    }
    match IO.file_info(path) {
        Result.Ok(info) -> println("{info.exists} {info.is_file} {info.size}")
        Result.Err(e) -> println(describe(e))
    }
    println("{IO.extension("a/b.iron")} {IO.basename("a/b.iron")} {IO.join_path("a", "b")}")
    println("{IO.remove(path).is_ok()} {IO.remove(path).is_err()} {IO.file_exists(path)}")
    val _ = IO.remove(path)    -- cleaning up: nothing to do if it fails
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

func describe(e: IOError) -> String {
    match e {
        IOError.NotFound(path) -> return "{path} does not exist"
        IOError.TooLarge(path, limit) -> return "{path} holds more than {limit} bytes"
        IOError.IsDirectory(path) -> return "{path} is a directory"
        else -> return "another failure"
    }
    return ""
}

func size_of(path: String) -> String {
    match IO.read_file_max(path, 16) {
        Result.Ok(text) -> return "{text.byte_len()} bytes"
        Result.Err(e) -> return describe(e)
    }
    return ""
}

func main() {
    val path = "/tmp/iron_manual_io.txt"
    IO.write_file(path, "one\ntwo\n").expect("the file is written")
    println("{size_of(path)}, {size_of("/tmp/iron_manual_missing_file")}, {size_of("/tmp")}")
    IO.append_file(path, "three and more\n").expect("the file is appended to")
    println("{size_of(path)}")
    match IO.read_lines(path) {
        Result.Ok(lines) -> println("{lines.len()} lines, the second is {lines[1]}")
        Result.Err(e) -> println(describe(e))
    }
    match IO.file_info(path) {
        Result.Ok(info) -> println("{info.exists} {info.is_file} {info.size}")
        Result.Err(e) -> println(describe(e))
    }
    println("{IO.extension("a/b.iron")} {IO.basename("a/b.iron")} {IO.join_path("a", "b")}")
    println("{IO.delete_file(path).is_ok()} {IO.delete_file(path).is_err()} {IO.file_exists(path)}")
    val _ = IO.delete_file(path)    -- cleaning up: nothing to do if it fails
}
```
-->

```output
8 bytes, /tmp/iron_manual_missing_file does not exist, /tmp is a directory
/tmp/iron_manual_io.txt holds more than 16 bytes
3 lines, the second is two
true true 23
iron b.iron a/b
true true false
```

#### 9.5.1 An open file: `FileHandle`

`FileHandle.open(path, mode) -> Result[shared FileHandle, IOError]` opens
a file and keeps it open, so that a program reads it or writes it a piece at a
time, at the place it chooses, without opening it again. `FileHandle`,
`OpenMode`, `LineReader` and `IOError` need no import. `mode` says what
the file is opened for:

| `OpenMode` | The file | Reads | Writes |
|---|---|---|---|
| `Read` | must exist | yes | no |
| `Write` | is created, or emptied when it exists | no | at the position |
| `Append` | is created when it does not exist | no | always at the end |
| `ReadWrite` | is created when it does not exist; an existing file keeps its contents | yes | at the position |

An open file has a position, the offset of the byte the next `read` gives
or the next `write` replaces; it starts at 0. The operations:

| Method | Result |
|---|---|
| `h.read(max_bytes: Int) -> Result[String, IOError]` | the next bytes, at most `max_bytes`, and the position moves past them; `""` at the end of the file. On a file the piece is `max_bytes` long unless the file ends first; on a pipe or a terminal it is what is there (at least one byte, unless the other side has closed) |
| <!-- unreleased -->`h.read_into(out: ViewMut[UInt8]) -> Result[Int, IOError]` | reads the next bytes into `out` and gives their number, by the rules of `read(out.len())`: `out` is filled unless the file ends first, and 0 is the end of the file (or an empty `out`). No `String` is made: the read for bytes that are not text, and for a buffer that is used again<!-- /unreleased --> |
| `h.read_at(offset: Int, max_bytes: Int) -> Result[String, IOError]` | the bytes from `offset` on, as `IO.read_range` gives them; the position does not move |
| <!-- unreleased -->`h.read_into_at(offset: Int, out: ViewMut[UInt8]) -> Result[Int, IOError]` | reads into `out` from `offset` on, by the rules of `read_into`; the position does not move<!-- /unreleased --> |
| `h.write(data: String) -> Result[Void, IOError]` | writes all of `data` at the position (at the end, for `Append`) and moves the position past it |
| `h.write_at(offset: Int, data: String) -> Result[Void, IOError]` | writes all of `data` at `offset`, extending the file when it ends before; the position does not move |
| `h.seek(offset: Int) -> Result[Void, IOError]` | sets the position to `offset` bytes from the start; past the end is allowed (a read there finds the end, a write there extends the file) |
| `h.position() -> Result[Int, IOError]` | the position |
| `h.size() -> Result[Int, IOError]` | the size of the file now |
| `h.truncate(size: Int) -> Result[Void, IOError]` | cuts the file to `size` bytes, or extends it with zero bytes; the position does not move |
| `h.sync() -> Result[Void, IOError]` | returns when the system reports the bytes written so far on the device |
| <!-- unreleased -->`h.try_lock(offset: Int, length: Int) -> Result[Bool, IOError]` | takes a lock on a range of bytes that no other open file can hold with it, or gives `false`; it does not wait<!-- /unreleased --> |
| <!-- unreleased -->`h.try_lock_shared(offset: Int, length: Int) -> Result[Bool, IOError]` | the same for a lock that others can hold as well<!-- /unreleased --> |
| <!-- unreleased -->`h.unlock(offset: Int, length: Int) -> Result[Void, IOError]` | gives back the locks of this file on the range<!-- /unreleased --> |
| <!-- unreleased -->`h.is_locked(offset: Int, length: Int) -> Result[Bool, IOError]` | whether another open file holds a lock on any byte of the range<!-- /unreleased --> |
| `h.close()` | closes the file now |

Nothing is buffered in the program: each call is done by the system when
it is made. A `write` that returned `Ok` is with the system, and `close()`
has nothing left to write; `sync()` is the call that says the bytes
survive a power failure, which a log needs before what it records is
acted on. A piece holds at most what a `String` holds, and any bytes: a
`String` is not required to be text.

Every failure is an `IOError` with the path the file was opened with.
`DiskFull(path, written)` keeps the number of bytes of that `write` that
reached the file. Any operation after `close()` is `IOError.Closed(path)`.
A read through a handle opened with `Write` or `Append`, and a write or a
`truncate` through one opened with `Read`, are `IOError.Other(path, 9,
"Bad file descriptor")`. A file that has no position (a pipe) fails `seek`,
`position`, `read_at` and `write_at` with `Other`. A negative `max_bytes`,
`offset` or `size` is a panic, and so is `write_at` on a handle opened
with `Append`, whose writes all go to the end.

`open` gives the file behind a `shared` handle (section 6.3), so an open
file goes where any handle goes: it is returned from the function that
opened it, kept in a field or a list, given to a function
(`func load(h: shared FileHandle)`), and every copy of the handle is the
same open file with the same position. The file is closed when the last
reference to it ends, or at the first `close()` through any of them,
whichever comes first; a later `close()` or the end of the last reference
then does nothing, even when the descriptor number has been given to
another file since, and the other references get `IOError.Closed` from
then on. `h.fd` is the descriptor the file was opened under; a handle
does not change once it is made, so the number stays when the file is
closed. A
program's own type that wraps an open file keeps a `shared FileHandle` in
a field in the same way.

Tasks may use one handle: an operation that runs while another task
closes the file finishes on that file, and the next one is
`IOError.Closed`. The position is one for all of them, so tasks that read
or write the same file at places of their own use `read_at` and
`write_at`, which do not depend on it.

<!-- unreleased -->**Locks.** Programs that share a file agree with locks on ranges of its
bytes. The bytes need not exist: a lock on a fixed offset past the end is a
common sign for "I am writing". On Linux and macOS a lock keeps out only
those that ask for one; on Windows the system also refuses reads and writes
of bytes another file has locked, so lock bytes that hold no data. A lock
belongs to the open file and not to the process. Two handles of one program
that opened the same path exclude each other, all references to one handle
hold its locks together, and closing another handle of the file drops none
of them. It ends with `unlock`, with `close`, and with the program, however
it ends. `try_lock` needs a file opened for writing and `try_lock_shared`
one opened for reading. Taking the other kind of lock on a range the file
has locked already changes the lock on Linux and macOS; on Windows the
first has to be given back before. The locks are open-file-description
locks on Linux and macOS, which the older `fcntl` locks of other programs
respect, and `LockFileEx` on Windows. A file system that has no locks
answers with an error.<!-- /unreleased -->

A `LineReader` reads a file one line at a time, in the memory of one
piece of it. `LineReader.open(path) -> Result[LineReader, IOError]` opens
the file for reading; the reader then holds the only reference, and the
file is closed with the reader. `LineReader.new(h) -> LineReader` reads
through a `shared FileHandle` the program opened, from its position on,
and keeps a reference to it.
`lines.next() -> Result[String?, IOError]` gives the next line without its
line ending (`"\n"` or `"\r\n"`), and `null` after the last one. A last
line that no line ending follows is a line, an empty file has none, and
the lines are those `IO.read_lines` gives. `lines.close()` closes the
file, for every reference to it; `next` is then `IOError.Closed`. A
`LineReader` is `nocopy`: it holds the bytes it has read and not yet
returned, which two readers cannot share.

The reader owns the position of the file while it is in use. It reads
ahead, so the position is past the lines it has returned, and a program
that keeps its own reference and calls `read`, `write` or `seek` through
it moves the position under the reader, which goes on from wherever it
was left. `read_at`, `write_at`, `size` and `sync` do not touch the
position and are safe beside a reader.

<!-- unreleased -->
```iron
import io

-- Two fixed-size records, the second replaced in place, and the lines of
-- the file read back one at a time.
func run(path: String) -> Result[Void, IOError] {
    val out = try FileHandle.open(path, OpenMode.Write)
    try out.write("AAPL 101.50\nMSFT 310.25\n")
    try out.write_at(12, "MSFT 311.00\n")
    try out.sync()
    out.close()

    val log = try FileHandle.open(path, OpenMode.Append)
    try log.write("GOOG 142.75\n")
    println("size {try log.size()}")
    log.close()

    val file = try FileHandle.open(path, OpenMode.Read)
    println("record 1: {(try file.read_at(12, 11))}")
    try file.seek(24)
    println("from 24: {(try file.read(4))}, now at {try file.position()}")

    var lines = try LineReader.open(path)
    var count = 0
    while true {
        val line = try lines.next()
        if line == null { break }
        count += 1
    }
    println("{count} lines")

    -- a reader given the open file, from the second record on
    try file.seek(12)
    var rest = LineReader.new(file)
    val record = try rest.next()
    if record != null { println("next record: {record}") }
    file.close()
    println("closed: {file.size().is_err()}")
    return Result.Ok()
}

func main() {
    val path = "/tmp/iron_manual_filehandle.txt"
    match run(path) {
        Result.Ok(_) -> println("done")
        Result.Err(e) -> println("failed")
    }
    println("{FileHandle.open("/tmp/iron_manual_missing_file", OpenMode.Read).is_err()}")
    val _ = IO.remove(path)    -- cleaning up: nothing to do if it fails
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

-- Two fixed-size records, the second replaced in place, and the lines of
-- the file read back one at a time.
func run(path: String) -> Result[Void, IOError] {
    val out = try FileHandle.open(path, OpenMode.Write)
    try out.write("AAPL 101.50\nMSFT 310.25\n")
    try out.write_at(12, "MSFT 311.00\n")
    try out.sync()
    out.close()

    val log = try FileHandle.open(path, OpenMode.Append)
    try log.write("GOOG 142.75\n")
    println("size {try log.size()}")
    log.close()

    val file = try FileHandle.open(path, OpenMode.Read)
    println("record 1: {(try file.read_at(12, 11))}")
    try file.seek(24)
    println("from 24: {(try file.read(4))}, now at {try file.position()}")

    var lines = try LineReader.open(path)
    var count = 0
    while true {
        val line = try lines.next()
        if line == null { break }
        count += 1
    }
    println("{count} lines")

    -- a reader given the open file, from the second record on
    try file.seek(12)
    var rest = LineReader.new(file)
    val record = try rest.next()
    if record != null { println("next record: {record}") }
    file.close()
    println("closed: {file.size().is_err()}")
    return Result.Ok()
}

func main() {
    val path = "/tmp/iron_manual_filehandle.txt"
    match run(path) {
        Result.Ok(_) -> println("done")
        Result.Err(e) -> println("failed")
    }
    println("{FileHandle.open("/tmp/iron_manual_missing_file", OpenMode.Read).is_err()}")
    val _ = IO.delete_file(path)    -- cleaning up: nothing to do if it fails
}
```
-->

```output
size 36
record 1: MSFT 311.00
from 24: GOOG, now at 28
3 lines
next record: MSFT 311.00
closed: true
done
true
```

<!-- unreleased -->
#### 9.5.2 Replacing a file durably: `IO.replace_file`

`write_file` empties a file and then fills it: a program that stops in
between leaves half of it. `IO.replace_file(path, content)` is for a file
that must never be seen that way, a checkpoint or a state that is read
after a restart. It does these steps, in this order:

1. creates a file with a name nobody else has (`.iron-replace-...`) in the
   directory of `path`;
2. writes all of `content` to it;
3. syncs it: the contents are on the device;
4. puts it in the place of `path` in one step of the file system;
5. syncs the directory: the new entry is on the device.

Whoever opens `path` at any moment, another process included, finds the
old contents or the new, whole. The same holds after a crash of the program
or of the machine. When there is no file at `path`, the call creates it.

The result says how far it came:

| Result | `path` now | After a power failure |
|---|---|---|
| `Ok(ReplaceSync.Complete)` | the new contents | the new contents |
| `Ok(ReplaceSync.ContentsOnly)` | the new contents | the new or the old, whole: the system has no way to sync a directory |
| `Err(ReplaceError.NotReplaced(e))` | as it was before the call | as it was |
| `Err(ReplaceError.Uncertain(e))` | the new contents, or the system can no longer say | the new or the old, whole |

`e` is the `IOError` of the step that failed, with `path` as its path;
`DiskFull(path, written)` counts the bytes of the new file, which is
removed. After `Uncertain` the program may go on with the new contents, but
must not tell anyone that they are safe; calling `replace_file` again is
how it finds out.

```iron
import io

func save(path: String, state: String) -> String {
    match IO.replace_file(path, state) {
        Result.Ok(sync) -> return match sync {
            ReplaceSync.Complete -> "saved"
            ReplaceSync.ContentsOnly -> "saved, the directory not synced"
        }
        Result.Err(failure) -> return match failure {
            ReplaceError.NotReplaced(_) -> "not saved, the checkpoint before it stands"
            ReplaceError.Uncertain(_) -> "saved, perhaps not for good"
        }
    }
}

func main() {
    val path = "/tmp/iron_manual_checkpoint.txt"
    println(save(path, "position 41"))
    println(save(path, "position 42"))
    println(IO.read_file(path).expect("the checkpoint"))
    println(save("/tmp/iron_manual_no_directory/checkpoint.txt", "position 43"))
    IO.remove(path).expect("the checkpoint is deleted")
}
```

```output
saved
saved
position 42
not saved, the checkpoint before it stands
```

**One call, one file.** Two files cannot be replaced in one step. A
checkpoint that names other files, or says how far they are written, is
true only if those are on the device first: `sync` each of them (section
9.5.1), and only then replace the checkpoint. Keep the checkpoint before
it under another name if the program must be able to go back.

**It waits for the device.** A sync takes as long as the device takes,
often milliseconds. A program that must not wait does this in a task of its
own.

**What is kept.** The permissions of the file that was at `path` are given
to the new one; its owner, extended attributes and other names (hard links)
are not. A symbolic link at `path` is itself replaced, not the file it
leads to. A directory, a pipe or a device at `path` is an error. A process
that is killed before step 4 leaves its `.iron-replace-` file behind; it is
never read again and can be deleted when no replacement is running.

**It never copies.** `move_file` copies when the two paths are on
different devices. Here the new file is made in the directory of `path`,
and if the system refuses the replacement there, the call fails with
`NotReplaced`.

**Platforms.** On Linux the syncs are `fsync` of the file and of the
directory; on macOS `F_FULLFSYNC`, which also empties the cache of the
drive, or `fsync` where the file system does not have it. Windows has no
sync of a directory: the replacement is `MoveFileEx` with
`MOVEFILE_REPLACE_EXISTING` and `MOVEFILE_WRITE_THROUGH`, and the best
result there is `ContentsOnly`. A device that reports a sync it did not do
cannot be found out.
<!-- /unreleased -->

<!-- unreleased -->
#### 9.5.3 A mapped file: `MappedFile` (`import io`)

A `MappedFile` lends the bytes of a file where the system keeps them, so a
program that reads a large file once makes no copy of it. A file that is
larger than the memory of the machine can be mapped.

| Function or method | Result |
|---|---|
| `MappedFile.open(path) -> Result[shared MappedFile, IOError]` | maps the file, all of it, to read |
| `MappedFile.snapshot(path) -> Result[shared MappedFile, IOError]` | maps a clone of the file that no other program can reach |
| `f.bytes() -> Bytes` | all of the bytes, lent (section 2.3.1); empty for an empty file |
| `f.len() -> Int`, `f.path() -> String` | the size of the file when it was mapped, and the path it was opened with |
| `f.check() -> Result[Void, IOError]` | `Changed(path)` when the size or the time of modification of the file is another now; `Closed(path)` after `close()` |
| `f.close() -> Result[Void, IOError]` | the answer of `check()`, and ends the use of the file |
| `f.read_in_order()` | tells the system that the file will be read from start to end, so that it reads ahead further |
| `f.preload(from: Int, to: Int)` | brings the bytes from `from` up to `to` into the program's memory with one call of the system |
| `f.unload(from: Int, to: Int)` | gives their memory back before the file is unmapped; they can be read again |

The mapping is read-only: `bytes()` is a `Bytes`, which nothing can be
written through. There is no lent `String` of a mapped file, since text that
was checked could change afterwards: `String.from_utf8(f.bytes().slice(a, b))`
copies the bytes and checks the copy.

**When another program writes the file.** What can happen depends on the form
and on the system:

| | The bytes can change | The file can be cut |
|---|---|---|
| `open` on Linux and macOS | yes | yes: reading what is gone stops the program |
| `open` on Windows | no: other programs cannot open the file to write, cut or delete it while it is mapped | no |
| `snapshot` | no | no |

A byte that changes can make a result wrong. It cannot make the program read
or write outside its values: every index is checked with the value it is used
with. `check()` and `close()` report the change afterwards, by the size and
the time of modification, so a program that needs to know calls `close()` and
looks at the answer before it uses what it computed. Two things are not seen
that way: a change of the same size within the few milliseconds that a file
system gives one time, and a program that sets the time back.

When a file is cut while it is mapped, reading a page past its new end stops
the program with a message that names the file (`a mapped file became shorter
while it was read`). It is a panic and not an error value, because it happens
at the read of a byte. The rest of the last page reads as zero bytes. On Linux
and macOS the message comes from a handler of `SIGBUS` that is installed with
the first mapping; every other `SIGBUS` goes to the handler that was there
before. C code that installs a handler of its own later comes first, and the
program then stops by that one. What was printed and is still in the buffer of
standard output is lost. A program that must go on when a file is cut reads it
with a `FileHandle`. On macOS the mapping can keep the bytes the file had before
it was cut: the program then reads those to the end and does not stop, so do not
count on the message there.

`open` on Windows is `PermissionDenied(path)` while another program has the
file open to write. A program there that mapped the file to write it before
and closed the file since is not found.

`snapshot` needs a file system that clones a file without copying it: APFS,
btrfs, and XFS where it was made with that (the default today). Everywhere
else, Windows included, it is `Unsupported(path)`; it never copies the bytes
and never maps the file itself instead. The clone is made in the directory of
the file, which the program must be able to write, has no name there once
`snapshot` returns, and is gone with the last reference.

A pipe, a device, and a file that reports no size but has contents (`/proc`)
are `Unsupported(path)`.

**How long it lasts.** The file stays mapped until the last reference to the
handle ends. A view of it is a view like any other (section 2.3.1): it cannot
be stored, returned from the function that holds the handle or kept past it.
`close()` through one reference takes nothing from a view, in this task or in
another; `bytes()` after it is a panic, and a second `close()` is `Ok`. Tasks
that read one file each hold a reference and take a view of their own.

```iron
import io

-- The lines of the file in the bytes [from, to).
func count_lines(file: shared MappedFile, from: Int, to: Int) -> Int {
    var lines = 0
    for byte in file.bytes().slice(from, to) {
        if byte == 10 { lines += 1 }
    }
    return lines
}

func run(path: String) -> Result[Int, IOError] {
    val file = try MappedFile.open(path)
    val half = file.len() / 2
    val first = spawn("first half") { return count_lines(file, 0, half) }
    val second = spawn("second half") { return count_lines(file, half, file.len()) }
    val a = await first
    val b = await second
    try file.close()    -- an error when the file changed while it was read
    return Result.Ok(a + b)
}

func main() {
    val path = "/tmp/iron_manual_mapped.txt"
    IO.write_file(path, "AAPL 101.50\nMSFT 310.25\nGOOG 170.10\n").expect("/tmp is writable")
    match run(path) {
        Result.Ok(lines) -> println("{lines} lines")
        Result.Err(_) -> println("it cannot be read, or it changed meanwhile")
    }
    IO.remove(path).expect("it was there")
}
```

```output
3 lines
```
<!-- /unreleased -->

### 9.6 `time` (import)

`Time.now() -> Float` (seconds since the Unix epoch), `Time.unix_ms() -> Int`
(milliseconds since the Unix epoch), `Time.now_ms() -> Int`
and `Time.now_ns() -> Int` (milliseconds and nanoseconds of a monotonic clock
with an arbitrary origin, for measuring durations), `Time.sleep(ms:
Int)`<!-- unreleased -->, `Time.sleep_ns(ns: Int)` (the same sleep for a time in
nanoseconds: `Time.sleep_ns(due - Time.now_ns())` sleeps until a deadline)<!-- /unreleased -->, `Time.since(start: Float) -> Float` (seconds elapsed since a
`Time.now()` value), and `Time.Timer(seconds: Float) -> Timer` with the
fields `elapsed_ms` and `duration_ms` and the methods `done() -> Bool`,
`update(dt: Float)` and `reset()` (the last two need a `var` timer).
A timer counts whole milliseconds: `Time.Timer(seconds)` and
`update(dt)` convert like a `Float` to `Int` conversion (truncating,
saturating at the `Int` limits, NaN to 0, section 2.9) and the elapsed time
saturates instead of wrapping. `Time.now_ms()` and `Time.now_ns()` are
monotonic; `Time.now()` is the wall clock. `Time.sleep` of zero or a
negative time returns at once.
A clock that the system cannot read stops the program (`iron: panic:
cannot read the system clock CLOCK_MONOTONIC (id 1): ...`, with the
system's error) instead of giving a time; the two clocks used do not fail
on the supported systems, so no function of the module returns an error.

`Time.sleep` can return before its time. On POSIX systems a signal whose
handler runs in the sleeping thread ends the sleep, and the sleep is not
resumed. A program that called `OS.trap_shutdown_signals()` (section
9.6.1) relies on this: when SIGINT or SIGTERM arrives (on Windows Ctrl+C,
Ctrl+Break or the closing of the console), the main thread leaves its
`Time.sleep` at once, so a loop that sleeps and then polls
`OS.shutdown_signal()` sees the signal without waiting for the sleep to
end. This holds on every system and whichever thread the system gives the
signal to. Only a sleep the main thread is in when the signal arrives is
cut: a signal that arrived
while it was awake cuts no later sleep<!-- unreleased -->, except one that
`OS.shutdown_signal()` has not returned to the program yet, which ends the next
sleep of the main thread as it begins (one sleep, not every later one), so the
loop does not sleep through a signal that came between its poll and its
sleep<!-- /unreleased -->, and a sleep in another thread runs
to its end, so a task that must notice a shutdown quickly sleeps in short
steps<!-- unreleased -->, or is started in a `TaskGroup` that `main` cancels: a sleep in a
task that is asked to stop ends at once (section 7.6)<!-- /unreleased -->.
`Time.sleep` does not say that it was cut short; a program that needs the
whole time measures it with `Time.now_ms()` and sleeps again.
<!-- unreleased -->

A sleep that is not cut short lasts at least its time. How much longer
depends on the system and on its load: on an idle machine `Time.sleep(1)`
takes between one and two milliseconds on Linux and on Windows 10 (version
1803) and later. On an older Windows a sleep ends on a tick of the system
timer, up to 15.6 ms after its time.

What is said of `Time.sleep` holds for `Time.sleep_ns` too. Linux adds up to
50 microseconds to a sleep by itself, and Windows counts in steps of 100
nanoseconds, so a very short sleep is mostly the system's part.

<!-- /unreleased -->
`Duration` is a length of time in nanoseconds, negative for a step toward
the past: one `Int`, the field `ns`, which holds a little more than 292
years either way. It is built with `Duration.nanos(n)`,
`Duration.micros(n)`, `Duration.millis(n)` (also spelled
`Duration.from_ms(n)`), `Duration.seconds(n)`, `Duration.minutes(n)`,
`Duration.hours(n)` or `Duration.days(n)`, and read with `d.ns` or
`d.to_ns()`, or in whole milliseconds, rounded toward zero, with
`d.to_ms()` (what a timeout parameter takes). A factory given a length
that nanoseconds in an `Int` cannot hold (more than 106751 days, 2562047
hours, 153722867 minutes, 9223372036 seconds, either way) stops the
program with a message that names it, for example `Duration.days: the
length is outside the range of a Duration`; it never wraps.

```iron
import time

func main() {
    val started = Time.now_ms()
    Time.sleep(5)
    println("{Time.now_ms() - started >= 5} {Duration.seconds(2).to_ms()} {Time.Timer(0.5).done()}")
}
```

```output
true 2000 false
```

### 9.6.1 `os` (import)

`OS.env(name) -> String?` reads an environment variable (`null` when it is
not set), `OS.env_or(name, fallback) -> String` returns `fallback` instead,
and `OS.has_env(name) -> Bool` tests for it (an empty value counts as set).
Names and values are UTF-8 on every platform. A name that is empty or
holds `=` or a zero byte is never set.

For long-running programs: `OS.trap_shutdown_signals()` makes SIGINT and
SIGTERM (Ctrl+C, Ctrl+Break and closing the console on Windows) set a flag
instead of ending the process, and `OS.shutdown_signal() -> Int?` returns
the first such signal received (2 or 15), or `null` when none has arrived, for the program to poll and
shut down cleanly; a second signal ends the process at once. When the
console is closed, Windows ends the process a few seconds later (about
five) whatever the program does: that is the time it has to drain and
return from `main`.
`OS.exit(code)` ends the process with an exit status (after flushing
standard output; drops, defers and other tasks do not run),
`OS.pid() -> Int` is the process id and `OS.cpu_count() -> Int` the
number of CPUs the process may run on (its affinity mask on Linux).

Failure follows the library convention (section 9.1.1). The status of
`OS.exit` is 0 to 255, what a process can report on every system: any
other `code` is a panic that names the line of the call and the code
(`iron: exit with a status that is not 0 to 255`), because the system
would keep only its low 8 bits and `OS.exit(256)` would end the program
with status 0. If the system refuses a handler,
`OS.trap_shutdown_signals()` stops the program with the signal and the
system's error (`iron: cannot trap SIGTERM`): the program would otherwise
be killed by a signal it believes it handles. The fallback of `env_or` and
the `false` of `has_env` mean only that the variable is not set.

```iron
import os

func main() {
    OS.trap_shutdown_signals()
    if OS.shutdown_signal() == null {
        println("no signal yet")
    }
}
```

```output
no signal yet
```

```iron
import os

func main(args: [String]) {
    val home = OS.env("IRON_MANUAL_UNSET_VAR")
    if home == null {
        println("unset")
    }
    println("{OS.env_or("IRON_MANUAL_UNSET_VAR", "default")} {args.len()}")
}
```

```output
unset
default 0
```

### 9.6.2 `atomic` (import)

`AtomicInt.new(v)` and `AtomicBool.new(b)` make a value that tasks share
without a lock. Copies of the handle (a spawn's capture, a field, an
argument) refer to the same value, freed with the last copy. `get()`,
`set(v)`, `swap(v)` (returns the previous value) and
`compare_and_set(expected, desired)` (whether it stored) work on both;
`AtomicInt.add(d)` adds and returns the new value. Every operation is
sequentially consistent, and orders the plain memory around it (section
7.5.2).

```iron
import atomic

func main() {
    val hits = AtomicInt.new(0)
    val t = spawn("worker") {
        for i in range(1000) {
            hits.add(1)
        }
        return 0
    }
    for i in range(1000) {
        hits.add(1)
    }
    await t
    println("{hits.get()} {hits.compare_and_set(2000, 1)} {hits.get()}")
}
```

```output
2000 true 1
```

### 9.6.3 Dates, times of day and time zones (`import time`)

`import time` also has the calendar: a date, a time of day, the two
together, an instant, and the time zone that takes one to the other. All
of it is integer arithmetic that gives the same answer on every machine:
nothing reads the system's clock settings or its time zone files. Text is
ISO 8601. What can fail returns a `Result` whose error is a `TimeError`
(section 9.1.1):

| `TimeError` | Meaning |
|---|---|
| `Invalid(position)` | the text is not a date or a time: the position (bytes from 0) of the first character that cannot be part of it, or just past the end when the text stops too early |
| `OutOfRange` | a field outside its range (month 13, 30 February, hour 24, second 60, an offset of a day or more), or a result the type cannot hold |
| `UnknownZone(name)` | `Zone.named` was given a name that is not in the table |
| `Ambiguous(earlier, later)` | `Zone.to_instant`: the local time happens twice, because the clocks were set back; the two instants |
| `Skipped(change)` | `Zone.to_instant`: the local time never happens, because the clocks were set forward over it; the instant of the change |

**`Date`** is a day of the proleptic Gregorian calendar, held as `days`
since 1970-01-01. `Date.of(year, month, day)` (years 1 to 9999) and
`Date.parse("2024-03-08")` return `Result[Date, TimeError]`. `year()`,
`month()`, `day()`; `weekday()` is 1 for Monday to 7 for Sunday;
`add_days(n)` is the date `n` days later and `a.days_until(b)` the number
of days from `a` to `b`. Two dates are compared by their `days`.
`to_string()` gives `2024-03-08`.

**`TimeOfDay`** is `ns` nanoseconds since midnight (a count outside one
day is read modulo a day). `TimeOfDay.of(hour, minute, second)` and
`TimeOfDay.parse(text)` return a `Result`; the text is `09:30`,
`09:30:00` or `09:30:00.123456789` with one to nine decimals. `hour()`,
`minute()`, `second()`, `nanosecond()`. `to_string()` gives `09:30:00`,
and 3, 6 or 9 decimals when the second has a fraction.

**`DateTime`** is a `date` and a `time` with no zone, what a clock on the
wall shows: `DateTime(date, time)`, or `DateTime.parse(text)` for a date,
`T` or a space, and a time. `to_string()` gives `2024-03-08T09:30:00`.

**`Instant`** is a point in time: `unix_ns` nanoseconds since
1970-01-01T00:00:00Z, without leap seconds, from
1677-09-21T00:12:43.145224192Z to 2262-04-11T23:47:16.854775807Z. Two
instants are compared by their `unix_ns`. `Instant.now()` reads the wall
clock (to the millisecond); `Instant.from_unix_seconds(s)` and
`Instant.from_unix_ms(ms)` return a `Result` (`OutOfRange` outside the
range). `Instant.parse(text)` reads a date and time with its offset from
UTC: `Z`, `+hh:mm`, `+hhmm`, `+hh` or `+hh:mm:ss`. A text with no offset
is a `DateTime`, not an instant: `Instant.parse` answers `Invalid` at its
end. `unix_seconds()` and `unix_ms()` round toward the past. `plus(d)`
and `minus(d)` move by a `Duration` and `a.since(b)` is the `Duration`
from `b` to `a`, all three to the nanosecond: `b.plus(a.since(b))` is
`a`. `to_string()` gives the time in UTC: `2024-03-08T14:30:00Z`.

**`Zone`** is UTC (`Zone.utc()`), a fixed offset (`Zone.fixed(seconds)`,
east of UTC, less than a day either way) or a named zone:
`Zone.named(name)` knows `UTC`, `America/New_York`, `America/Chicago` and
`America/Sao_Paulo`, each with every change of its clocks since the zone
began, from the IANA time zone database. The table is part of the
compiler (`Zone.tzdata_version()` names the release it was made from), so
a program gives the same answers wherever it runs. Any other name is
`UnknownZone`: no name falls back to UTC. `name()` gives `UTC`, `+02:00`
or `America/New_York`. `offset_at(t)` is the offset in force at an
instant, in seconds east of UTC; `to_local(t)` is the `DateTime` a clock
in the zone shows; `format(t)` is that with the offset,
`2024-03-08T09:30:00-05:00` (`Z` for no offset; an offset that is not
whole minutes, as New York's before 1883, prints its seconds).
`to_instant(local)` goes back, and is where a change of the clocks
shows: an hour that happens twice is `Ambiguous` with both instants, an
hour that is stepped over is `Skipped`, and the program chooses.

Arithmetic that has no answer stops the program, like an index out of
range: `add_days` past the years 1 to 9999, `plus` and `minus` past the
range of an `Instant`, `since` of two instants more than 292 years apart.

```iron
import time

func describe(zone: Zone, text: String) -> String {
    val local = DateTime.parse(text).expect("a date and time")
    return match zone.to_instant(local) {
        Result.Ok(t) -> zone.format(t)
        Result.Err(e) -> match e {
            TimeError.Ambiguous(first, second) -> "twice: {zone.format(first)} and {zone.format(second)}"
            TimeError.Skipped(change) -> "never: the clocks change at {zone.format(change)}"
            else -> "no such instant"
        }
    }
}

func main() {
    val ny = Zone.named("America/New_York").expect("a zone of the table")
    val day = Date.parse("2024-03-08").expect("a date")
    val open = ny.to_instant(DateTime(day, TimeOfDay.of(9, 30, 0).expect("a time"))).expect("an instant")
    val close = open.plus(Duration.minutes(390))
    println("{day} is weekday {day.weekday()}; the session is {open} to {close}")
    println("{ny.format(close)}, {close.since(open).to_ms() / 60000} minutes, next Monday is {day.add_days(3)}")
    println(describe(ny, "2024-03-10 02:30:00"))
    println(describe(ny, "2024-11-03 01:30:00"))
    println("{Instant.parse("2024-03-08 09:30:00.250-05:00").expect("an instant")} {Zone.named("Europe/Paris").is_ok()}")
}
```

```output
2024-03-08 is weekday 5; the session is 2024-03-08T14:30:00Z to 2024-03-08T21:00:00Z
2024-03-08T16:00:00-05:00, 390 minutes, next Monday is 2024-03-11
never: the clocks change at 2024-03-10T03:00:00-04:00
twice: 2024-11-03T01:30:00-04:00 and 2024-11-03T01:30:00-05:00
2024-03-08T14:30:00.250Z false
```

Month and year arithmetic, formats other than ISO 8601, week numbers and
zone abbreviations (`EST`) are not provided. The table is regenerated from
a newer release of the database with `scripts/gen_tzdata.py`.

### 9.7 `log` (import)

`Log.debug(msg)`, `Log.info(msg)`, `Log.warn(msg)` and `Log.error(msg)`
write a line `[YYYY-MM-DD HH:MM:SS] [LEVEL] msg` (local time; colored
when standard error is a terminal) to standard error; `Log.set_level(level)`
with `Log.DEBUG` (0), `Log.INFO` (1, the default), `Log.WARN` (2) or
`Log.ERROR` (3) hides messages below the level. Any `Int` is a level: one
below `Log.DEBUG` shows everything, one above `Log.ERROR` hides everything.
The message is written as given, every byte of it (a newline in it starts
a new line); a line from one task is never mixed with another's.

### 9.8 `hint` (import)

`Hint.black_box(x: Int) -> Int` returns its argument while preventing the
C optimizer from reasoning about it; it exists for benchmarks.
`Hint.likely(c)` and `Hint.unlikely(c)` return the Bool unchanged and tell
the optimizer which outcome is expected.

### 9.9 Memory and concurrency types

These are always available and are described in sections 6 and 7. Each
one is constructed like any object, `Type(args)` or `Type[T](args)` when
no argument carries the element type and no expected type gives it
(section 2.8); there is no `.new` method (`E0333`):

| Type | API |
|---|---|
| `Box[T]` (nocopy) | `Box(v)` or `Box[T](v) -> Box[T]`, `Box.null() -> Box[T]`, `b.unwrap() -> *unchecked T`, `b.is_null() -> Bool`, `b.free()` |
| `Arena` | `Arena(bytes)`, `Arena.synchronized(bytes)`, `a.save() -> ArenaSave`, `a.restore(p: ArenaSave)`, `a.reset()`, `a.used() -> Int`, `a.capacity() -> Int` |
| `Ptr` | `Ptr.of(x) -> *unchecked T`, `Ptr.cast[U](p) -> *unchecked U` |
| `Channel[T]` (nocopy) | `Channel[T](capacity: Int)`, `ch.send(v: T)`, `ch.recv() -> T` |
| `Mutex[T]`, `MutexGuard[T]` (nocopy) | `Mutex(v)` or `Mutex[T](v)`, `m.lock() -> MutexGuard[T]`, `g.get() -> T`, `g.set(v: T)` |
| `RWLock[T]`, `RWReadGuard[T]`, `RWWriteGuard[T]` (nocopy) | `RWLock(v)` or `RWLock[T](v)`, `l.read()`, `l.write()`, `g.get() -> T`, `g.set(v: T)` (write guard only) |
| `FileHandle` (nocopy) | `FileHandle.open(path, mode: OpenMode) -> Result[shared FileHandle, IOError]`, `read`, `read_at`, `write`, `write_at`, `seek`, `position`, `size`, `truncate`, `sync`, `h.close()`, field `fd: Int` (section 9.5.1) |
| `Map[K, V]`, `Set[T]` | section 9.10 |

### 9.10 `Hashable`, `Map` and `Set`

`Map[K, V]` is a hash table from keys of type `K` to values of type `V`;
`Set[T]` is a hash set of `T`. Both are constructed empty, with their type
arguments written out (`Map[String, Int]()`, `Set[Int]()`) or taken from
the expected type (`var m: Map[String, Int] = Map()`, `return Set()` in
a function returning `Set[Int]`, section 2.8), and both are library objects: there is no literal and no
`m[k]` indexing. The key type must satisfy `Hashable` (`E0206`): the
integer types, `Bool` and `String` do, and an object does when it declares
`impl Hashable` with `pure func hash() -> Int` and `pure func
equals(other: Hashable) -> Bool` (section 5.5); two keys are the same
entry when their hashes agree and `equals` is true. The interface type
`Hashable` itself is a key type too: `Map[Hashable, V]` and
`Set[Hashable]` hold keys of different implementors, hashed and compared
through the implementor's `hash` and `equals`. Keys of two different
concrete types are never the same entry, whatever their hashes and
`equals` say. No other interface type is a key type (`E0206`, section
2.8). The value type may be
anything that can be stored in a list, including lists, `shared` handles,
closures and other maps; function, `shared` and pointer types are written as
type arguments like any other (`Map[String, func(Int) -> Int]()`,
`Map[Int, shared Node]()`). A function type, a `shared` handle (`shared
Hashable` included) or a pointer is not `Hashable`, so it cannot be a key
or a set item.

```iron
object Pt impl Hashable {
    val x: Int
    pure func hash() -> Int {
        return self.x
    }
    pure func equals(other: Hashable) -> Bool {
        if other is Pt {
            return self.x == other.x
        }
        return false
    }
}

object Tag impl Hashable {
    val name: String
    pure func hash() -> Int {
        return self.name.len()
    }
    pure func equals(other: Hashable) -> Bool {
        if other is Tag {
            return self.name == other.name
        }
        return false
    }
}

func main() {
    var seen = Set[Hashable]()
    seen.add(Pt(2))
    seen.add(Tag("ab"))
    println("{seen.add(Pt(2))} {seen.len()}")
}
```

```output
false 2
```

<!-- unreleased -->
The compiler does not check that `hash` and `equals` agree. In a `test`,
`Testing.check_hashable` tries a list of sample keys (section 9.16).
<!-- /unreleased -->

| Method | Meaning |
|---|---|
| `m.put(k, v)` | insert or overwrite; the old value is dropped; takes ownership of `k` and `v` |
| `m.get(k) -> V` | the value; panics when the key is absent; borrows `k` |
| `m.get_or(k, d) -> V` | the value, or `d` when the key is absent; borrows `k`, takes ownership of `d` |
| `m.find(k) -> V?` | a copy of the value, or `null` when the key is absent; borrows `k` |
| `m.has(k) -> Bool` | whether the key is present; borrows `k` |
| `m.remove(k) -> Bool` | drop the entry; whether it was present; borrows `k` |
| `m.len() -> Int`, `m.clear()` | entry count; drop every entry |
| `m.keys() -> [K]`, `m.values() -> [V]` | fresh lists of copies, in no particular order |
| `m.copy()`, `m.take()` | an independent copy; move the contents out, leaving `m` empty |
| `s.add(x) -> Bool` | insert; whether `x` was new; takes ownership of `x` |
| `s.has(x)`, `s.remove(x) -> Bool`, `s.len()`, `s.clear()` | as for a map; `has` and `remove` borrow `x` |
| `s.values() -> [T]`, `s.copy()`, `s.take()` | as for a map |

A map or set owns its keys and values exactly as a list owns its elements
(section 6.8): `put` and `add` take ownership of their arguments, the key
as well as the value (a value copied out of a binding is retained or
cloned first; for a list, an interface value or a value holding one the
copy is written, `E0328`, and a `nocopy` value cannot be inserted from a
binding, `E0286`). Every read by key borrows the key: `get`, `get_or`,
`find`, `has` and `remove` on a map, `has` and `remove` on a set, on a table held
by value or behind a `shared` handle. The key is compared where it is. A
key that is a binding, a parameter, a field or an element stays with its
owner, with no copy and no `copy` block run, also when the key is an
interface value, holds one, or is `nocopy`; a key that is a fresh value
(`m.has(Pt(1, 2))`, a call's result) is dropped when the lookup returns.
`remove` drops the entry's own key and value, never the key it was given.
The default of `get_or` is not a key: the map takes ownership of it and
returns it when the key is absent. `get` and `get_or`
ordinarily hand out a copy that the caller owns. For an interface value or
a value holding one by value, also inside a list, a map or a set
(`Map[String, [Shape]]`), `get` lends the element and `get_or`
requires an explicit `.copy()` on the result (6.8). A value that is or holds a `nocopy`
value such as a `Box` cannot be copied: `get` lends it for the expression,
`m.get(k).unwrap()`, and binding, storing or returning it, `get_or`,
`values()` and `copy()` are `E0286` (section 6.7). The table cannot
change while it lends a value, of either kind: a `put`, `remove` or
`clear` of it by a call that was passed the value or a part of it, by a
method called on the value, by a later operand of the statement that
still reads it, or in an arm of a `match` on the value or on a part of
it with a payload, is a panic (`list changed while a pointer to one of
its elements is in use`). A number or an enum of plain variants read
from the value is a copy and lends nothing: after `m.get(k).n`, and in
the arms of `match m.get(k).kind`, the table is free to change. `remove`, `clear` and scope exit
drop what they remove, and a map binding is never duplicated implicitly
(`E0328`): write `copy()` or `take()`, or share it as `shared Map[K, V]`.
`put`, `remove`, `clear`, `add` and `take` need a `var` binding (`E0235`).
`get` and `get_or` return a copy of the value: a field of it is
not an assignment target (`E0389`, section 4.3), and a mutating method
is not called on a copy that shares nothing with the table (`E0235`,
section 5.3).
`for (k, v) in m` visits every entry with read-only copies of the key and
the value, except that a value holding an interface (also inside a list,
a map or a set) or a `nocopy` part is lent to the body. <!-- unreleased -->The value of a turn
is the one of the entry whose key was copied, also when the `copy` block of
the key made the copy equal to another key or to none.<!-- /unreleased --> The body cannot change the table while it lends the
value. A map of such values that belongs to something else (`for (k, v) in
m.get(a)`, `in ms[i]`, `in m.get(a).items`) is read where it is, never
copied: until the loop ends the body cannot change it, change the table
that lends it, or drop it from the list that holds it (the same panic). The map of a loop is evaluated once, and a
temporary it is read from (`for (k, v) in make().items`) lives until the
loop is left. `for x in s` visits every item. When keys hold an interface value,
request their snapshot explicitly with `m.keys()` or `s.values()`
(`E0328`).
Iterating a map or set whose keys hold a `nocopy` value, and `keys()` of one, is `E0286`. Iteration order is unspecified,
and the loop body must not add or remove entries of the map it iterates.
`get` is the accessor of a key the program knows is there, as `xs[i]` is
of an index: on a missing key it is a panic ("key not found in map", with
the line of the call). When a missing key is an ordinary outcome, `find`
returns a `V?`, a copy of the value or `null`, to check with `!= null`
like any other optional; `get_or` names a fallback, and `has` only asks.

```iron
func main() {
    var prices = Map[String, Float]()
    prices.put("PETR4", 38.5)
    val p = prices.find("PETR4")
    if p != null {
        println("PETR4 {p}")
    }
    if prices.find("VALE3") == null {
        println("no price for VALE3")
    }
}
```

```output
PETR4 38.5
no price for VALE3
```

`find` exists where it can give that answer. A map that lends its values
(an interface value, a value holding one, or a `nocopy` part, above) never
copies them, and no optional holds a loan; a map whose value type is
already optional (`Map[String, Int?]`) would answer `null` both for an
absent key and for a key mapped to `null`. `find` on either is `E0220`:
test `has(k)`, then read the value with `get(k)`.
Maps and sets can be elements of a list (`[Map[String, Int]]`,
`[Set[String]]`): the list owns its tables, `copy()` clones each one, and
`ms[i].put(k, v)` changes the table in place. A list of channels
(`[Channel[T]]`) owns its channels and destroys them with the list.

```iron
object Pt impl Hashable {
    val x: Int
    val y: Int
    pure func hash() -> Int {
        return self.x * 31 + self.y
    }
    pure func equals(other: Hashable) -> Bool {
        if other is Pt {
            return self.x == other.x and self.y == other.y
        }
        return false
    }
}

func main() {
    var counts = Map[String, Int]()
    for w in ["a", "b", "a"] {
        counts.put(w, counts.get_or(w, 0) + 1)
    }
    var keys = counts.keys()
    keys.sort()
    println("{counts.len()} {keys[0]} {counts.get("a")} {counts.has("z")}")
    var total = 0
    for (k, v) in counts {
        total += v
    }
    println("{total} {counts.remove("b")} {counts.remove("b")}")

    var seen = Set[Pt]()
    println("{seen.add(Pt(1, 2))} {seen.add(Pt(1, 2))} {seen.has(Pt(1, 2))} {seen.len()}")

    var groups = Map[String, [Int]]()
    groups.put("even", [2, 4])
    var even = groups.get("even")
    even.push(6)
    groups.put("even", even.take())
    println("{groups.get("even").len()}")
}
```

```output
2 a 2 false
3 true false
true false true 1
3
```

A lookup borrows its key and insertion takes ownership of it. The `copy`
block below runs only for the copy the program writes:

```iron
object Id impl Hashable {
    val n: Int
    copy {
        println("copied")
    }
    pure func hash() -> Int {
        return self.n
    }
    pure func equals(other: Hashable) -> Bool {
        if other is Id {
            return self.n == other.n
        }
        return false
    }
}

func main() {
    var m = Map[Hashable, Int]()
    m.put(Id(1), 10)
    val k: Hashable = Id(1)
    println("{m.has(k)} {m.get(k)} {m.get_or(k, 0)} {m.remove(k)} {m.has(k)}")
    m.put(k.copy(), 11)
    println("{m.get(k)}")
}
```

```output
true 10 10 true false
copied
11
```

### 9.11 `net`, `http`, `websocket` and `url` (import)

The networking modules are documented in [docs/networking.md](networking.md).
In summary: `net` provides `Net.tcp_dial(host, port, timeout)`,
`Net.tcp_listen(host, port)`, `TcpListener.accept`, `TcpSocket.read`,
`TcpSocket.write`, `close`, UDP (`Net.udp_bind`, `Net.udp_sendto_v4`,
`Net.udp_sendto_v6`, `UdpSocket.recvfrom`), `IPv4Addr` / `IPv6Addr`
parsing and formatting and `Net.lookup_host`; every operation that can
fail returns a `Result` whose error is the enum `NetError` (section 9.1.1):
`Net.tcp_dial -> Result[TcpSocket, NetError]`, `TcpSocket.read ->
Result[String?, NetError]` (null once the peer has closed the stream),
`TcpSocket.write` and the UDP sends `-> Result[Void, NetError]`,
`UdpSocket.recvfrom -> Result[UdpPacket, NetError]` (a datagram longer than
`max_bytes` is a packet with `truncated` true), `IPv4Addr.parse`,
`IPv6Addr.parse` and `Net.lookup_host -> Result[[Address], NetError]`. The
variants of `NetError` keep what the failure knows: `InvalidArgument(name)`,
`BadAddress(text)`, `Resolve(host, code, message)`, `Refused`,
`Unreachable`, `AddressInUse`, `AddressNotAvailable` and `PermissionDenied`
(the endpoint and the system's error number), `Reset(endpoint, errno,
bytes_written)`, `TimedOut(endpoint, timeout, bytes_written)`,
`MessageTooLarge(endpoint, length)`, `OutOfMemory`, `Closed` (the program
closed the socket)<!-- unreleased -->, `Cancelled(endpoint, bytes_written)` (the task was asked
to stop, section 7.6)<!-- /unreleased --> and `Other(endpoint, errno, message)`. `format` of an
address value that names no address stops the program.
<!-- unreleased -->`Net.poller() -> Result[NetPoller, NetError]` waits for many sockets at once:
`poller.add(socket, token, NetInterest.Read)` watches a `TcpSocket`, a
`TcpListener` or a `UdpSocket`, and `poller.wait(timeout) ->
Result[[NetReady], NetError]` gives the tokens of those that are ready. The
poller owns no socket, and closing a socket removes it.
<!-- /unreleased -->`http` provides a server (`Http.listen`, `HttpServer.accept`,
`HttpConnection.read_request`, `send_response`, `Http.listen_tls`), a
client (`Http.get`, `Http.post_json`, `Http.request`, `HttpClient.open`)
and response builders (`Http.response`, `json_response`, `html_response`,
`text_response`, `file_response`, `Http.header`); requests and responses
are objects with `headers` and `body` fields, and a response has a
`status`. Every operation that can fail returns a `Result` whose error is
the enum `HttpError` (section 9.1.1): `Http.listen -> Result[HttpServer,
HttpError]`, `HttpServer.accept -> Result[HttpConnection, HttpError]`,
`HttpServer.port -> Result[Int, HttpError]`, `read_request ->
Result[HttpRequest, HttpError]`, `send_response` and
`send_response_keep_alive -> Result[Void, HttpError]`, the client calls
(`Http.get`, `Http.post_json`, `Http.request`, the `_with_ca` and
`_insecure` forms, `HttpClient.request`) `-> Result[HttpResponse,
HttpError]`, `HttpClient.open -> Result[HttpClient, HttpError]`,
`Http.listen_tls`, `HttpsServer.accept`, `accept_tcp` and
`HttpsPendingConnection.handshake` likewise with their value,
`Http.response` and `Http.file_response -> Result[HttpResponse,
HttpError]`, `Http.poller -> Result[HttpPoller, HttpError]`,
`HttpPoller.next -> Result[HttpConnection, HttpError]` and
`HttpPoller.park -> Result[Void, HttpError]`. A response with a status
outside 2xx is `Ok`; a failure hands out no request or response, not
even a partly filled one. `Http.json_response`, `html_response` and
`text_response` return the response and stop the program on a status
outside 100..999. `Http.header(headers, name)` returns `String?`: null
when no field has that name, `""` for a field with an empty value. The
variants of `HttpError` keep what the failure knows:
`InvalidArgument(name)`, `BadUrl(url, position)`,
`UnsupportedScheme(scheme)`, `Resolve(host, code, message)`,
`Connect(host, port, errno, message)`, `Tls(TlsError)`, `Send(errno,
message, bytes_sent)`, `Receive(status, errno, message)`,
`TimedOut(phase, status, timeout)` (the phase is `"connect"`, `"tls"`,
`"send"`, `"receive"`, `"pool"` or `"accept"`), `Truncated(status,
bytes_received)`, `Malformed(status, part)`, `UnsupportedTransfer(status)`,
`HeadersTooLarge(limit)`, `BodyTooLarge(status, limit, declared)`,
`File(path, errno, message)`, `Closed` (the program closed the server,
connection, client or poller) and `OutOfMemory`; the status is 0 before a
status line was read. `TlsError` names the TLS failure (`Unavailable`,
`InvalidArgument`, `Context`, `TrustStore`, `Certificate`, `PrivateKey`,
`Handshake`, `Verify`, `Read`, `Write`, `ClosedByPeer`, `TimedOut`,
`OutOfMemory`) with the file or host name it concerns, the OpenSSL code
and its text, the X509 verify result of a `Verify` and the system's error
number. Both enums
are listed in [docs/networking.md](networking.md#http-errors). The cause of a TLS failure (`https://`,
`wss://`, `Http.listen_tls`) is kept as a `TlsError`, an enum declared for
a program that imports `http`, `websocket` or `mysql`; the `http`
operations return it inside `HttpError.Tls`, the `websocket` operations
inside `WebSocketError.Tls` and the `mysql` operations inside
`MysqlError.Tls`.
`websocket` provides `WebSocket.connect` (and the `_with_ca`,
`_insecure` and `_with_protocols` variants), `send_text`, `send_bytes`,
`ping`, `receive`, `close`, `abort`, `is_open`, `protocol` and the server side
`HttpConnection.upgrade_websocket` (a server imports `http` too: section
5.9); every operation of it that can fail returns a
`Result[T, WebSocketError]`, and `receive` gives a `WebSocketMessage`
(`Text`, `Binary`, `Ping`, `Pong` or `Close(code, reason)`). `url` provides `Url.parse(s) ->
Result[Url, UrlError]`, `Url.build(u)`, `Url.resolve(base, ref)`,
`Url.percent_encode`, `Url.percent_decode` and a `Url.builder()`.
All timeouts are integer milliseconds.

`Url.parse` splits RFC 3986 references without decoding or case folding:
the text before the first `:` is the scheme when it is a letter followed
by letters, digits, `+`, `-` or `.` and no `/`, `?` or `#` comes first
(otherwise the input is a relative reference); the user info runs to the
last `@` of the authority; a host in brackets ends at the first `]`, which
must be followed by nothing or `:` and a port; a host without brackets
cannot hold `:`, `[` or `]`; the port is decimal digits up to 65535. The
field `port` of a `Url` is an `Int?`: a URL without a port, or with an
empty one, has a `null` port, and `Url.builder().set_port(null)` removes
one. `Url.default_port(scheme)` gives the port of `http`, `https`, `ws`,
`wss`, `ftp`, `ssh` or `sftp` and `null` for any other scheme;
`Url.hex_digit_value(byte)` gives `null` for a byte that is not a hex
digit. `Url.build` writes the reference back so that `Url.parse` of the
result gives the same fields. `Url.resolve` follows RFC 3986 section 5.2;
an empty query or authority counts as absent (a `Url` cannot tell them
apart), and an empty reference gives the base without its fragment.

<!-- unreleased -->
Both `Url.build(u)` and the builder's `build()` panic if the port is below
0 or above 65535. Use `null` to leave the port out.
<!-- /unreleased -->

`Url.parse`, `Url.resolve`, `Url.percent_decode` and `Url.parse_port`
return a `Result` (section 9.1.1) whose error is the enum `UrlError`. The
variant names the component and the payload is a position in the text
that was given, in bytes from 0:

| Variant | Cause | Payload |
|---|---|---|
| `Empty` | the input of `parse` is empty | none |
| `TooLong(length)` | the input is longer than 8192 bytes | its length in bytes |
| `BadHost(at)` | a host without brackets holds `:`, `[` or `]` | the position of the first such character |
| `BadIpv6(at)` | `[` without `]`, or text after the `]` that is not `:` and a port | the position of the `[`, or of the first character after the `]` |
| `BadPort(at)` | the port is not all digits or is above 65535 | from `parse` and `resolve`, where the port starts; from `parse_port`, the first byte that is not a digit, and 0 for an empty text or a value above 65535 |
| `BadPercent(at)` | a `%` given to `percent_decode` is not followed by two hex digits | the position of the `%` |

```iron
import url

func describe(text: String) -> String {
    return match Url.parse(text) {
        Result.Ok(u) -> {
            val port = u.port
            if port == null { return "{u.host}, no port" }
            return "{u.host}, port {port}"
        }
        Result.Err(e) -> match e {
            UrlError.Empty -> "empty"
            UrlError.TooLong(length) -> "{length} bytes is too long"
            UrlError.BadHost(at) -> "bad host at byte {at}"
            UrlError.BadIpv6(at) -> "bad IPv6 host at byte {at}"
            UrlError.BadPort(at) -> "bad port at byte {at}"
            UrlError.BadPercent(at) -> "bad escape at byte {at}"
        }
    }
}

func main() {
    println(describe("https://example.com/prices"))
    println(describe("https://example.com:8443/prices"))
    println(describe("https://example.com:https/prices"))
}
```

```output
example.com, no port
example.com, port 8443
bad port at byte 20
```

A port outside 0..65535 given to `net` is
`NetError.InvalidArgument("port")`. `TcpSocket.write` writes the whole
buffer within its deadline (on `TimedOut` and `Reset` the error carries what
was written before it); `TcpSocket.read`
returns what one receive gives, at most `max_bytes`. A `WebSocket` value
names its connection: after `close` or `abort` every copy of it is stale
(`is_open` is false, the other calls fail with `WebSocketError.Closed`).
A `WebSocketError` says which failure it was and keeps what is known:
`InvalidArgument(name)`, `BadUrl(url, position)`, `Connect(NetError)`,
`Tls(TlsError)`,
`Handshake(status, what)`, `Protocol(violation, close_code)`,
`MessageTooLarge(limit, length)`, `InvalidUtf8`,
`ClosedByPeer(code, reason)`, `Closed`, `Transport(number, text, inside)`,
`TimedOut(usable)`,<!-- unreleased --> `Cancelled(usable)` (the task was asked to stop, section
7.6),<!-- /unreleased --> `Failed` and `OutOfMemory`. A close frame is a message,
not a failure; the calls after it fail with `ClosedByPeer` and its code and
reason, and `is_open` is false. A deadline that passed before any byte of a
frame was read or written is `TimedOut(true)` and leaves the socket usable.
After a receive fails any other way (a protocol violation, a message over
the limit, invalid UTF-8, the stream ending, a deadline inside a frame), or
a send stops inside its frame, the connection is failed and later receives
and sends fail with `Failed`. `close` always closes the transport, also
when it reports an argument it cannot use.

### 9.11.1 `json` (import)

The `json` module is documented in [docs/json.md](json.md). `Json` is a
JSON value: match on `v.node` (`JsonNode.Null`, `Bool`, `Int`, `Float`,
`Str`, `Arr`, `Obj`) or use the typed accessors (`as_int() -> Int?`,
`find(key) -> Json?`, `at(i) -> Json?`, `get_string(key)`,
`pointer("/a/0")`, `path("a.0")`), which return `null` where nothing is
there. Arrays and objects are shared between copies of a `Json` (`clone()`
makes a deep copy) and keep their insertion order; integers that fit in 64
bits stay `Int`. `Json.parse(text)` is a strict RFC 8259 parser that
returns a `Result[Json, JsonError]` (section 9.1.1); a `JsonError` says
which failure it was (`Expected`, `Syntax`, `TooDeep`, `TooLarge`,
`BadUtf8`, `BadString`, `BadNumber`) and keeps what was expected or what
is wrong and a `JsonPosition` (`offset`, `line`, `column`), and
`Json.describe(error)` is the error as one line of text.
`Json.parse_with(text, JsonLimits(max_depth, max_bytes))` bounds untrusted
input. `to_string()`, `pretty()` and `format(indent, sort_keys)` serialize
with shortest round-trip floats.<!-- unreleased --> JSON cannot write a NaN or an infinity:
`Json.float`, `JsonWriter.float` and `JsonWriter.field_float` stop the
program for one, with a message naming the call, so test `is_finite()`
first where one can arise.<!-- /unreleased --> `JsonWriter` streams JSON into a native
buffer, and `JsonDoc.parse(text)` and `JsonReader.parse(text)` (both a
`Result` with the same `JsonError`) read a document without building a
tree.
<!-- unreleased -->

`JsonReader.parse` checks the whole text before it gives the first value.
`JsonReader.stream(text)` gives a `JsonStream`, which has the same methods
and checks the text while it is read: a program may then have acted on the
first part of a text that turns out to be broken, so it is for programs
that can take that back. `finish()`, a `Result[Void, JsonError]`, checks
the rest and says whether the text was JSON, with the error `parse` gives.
It cannot be forgotten, in any build: a local reader that can end without
it, on any way out, is `E0315`; a result of `finish()` that is not used,
`val _ =` included, is `E0316`; using the reader after it, or calling it on
a reader that is a parameter or a capture, is `E0317`. A reader that is
stored where the compiler does not follow it (a field, an optional, a list,
a payload, a global, a `shared` handle) stops the program when it ends
unfinished. A reader leaves its function by `return r.take()`.

`key_bytes()` and `string_bytes()` of both readers lend a key or a string
as `Bytes` instead of copying it: a view of the reader (section 2.3.1),
which any later step of the reader ends (`E0370`). They stop the program
where there is no key or no string; `next_item()` and `peek()` ask first.
The [JSON guide](json.md) has examples of both.

`Json.decode[T](text)` reads a text into a `T`, a
`Result[T, JsonDecodeError]`. T is a type that says `impl JsonDecodable`, a
number, a `String`, a `Bool`, a `Json`, or a list, a `Map` from `String` or an
optional of these. The default body of `JsonDecodable` is generated from the
fields of the type (section 8.1): each is read from the key of its name, or
the one that `//json:NAME` gives, and `//json:skip` leaves one out. Keys that
no field has are ignored; a `T?` field may be absent or `null`; an integer is
accepted for a `Float`, and not `3.0` for an `Int`. With an `init` without
parameters, fields that the text does not mention keep their value. The error
is `JsonDecodeError.Text(JsonError)` for a text that is not JSON, and
`JsonDecodeError.Fields([JsonFieldError])`, with the path and the problem of
every field that does not fit, for one that is. A type that defines its own
`read_json(var r: JsonStream)` is read by that. A field whose type cannot be
read, and a `//json:` directive that the library does not know, are `E0232` at
the field.
<!-- /unreleased -->

```iron
import json

func main() {
    match Json.parse("\{\"id\": 7, \"tags\": [\"a\"], \"price\": 9.5}") {
        Result.Ok(doc) -> {
            val tags = doc.find("tags")
            if tags != null {
                tags.push(Json.str("b"))
            }
            println("{doc.get_int("id")} {doc.get_float("price")} {doc.find("missing") == null} {doc}")
        }
        Result.Err(e) -> println(Json.describe(e))
    }
    match Json.parse("[1, 2,]") {
        Result.Ok(doc) -> println("{doc}")
        Result.Err(e) -> println(Json.describe(e))
    }
    val w = JsonWriter.compact()
    w.begin_object()
    w.field_string("name", "Ann")
    w.field_int("visits", 3)
    w.end_object()
    println(w.finish())
}
```

```output
7 9.5 true {"id":7,"tags":["a","b"],"price":9.5}
trailing comma before closing bracket at line 1, column 6
{"name":"Ann","visits":3}
```

### 9.11.2 `mysql` (import)

`import mysql` is a MySQL and MariaDB client that speaks the client/server
protocol itself (TLS, the `caching_sha2_password`,
`mysql_native_password`, `sha256_password` and `mysql_clear_password`
plugins, the text and binary protocols); it is documented in
[docs/mysql.md](mysql.md). It reports failure by the convention of
section 9.1.1. `Mysql.connect(MysqlConfig)` and `Mysql.connect_url(url)`
return a `Result[MysqlConn, MysqlError]`, and `Mysql.parse_url(url)` a
`Result[MysqlConfig, MysqlError]`. A `MysqlConn` is `nocopy`; `query(sql)`
and `exec(sql, params: [MysqlValue])` (a prepared statement, cached per
connection) return a `Result[MysqlResult, MysqlError]`, `prepare(sql)` a
`Result[MysqlStmt, MysqlError]`, and `run(sql)`, `begin`, `commit`,
`rollback`, `ping`, `reset` and `select_db` a `Result[Void, MysqlError]`;
`escape`, `quote`, `close` and `is_open` report no failure. A
`nocopy MysqlResult` holds every row: `row_count()`, `column_count()`,
`column(i)`, `col(name)` (an `Int?`, `null` when no column has the name),
`affected_rows()`, `last_insert_id()`, `next_result()` and typed readers
by row and column: `int`, `uint`, `float`, `text`, `bytes`, `bool`,
`datetime` and `time` return `Result[T?, MysqlReadError]` with `null` only
for SQL NULL,
`value` returns `Result[MysqlValue, MysqlReadError]`, and `int_or` and the
like return the value or a fallback. `Mysql.open_pool(config,
MysqlPoolOptions(min, max))` returns a
`Result[shared MysqlPool, MysqlError]`; any number of tasks share the pool
(`query`, `exec`, `run`, `acquire`, each a `Result`).

`MysqlError` is an enum that keeps the cause: `Server(code, sqlstate,
message)`, `Network(class, errno, message, not_delivered)`,
`Tls(TlsError, not_delivered)`, `Protocol(message)`,
`PacketTooLarge(size, limit)`, `StatementTooLarge(size, limit)`, `Closed`,
`StatementClosed`, `Auth(message)`, `InsecureAuth(message)`,
`TlsRequired`, `ParamCount(placeholders, given)`,
`InvalidArgument(message)`, `BadUrl(message)`, `PoolTimeout(waited, max)`,
`PoolClosed`, `ResultTooLarge`, `LocalInfile`, `OutOfMemory` and
`Unavailable`. `import mysql` brings the enum `TlsError` with it, as
`import http` does. The last value of `Network` and `Tls` is true when the
command is known not to have reached the server. After any error
`conn.is_open()` says whether the connection can still be used.
`MysqlReadError` is `Conversion(column_type, wanted)`. No operation panics on a server or
network failure. A row or column index that the result does not have is
an index out of range: the readers, `is_null` and `column(i)` stop the
program, as do `escape` and `quote` for a text that would exceed 4 GiB.

### 9.11.3 `ml` (import)

`import ml` is a tensor and automatic differentiation library backed by
LibTorch; it is documented in [docs/ml.md](ml.md). A `Tensor` owns a
reference-counted LibTorch tensor: copying a `Tensor` shares it, and the
native tensor is released when the last copy goes away. A view (such as
`transpose`) keeps its storage alive after the tensor it came from is
dropped. `Ml.from_floats(values, sizes, device)` (and `from_float32s`,
`from_ints`, `from_bools`) copies a list into a new tensor. The operators
are generated from LibTorch's schemas with one name per overload
(`add_tensor`, `add_scalar`, `mul_tensor`, `pow_tensor_scalar`, `matmul`,
`sum`, `transpose_int` and so on); an overload's defaulted arguments live in
an options object taken by its `_with` form (`sum_dim_intlist_with(dims,
MlSumDimIntlistOpOptions)`), and number arguments are `MlScalar` (a list of
them `[MlScalar]`). Every overload whose argument and result types map is
declared (2250 of LibTorch's 3110 registered overloads; the rest are
private `_` operators and seven that take a `Storage` or `Stream`, which
Iron does not have); a program compiles only the ones it calls. A result
tuple that holds a tensor list is a generated object with a field per
element (`MlHistogramddResult` with `hist` and `bin_edges`). Every operation that
LibTorch can reject returns `MlResult[T]` (`Ok(T)` or `Err(MlError)`), or
`MlError?` when it has no value; an `MlError` has a `kind` (`MlErrorKind`),
the operation and LibTorch's <!-- unreleased -->message. The calls that have
no error in their type and panic instead (`MlModule.new`, `Tensor.grad`, the
mode guards and a few more) are listed in `docs/ml.md`<!-- /unreleased --><!-- released: message, and nothing panics -->. `MlDevice.cpu()`
and `MlDevice.cuda(index)` choose a device; a CUDA request without a CUDA
backend or device is an `MlErrorKind.DeviceUnavailable` error.

`iron check` and the editor need nothing besides the compiler. Building a
program that imports `ml` needs a backend package (the C++ bridge and its
LibTorch), which the first such build installs into `~/.iron/ml`: the
CPU or CUDA flavor (`[ml] backend` in `iron.toml`, `--ml-backend`,
`IRON_ML_BACKEND`, or `auto`, which takes CUDA when an NVIDIA driver for
it is present). `iron ml status`, `install` and `remove` manage the
packages; with `--offline` or `IRON_OFFLINE=1` nothing is downloaded and a
missing package is an error naming `iron ml install`.

### 9.12 `crypto` and `encoding` (import)

The cryptography modules are documented in [docs/crypto.md](crypto.md).
Binary data is a `String` (strings hold arbitrary bytes; measure and cut it
with `byte_len` and `byte_slice`). `encoding` provides `Hex.encode`,
`Hex.decode`, `Base64.encode`, `Base64.decode`, `Base64.url_encode` and
`Base64.url_decode`; decoders return `Result[String, DecodeError]`: the
decoded bytes, or which of `InvalidCharacter(Int)`, `Truncated(Int)` and
`InvalidPadding(Int)` is wrong with the text, with its byte offset. `crypto` provides digests
(`Crypto.hash(HashAlgorithm.Sha256, data)`, `Crypto.sha256(data)`, ... and
the streaming `Hasher.new(alg)` / `Hasher.hmac(alg, key)` with `update` and
`finish`), `Crypto.hmac`, `Crypto.hkdf`, `Crypto.pbkdf2`, `Crypto.scrypt`,
password hashing (`hash_password`, `verify_password`,
`password_needs_rehash`), `constant_time_equal`, `xor`, `random_bytes`,
`random_int`, `random_token`, authenticated encryption (`seal`, `open`,
`encrypt`, `decrypt` with `AeadAlgorithm.Aes256Gcm` or `ChaCha20Poly1305`)
and RSA-OAEP. Fallible calls return `Result[String, CryptoError]`
(`verify_password` a `Result[Bool, CryptoError]`); `CryptoError` is an enum
that keeps the cause (`KeySize(expected, actual)`, `CostParameter(name,
value)`, `MalformedHash(offset)`, `Library(operation, code, text)` and nine
more, listed in the guide). A forged ciphertext is
`Err(CryptoError.AuthenticationFailed)`, not a panic, and there is no
plaintext to read from it. The module is OpenSSL 3's libcrypto and links it like `http` does.

```iron
import crypto
import encoding

func main() {
    println(Hex.encode(Crypto.sha256("abc")))
    val key = Crypto.random_bytes(32)
    val box = Crypto.encrypt(AeadAlgorithm.ChaCha20Poly1305, key, "secret", "").expect("a 32-byte key")
    match Crypto.decrypt(AeadAlgorithm.ChaCha20Poly1305, key, box, "") {
        Result.Ok(back) -> println("{back} {Base64.url_encode("hi?")}")
        Result.Err(e) -> println("not decrypted: {e}")
    }
    match Crypto.decrypt(AeadAlgorithm.ChaCha20Poly1305, key, box + "x", "") {
        Result.Ok(back) -> println(back)
        Result.Err(e) -> println("not decrypted: {e}")
    }
}
```

```output
ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
secret aGk_
not decrypted: AuthenticationFailed
```

### 9.13 `raylib` (import)

`import raylib` makes the raylib bindings available: the objects
`Vector2`, `Vector3`, `Color`, `Rectangle`, `Texture`, `Font` and so on,
the enums `KeyboardKey`, `MouseButton`, `ConfigFlags` and others, and the
functions as `snake_case` methods on namespace objects (`Window.init`,
`Window.should_close`, `Draw.begin`, `Draw.text`, `Input.is_key_down`, ...).
The full binding list is `src/stdlib/raylib.iron`, and the graphics guide at
[ironlang.dev/raylib](https://ironlang.dev/raylib/) shows complete programs.

The resource types `Image`, `Texture`, `RenderTexture`, `Font`, `Mesh`,
`Shader`, `Material`, `Model`, `ModelAnimation`, `Wave`, `AudioStream`,
`Sound` and `Music` are `nocopy` (6.7). Ordinary calls borrow their
arguments. For example, `Draw.begin_texture_mode(target)` lends the
render texture. Its color and depth attachments belong to the target.
Unload the owner once, after its last use. An update that returns the
same resource transfers ownership to the result, as in
`image = image.resize(w, h)`. Use `Image.copy()` or `Wave.copy()` for
independent data. <!-- released: Release a sound alias with `unload_alias()` before
unloading the source sound. --><!-- unreleased -->A sound and its aliases (`Sound.alias()`) play the same samples:
unload each of them once, in any order, and the last one frees the samples.<!-- /unreleased -->

<!-- unreleased -->
What raylib, the file system, the graphics driver or the sound device can
refuse returns a `Result` whose error is a `RaylibError`: `Window.init`,
`Audio.init`, every loader and writer, and `play()`. A window that cannot be
opened is `RaylibError.Platform`, a file that cannot be read
`RaylibError.File(IOError)`.
<!-- /unreleased -->

raylib is not thread-safe. Its window, input, timing and drawing functions,
and everything that touches the graphics context (loading a `Texture`, a
`Shader`, a `Font` or a `Model`, uploading a `Mesh`), belong to the thread
that opened the window: 265 of the bindings are declared `main-thread`, and
a task that calls one is an error in a borrow-checked function (6.9.8).
A task may decode, filter and draw into an `Image`, load a `Wave`, read
and write files and do vector math, and hand the result to the main thread.

### 9.14 `decimal` (import)

`import decimal` gives `Decimal`, an exact decimal number for money:
prices, quantities, fees and balances. It is written in Iron
(`src/stdlib/decimal.iron`), an ordinary object with methods: there is no
decimal literal and no operator, so a sum is `a.add(b)`.

A `Decimal` is a sign, a coefficient and a scale: its value is
`coefficient / 10^scale`. The coefficient is a whole number from 0 to
18446744073709551615 (every number of 19 digits, and the 20-digit ones up
to that limit) and the scale, the number of digits after the point, is 0
to 18. The scale is part of the value as it is written: `1.50` keeps its
two places, prints as `1.50`, and equals `1.5`. There is no negative
zero, no NaN and no infinity. A `Decimal` is 16 bytes, is copied like an
`Int`, and no arithmetic operation allocates.

Three rules hold for every operation:

- **Exact or an error.** `add`, `sub` and `mul` give the exact result. A
  result that does not fit the coefficient at the scale it must have is
  `Err(DecimalError.Overflow)`: nothing wraps and nothing is cut.
- **Rounding is asked for.** An operation that can lose a digit takes the
  scale of its result and a `RoundingMode`; there is no default mode and
  no setting elsewhere that changes a result.
- **The same digits everywhere.** A result depends only on the operands:
  it is the same on every machine, in a debug and a `--release` build.

```text
enum RoundingMode { HalfEven, HalfUp, TowardZero, Floor, Ceiling }
enum DecimalError { Overflow, NotFinite, DivisionByZero }
```

| `RoundingMode` | 2.5 | 3.5 | -2.5 | 2.51 | -2.49 |
|---|---|---|---|---|---|
| `HalfEven`: to the nearest, a tie to the even neighbour | 2 | 4 | -2 | 3 | -2 |
| `HalfUp`: to the nearest, a tie away from zero | 3 | 4 | -3 | 3 | -2 |
| `TowardZero`: the extra digits are dropped | 2 | 3 | -2 | 2 | -2 |
| `Floor`: toward negative infinity | 2 | 3 | -3 | 2 | -3 |
| `Ceiling`: toward positive infinity | 3 | 4 | -2 | 3 | -2 |

| Making one | Description |
|---|---|
| `Decimal.from_int(n: Int) -> Decimal` | the whole number, scale 0 |
| `Decimal.from_scaled(units: Int, scale: Int) -> Decimal` | `units / 10^scale`: `from_scaled(12345, 2)` is `123.45` |
| `Decimal.parse(text: String) -> Result[Decimal, ParseError]` | the number a text writes. It reads what `to_float()` reads (section 9.2) except `inf` and `NaN`: whitespace around, a sign, digits with an optional fraction or a fraction alone, an optional exponent. The scale is the number of digits written after the point, less the exponent, and not below 0: `"12.50"` has scale 2, `"1.5e-3"` is `0.0015`, `"1e3"` is `1000`. A text with more than 18 places, or whose coefficient does not fit, is `OutOfRange`: a text is never rounded |
| `Decimal.from_float(f: Float, scale: Int, mode: RoundingMode) -> Result[Decimal, DecimalError]` | the exact binary value of `f` rounded to `scale` places; `NotFinite` for a NaN or an infinity. There is no conversion from a `Float` that does not say where it rounds: `0.1` as a `Float` is `0.1000000000000000055...` |

| Method | Description |
|---|---|
| `a.add(b)`, `a.sub(b) -> Result[Decimal, DecimalError]` | exact; the scale of the result is the larger of the two |
| `a.mul(b) -> Result[Decimal, DecimalError]` | exact; the scale is the sum of the two. `Overflow` when that is above 18 or the digits do not fit |
| `a.mul_to(b, scale: Int, mode: RoundingMode) -> Result[Decimal, DecimalError]` | the product with exactly `scale` places, rounded once from the exact product |
| `a.div(b, scale: Int, mode: RoundingMode) -> Result[Decimal, DecimalError]` | the quotient with exactly `scale` places, rounded once from the exact quotient: `1 / 3` at scale 5 is `0.33333`; `DivisionByZero` when `b` is zero, whatever its scale |
| `d.neg()`, `d.abs() -> Decimal` | never fail |
| `d.round(scale: Int, mode: RoundingMode) -> Decimal` | at most `scale` places: a value with more is rounded, any other is returned as it is. Never fails |
| `d.rescale(scale: Int, mode: RoundingMode) -> Result[Decimal, DecimalError]` | exactly `scale` places: rounded, or zeros appended (`Overflow` when they do not fit) |
| `a.compare(b) -> Int` | -1, 0 or 1, by value: `1.0` and `1.00` compare 0 |
| `a.equals(b) -> Bool`, `a.hash() -> Int` | `Decimal` is `Hashable` (section 9.10) by value: `1.0` and `1.00` are one key of a `Map` and one item of a `Set` |
| `d.is_zero()`, `d.is_negative() -> Bool`, `d.scale() -> Int` | |
| `d.to_string() -> String`, `"{d}"` | the sign, the digits, and exactly `scale()` digits after the point. `Decimal.parse` of it gives the same value and scale |
| `d.push_to(var out: StringBuilder)` | appends that text to a builder without a `String` in between |
| `d.to_int(mode: RoundingMode) -> Result[Int, DecimalError]` | rounded to a whole number; `Overflow` outside `Int` |
| `d.to_scaled(scale: Int, mode: RoundingMode) -> Result[Int, DecimalError]` | `d * 10^scale` rounded to a whole number, the inverse of `from_scaled`: `123.456` at scale 2 is `12346` |
| `d.to_float() -> Float` | the nearest `Float` |

A `scale` argument outside 0 to 18 is a panic: it is a mistake the
caller rules out before the call (section 9.1.1). Everything that
depends on the values is a `Result`, a zero divisor included: `div` by a
zero `Decimal` is `Err(DecimalError.DivisionByZero)`, where `/` on an
`Int` panics, because the divisor of a money computation is data (a
price, a quantity, a count) and a program that trades must not stop on
it. `try` (section 9.1.2) passes the error on in a function that returns
a `Result` with the same error:

```iron
import decimal

-- What an order costs: price times quantity, rounded to cents, plus a
-- fee in basis points of that, rounded up.
func cost(price: Decimal, quantity: Decimal, fee_bps: Decimal) -> Result[Decimal, DecimalError] {
    val gross = try price.mul_to(quantity, 2, RoundingMode.HalfEven)
    val rate = try fee_bps.div(Decimal.from_int(10000), 6, RoundingMode.HalfEven)
    val fee = try gross.mul_to(rate, 2, RoundingMode.Ceiling)
    return gross.add(fee)
}

func main() {
    val price = Decimal.parse("101.37").expect("a constant")
    val quantity = Decimal.from_int(250)
    val bps = Decimal.parse("3.5").expect("a constant")
    match cost(price, quantity, bps) {
        Result.Ok(total) -> println("total {total}")
        Result.Err(_) -> println("the amount does not fit")
    }
    val a = Decimal.parse("0.1").expect("a constant")
    val b = Decimal.parse("0.2").expect("a constant")
    println("{a.add(b).expect("small")} {0.1 + 0.2}")
    println("{Decimal.parse("1.50").expect("a constant").equals(Decimal.parse("1.5").expect("a constant"))}")
    println("{Decimal.from_float(0.1, 18, RoundingMode.HalfEven).expect("finite")}")
}
```

```output
total 25351.37
0.3 0.30000000000000004
true
0.100000000000000006
```

**`Decimal` or a scaled `Int`.** Both are exact. Use a `Decimal` where
amounts arrive as text with a varying number of places, where operands
of different scales meet, where a result must be rounded in a stated
way, or where an overflow must be noticed: it carries the scale, checks
every operation and prints itself. Use an `Int` that counts a fixed unit
(cents, ticks of 1/10000) in an inner loop where every value has the
same unit and its range is known: an `Int` addition is a few instructions
where a `Decimal` one is about sixty, but an `Int` wraps silently on
overflow<!-- unreleased --> unless the build checks it (section 3.2.1)<!-- /unreleased --><!-- released:  (section 3.2) -->, a product of two scaled values has to be divided
back by hand, and the scale lives in the program's comments.
`from_scaled` and `to_scaled` convert between the two at the boundary. A
`Float` is for measurements and statistics, never for an amount of
money: it cannot hold `0.1`.

<!-- unreleased -->
### 9.15 `compress` (import)

`import compress` gives `Zstd`, `Gzip`, `Zlib` and `Lz4`: compression and
decompression of whole buffers, and readers and writers that work on a
file piece by piece, so that an archive larger than memory is read in the
memory of one piece.

A program names the format it expects. Nothing looks at the name of a
file or at its first bytes to choose one, and `FileHandle.open` keeps
giving the bytes of the file as they are.

The four objects have the same members:

| Member | Result |
|--------|--------|
| `Zstd.compress(data: String, level: Int)` | `Result[String, CompressError]`: `data` as one archive |
| `Zstd.decompress(data: String)` | `Result[String, CompressError]`: the data of the archive |
| `Zstd.open(path: String)` | `Result[shared CompressReader, CompressError]`: a reader of the file, from its first byte |
| `Zstd.reader(file: shared FileHandle)` | `shared CompressReader`: a reader of an open file, from its position on |
| `Zstd.create(path: String, level: Int)` | `Result[shared CompressWriter, CompressError]`: a writer into a new or emptied file |
| `Zstd.writer(file: shared FileHandle, level: Int)` | `shared CompressWriter`: a writer into an open file, at its position |

Binary data is a `String` (section 9.12): measure and cut it with
`byte_len` and `byte_slice`.

**Formats.** The formats are those of the reference tools: zstd frames
(`.zst`), gzip members (`.gz`, RFC 1952), zlib streams (RFC 1950, the form
in which PNG, git and PDF hold deflate; raw deflate is not read) and lz4
frames (`.lz4`; not the legacy format of `lz4 -l`).
Several frames one after the other are one stream, as the tools read them
(`cat a.gz b.gz`), and zstd and lz4 skippable frames are skipped. After a
complete frame, bytes that do not start another frame are an error, with
one exception the gzip tool makes: zero bytes from the last gzip member
to the end of the input, the padding of a file written in blocks, are
passed over. A zlib stream is always one: any byte after it is an error,
also when it starts another stream. An empty input holds no archive and is `Truncated`. What is written has a
checksum of the data (zstd and lz4 frames with the content checksum, as
their tools write; gzip always has a CRC-32 and zlib an Adler-32), and a gzip header with no file
name and no time, so the same data at the same level gives the same
bytes.

**Levels.** `Zstd` takes levels 1 to 22, `Gzip` and `Zlib` 1 to 9 and `Lz4`
1 to 12, as the tools number them; the tools' defaults are 3, 6 and 1. A level
outside the range stops the program (`iron: Zstd.compress with a level
outside 1 to 22`), as a negative count given to a `FileHandle` does: it is
a mistake of the program, not of the data.

**Failure.** Bad input is never a panic. Every operation that can fail
returns a `Result` with a `CompressError`:

| Variant | Meaning |
|---------|---------|
| `Truncated` | the input ends inside an archive |
| `Corrupt` | the bytes are not what the format allows |
| `BadChecksum` | the data decoded and its checksum does not match |
| `NotThisFormat` | the input does not start as this format does |
| `Unsupported(String)` | a valid archive that the library does not read; the text says what: a zstd frame or a zlib stream that needs a dictionary, a zstd window larger than 128 MiB, an lz4 frame that needs a dictionary |
| `TooLarge(Int)` | the result of a whole-buffer operation, or a line, is longer than a `String` can be (the limit, 4294967294 bytes), or does not fit the buffer that `Lz4.compress_block` and its companions were given (its length) |
| `OutOfMemory` | the system has no memory for the operation |
| `Io(IOError)` | the file operation under a reader or a writer failed (section 9.5) |

`Compress.describe(error)` is the error as one line of text.

**Readers.** A `CompressReader` has three methods:

- `read(max_bytes: Int) -> Result[String, CompressError]`: the next
  bytes of the data, `max_bytes` of them unless the data ends first, and
  `""` at the end, as `FileHandle.read`. A negative `max_bytes` stops the
  program.
- `read_line() -> Result[String?, CompressError]`: the next line without
  its line ending (`"\n"` or `"\r\n"`), and `null` after the last one, as
  `LineReader.next`. A last line that no line ending follows is a line.
- `close()`: closes the file now.

`read` and `read_line` take from the same stream and may be mixed. An
archive is checked as it is read: the bytes returned before a failure are
those the archive held up to there, the failure is the result of the
first call that has no byte to return before it, and a checksum is known
to match only when the read that reaches the end of its frame has
returned. `read_line` does not give the start of a line that a failure
cut: it reports the failure, and so does every later call. A program
that must not act on data from a damaged archive reads to the end first.

```iron
import compress
import io

func main() {
    val writer = Zstd.create("bars.csv.zst", 3).expect("create")
    writer.write("time,close\n09:30,1050.25\n").expect("write")
    writer.write("09:31,1050.50\n").expect("write")
    writer.finish().expect("finish")

    val bars = Zstd.open("bars.csv.zst").expect("open")
    var rows = 0
    while true {
        match bars.read_line() {
            Result.Ok(line) -> {
                if line == null { break }
                println(line)
                rows = rows + 1
            }
            Result.Err(e) -> {
                println("bars.csv.zst: {Compress.describe(e)}")
                break
            }
        }
    }
    println("{rows} lines")

    -- The same file as bytes, in pieces of at most 1 MiB.
    val bytes = Zstd.open("bars.csv.zst").expect("open")
    var total = 0
    while true {
        val piece = bytes.read(1048576).expect("read")
        if piece.byte_len() == 0 { break }
        total = total + piece.byte_len()
    }
    println("{total} bytes")
    IO.remove("bars.csv.zst").expect("delete")
}
```

```output
time,close
09:30,1050.25
09:31,1050.50
3 lines
39 bytes
```

**Writers.** A `CompressWriter` has `write(data: String)`, `finish()`
and `close()`; the first two return `Result[Void, CompressError]`.
Compressed bytes reach the file as they are produced, in pieces the
format decides. `finish()` ends the archive: only then does the file hold
all of the data and the end mark of the format, and only its `Ok` says
so. The file stays open after it (a writer made by `writer(file, level)`
leaves the file to the program, which may write more to it or `sync` it).
A writer that is closed or dropped before `finish()` leaves the archive
without its end mark, and every reader of it, the reference tools
included, reports it as truncated: a function that returns early never
leaves an archive that looks complete and is not.

**Holding and sharing.** A reader and a writer are `nocopy` and are
handed out behind `shared`, as a `FileHandle` is (section 6.7): a
function returns one, an object keeps one in a field. The file is closed
when the last reference ends, or by `close()`; an operation after
`close()`, and a `write` or `finish` after `finish()`, is
`CompressError.Io(IOError.Closed(path))`. Two tasks that hold the same
reader each get whole pieces and whole lines, every byte once; which task
gets which is not decided. A reader relies on the position of its file: a
program that keeps its own reference to the file and reads or seeks
through it moves the position under the reader.

**zlib.** `Zlib` is for data that another format or protocol holds as a zlib
stream. The program cuts the stream out and gives all of it to
`decompress`, which compares the checksum:

```iron
import compress

func main() {
    val rows = "9:30,1050.25\n9:31,1050.50\n9:32,1050.25\n9:33,1050.50\n"
    val packed = Zlib.compress(rows, 6).expect("compress")
    val back = Zlib.decompress(packed).expect("decompress")
    println("{back == rows}")

    match Zlib.decompress(packed + "x") {
        Result.Ok(_) -> println("read")
        Result.Err(e) -> println(Compress.describe(e))
    }
    match Gzip.decompress(packed) {
        Result.Ok(_) -> println("read")
        Result.Err(e) -> println(Compress.describe(e))
    }
}
```

```output
true
the compressed data is corrupt
the data is not in this compression format
```

**LZ4 on the program's own buffers.** `Lz4` has six more members. They
read a `Bytes` and write into a `ViewMut[UInt8]` that the program
provides, so nothing is copied into a `String` and one buffer serves many
calls:

| Member | Result |
|--------|--------|
| `Lz4.block_bound(length: Int)` | `Int`: the most bytes that a block of `length` bytes takes |
| `Lz4.compress_block(data: Bytes, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: `data` as one block in `out`; the number of bytes written |
| `Lz4.decompress_block(data: Bytes, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: the data of the block `data`; the number of bytes written |
| `Lz4.frame_bound(length: Int)` | `Int`: the most bytes that a frame of `length` bytes takes |
| `Lz4.compress_frame(data: Bytes, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: `data` as one frame in `out`; the number of bytes written |
| `Lz4.decompress_frame(data: Bytes, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: the data of the frames in `data`; the number of bytes written |

A block is the lz4 format without a header: it has no length and no
checksum, so the program keeps the length of the block and the length of
the data, and a changed block may decode to other data without an error.
A frame is what the `lz4` tool reads and writes. `compress_block` writes
the bytes that liblz4's `LZ4_compress_default` writes, and
`compress_frame` those of `LZ4F_compressFrame` with independent blocks of
up to 4 MiB, the length of the data and its checksum. `decompress_frame`
reads every frame that `Lz4.decompress` reads and compares every checksum
there is; only a frame that names a dictionary is `Unsupported`.

When the result does not fit `out`, the error is `TooLarge` with the
length of `out`. After a call, the bytes of `out` past the count (all of
them after an error) may have changed; bytes outside `out` never do.

```iron
import compress

func main() {
    val text = "time,close,time,close,time,close,time,close,time,close"
    val data = text.bytes()

    var packed = fill(Lz4.block_bound(data.len()), UInt8(0))
    val size = Lz4.compress_block(data, packed.view_mut()).expect("compress")
    println("{data.len()} bytes in {size}")

    var plain = fill(data.len(), UInt8(0))
    val block = packed.view().slice(0, size)
    val count = Lz4.decompress_block(block, plain.view_mut()).expect("decompress")
    println("{count} bytes back")

    match Lz4.decompress_block(block, plain.view_mut().slice(0, 20)) {
        Result.Ok(n) -> { println("{n} bytes") }
        Result.Err(e) -> { println(Compress.describe(e)) }
    }
}
```

```output
54 bytes in 21
54 bytes back
the result is larger than 20 bytes
```

**zlib streams on the program's own buffers.** `Zlib` has three such
members:

| Member | Result |
|--------|--------|
| `Zlib.bound(length: Int)` | `Int`: the most bytes that the stream of `length` bytes takes |
| `Zlib.compress_into(data: Bytes, level: Int, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: `data` as one zlib stream in `out`; the number of bytes written |
| `Zlib.decompress_into(data: Bytes, out: ViewMut[UInt8])` | `Result[Int, CompressError]`: the data of the zlib stream `data`; the number of bytes written |

They are written in Iron and do not use the zlib library. Levels are 1 to
9, as in `Zlib.compress`, but the compressed bytes are others: any reader
of the format takes both. `decompress_into` accepts and refuses what
`Zlib.decompress` does, with the same errors. `TooLarge` and the bytes of
`out` past the count are as for `Lz4`.

```iron
import compress

func main() {
    val text = "time,close,time,close,time,close,time,close,time,close"
    val data = text.bytes()

    var packed = fill(Zlib.bound(data.len()), UInt8(0))
    val size = Zlib.compress_into(data, 6, packed.view_mut()).expect("compress")

    var plain = fill(data.len(), UInt8(0))
    val stream = packed.view().slice(0, size)
    val count = Zlib.decompress_into(stream, plain.view_mut()).expect("decompress")
    println("{count} bytes back")

    match Zlib.decompress_into(packed.view().slice(0, size - 1), plain.view_mut()) {
        Result.Ok(n) -> { println("{n} bytes") }
        Result.Err(e) -> { println(Compress.describe(e)) }
    }
}
```

```output
54 bytes back
the compressed data ends before its end mark
```

**Where it runs.** The libraries are zstd, lz4 and zlib, built into a
program that imports `compress`, on Linux, macOS and Windows. The module
is not available for the web target: `import compress` is an error there.
<!-- /unreleased -->
<!-- unreleased -->

### 9.16 `testing` (import)

`import testing` gives what the `test` blocks of section 10.2.1 use beside
`assert`: `Gen`, a source of generated values, `Testing.check_hashable`,
which checks a key type, and `Region`, which marks the part of a test whose
allocations are counted.

**Generated values.** A test makes one with `Gen()` and draws the values
it needs; `iron test` runs it on many inputs, and makes a failing input
smaller. Every method draws the next value of the case the test is run on:

| Method | Value | Simplest |
|--------|-------|----------|
| `int(min: Int, max: Int)` | an `Int` from `min` to `max`, both included | 0, or the end of the range nearest to it |
| `bool()` | a `Bool` | `false` |
| `float(min: Float, max: Float)` | a finite `Float` from `min` to `max`, both included, a whole number in about one of four | a whole number near 0 |
| `string(min_len: Int, max_len: Int)` | a `String` of that many characters: printable ASCII, tab, newline and some characters outside ASCII (accents, CJK, an emoji, combining and zero-width ones) | the shortest, made of `a` |
| `bytes(min_len: Int, max_len: Int)` | a `String` of that many bytes of any value | the shortest, made of zero bytes |
| `pick[T](items: [T])` | a copy of one of the items | the first |
| `list[T](min_len: Int, max_len: Int, item: func(Gen) -> T)` | a list of that many items, each made by `item` | the shortest, of the simplest items |

"Simplest" is what a failing input is made smaller towards. Values are not
drawn evenly: small numbers, the ends of a range and short lists come more
often than chance gives them, since that is where programs fail.

The values of an object are drawn one by one, in `item` or in a function of
the test's own that takes a `Gen`:

<!-- doctest-test -->
```iron
import testing

object Order {
    val id: Int
    val side: String
    val quantity: Int
}

func any_order(g: Gen) -> Order {
    return Order(g.int(1, 1000000), g.pick(["buy", "sell"]), g.int(1, 500))
}

func net(orders: [Order]) -> Int {
    var total = 0
    for o in orders {
        if o.side == "buy" {
            total += o.quantity
        } else {
            total -= o.quantity
        }
    }
    return total
}

test "the net position is within what was traded" {
    val g = Gen()
    val orders = g.list(0, 30, any_order)
    var traded = 0
    for o in orders {
        traded += o.quantity
    }
    val n = net(orders)
    assert(n <= traded and n >= -traded)
}
```

A wrong range (`max` below `min`, a negative length, an end of a `float`
that is not finite) and a `pick` from an empty list are mistakes of the test
and panic. So does a draw outside a `test` block, where there is no case to
take values from: `Gen` is not a source of random numbers for a program
(`Math.random_int` is, section 9.4). The values are drawn by the test's own
thread, before it hands them to tasks; a draw in a task panics, since the
order of the draws is what makes a case the same each time. One case draws at
most 1048576 values, each character and each item of a list counted.

**Regions.** `Region.begin(name: String)` and `Region.end(name: String)`
mark a part of a test for `iron test --allocations` (section 10.2.1). Each
pair is one pass of the region of that name. A region belongs to the thread
that begins it, which must end it. Regions may lie inside each other, at
most 16 deep; `end` repeats the name of the one begun last. A test marks at
most 32 different names. Under the option, breaking one of these rules
panics; in any other run, and in a program, both functions do nothing.

**The laws of `Hashable`.** `Map` and `Set` find a key by its `hash` and then
by its `equals` (section 9.10). The compiler checks the signatures of the two
methods and that they are `pure`, not that they agree: with a key type whose
equal keys have different hashes, a set does not find a key that is equal to
one it holds. `Testing.check_hashable(samples)` takes a list of keys and fails
the test when they show that one of these laws is broken:

1. reflexivity: a key equals itself;
2. symmetry: `a.equals(b)` and `b.equals(a)` give the same answer;
3. equal keys have equal hashes;
4. transitivity: when `a` equals `b` and `b` equals `c`, `a` equals `c`.

<!-- doctest-test -->
```iron
import testing

object Key impl Hashable {
    val id: Int
    val revision: Int
    pure func hash() -> Int {
        return self.id
    }
    pure func equals(other: Hashable) -> Bool {
        if other is Key {
            return self.id == other.id
        }
        return false
    }
}

test "Key keeps the laws of Hashable" {
    Testing.check_hashable([Key(1, 0), Key(1, 1), Key(2, 0)])
}

test "a set finds an equal key of another revision" {
    var seen = Set[Key]()
    seen.add(Key(1, 0))
    assert(seen.has(Key(1, 1)))
}
```

If `hash` returned `self.id * 31 + self.revision`, which reads a field
`equals` ignores, the first test would fail with the law and the indices of
the samples, counted from 0:

```text
test Key keeps the laws of Hashable ... FAILED
    assertion failed: Hashable law broken: equal keys have equal hashes: samples[0] equals samples[1], their hashes are 31 and 32
```

- **It is evidence from the samples, not a proof.** A law that only other
  keys break is not noticed. Choose keys that are equal but differ in a
  field, keys that differ in one field only, and unequal keys with the same
  hash, which are allowed: `equals` tells them apart. A list without two
  equal keys says nothing about hashes. The samples may come from a `Gen`.
- **Keep the list small,** a few keys to a few dozen: every group of three is
  looked at, so the time grows with the cube of their number. An empty list
  fails the test, since it checks nothing.
- **Keys of several types.** The samples have one type, an object that
  declares `impl Hashable`, or `Hashable` itself for keys of several types
  (`val keys: [Hashable] = [Key(1, 0), Tag("a")]`). Then `equals` is called
  on keys of different types as well. A table does not do that: two keys of
  different concrete types are never the same entry, whatever `equals` says
  (section 9.10). So write an `equals` that is false for a key of another
  type, as `if other is Key` does above. The check reports one that is true
  in one direction only, or for keys whose hashes differ; one that is true
  both ways with equal hashes breaks no law here, and a table still keeps the
  two keys apart. The integer types, `Bool` and `String` are keys without
  methods to check, and are an error here.
- **Only for tests.** A program that does not call it has nothing of it, and a
  build leaves out the `test` blocks that do.
<!-- /unreleased -->

<!-- unreleased -->
### 9.17 `binary` (import)

`import binary` gives `Binary`, which reads the numbers of a binary record
and writes them: a file of fixed-size records, a message of an exchange
feed, a journal. It does no file I/O: the bytes come from wherever the
program has them.

Every type has a read and a write in each byte order. For the 32-bit signed
integer they are:

- `Binary.read_i32_le(bytes: Bytes, offset: Int) -> Result[Int32, BinaryError]`,
  the number that starts at `offset`;
- `Binary.write_i32_le(var out: StringBuilder, value: Int32)`, which appends
  the bytes of `value`.

| In the name | Type | Bytes |
|---|---|---|
| `i16`, `u16` | `Int16`, `UInt16` | 2 |
| `i32`, `u32` | `Int32`, `UInt32` | 4 |
| `i64`, `u64` | `Int`, `UInt64` | 8 |
| `f32`, `f64` | `Float32`, `Float` | 4, 8 |

`i` is a signed integer (two's complement), `u` an unsigned one and `f` a
float. The name ends in the order of the bytes: `le` is little-endian, the
least significant byte first, and `be` is big-endian, the order of most
network protocols: `read_u16_be`, `write_f64_le`.

**Offsets.** An offset is an ordinary `Int`, counted from 0 in the bytes
the call is given, and need not be a multiple of the width. `bytes` is a
view (section 2.3.1): a `String`, a `[UInt8]` or a slice of either is lent
to the call, nothing is copied, and the reader keeps nothing.

**A record that is too short is an error.** Both ends are checked before a
byte is read, and no missing byte is taken for a zero (for a scan that
wants the padding there is `load_u64_le_or`):

- `BinaryError.Truncated(offset, required, remaining)`: the number takes
  `required` bytes and only `remaining` are left at `offset`, 0 at the end
  of the bytes and past it;
- `BinaryError.NegativeOffset(offset, required)`: the offset is below 0.

The check is of the bytes of one number. A record that is cut inside the
padding at its end still has all its numbers: a program that must refuse
it compares the length with the size of a record.

**Bits are kept.** A float is read and written bit for bit: the sign of a
zero and the payload of a NaN survive, and writing what was read gives
the same bytes. A write cannot fail. Padding is written by the program,
with `push_byte` or `push_bytes`.

```iron
import binary

object Trade {
    val number: UInt32
    val price: Float
}

func read_trade(record: Bytes) -> Result[Trade, BinaryError] {
    val number = try Binary.read_u32_le(record, 0)
    -- Bytes 4 to 7 are padding.
    val price = try Binary.read_f64_le(record, 8)
    return Result.Ok(Trade(number, price))
}

func main() {
    var out = StringBuilder()
    out.push_bytes("\x2A\0\0\0\0\0\0\0".bytes())
    Binary.write_f64_le(out, 5437.25)
    val record = out.finish()
    for size in [16, 11] {
        match read_trade(record.bytes().slice(0, size)) {
            Result.Ok(t) -> println("trade {t.number} at {t.price}")
            Result.Err(e) -> {
                match e {
                    BinaryError.Truncated(at, required, remaining) ->
                        println("byte {at}: {required} bytes needed, {remaining} left")
                    BinaryError.NegativeOffset(at, _) -> println("no byte {at}")
                }
            }
        }
    }
}
```

```output
trade 42 at 5437.25
byte 8: 8 bytes needed, 3 left
```
<!-- /unreleased -->

<!-- unreleased -->
### 9.18 `regex` (import)

`import regex` gives `Regex`: regular expressions over text or bytes. The
engine is written in Iron, checked like any other program, and never
backtracks. One search takes time bounded by the size of the
pattern times the length of the text, whatever the two are, so a pattern
or a text that comes from outside the program cannot make it hang. The
price is that backreferences and look-around do not exist.

```iron
import regex

func main() {
    val pair = Regex.compile("(?<key>[a-z]+)=(\\d+)").expect("a valid pattern")
    val line = "width=80, height=24"
    for m in pair.find_all(line) {
        println("{m.start}..{m.end} {m.text(line)}")
    }
    val first = pair.captures(line)
    if first != null {
        val key = first.named("key")
        if key != null { println("the key is {key.text(line)}") }
    }
    println(pair.replace(line, "$2 $key"))
    match Regex.compile("(a|b") {
        Result.Ok(_) -> println("compiled")
        Result.Err(e) -> println(Regex.describe(e))
    }
}
```

```output
0..8 width=80
10..19 height=24
the key is width
80 width, 24 height
invalid regular expression at byte 0: a ( without its )
```

In an Iron string a `\` is written `\\` and a `{` is written `\{`, so the
pattern `\d{4}` is `"\\d\{4}"`.

**Members.** `text` is a `Bytes` view, so a `String`, a slice of its bytes
and a `[UInt8]` are lent without a copy; `replace` and `split`, which make
new text, take a `String`.

| Member | Result |
|--------|--------|
| `Regex.compile(pattern: String)` | `Result[Regex, RegexError]`: a pattern for UTF-8 text |
| `Regex.compile_bytes(pattern: String)` | `Result[Regex, RegexError]`: a pattern for bytes |
| `Regex.escape(text: String)` | `String`: a pattern that matches `text` and nothing else |
| `Regex.describe(error: RegexError)` | `String`: the error as one line of text |
| `is_match(text)` | `Bool`: whether there is a match anywhere; stops as soon as that is known |
| `find(text)` | `RegexMatch?`: the first match |
| `find_from(text, start: Int)` | `RegexMatch?`: the first match that starts at byte `start` or later |
| `find_after(text, previous: RegexMatch)` | `RegexMatch?`: the match that follows `previous` |
| `find_all(text)` | `[RegexMatch]`: every match, from left to right, none overlapping |
| `captures(text)`, `captures_from(text, start: Int)` | `RegexCaptures?`: as `find` and `find_from`, with the groups |
| `captures_all(text)` | `[RegexCaptures]`: as `find_all`, with the groups |
| `replace(text: String, with: String)` | `String`: every match replaced |
| `replace_first(text: String, with: String)` | `String`: the first match replaced |
| `split(text: String)` | `[String]`: the pieces between the matches |
| `group_count()` | `Int`: the capturing groups, the whole match not counted |
| `group_index(name: String)` | `Int?`: the number of a named group |

A `RegexMatch` has `start` and `end`, `len()` and `text(source: String)`.
A `RegexCaptures` has `whole()`, `get(i: Int) -> RegexMatch?` with groups
counted from 1 by their opening parentheses (0 is the whole match),
`named(name: String) -> RegexMatch?` and `group_count()`. A group that took
no part in the match, as `(b)` in `(a)|(b)` on `"a"`, is `null`; one inside
a repetition is where it matched last.

**Positions are byte offsets**, in both modes: `text.byte_slice(m.start,
m.end)` is the match, at no cost that grows with the text, where a position
in characters would have to be counted from the start of the text at every
use. In a text pattern every position is on a character boundary.
`find_from` is not a search in a slice: `^` and `\b` see what comes before
`start`. To go through the matches without a list of them:

```iron
import regex

func main() {
    val word = Regex.compile("\\w+").expect("a valid pattern")
    val text = "one two  three"
    var longest = 0
    var m = word.find(text)
    while m != null {
        longest = max(longest, m.len())
        m = word.find_after(text, m)
    }
    println("{longest}")
}
```

```output
5
```

**Syntax.**

| Syntax | Meaning |
|--------|---------|
| `abc` | these characters |
| `\.` `\\` `\[` ... | an escaped punctuation character or space stands for itself |
| `\n \r \t \f \v \a`, `\x41`, `\x{1F600}` | control characters, and a character by its number in hexadecimal |
| `.` | any character but `\n`; under `(?s)` any at all |
| `[a-z_]`, `[^a-z]` | a class: characters, ranges and escapes; with `^` first, everything else. `]` first and `-` first or last stand for themselves |
| `[[:alpha:]]`, `[[:^alpha:]]` | in a class, the ASCII classes `alnum alpha ascii blank cntrl digit graph lower print punct space upper word xdigit` |
| `\d \w \s`, `\D \W \S` | ASCII digits, `[0-9A-Za-z_]` and ASCII white space, and everything else |
| `\p{Lu}`, `\pL`, `\P{L}`, `\p{^L}` | a Unicode general category, by its one or two letters (Unicode 15.0), and everything else. Scripts and other properties are not supported |
| `x*`, `x+`, `x?`, `x{3}`, `x{3,}`, `x{3,7}` | repetition, as many times as possible; followed by `?`, as few as possible. The numbers go up to 1000 |
| `x\|y` | `x`, or else `y` |
| `(x)`, `(?:x)` | a group that captures, and one that does not |
| `(?<name>x)`, `(?P<name>x)` | a capturing group with a name |
| `^`, `$` | the start and the end of the text; under `(?m)` those of a line. `$` alone is not the place before a last `\n` |
| `\A`, `\z` | the start and the end of the text, always |
| `\b`, `\B` | between a `\w` and something else, and not there |
| `(?i)`, `(?m)`, `(?s)`, `(?x)` | from here to the end of the group: case ignored; `^` and `$` at lines; `.` matches `\n`; white space and `#` comments in the pattern ignored |
| `(?i-s)`, `(?i:x)`, `(?-i:x)` | flags together, turned off, and for one group only |

`(?i)` uses the simple case folding of Unicode, one character for one
character: `ß` equals `ẞ` and not `SS`. The classes `\d \w \s` and
`[[:name:]]` do not grow under it.

**Which match.** The one that starts first. Of the matches that start
there, the one the order of the pattern prefers, as in Perl and Python:
`a|ab` on `"ab"` is `"a"`, `a+?` is one `a`. (An engine of the POSIX kind
would take the longest.) Where matches are listed, the search goes on at the
end of the last one, and an empty match right after another match is passed
over: `a*` in `"baac"` is found at 0, 1 to 3 and 4.

**What is refused.** A construct of another engine is never read as
something else: a pattern compiles with the meaning of the table, or it is
an error that says where.

| Variant | Meaning |
|---------|---------|
| `RegexError.Invalid(Int, String)` | the pattern breaks the syntax: `(a`, `[b-a]`, `*a`, `a**`, `\q`, a `{` that is not a repetition |
| `RegexError.Unsupported(Int, String)` | a construct this engine does not have: `\1`, `(?=x)`, `(?<=x)`, `(?>x)`, `a*+`, `\Z`, `\p{Greek}` |
| `RegexError.TooLarge(Int, String)` | a repetition of more than 1000 times, groups nested over 250 deep, or a pattern whose compiled form is over the engine's limit |

The number is the byte of the pattern where the construct starts, and the
text says what is wrong with it.

**Bytes.** A pattern made by `compile_bytes` reads bytes: `.` is any byte
but `\n`, `[^a]` any byte but `a`, `\xFF` that byte. A character of the
pattern beyond ASCII stands for its UTF-8 bytes, and is refused in a class.
`(?i)` knows ASCII only, and `\p` is refused.

**Text that is not valid UTF-8** is not an error in a text pattern. A byte
that is not part of a valid character matches nothing, not even `.` or
`[^a]`, so a match never contains one, and the search goes on after it:
`.` in `"a\xFFb"` finds `a` and `b`. Use `compile_bytes` when such bytes
are to be matched.

**Replacement.** In `with`, `$1` or `${1}` is the text of a group (in an Iron
string the `{` is written `\{`), `$name` or `${name}` that of a named one, `$0` the
whole match and `$$` a dollar sign. `$name` takes as many letters, digits
and `_` as follow it. A group that took no part gives no text.

**Mistakes of the program** stop it with a message: a `start` outside
`0` to `text.len()`, a group number or name the pattern does not have, a
`$` in a replacement that names nothing.

**Cost.** Compile a pattern once and keep it: a `Regex` is a handle, a copy
of it is a copy of the handle, and any number of tasks may search with one
at the same time. Asking for groups costs more than asking for the match,
and `is_match` is the cheapest question. A search that is running holds a few
megabytes at most, which the `Regex` keeps for the next one. Text that every
match has to contain, such as `ms=` in `[a-z]+ ms=\d+$`, makes a search
faster: it is looked for first, many bytes at a time. When the pattern can
match a line feed, that holds only for text at a fixed distance from the
start of the match, and for text whose first byte nothing before it in the
pattern can match, such as the `=` of `(\w+)=(\w+)`. The bound is that of one search: a
pattern such as `a.*z|a`, whose every match looks at the rest of the text
first, makes `find_all` look at it once for each match.

The module is not available for the web target: `import regex` is an error
there.
<!-- /unreleased -->

<!-- unreleased -->
### 9.19 `sqlite` (import, experimental)

`import sqlite` gives `Database`: SQLite 3 database files, read by an engine
written in Iron. It is not the SQLite library and does not need it. What
there is today opens a file and reads it: a table or an index row by row,
or with `SELECT` statements (section 9.19.1). There is no writing yet, and
the interface may change.

```iron
import sqlite

func total(path: String) -> Result[Float, DbError] {
    val db = try Database.open(path)
    var rows = try db.scan("trades")
    var sum = 0.0
    while try rows.next() {
        sum += try rows.float_or(2, 0.0)
    }
    return Result.Ok(sum)
}

func main() {
    match total("trades.db") {
        Result.Ok(sum) -> println("{sum}")
        Result.Err(e) -> println(Database.describe(e))
    }
}
```

| Operation | Meaning |
|---|---|
| `Database.open(path) -> Result[shared Database, DbError]` | opens a file for reading, under SQLite's own locks |
| `Database.open_immutable(path) -> Result[shared Database, DbError]` | opens a file nobody writes meanwhile, without locks |
| `Database.from_bytes(image: Bytes) -> Result[shared Database, DbError]` | a database whose file is in memory |
| `db.tables()`, `db.indexes()` | `Result[[DbTable], DbError]`, `Result[[DbIndex], DbError]`: what the file holds |
| `db.scan(table)`, `db.scan_index(index)` | `Result[DbRows, DbError]`: the rows of a table, the entries of an index, in their order |
| `db.set_cache_size(bytes)`, `db.close()` | how much of the file is kept in memory (2048 pages at first); the end |
| `rows.next() -> Result[Bool, DbError]` | goes to the next row, false after the last |
| `rows.seek(rowid) -> Result[Bool, DbError]` | goes to the row with this rowid; when there is none, `next` gives the first row after it |
| `rows.rowid() -> Int`, `rows.column_count()`, `rows.restart()` | the rowid of the row; the number of its values; back before the first row |
| `rows.value(i) -> Result[DbValue, DbError]` | the value of column `i` (from 0): `Null`, `Int`, `Float`, `Text` or `Blob` |
| `rows.int(i)`, `rows.float(i)`, `rows.text(i)`, `rows.blob(i)` | the value as `Int?`, `Float?`, `String?`, in a `Result`; `null` for a NULL |
| `rows.int_or(i, d)`, `rows.float_or(i, d)`, `rows.text_or(i, d)` | the same with `d` for a NULL |

**Values.** SQLite keeps a type with each value and not with the column, so
a column declared `INTEGER` can hold a text. Nothing is converted: a value
that is not what was asked for is `DbError.WrongType`. The one exception is
that `float` takes an integer that is a float exactly. A column added to
the table after a row was stored gives its `DEFAULT`, as in SQLite.
`DbTable.columns` has the name, the declared type and the place in the
primary key of each column. A blob is a `String` of any bytes.

**Other programs.** A scan holds SQLite's shared lock from the time it is
made until the `DbRows` ends, so it sees one state of the database, and a
program that wants to write waits for it. End a scan soon: put it in a
function or a block of its own. While another connection is in the middle
of writing the file, the answer is `DbError.Busy`. When a program stopped
in the middle of a write, the answer is `DbError.NeedsRecovery`: the file
is not read, because half of a change may be in it, and opening it once
with a program that writes makes it whole.

**Damaged files.** Each number in the file that leads somewhere is checked
before it is followed. A file that breaks the rules of the format gives
`DbError.Corrupt` with the page and the reason; it does not stop the
program. The format has no checksums, so a value that was changed and is
still well formed cannot be told from a good one.

**What is refused,** each with `DbError.Unsupported` and a text that names
it: UTF-16 databases, databases in write-ahead mode (`open_immutable` reads
one whose log is empty), virtual tables (they are not listed), generated
columns that are not stored, and an added column whose default is not a
constant. A name of a table that does not exist is `DbError.NotFound`.

A `Database`, its rows and its statements belong to one task. Another task
opens the file for itself.

#### 9.19.1 Statements

`db.prepare(sql)` reads a `SELECT` statement once; the `DbStatement` it
gives can be run any number of times, with other values for its parameters.

```iron
import sqlite

func largest(path: String, symbol: String) -> Result[Float?, DbError] {
    val db = try Database.open(path)
    var find = try db.prepare("SELECT max(price * size) FROM trades WHERE symbol = ?1")
    find.bind(1, DbValue.Text(symbol))
    if try find.step() { return find.float(0) }
    return Result.Ok(null)
}

func main() {
    match largest("trades.db", "ABC") {
        Result.Ok(most) -> { if most != null { println("{most}") } }
        Result.Err(e) -> println(Database.describe(e))
    }
}
```

| Operation | Meaning |
|---|---|
| `db.prepare(sql) -> Result[DbStatement, DbError]` | reads and plans one statement |
| `s.bind(n, value)`, `s.bind_name(name, value)` | gives a parameter its `DbValue`: by its number, from 1 as in `?1`, or by its name with its sign, as in `":low"`. A parameter that was given nothing is NULL |
| `s.parameter(name) -> Int?`, `s.parameter_count()` | the number of a named parameter; how many there are |
| `s.step() -> Result[Bool, DbError]` | runs the statement up to its next row, false after the last |
| `s.reset()` | back to before the first row; the parameters keep their values |
| `s.column_count()`, `s.column_name(i)` | the columns of the result |
| `s.value(i)`, `s.is_null(i)` | the value of column `i` (from 0) as a `DbValue`; whether it is NULL |
| `s.int(i)`, `s.float(i)`, `s.text(i)`, `s.blob(i)`, `s.int_or(i, d)`, `s.float_or(i, d)`, `s.text_or(i, d)` | the value as in a `DbRows` |
| `s.explain() -> String` | how the statement finds its rows, a line for each table |

Give values to a statement as parameters and never as part of its text: a
parameter cannot change what the statement says.

A statement holds the read lock from its first `step` until the last row or
`reset`, or until it ends. When a table was changed since the statement was
prepared, `step` plans it again, and the columns may be others.

**Rows as objects.** `all` and `first` run a statement and read its rows into
objects of a type that states `impl DbRow`. A field takes the value of the
column with its name, the case of ASCII letters aside:

```iron
import sqlite

object Trade impl DbRow {
    val id: Int
    val symbol: String
    //db:px
    val price: Float
    val note: String?
}

func large(db: shared Database, least: Float) -> Result[[Trade], DbError] {
    var find = try db.prepare("SELECT id, symbol, px, note FROM trades WHERE px >= ?1 ORDER BY id")
    return find.all[Trade]([DbValue.Float(least)])
}

func main() {
    match Database.open("trades.db") {
        Result.Ok(db) -> {
            for t in large(db, 10.0).expect("the trades") { println("{t.symbol} {t.price}") }
        }
        Result.Err(e) -> println(Database.describe(e))
    }
}
```

| Operation | Meaning |
|---|---|
| `s.all[T](values) -> Result[[T], DbError]` | runs `s` with `values` for its parameters, in their order, and gives every row |
| `s.first[T](values) -> Result[T?, DbError]` | the first row, `null` when there is none |

A field is an `Int`, a `Float`, a `String`, a `Bool` (stored as 0 or 1), an
optional of one of these, which takes a NULL, or a `DbValue`, which takes
anything; another type is refused when the program is compiled. `//db:NAME`
names the column when it has another name than the field, and `//db:skip`
leaves the field at its default. A column that is missing and a value that
does not fit are errors that name the column: nothing is converted or left
out in silence. The statement is reset afterwards, after an error too, and
gives its lock back.

**What there is.** `SELECT` with `DISTINCT`, `WHERE`, `GROUP BY`, `HAVING`,
`ORDER BY` (`COLLATE`, `NULLS FIRST` and `LAST`), `LIMIT` and `OFFSET`;
`VALUES`; inner, cross, left and natural joins with `ON` and `USING`;
subqueries as a table, as a value, in `IN` and in `EXISTS`, correlated ones
too; `UNION`, `UNION ALL`, `INTERSECT` and `EXCEPT`; `WITH`; views. All
operators of expressions, `CASE`, `CAST`, `LIKE`, `GLOB`; the aggregates
`count`, `sum`, `total`, `avg`, `min`, `max`, `group_concat` and
`string_agg` with `DISTINCT` and `FILTER`; and the functions `abs`,
`char`, `coalesce`, `concat`, `concat_ws`, `glob`, `hex`, `ifnull`, `iif`,
`instr`, `length`, `like`, `likelihood`, `likely`, `lower`, `ltrim`, `max`,
`min`, `nullif`, `octet_length`, `quote`, `replace`, `round`, `rtrim`,
`sign`, `substr`, `substring`, `trim`, `typeof`, `unicode`, `unlikely`,
`upper` and `zeroblob`.

The values follow SQLite's rules: how a text compares with a number, when a
sum becomes a float, what a cast makes of a text. An answer that is not
SQLite's is a bug, with two exceptions: a name in double quotes that is no
column is an error, where SQLite takes it for a text; and a text such as
`'1e210'` is read as the nearest float, where some versions of SQLite give the
one beside it.

**What is refused,** each by its name: right and full joins, joins in
parentheses, window functions, recursive `WITH`, table functions, `REGEXP`,
`MATCH` and `->`, comparisons of rows of values, `ORDER BY` inside an
aggregate, collations a program defined, the functions of dates and of
JSON, and every statement that is not a `SELECT`. A statement that breaks the rules
of SQL is `DbError.Syntax` with the byte where it does.

**Cost.** Conditions joined by `AND` that compare a column with a value, or
with a column of a table further left, are looked up, in joins too: by the
rowid or an `INTEGER PRIMARY KEY`, or by an index, a `UNIQUE` or a `PRIMARY
KEY` whose first columns they name with `=`, with one range after them. An
index that holds every column the statement uses is read alone. Every other
condition is asked of each row, and a join without a condition that can be
looked up goes through each pair. Tables are joined in the order they are
written. Indexes with a `WHERE`, indexes of expressions and those of a
`WITHOUT ROWID` table beside its primary key are not used. A table that is
gone through whole, or by a range of the rowid, is read a page at a time:
comparisons of its columns with values, and the aggregates of one table
without a key or grouped by a column of integers, are then worked out for the
whole page, which is many times faster than row by row; `WHERE a = 1 AND b <
?` takes part in it, `WHERE a + 1 = 2` does not. `ORDER BY`, `GROUP BY`,
`DISTINCT` and the subqueries keep their rows in memory, `ORDER BY` with
`LIMIT` only about as many as it asks for. `s.explain()`
says what was chosen; its text is for people, and may change:

```text
look up trades by the index trades_symbol (symbol =, day from to)
scan notes
```
<!-- /unreleased -->

<!-- unreleased -->
### 9.20 `csv` (import)

`import csv` reads and writes delimited text: `CsvReader`, `CsvWriter`,
their `CsvOptions`, and `Csv` for a whole text at once. The format is RFC
4180 with what files in use need beyond it. A file that is not regular is an
error with its place and never a guess: a quote read the wrong way moves
every column after it without a sign.

```iron
import csv

func total(text: String) -> Result[Float, CsvError] {
    var r = CsvReader.of(text)
    try r.read_header()
    val price = try r.column("price")
    val size = try r.column("size")
    var sum = 0.0
    while try r.next() { sum += try r.float(price) * try r.float(size) }
    return Result.Ok(sum)
}

func main() {
    for text in ["price,size\n10.5,2\n3,4\n", "price,size\n10.5,two\n"] {
        match total(text) {
            Result.Ok(sum) -> println("{sum}")
            Result.Err(e) -> println(Csv.describe(e))
        }
    }
}
```

```output
33
column 'size', line 2, column 6: expected a number, found 'two'
```

#### 9.20.1 Reading

| | reads |
|---|---|
| `CsvReader.of(text)` | a `String` |
| `CsvReader.open(path)` | the file `path` (a `Result`) |
| `CsvReader.from_file(file)` | an open `FileHandle`, from where it stands |
| `CsvReader.mapped(file)` | a `shared MappedFile` (section 9.5) |

Each has a form with options, `of_with(text, options)` and so on. The input
may be of any size: the reader takes in 64 KiB at a time, and its memory is
that or the longest record.

The reader is the record: `next()` goes to the next one and is `Ok(false)`
after the last.

- `len()` is the number of fields, and `field(i)`, from 0, lends the bytes of
  one: without its quotes, and with `""` as `"`. They are gone with the next
  `next()`, and reading them after it is an error (`E0370`). An index that
  the record does not have stops the program.
- `text(i)` is a copy, checked to be UTF-8. `int(i)`, `float(i)` and
  `bool(i)` read the field as `to_int()` and `to_float()` do, and as `true`
  or `false` in any case. An empty field and one that is something else are
  errors and never 0. `is_empty(i)` says whether a field is empty, or
  missing at the end of the record. `record()` is the record as `[String]`.
- `read_header()` takes the next record for the names of the columns, and
  `set_header(names)` gives them to a file without one. `column(name)` is the
  index of a column; a name that is missing or there twice is an error.
  Without either call the first record is a record like the others.
- `position()` is where the record starts, and `place(i)` where field `i`
  does: a `CsvPosition` with the byte `offset` from 0, and the `line` and
  `column` from 1.

`Csv.parse(text)` gives every record as `[[String]]`, and `Csv.count(text)`
the number of records. `r.count()` is the number of those that are left in a
reader.

**Every field in one go.** `r.fold(sink)` reads the records that are left and
gives each field to a copy of `sink`, an object of the program that is a
`CsvSink`, which it returns. It finds the errors that `next()` finds, reads
the same records, and is the fastest way through a large file:

```iron
import csv

// The longest field, and the number of empty ones.
object Widths impl CsvSink {
    var longest: Int
    var empty: Int
    init() {
        self.longest = 0
        self.empty = 0
    }
    func field(value: Bytes) {
        if value.len() > self.longest { self.longest = value.len() }
        if value.len() == 0 { self.empty += 1 }
    }
    func end_record(fields: Int) {}
}

func main() {
    var r = CsvReader.of("id,note\n1,\n2,\"a \"\"b\"\"\"\n")
    match r.fold(Widths()) {
        Result.Ok(w) -> println("{w.longest} {w.empty}")
        Result.Err(e) -> println(Csv.describe(e))
    }
}
```

```output
5 1
```

`field` is lent the bytes for the call, and `end_record` comes after the last
field of each record. After an error the sink is gone.

**What is a record.** LF, CR LF and CR each end one, also mixed. Inside
quotes a line end belongs to the field, byte for byte. The last record needs
none. A blank line is passed over (`blank_lines = true` makes it a record
with one empty field); a line that is `""` is a record. A UTF-8 byte order
mark at the start is passed over.

**What is an error.** All are a `CsvError`; `Csv.describe(e)` is one as text.

| | |
|---|---|
| `BareQuote(at)` | a quote inside a field that does not start with one |
| `AfterQuote(at)` | text between a closing quote and the next delimiter or line end |
| `UnclosedQuote(at)` | the input ends inside the quotes that open there |
| `FieldCount(expected, found, at)` | a record has another number of fields than the first |
| `TooLarge(limit, value, at)` | more than a limit of the options allows |
| `Encoding(what, at)` | a field asked for as text is not UTF-8, or the file is in UTF-16 |
| `NoColumn(name)`, `TwoColumns(name)` | `column(name)` found none, or two |
| `Fields(list)` | a field is not the number or `Bool` asked for: a `CsvFieldError` with its `column`, `position` and `problem` |
| `Io(error)` | the file could not be read or written |

After `FieldCount` the next `next()` goes on with the record behind it. Every
other error of `next()` ends the reading, and later calls give it again.

#### 9.20.2 Reading into objects

`impl CsvDecodable` is all an object needs to be read from a record. Each
field is read from the column of its name.

```iron
import csv

object Trade impl CsvDecodable {
    val symbol: String
    val price: Float       //csv:px
    val size: Int
    val venue: String?
    val note: String?      //csv:skip
}

func show(text: String) {
    match Csv.decode[Trade](text) {
        Result.Ok(trades) -> { for t in trades { println("{t.size} {t.symbol} at {t.price}") } }
        Result.Err(e) -> println(Csv.describe(e))
    }
}

func main() {
    show("symbol,px,size\nABC,10.5,200\nXYZ,3,75\n")
    show("symbol,px,size\nABC,ten,2.5\n")
}
```

```output
200 ABC at 10.5
75 XYZ at 3
column 'px', line 2, column 5: expected a number, found 'ten'; column 'size', line 2, column 9: expected an integer, found '2.5'
```

- `Csv.decode[T](text)` takes the first record for the header and gives every
  record after it as `[T]`; `decode_with(text, options)` is the same with
  options. The first record that is wrong ends the reading.
- `r.read[T]()` gives the current record of a `CsvReader` as a T, for input
  that is not to be in memory at once: after `try r.read_header()`,
  `while try r.next() { val t = try r.read[Trade]() }`. After an error of
  `read` the next `next()` goes on with the record behind it.
- `//csv:NAME` gives the column another name, which may have spaces, and
  `//csv:skip` leaves a field out: it needs a value without the file, so it
  is optional, or the type has an `init` without parameters. `//csv:-`,
  `//csv:omitempty` and others that mean something elsewhere are errors of
  the compiler and not the names of columns.
- A field may be a `String`, `Int`, `Float`, `Bool`, `Float32`, a whole
  number of 8, 16 or 32 bits, or one of them made optional. An optional field
  is `null` when its field is empty or its column is not there.
- Any other field needs a value. An empty field is an error, also for a type
  with an `init`, whose value stands only when there is no such column. Text
  is the exception: an empty field is the `String` `""`.
- All fields of a record that are wrong are in the one `CsvError.Fields`.

A type that a record holds in another way, or a file without a header, has a
`read_csv` of its own, and `r.invalid(i, message)` is the error for what it
finds wrong with field `i`:

```iron
import csv

object Level impl CsvDecodable {
    val price: Int
    val size: Int
    static func read_csv(var r: CsvReader) -> Result[Level, CsvError] {
        val size = try r.int(1)
        if size <= 0 { return Result.Err(r.invalid(1, "a level has a size")) }
        return Result.Ok(Level(try r.int(0), size))
    }
}

func levels(text: String) -> Result[Int, CsvError] {
    var r = CsvReader.of(text)
    var sum = 0
    while try r.next() { sum += (try r.read[Level]()).size }
    return Result.Ok(sum)
}

func main() {
    println("{levels("100,5\n101,7\n").value_or(0)}")
    match levels("100,5\n101,0\n") {
        Result.Ok(_) -> {}
        Result.Err(e) -> println(Csv.describe(e))
    }
}
```

```output
12
column '2', line 2, column 5: a level has a size
```

#### 9.20.3 Options

`CsvOptions()` is a file with commas and `CsvOptions.tsv()` one with tabs.
Every field may be set. A delimiter, a quote, an escape and a comment are one
byte each and all different; anything else stops the program.

| Field | At first | |
|---|---|---|
| `delimiter` | `","` | between two fields |
| `quote` | `"\""` | around a field; `""` for a file without quotes |
| `escape` | `""` | before a byte that is taken as it is, for files that write `\"` and not `""` |
| `comment` | `""` | a line that starts with it is no record |
| `trim` | `false` | leaves out spaces and tabs around a field, outside its quotes |
| `blank_lines` | `false` | a blank line is a record with one empty field |
| `ragged` | `false` | records may have different numbers of fields |
| `lax_quotes` | `false` | a field with a quote out of place is kept as it stands, with its quotes |
| `crlf` | `false` | a writer ends records with CR LF |
| `max_field_bytes` | 16 MiB | the longest field |
| `max_fields` | 65,536 | the most fields of a record |
| `max_record_bytes` | 64 MiB | the longest record that is kept in memory |

#### 9.20.4 Writing

`CsvWriter.text()` builds a `String`, `CsvWriter.create(path)` writes a new
file or replaces one, and `CsvWriter.to_file(file)` writes to an open
`FileHandle` (opened with `OpenMode.Append`, it adds to a file). Each has a
form with options.

`field(text)`, `int(n)`, `float(x)`, `bool(b)`, `bytes_field(view)` and
`empty()` add a field, `end_record()` ends the record, and `record(list)`
writes a whole one from a `[String]`. `finish()` ends the writing and is a
`Result`: the text, or `""` for a file. A writer that is not finished is an
error (`E0315`). The first error of any call is kept, the calls after it do
nothing, and `finish()` gives it.

A field is written in quotes when it holds the delimiter, a quote or a line
end, starts or ends with a space or a tab, or would be taken for a comment, a
blank line or a byte order mark. A `Float` is written as the shortest text
that reads back as the same number. Records have as many fields as the first
one unless `ragged` is set.

```iron
import csv

func main() {
    var w = CsvWriter.text()
    w.record(["symbol", "price", "note"])
    w.field("ABC")
    w.float(10.25)
    w.field("half day, \"thin\"")
    w.end_record()
    match w.finish() {
        Result.Ok(text) -> print(text)
        Result.Err(e) -> println(Csv.describe(e))
    }
}
```

```output
symbol,price,note
ABC,10.25,"half day, ""thin"""
```

A field that starts with `=`, `+`, `-` or `@` is written as it is. A
spreadsheet program may run such a field as a formula: a program that writes
text from others for people to open in one has to change those fields itself.
<!-- /unreleased -->

---

<!-- unreleased -->
### 9.21 `image` (import)

`import image` gives `Bitmap`, a picture in memory, and `Png`, `Jpeg` and
`Webp`, which read and write the files of these formats. All of it is written
in Iron, and it works on whole buffers.

```iron
import image

func main() {
    val picture = Bitmap.of(2, 2, PixelLayout.Rgb8, [
        UInt8(255), UInt8(0), UInt8(0), UInt8(0), UInt8(255), UInt8(0),
        UInt8(0), UInt8(0), UInt8(255), UInt8(255), UInt8(255), UInt8(255)])
    val file = Png.encode(picture, 6).expect("a small picture")

    match Png.decode_as(file, PixelLayout.Rgba8, ImageLimits.standard()) {
        Result.Ok(back) -> {
            println("{back.width} x {back.height}")
            for y in range(back.height) {
                val row = back.pixels.view().slice(back.row_start(y), back.row_start(y + 1))
                println("red {row[0]}, green {row[1]}, blue {row[2]}, alpha {row[3]}")
            }
        }
        Result.Err(e) -> println(Bitmap.describe(e))
    }
    match Png.decode("GIF89a") {
        Result.Ok(_) -> println("a picture")
        Result.Err(e) -> println(Bitmap.describe(e))
    }
}
```

```output
2 x 2
red 255, green 0, blue 0, alpha 255
red 0, green 0, blue 255, alpha 255
the data is not in this format
```

**Pictures.** A `Bitmap` has a `width`, a `height`, a `layout` and the list
of bytes `pixels`. The rows follow each other from the top to the bottom,
without padding. The layout says what a pixel is: `Gray8`, `GrayAlpha8`,
`Rgb8` or `Rgba8` with a byte for each channel, `Gray16`, `GrayAlpha16`,
`Rgb16` or `Rgba16` with two, the low one first on every machine. The
channels are in the order of the name, and alpha is not multiplied into the
colour. (`Bitmap` is not the `Image` of `raylib`, so a program may import
both.)

| Member | Result |
|--------|--------|
| `Bitmap(width, height, layout)` | a picture whose bytes are all 0 |
| `Bitmap.of(width, height, layout, pixels: [UInt8])` | a picture of the program's pixels |
| `stride() -> Int` | the bytes of a row |
| `row_start(y: Int) -> Int` | where row `y` starts in `pixels`; `y` may be the height |
| `convert(layout: PixelLayout) -> Bitmap` | the same picture in another layout |
| `crop(x, y, width, height) -> Bitmap` | a copy of a part, which has to lie inside the picture |
| `Bitmap.pixel_bytes(layout) -> Int` | the bytes of a pixel |
| `Bitmap.describe(error: ImageError) -> String` | the error as one line of text |
| `Bitmap.format_of(data: Bytes) -> ImageFormat?` | `ImageFormat.Png`, `ImageFormat.Jpeg` or `ImageFormat.Webp` by the first bytes of a file, or `null` |
| `Bitmap.decode(data: Bytes) -> Result[Bitmap, ImageError]` | the picture in a file of any of the formats, as the `decode` of the format gives it |

`convert` gives the three colours the value of gray, makes a missing alpha
opaque, and drops an alpha without blending. 8 bits become 16 by repeating
the byte and 16 become 8 by keeping the high byte. Gray is 0.299 of red,
0.587 of green and 0.114 of blue. A side of 0, a list of another length than
the size asks for, a row or a part outside the picture stop the program.

**Reading.** `Jpeg` and `Webp` have the same four functions as `Png`.

| Function | Result |
|--------|--------|
| `Png.info(data: Bytes)` | `Result[ImageInfo, ImageError]`: `format`, `width`, `height`, `layout`, `orientation`; `data` may end where the pixels start |
| `Png.decode(data: Bytes)` | `Result[Bitmap, ImageError]`: the picture in the layout of the file, within `ImageLimits.standard()` |
| `Png.decode_as(data: Bytes, layout: PixelLayout, limits: ImageLimits)` | the same in the layout `layout`, by the rules of `convert` |
| `Png.decode_into(data: Bytes, layout: PixelLayout, limits: ImageLimits, out: ViewMut[UInt8])` | `Result[ImageInfo, ImageError]`: the pixels are written to the start of `out`, a buffer of the program that can be used again |

**PNG.** Every kind of pixel of the format is read, interlaced or not. The layout of
the file is the one that keeps every value: a palette is `Rgb8`, gray of 1, 2
and 4 bits is `Gray8`, and a transparent colour (tRNS) adds an alpha. Every
checksum is compared. No colour is changed: gamma, colour profiles and
other metadata are passed over, and of an animation the still picture is
read. An index outside the palette is black, and bytes after the end of the
compressed pixels or of the file are ignored, as other readers do.

**JPEG.** Baseline, extended and progressive files with 8 bits a sample are
read, with every pair of sampling factors. The layout is `Gray8` or `Rgb8`;
the inks of a CMYK or YCCK file become red, green and blue without a colour
profile. The pixels are those that libjpeg gives with its settings
unchanged, to the bit. A file that ends before its last block or without the
marker of its end is `Truncated`: no gray area takes the place of what is
missing. Lossless, hierarchical and arithmetic coded files and files with 12
bits a sample are `Unsupported`.

**WebP.** Still pictures of both kinds are read, the lossy (VP8) with or
without an alpha beside it and the lossless (VP8L). The layout is `Rgba8`
when the file has an alpha and `Rgb8` when not. The pixels are those that
libwebp gives with its settings unchanged, to the bit. An animation is
`Unsupported`; colour profiles and other metadata are passed over.

A camera writes its pixels as the sensor has them and says in the EXIF data
how to turn them. `info` of a JPEG or a WebP gives that as `orientation`, and
`decode` does not turn the picture:

| `orientation` | To be upright, the picture is turned |
|---------|---------|
| 1 | not at all; also when the file says nothing, and for a PNG |
| 3, 6, 8 | by half a turn, a quarter to the right, a quarter to the left |
| 2, 4, 5, 7 | as for 1, 3, 6, 8, after left and right have changed places |

**Limits.** `ImageLimits(max_width, max_height, max_pixels)` says which
sizes the program is ready for; `ImageLimits.standard()` is 65,535 on each
side and 100 million pixels. The size is compared before memory is taken for
the pixels, and a file that is too short to hold its picture is refused
before as well.

**Writing.** `Png.encode(image: Bitmap, level: Int)` gives the file as a
`Result[String, ImageError]`, which `IO.write_file` writes. Levels are those
of `Zlib`, 1 to 9. The file has the layout of the picture, but an alpha that
is opaque everywhere is left out, so an opaque `Rgba8` reads back as `Rgb8`.

`Jpeg.encode(image: Bitmap, quality: Int, sampling: JpegSampling)` gives a
baseline JPEG file. The quality goes from 1, the smallest file, to 100, and
is the scale of libjpeg; 75 to 90 suit most photos. `JpegSampling.Yuv420`
keeps one colour for each two by two pixels and the brightness of each;
`JpegSampling.Yuv444` keeps every colour, which text and thin lines need. The
file is the one that libjpeg writes for the same settings. JPEG has no
alpha and 8 bits a sample, so an alpha is dropped and 16 bits become 8, as
in `convert`; the gray layouts give a gray file.

`Webp.encode_lossless(image: Bitmap)` gives a WebP file of the lossless kind:
each pixel reads back as it was, the colours under a transparent alpha
included, with 16 bits made 8. A side may have 16,384 pixels. There is no
function that writes lossy WebP files.

```iron
import image

func main() {
    var picture = Bitmap(64, 48, PixelLayout.Rgb8)
    for i in range(picture.pixels.len()) { picture.pixels[i] = UInt8(i / 40 & 255) }
    val file = Jpeg.encode(picture, 85, JpegSampling.Yuv420).expect("a small picture")

    val format = Bitmap.format_of(file)
    if format != null and format == ImageFormat.Jpeg { println("JPEG") }
    match Jpeg.info(file) {
        Result.Ok(found) -> println("{found.width} x {found.height}, orientation {found.orientation}")
        Result.Err(e) -> println(Bitmap.describe(e))
    }
    match Bitmap.decode(file.bytes().slice(0, 700)) {
        Result.Ok(_) -> println("a picture")
        Result.Err(e) -> println(Bitmap.describe(e))
    }
}
```

```output
JPEG
64 x 48, orientation 1
the data ends too early
```

**Failure.** Bad data is never a panic, and nothing of a damaged picture is
given; `decode_into` may have written to its buffer.

| `ImageError` | Meaning |
|---------|---------|
| `NotThisFormat` | the data does not start as this format does |
| `Truncated` | the data ends too early |
| `Corrupt(String)` | the data is not what the format allows; the text says what |
| `BadChecksum` | a checksum of the file does not match |
| `Unsupported(String)` | a valid file of a kind that the library does not read |
| `TooLarge(Int, Int)` | the width and the height of a picture over the limits, or larger than a file of the format can be |
| `NoRoom(Int)` | the buffer of `decode_into` is too short; the bytes it needs |

The module is not available for the web target.
<!-- /unreleased -->

## 10. Programs, projects and the command line

### 10.1 Single files

`ironc build file.iron` compiles one file to a binary in the current
directory, named after the file without `.iron` (`-o` picks the path), `ironc run file.iron` compiles and runs it, and
`ironc check file.iron` type-checks it. `iron build file.iron`, `iron run
file.iron` and `iron check file.iron` do the same. A single file may
`import` only standard library modules.

### 10.2 Packages

`iron init name` (or `iron init --lib name`) creates a package: a
directory with an `iron.toml` manifest, `src/main.iron` (or `src/lib.iron`
for a library) and a `.gitignore`; it also runs `git init` there when the
directory is not a git repository and `git` is installed. Inside a package, `iron build` compiles
every `.iron` file under `src/` and `vendor/` into `target/`, `iron run`
builds and runs it, `iron check` type-checks the same sources, `iron test`
runs the package's `test "name" { ... }` blocks (section 10.2.1) and every
`tests/test_*.iron` program, and `iron fmt file.iron` reformats a file
(`--check` only reports, and exits with 0 when the file is formatted, 1
when it would change, 2 when it does not parse and 3 when it cannot be
read). `iron fmt --migrate-comments [paths]` rewrites
the transitional `--` comments, `///` documentation lines and `@fusible`
in every `.iron` file under the given files or directories (the current
directory by default) to `//` and `//iron:fusible` (section 1.2); it
changes only comments as the lexer reads them, checks that every rewritten
file still lexes, parses and documents the same, and with `--check` only
lists the files it would change. In a package, `iron build`, `iron run` and `iron
check` take no file argument (a `.iron` file given to them is compiled on
its own, as a single file of section 10.1, without the package; program
arguments follow `--` in `iron run`), and `iron test` takes one, a name filter (`iron test -- -name` for
a filter that starts with `-`)<!-- unreleased -->, `--fuzz`, `--replay` and `--allocations` (section 10.2.1)<!-- /unreleased -->; any other argument is an error, as is a
second file given to `ironc`. Builds and checks of the same package may run
at the same time. All files of a package share one namespace: a
`pub` declaration in one file is visible in every other file, and a
private one only in its own (`E0320`, section 5.10). `import` of a package file is
optional and documents the dependency. The files are compiled in this
order, which is the order of their globals' initialization where those do
not depend on each other (section 5.7): the vendored files, `src/lib.iron`,
the other files under `src/` sorted by path, `src/main.iron`.

<!-- unreleased -->
`iron init` also writes an `AGENTS.md`, one page about Iron for a coding agent.
`iron guide` prints the documentation installed with the compiler and `iron
explain E0377` what a diagnostic means; neither needs a network.
<!-- /unreleased -->

```toml
[package]
name = "demo"
version = "0.1.0"
type = "bin"            # or "lib"
description = "optional"
iron = ">= 4.4.0"       # optional compiler version constraint
borrow_check = "on"     # optional: "on", "off", "strict" or "changed"
elide_checks = "off"    # optional: "off" (the default) or "on"
caps = "io net"         # optional: the capabilities its functions may use
```

`warnings_as_errors = "on"` in `[package]` (`"off"` is the default) makes
`iron build`, `run`, `check` and `test` fail when the package's code, its
tests included, has a warning. The warnings are printed as warnings, with
their codes, followed by one line saying how many stopped the build; the
status is 1 and no binary is written. Every warning with a `W` code
counts, except one located in the standard library, which a program
cannot fix. `--warnings-as-errors` and `--no-warnings-as-errors` replace
the setting for one invocation (the last one given wins), and `ironc`
takes the same two flags for a single file. Any other value stops the
build.

The optional `[borrow]` table holds the package's borrow-check settings:
`contracts = "packages"` (the default) or `"files"`, which calls read the
contracts in `iron.borrow` (section 6.9.17); `vouch_reasons = true`,
`false` (the default) or `"issue"`; and the ratchet, `min_verified` and
`min_fully_verified`, whole numbers (section 6.9.18). An unknown key or
value stops the build.

<!-- unreleased -->A table iron does not know, a key `[package]`, `[build]`, `[borrow]` or
`[ml]` does not have, a key before the first table, a key of `[package]`
under another table, and a line that is not a table, a key with a value or
a comment stop the build with the line, in the package's manifest and in
that of a vendored package: a misspelled `caps` or `borrow_check` would
otherwise be no limit at all. When the package asks for another compiler
version with `iron`, the message says that too. An unknown key of `[web]`
is a warning, and one of `[fmt]` is ignored.

<!-- /unreleased -->Values are TOML basic strings (the escapes `\"`, `\\`, `\t`, `\n` and
`\r`); a malformed string stops the build with its line. The `name` is the
name of the output file (`target/<name>`, `target/lib<name>.a`), so it may
not be empty, `.` or `..`, or contain `/ \ : " < > | ? *` or control
characters; `iron init` without a name derives it from the directory, with
such characters replaced by `_`. `type` is `"bin"` or `"lib"`.
<!-- unreleased -->A library uses the standard library as a program does, imports included; its
stub imports the modules it imports, so that a program that uses it has their
types. `Channel`, `Mutex` and `RWLock` are the exception: the stub cannot say
which objects a function hands to another thread, so naming one of them in a
library is an error (`E0202`).<!-- /unreleased -->

The `iron` constraint uses full `X.Y.Z` versions with the operators `>=`,
`>`, `<=`, `<`, `=` (or no operator for an exact version), `^` (same
major, or same minor before 1.0) and `~` (same minor), and comma-separated
clauses are combined with AND (`">= 4.0.0, < 5.0.0"`). A pre-release such
as `4.4.0-alpha` sorts before `4.4.0`. A mismatch stops the build with the
version to install. There is no `[dependencies]` table: a manifest that
declares one fails with a vendoring hint.

`borrow_check` is the package's default for the borrow checker (section
6.9): with `"on"`<!-- unreleased -->, the default,<!-- /unreleased --> or `"strict"` (or `"changed"`, for the code changed since a git revision) a borrow-check failure in the package's own
code (`src/` and its tests) is a compile error, with `"off"`<!-- released: , the default, -->
it is not reported. Any other value stops the build (`E0373`). Hints on
single functions and the command line come before it, and vendored code
does not take it (section 6.9.1).

`elide_checks = "on"` lets a release build drop the run-time checks the
borrow checker has proven cannot fail, in fully verified code and for the
rules that are eligible (section 6.9.16); none is yet. `--elide-checks` and
`--no-elide-checks` replace it for one invocation. Any other value stops
the build (`E0373`).
<!-- unreleased -->

`check_overflow = "on"` in `[build]` makes integer overflow stop the
program, in the package, its tests and its vendored code, in every build;
`"off"` makes it wrap, with `--debug` too. Without the key a `--debug` build
checks and any other wraps (section 3.2.1). `--check-overflow` and
`--no-check-overflow` replace it for one invocation. Any other value stops
the build (`E0373`).

<!-- /unreleased -->
`caps` bounds the capabilities of the package's functions (section 5.11):
`"none"`, `"all"`, or capability names separated by spaces or commas. A
hint on a function or object comes before it; tests and vendored code do
not take it. Any other value stops the build (`E0385`).

<!-- unreleased -->
A `[vendor.NAME]` table holds what the program says about the library in the
directory `vendor/NAME`: one table for each library, in any order. Its one
key, `caps`, is required, and is the program's limit on what the library may
use (section 5.11), in the form of the package's `caps`. A name with other
characters than letters, digits, `_` and `-` is quoted
(`[vendor."my.lib"]`). A table whose directory is not there (the case of its
letters counts), a second table for one library and an unknown key stop the
build. These tables have an effect only in the manifest of the program being
built: those in the `iron.toml` of a vendored package are read when that
package is built on its own.
<!-- /unreleased -->

#### 10.2.1 Test blocks

A `test "name" { ... }` declaration, at the top level of any file, is a
test: a body checked like a function's, run by `iron test` (or `ironc test
file.iron`) and left out of every other build. `test` is a keyword only in
this position. The tests of a package are compiled with its sources, so a
test in `src/` can call that file's private functions; each runs in its own
process, and a failed `assert`, `assert_eq`, `assert_ne` or a panic fails
it. The name is a string literal without interpolation (escapes allowed).
Each selected test prints `test <name> ... ok` or `test <name> ... FAILED`
followed by its output, indented; a failed `assert(cond)` reports its
`file:line` (the path as the build names the file, `src/a/b.iron` in a
package), `assert_eq` also the expected and actual values. The run ends
with `P passed, F failed` (and `, K filtered out` when a filter, a
substring of the names, left tests out) and fails when a test failed.

<!-- doctest-test -->
```iron
func parse_digit(c: String) -> Int {
    return c.to_int_or(-1)
}

test "digits parse" {
    assert_eq(parse_digit("7"), 7)
    assert_eq(parse_digit("x"), -1)
}
```
<!-- unreleased -->

**Generated input.** A test that draws values from a `Gen` (`import
testing`, section 9.16) is run on many cases, each in a process of its own.
There is nothing to declare: the first run of a test shows whether it draws.

<!-- doctest-test -->
```iron
import testing

func reversed(s: String) -> String {
    var out = ""
    for i in range(s.len()) {
        out = s.char_at(i) + out
    }
    return out
}

test "reversing twice gives the text back" {
    val g = Gen()
    val s = g.string(0, 40)
    assert_eq(reversed(reversed(s)), s)
}
```

- `iron test` runs such a test on 16 fixed seeds, 0 to 15, and prints
  `test <name> ... ok (16 cases)`. Seed 0 is the simplest input: the shortest
  lists, zeros. The run is the same every time.
- `iron test --fuzz <count>` (`5000`) or `--fuzz <time>` (`30s`, `10m`,
  `2h`) makes the same run and then goes on with new cases, others each time.
  A count is for each test that takes generated input, a time is shared by
  all of them, and a filter chooses among them as usual. A test stops at its
  first failure, which is printed at once; Ctrl-C ends the run with its
  report.
- `iron test --replay <token>` runs one case and nothing else. It takes no
  filter and no `--fuzz`.

A failing case is made smaller: the test is run again on simpler inputs, and
one is kept when the test still fails at the same source line (for a stop
without a line, with the same message). The report shows the values the
smallest one drew, at most 40 lines of them, then the output, then the token
of exactly that case:

```text
test parse keeps the sign ... FAILED
    input (seed 5, made smaller in 10 runs):
      int(-100, 100): -10
    assertion failed: assert_eq at src/parse.iron:28: expected -10, got 10
    replay: iron test --replay iron1.18c617c5.0.t.iQE.9337ed47
```

A token holds the name of the test (as a hash) and the choices behind the
values, so it stays valid as long as the test keeps its name and draws its
values the same way, whatever else changes: it can be kept in a bug report,
and run again after the fix. When the test draws differently, `--replay` says
that this is not the same case. A case whose choices are too many for a
command line (more than about 2000 characters) gets a token of its seed, and
the report shows it as it was before it was made smaller. A test that fails
and then passes on the same input depends on something else (a file, the
clock, the order of its tasks); the report says so.

Making a case smaller stops after 2000 runs or 30 seconds. With `--fuzz`, a
case that runs longer than 60 seconds fails; it is printed with its token
and is not made smaller. The tests of a standalone program with its own
`main` take no generated input.

**Allocation counts.** `iron test --allocations` reports what the marked
regions of the tests allocate. The first pass of a region is its warm-up and
is not counted, so that lists reach their size and tables are filled;
`--allocations=N` leaves out the first N passes (0 counts them all).

<!-- doctest-test -->
```iron
import testing

func read_fields(line: Bytes, fields: ViewMut[Int]) {
    var field = 0
    var n = 0
    for b in line {
        if b == 44 {
            fields[field] = n
            field += 1
            n = 0
        } else {
            n = n * 10 + Int(b) - 48
        }
    }
    fields[field] = n
}

func split_fields(line: String) -> [Int] {
    var fields: [Int] = []
    for part in line.split(",") {
        fields.push(part.to_int_or(0))
    }
    return fields
}

test "decoding a line" {
    val line = "101,102,5000"
    var fields = fill(3, 0)
    for i in range(10) {
        Region.begin("in place")
        read_fields(line.bytes(), fields.view_mut())
        Region.end("in place")

        Region.begin("split")
        val made = split_fields(line)
        Region.end("split")
        assert_eq(made[2], fields[2])
    }
}
```

The first region is reported with `none` on every line, the second with:

```text
    region "split": 9 passes after 1 of warm-up
        heap           18 allocations, 2880 bytes
          src/decode.iron:20: 9 allocations, 2304 bytes: push
            | for part in line.split(",") {
          src/decode.iron:21: 9 allocations, 576 bytes: push
            | fields.push(part.to_int_or(0))
        arena          none
        runtime        none
        foreign calls  none
        other threads  none
```

| Line | What it counts |
|------|----------------|
| `heap` | Requests of the program and the standard library: how many, how many of them make an existing block larger (`to grow a block`), and the bytes asked for, which for a heap value leave out its header |
| `arena` | Values placed in an `Arena` and their bytes; then the blocks arenas took from the heap |
| `runtime` | The runtime's own tables, and the bookkeeping and threads of tasks |
| `foreign calls` | Requests of C code outside the runtime: a linked library, or the C library itself, as when a file is opened |
| `other threads` | Requests of any kind by threads that are in no region, while this one is open |

Each source line that causes requests is listed, with what asked: a `push`, a
`copy`, a text. The line is always one of the program's. What a function of
the standard library allocates is charged to the line that calls it, and a
copy the compiler makes to the line it makes it for: `val kept = message`
shows up as a `copy` when `message` owns a list inside an enum.

A region without a pass after its warm-up is reported as `not measured`, not
as zero. The report ends with what the counters do not see: memory that does
not come from `malloc` (`mmap`, the stack, a GPU). `foreign calls` are seen
on Linux with glibc, without a sanitizer; elsewhere that line says `not
observed on this platform`. The counters are in the test program of this
option only, and they make it slower, so the time of a pass that follows the
report comes from a second run of the test in an ordinary build. Tests run
one after the other. The report never fails a test. `--allocations` goes with
a filter and not with `--fuzz` or `--replay`; a test that takes generated
input runs on its simplest case. On macOS and Windows the option needs the
platform's C compiler and headers, since it compiles the runtime.
<!-- /unreleased -->

### 10.3 Third-party code

Iron has no package manager, registry or lockfile. To use third-party
Iron code, copy its source into `vendor/<name>/` and commit it. `iron
build`, `iron run` and `iron check` compile every `.iron` file under
`vendor/` together with `src/`: a vendored directory that has its own
`iron.toml` and `src/` contributes only its `src/`, other directories
contribute every `.iron` file recursively, and `tests/`, `examples/`,
`target/` and hidden directories are skipped. Vendored code shares the
package namespace, so its `pub` declarations are used directly; two
vendored libraries that declare the same name are a duplicate declaration
(`E0201`).<!-- unreleased --> A `[vendor.<name>]` table in the program's `iron.toml` limits
the capabilities the library may use (sections 5.11 and 10.2).<!-- /unreleased -->

### 10.4 Build flags

`iron build` and `iron run` accept `-o path` / `--output path`,
`--release` (optimized C compilation), <!-- unreleased -->`--dev` (also accepted
by `iron test`: compile the C without optimization, for quick rebuilds; the
program has the same checks and does the same, slower, and `dev = "on"` in
`[build]` of `iron.toml` makes it the default of builds without `--release`
or `--debug`, which `--no-dev` undoes for one invocation),<!-- /unreleased --> `--no-optimize` (skip Iron's own
IR optimizations), `--debug` (debug information on the `.iron` lines,
without optimization or inlining, for gdb, lldb or the Visual Studio
debugger), `--debug-build` (keep the generated C under
`.iron-build/`), `--emit-c` (`build` only: write the C file and stop
before the C compiler), `--dump-ir-passes`, `--report-compression`,
`--report-bounds-checks`,
`--warn-fusion-break`, `--force-comptime` (ignore the comptime cache),
`--target=web` (section 10.5) and `--target=<os>-<arch>` (cross
compilation, section 10.6). `--borrow-check` (or `--borrow-check=on`)<!-- unreleased -->, `--borrow-check=off`<!-- /unreleased -->,
`--borrow-check=strict` and `--no-borrow-check`, also accepted by `iron
check` and `iron test`, replace the package's `borrow_check` for one
invocation (section 6.9.1). `iron check --report-borrow` prints the stamp
of each function, and `--report-borrow=json` the same as JSON (section
6.9.2). `--elide-checks` and `--no-elide-checks`, also accepted by `iron
test` (whose builds keep every check), replace the package's
`elide_checks`, and `--report-elided` lists the run-time checks a release
build dropped and why the others stayed (section 6.9.16).<!-- unreleased --> `--format=json`,
accepted by `iron check`, `build` and `test`, prints the diagnostics as
JSON (section 10.7).<!-- /unreleased --> `--warnings-as-errors` and `--no-warnings-as-errors`, accepted by `iron build`, `run`, `check` and `test`, replace the package's
`warnings_as_errors` (section 10.2). <!-- unreleased -->`--check-overflow` and `--no-check-overflow`, accepted by `iron build`, `run` and `test`, say whether integer overflow stops the program (section 3.2.1); the last one given wins. <!-- /unreleased -->`iron check --update-contracts` writes the package's `iron.borrow`
(section 6.9.17), and `iron check --update-ratchet` raises the ratchet in
`iron.toml` (section 6.9.18). `--borrow-base=REV` gives `iron build`,
`check` and `test` the git revision `borrow_check = "changed"` is measured
from (section 6.9.1).
In a package the borrow checker keeps each function's result in
`target/.iron-cache/borrow/` and analyzes again only the functions an edit
can affect: the one that changed, and those that call it when its stamp or
its summary changed. Comments and layout are not an edit. The result is
the same with and without the stored results; `--no-borrow-cache`, accepted
by `iron check`, `build`, `run` and `test`, ignores them, and with them
`--report-borrow` ends with how many functions were analyzed and how many
were loaded. A single file given to `ironc` stores nothing, and neither
does a package of fewer than 64 functions: there the stored results would
cost more to read and write than analyzing again.
<!-- unreleased -->`iron check` of such a package goes further: it keeps, in the
same directory, which functions its checks had nothing to report about, and
leaves those out of every check that looks at one function at a time while
the function and all that its text can lead to are as they were. The switches
above turn this off as well, and `--report-borrow` does not use it. What is
reported is the same.<!-- /unreleased -->
`--simd=MODE` (`dispatch`, `baseline` or `off`) and `--target-cpu=CPU`
choose the SIMD implementation and the CPU baseline (the
[SIMD guide](simd.md)), `--ml-backend=FLAVOR` the backend of `import ml`
(section 9.11.3), and with `--offline`, also accepted by `iron test`,
nothing is downloaded (the toolchain, a runtime bundle, the ml backend): a
missing one is an error.
<!-- unreleased -->`--build-manifest` writes a record of what the
program was built from, and `--check-build-manifest=FILE` compares a build
with one (section 10.8).<!-- /unreleased -->
`--no-strict-v3` accepts a few removed syntax forms for
debugging old code. `--verbose` prints the generated C and the link line
and `--version` prints the compiler version and the toolchain it compiles
with. On Linux and macOS the environment variable `IRON_CFLAGS` adds C
compiler flags (separated by spaces, at most 16) to the compilation of the
program and of the runtime built into it, for example
`IRON_CFLAGS="-g -fsanitize=address,undefined" iron build` for a sanitizer
build.
<!-- unreleased -->
A library build passes the same flags to the C compiler for the objects
in its archive. To instrument a library and its caller, set `IRON_CFLAGS`
when building each of them.
<!-- /unreleased -->

`iron debug` builds the program with `--debug` and starts gdb on it (lldb
on macOS; `--gdb` and `--lldb` choose), `iron dap` is the debug adapter
that editors run, and `iron debug --check` shows what debugging needs on
the machine and how to install it.

On Linux and macOS a native build that compiles the runtime from source
keeps the objects it compiles: the runtime and standard library C sources
and the program's generated C, under `~/.iron/cache/c/` (or
`$IRON_CACHE_DIR/c/`). A later build with the same compiler, flags and
environment variables, from sources and headers of the same content,
links the stored objects instead of compiling again, so building an
unchanged program only links it. Each object is keyed on the pinned
clang, the host, every C compiler flag (`--release`, `--debug`,
`--target-cpu`, `--debug-build`, `IRON_CFLAGS`, ...), the environment
variables clang reads, and the content of every file its compilation
read. Missing objects are compiled in parallel, and builds running at the
same time share them. Objects unused for three days are removed. The
build output is the same with and without the cache; `--no-c-cache`,
accepted by `iron build`, `run` and `test`, or `IRON_NO_C_CACHE=1`
compiles everything from source and leaves the cache alone. When the
cache directory cannot be written, the build compiles from source.

<!-- unreleased -->
In a package, on Linux and macOS, the result of a whole command is kept as
well, in `target/.iron-cache/results/`. When nothing a command was made
from has changed, `iron check` prints its diagnostics again, `iron build`
and `iron run` find their program in place, and `iron test` runs the test
program it has (the tests themselves always run). A result belongs to one
compiler, one command line, one directory and one environment: another
value of any environment variable is another result. It names every file
the compiler, clang and the linker read, by content, and every place they
looked at and found nothing, and all of it is checked before the result is
used, as is the program itself. What cannot be checked, a command that
failed, and the commands whose purpose is a report or a file
(`--report-borrow`, `--why`, `--update-contracts`, `--verbose`, `--debug`,
`--target`, a library package) run in full. On macOS only the result of
`iron check` is kept. `--no-cache`, accepted by `iron check`, `build`,
`run` and `test`, or `IRON_NO_CACHE=1` uses and writes no stored result of
any kind: not these, not the borrow checker's, not the C objects.
`--no-borrow-cache` and `--no-c-cache` turn this one off with their own.
<!-- /unreleased -->

`--report-bounds-checks` prints the source line, function and access kind
for each checked list, array or view access left after Iron optimization,
then a total. It does not weaken a check and omits checks in the prepended
standard library.

### 10.5 The web target

`iron build --target=web` compiles a package to WebAssembly with the
Emscripten toolchain pinned in `.emsdk-version`, producing
`dist/web/index.html` together with its `.js` loader and `.wasm` module.
It runs on every host Iron supports; `emcc` (or `emcc.bat` on Windows)
must be on `PATH`, as `emsdk_env` leaves it. The `[web]` table of the
manifest configures it:

```toml
[web]
title = "My App"                 # page title
shell = "custom_shell.html"      # optional HTML template
initial_memory = 67108864        # bytes
stack_size = 5242880             # bytes
pthread_pool_size = 4
assets = ["assets/sprites.png"]  # files preloaded into the virtual FS
```

<!-- unreleased -->
The web target supports `encoding`, including hex and base64. It cannot
import `compress`, `crypto`, `http`, `ml`, `mysql`, `net`, `regex` or
`websocket`. Both `check --target=web` and `build --target=web` reject
these imports even if the program calls nothing from the module.
<!-- /unreleased -->
A web program cannot `await` (`E0501`) and must drive its frame loop from
`main` with a single canonical `while` loop (`E0700` to `E0703`).
<!-- unreleased -->
The canonical loop is `while not Window.should_close() { ... }`:

```iron
import raylib

func main() {
    Window.init(800, 450, "frames")
    var frames = 0
    while not Window.should_close() {
        frames += 1
        Draw.begin()
        Draw.clear(RAYWHITE)
        Draw.text("frame {frames}", 20, 20, 20, DARKGRAY)
        Draw.end()
    }
    println("closed after {frames} frames")
}
```

A page has to give the thread back to the browser after each frame, so the
compiler makes a function of one round of that loop, which the browser calls
for each frame, and keeps the locals of `main` between the calls. The program
means what it means natively: `break`, `continue` and `return` work in the
loop, what follows the loop runs when the loop ends, and the `drop` blocks run
where they do natively. A loop that asks `Window.should_close()` in another
way would never give the thread back, and is an error:

- a second frame loop (`E0700`);
- another condition, such as `while not done and not Window.should_close()`,
  or a condition or body that asks through a function (`E0701`): the other
  condition goes into the body as `if done { break }`;
- the loop inside another loop, inside an `in arena` block, or inside a block
  with a local that a checked pointer refers to (`E0702`);
- the loop in another function than `main` (`E0703`).

A page is never asked to close, so the loop ends only by its own `break` or
`return`.
<!-- /unreleased -->

### 10.6 The backend

Iron compiles to C and hands the C to a compiler it ships. The generated
C is C17 with the GNU extensions clang accepts under `-std=gnu17`
(statement expressions and `__builtin_*` intrinsics, `__attribute__`
annotations, `_Static_assert`), compiled with `-fwrapv` (integer overflow
wraps<!-- unreleased -->; a build that checks it tests each operation with
`__builtin_add_overflow` and its like<!-- /unreleased -->), `-fno-strict-aliasing` and `-ffp-contract=off` (every float
operation is rounded on its own; `a * b + c` is never fused into one
multiply-add, so a float result is the same on every target). It includes only the runtime header,
which itself depends only on the freestanding C headers (`stdint.h`,
`stddef.h`, `stdbool.h`, `stdarg.h`, `stdatomic.h`); every fixture in the
test suite also compiles with `-ffreestanding -nostdinc`.

The C compiler is a pinned toolchain, the same on every machine: clang,
lld, `llvm-ar`, `llvm-dlltool` and compiler-rt from LLVM 23.1.2, built
for the X86, AArch64 and WebAssembly targets and published per host
(macOS arm64 and x86_64, Linux x86_64 and arm64, Windows x86_64) as the
`toolchain-23.1.2-2` release. `ironc` looks for it at `$IRON_TOOLCHAIN`,
then next to itself in `<prefix>/lib/iron/toolchain/`, then in
`~/.iron/toolchain/23.1.2-2/`, where it downloads it on first use and
verifies its SHA-256. It never uses a compiler from `PATH`, refuses a
bundle built from another LLVM release and reports the one it uses in
`iron --version`; `iron toolchain info`, `iron toolchain path` and
`iron toolchain install` expose the same lookup. `IRON_TOOLCHAIN` is a
developer override: a mismatched version there only warns. The Linux
bundles run on glibc 2.28 or newer.

A native build targets the host: `aarch64-apple-darwin` and
`x86_64-apple-darwin` against libSystem, `x86_64-linux-gnu` and
`aarch64-linux-gnu` against glibc, and `x86_64-pc-windows-msvc` against
the Universal C Runtime. On Windows and macOS a native build links
against the host's runtime bundle (below) when one is installed; the
Windows release archive ships one next to `ironc`, so no Visual Studio
Build Tools are needed there. Otherwise, and on Linux, the runtime and
standard library C sources are compiled together with the program, so a
native build also needs the platform's C library headers and link inputs:
the Visual Studio Build Tools on Windows, the Xcode command line tools on
macOS, the C library development package on Linux.
When a platform prerequisite is missing `ironc` names it and offers to run
the installer; `iron toolchain check` probes for them explicitly.

`iron build --target=<os>-<arch>` (and `ironc build --target=...`) cross
compiles instead. The targets are `linux-x86_64`, `linux-arm64`,
`macos-arm64`, `macos-x86_64` and `windows-x86_64`. A cross build needs no
SDK: the generated C
is freestanding, and the program is linked against a *runtime bundle*,
the Iron runtime and standard library and the compiler builtins
precompiled for the target by the pinned toolchain, plus the target's C
library. On Linux that is a static musl, linked with `ld.lld`, and the
result is a static executable that runs on any distribution. On macOS
the program is linked with `ld64.lld` against
`libSystem` through a `libSystem.tbd` text stub that lists the symbols
the runtime uses; `dyld` binds them to the real library at run time,
the minimum system version is macOS 11, and arm64 executables are ad-hoc
signed by the linker. On Windows
the program is linked with `lld-link` against the Universal C Runtime
and the other system DLLs it calls (`ucrtbase`, `kernel32`, `ws2_32`,
`bcrypt`, all part of Windows 10 and later) through import libraries in
the bundle, with the bundle's own entry point in place of the MSVC
startup code; the executable needs neither the Build Tools nor the Visual
C++ redistributable, and a debug build carries CodeView information in a
PDB. The bundle's `kernel32` import library also carries a fixed list of
functions a C adapter needs to load a foreign DLL at run time, whether or
not the runtime calls them: library loading (`LoadLibraryW`,
`LoadLibraryExW`, `GetProcAddress`, `FreeLibrary`), the last error, UTF-8
and UTF-16 conversion, the performance counter, SRW locks and a few process
queries ([the foreign-library guide](foreign-libraries.md#building) lists
them), so such an adapter links with only `-L` and `-l` for itself. Any
other Win32 function needs an import library of its own, made with
`llvm-dlltool` from a `.def` file. An adapter that loads
its DLL with the runtime's `iron_library_open` needs none of the loading
functions itself. Each release publishes
`iron-rt-<version>-<target>.tar.gz` with a `.sha256` sidecar; `ironc`
looks for the bundle at `$IRON_RT_DIR/<target>`, then in
`<prefix>/lib/iron/rt/<target>`, then in `~/.iron/rt/<version>/<target>`,
where it downloads and verifies it on first use. A bundle must come from
the same compiler version and commit as `ironc`. The `IRON_RT_DIR` developer
override warns on a version or commit mismatch. Every bundle must match the
runtime ABI. Rebuild older bundles and external Iron static libraries when
upgrading to ABI 2, which adds aligned list storage. In a package `iron build --target=`
writes the binary to `target/<target>/<name>` (`<name>.exe` for Windows; a
target that names the host is a native build, written to `target/<name>`); `iron run` and `ironc run`
refuse a cross target because the binary cannot execute on the host, and
`--target` is not accepted for library packages or together with
`--target=web`.

Every bundle carries TLS: OpenSSL 3.5, built statically for the target,
is linked into programs that import `http` or `websocket`. Servers are
verified against the system's trust: the CA bundle of the Linux
distribution or macOS (`SSL_CERT_FILE` and `SSL_CERT_DIR` override it),
and on Windows the chain is checked by the system (CryptoAPI), which also
fetches roots Windows has not stored yet. The Windows and macOS bundles
also carry raylib; on macOS it is linked against `.tbd` stubs for the
frameworks it uses (AppKit, Foundation, CoreFoundation, CoreGraphics,
IOKit, `libobjc`). A Linux cross build cannot use raylib, because a
static executable cannot load the system's OpenGL; such a program is
built on the target, natively.

<!-- unreleased -->
### 10.7 Diagnostics as JSON

`--format=json` makes `iron check`, `iron build` and `iron test`, and the
same commands of `ironc`, print their diagnostics for a program to read
instead of as text (`--format=text`, the default): one JSON object per line
on standard output, in the order of the text form. The last line gives the
totals and whether the command succeeded. Everything else goes to standard
error: the status lines of `iron`, what the tests print, and the messages
that are not about a place in the source and have no code (a file that
cannot be read, a flag that does not exist, a program without `main`, an
error of the C compiler or the linker).

```text
$ iron check --format=json
{"schema_version": 1, "type": "diagnostic", "code": "E0200", "severity": "error", "message": "undefined identifier 'totl'", "file": "src/main.iron", "span": {"file": "src/main.iron", "line": 3, "col": 15, "end_line": 3, "end_col": 19, "char_col": 15, "end_char_col": 19}, "label": null, "notes": [{"kind": "help", "message": "did you mean 'total'?", "span": null}], "fix": {"kind": "replace", "title": "Replace with 'total'", "preferred": true, "effect": null, "behaviour": null, "order": null, "cost": 0, "edits": [{"file": "src/main.iron", "line": 3, "col": 15, "end_line": 3, "end_col": 19, "char_col": 15, "end_char_col": 19, "new_text": "total"}]}, "other_fixes": [], "explain": "iron explain E0200"}
{"schema_version": 1, "type": "summary", "success": false, "errors": 1, "warnings": 0, "fixes": {"tried": 0, "verified": 0, "keeps_behaviour": 0}, "tests": null}
```

Every line has:

| Field | Meaning |
|---|---|
| `schema_version` | the version of the format, `1`. It goes up when a field is taken away or changes its meaning; a new field does not raise it, so ignore the fields you do not know |
| `type` | `"diagnostic"`, or `"summary"` for the last line |

A diagnostic has:

| Field | Meaning |
|---|---|
| `code` | the code as section 11 lists it: `"E0377"`, `"W0613"` |
| `severity` | `"error"`, `"warning"` or `"note"` |
| `message` | the first line of the text form, without the code |
| `file` | the file, as the text form names it; in a package, relative to its root |
| `span` | the place, or `null` when the diagnostic is about a file as a whole |
| `label` | what the text form writes under the place, or `null` |
| `notes` | the secondary lines, in order: each has a `kind` (`"related"` for another place the message refers to, `"note"`, `"help"`), a `message`, and a `span`, `null` when the line is not about a place of its own |
| `fix` | the best edit the compiler knows for this diagnostic, or `null` |
| `other_fixes` | the other edits it knows, best first; one of them replaces `fix`, they are not applied together |
| `explain` | the command that prints the entry of the code |
| `rule`, `function`, `path` | of a borrow-check error only (section 6.9.14) |
| `witness` | with `--emit-witness` only, of a borrow-check error (section 6.9.17) |

A span has `file`, `line`, `col`, `end_line` and `end_col`. Lines and
columns start at 1, columns count bytes, and the end is exclusive.
`char_col` and `end_char_col` are the same two columns counted in characters
(Unicode code points); they are `null` when the line is not in the source
that was compiled.

A fix has:

| Field | Meaning |
|---|---|
| `kind` | what sort of edit it is: `"replace"`, `"insert"`, `"remove"`, or a kind of section 6.9.14 |
| `title` | the edit in a few words |
| `preferred` | whether it can be applied without choosing: the obvious one, and one that keeps the program's behaviour |
| `edits` | the edits to apply together: each has the fields of a span, the text it replaces, and `new_text`, the text to put there. An insertion has its end equal to its start |
| `effect`, `behaviour`, `order`, `cost` | what a verified fix of a borrow-check error changes (section 6.9.14); `null`, and `0` for `cost`, for the other fixes |

These are the quick fixes the language server offers for the same
diagnostic. A fix of a borrow-check error was checked by analyzing the
edited program; the others are made from the diagnostic and its line, so
check the program again after applying one.

The last line has:

| Field | Meaning |
|---|---|
| `success` | whether the command succeeded: `true` when the exit status is 0 |
| `errors`, `warnings` | how many diagnostics of each severity were printed. A command can fail with `errors` at 0: a warning under `--warnings-as-errors`, a failed test, or a message on standard error |
| `fixes` | the borrow checker's candidate fixes: how many were `tried`, how many were `verified`, how many of those `keeps_behaviour` |
| `tests` | `null`, or for `iron test` that ran its tests, how many `passed`, `failed` and were `filtered_out` |

The last line is printed also when the command fails before it reads the
program. When it is missing, the compiler itself was stopped: do not take
the lines before it as the whole answer.

A run-time stop is not a diagnostic of the compiler and is not part of this
format: a program that panics, or a test that fails, reports it on standard
error (with `IRON_PANIC_FORMAT=json`, as JSON of its own, section 6.9.13).
`iron run` does not accept `--format=json`, since its standard output is the
program's. `--why` and `--why-summary` (section 6.9.15) with `--format=json`
print one JSON object of their own.
<!-- /unreleased -->

---

<!-- unreleased -->
### 10.8 The build manifest

`iron build --build-manifest` writes a record of what the program was built
from, beside the program: `target/app.manifest.json` for `target/app`, or the
file named by `--build-manifest=FILE`. `ironc build` takes the same flags for
one file. Two builds of the same inputs write the same bytes, on any machine
and in any directory; when two results differ, the records of their builds
name what changed.

```json
{
  "format": "iron-build-manifest 1",
  "compiler": {
    "sha256": "4f0c...",
    "version": "10.0.0-alpha.dev.291+g4431102ae"
  },
  "flags": {
    "borrow_check": "on",
    "profile": "release"
  },
  "sources": {
    "src/main.iron": "9b1d..."
  }
}
```

The file is JSON of two levels: sections of named strings, every section
present, one entry on each line, the names of a section in byte order. So
`diff` of two manifests prints the entries that differ. A digest is the
SHA-256 of a file, as `sha256sum` prints it.

| Section | Entries |
|---|---|
| `compiler` | the version of `ironc`, with the commit of a development build, and the digest of its file |
| `toolchain` | the version of the pinned toolchain, the digest of its `clang`, and the version of the C library whose headers the build reads (on Linux, and in a build that links a runtime bundle) |
| `runtime` | one digest each for the runtime, the standard library and the C libraries that come with Iron; for the runtime bundle when one is linked (section 10.6); for the `ml` backend when the program imports `ml`, with the version of LibTorch |
| `target` | the target, and whether the build makes a `program`, an `archive` or the `tests` |
| `flags` | `profile` (`dev`, `release` or `debug`), `borrow_check`, `borrow_audit`, `debug_build`, `elide_checks`, `optimize`, `strict_v3`, `warnings_as_errors`, and the order of the `-l` libraries when there is more than one |
| `environment` | the variables that are set and reach the compilation: `IRON_CFLAGS`, `CPATH`, `SDKROOT` and others |
| `numerics` | `fp_contract` (`off`: every float operation rounds), the options of `IRON_CFLAGS` that change float arithmetic (`-ffast-math` changes `fp_contract` as well), the SIMD mode, and the CPU with the vector extensions the code may use |
| `libraries` | each `-l` library: the digest of the file found in a `-L` directory, or `system` |
| `configuration` | the digest of `iron.toml` and `iron.borrow`, the package's own and those of its vendored packages |
| `sources`, `vendor` | the digest of each `.iron` file of the package, and of its vendored code |
| `read_files` | the digest of each file read by `comptime read_file` |
| `supplied` | what the compiler cannot know: `--build-manifest-value=NAME=VALUE`, given any number of times, adds the seeds, the number of workers or the version of a calendar |

Flags that change what the build prints, and not the program, are not in it.
A setting that `iron.toml` makes is in the entry of the setting and in the
digest of the file. With `--simd=dispatch`, the default, the vector level
of the library's kernels is chosen by the machine the program runs on.

`iron build --check-build-manifest=FILE`, given with the flags of the build,
makes the record again and compares it with `FILE`. It builds and writes
nothing. Equal records end with status 0. Otherwise it prints each entry that
was changed, added or removed, and the status is 1:

```text
error: this build differs from the one recorded in 'target/app.manifest.json':
  flags "profile" changed: "release", now "dev"
  sources "src/fees.iron" added: "1c22..."
```

`supplied` is not compared, since it belongs to a run. A manifest is read back
only as `iron` writes it: formatted by another tool, it is an error.

**What it does not say.** The manifest holds no time, no name of a user or a
machine and no path outside the package: an absolute path inside a flag is
written `<path>`, and a file that a `comptime read_file` takes from elsewhere
is `<outside>/` and its last name. It has no digest of the program itself. It
does not cover the libraries of the system (those marked `system`, and OpenSSL
under `http`, `crypto` and `mysql`), nor the C library the program finds when
it runs, whose `sin` or `exp` may round differently from another version's.
The web target has no manifest yet.

A manifest describes the program beside it. A build without the flag removes
the one an earlier build left there, and a file that is not a build manifest
is never replaced.
<!-- /unreleased -->

## 11. Diagnostics

The compiler reports errors as `error[E0nnn]` and warnings as
`warning[W0nnn]`, each with the source location and usually a hint. The
codes cited in this manual:

| Code | Meaning |
|---|---|
| E0001 to E0005 | lexical errors: unterminated string, invalid character, invalid number, out of memory, string too long |
| E0101, E0102 | unexpected token, expected expression |
| E0175, E0176 | keyword used as a binding name; field without `val` or `var` |
| E0200, E0201 | undefined identifier; duplicate declaration |
| E0202, E0215, E0216, E0217, E0218 | type mismatch; return type; argument count; argument type; not callable |
| E0203, E0234, E0235, E0266, E0267 | reassigning a `val`; writing a field of a `val`; mutating call on a `val`; writing a parameter; a read-only place passed to a `var` parameter |
| E0204 | using a nullable value without a null check |
| E0205, E0206 | missing interface method; unsatisfied generic constraint |
| E0207, E0212, E0213, E0214, E0274, E0275 | heap value escapes; `free`/`leak` of a non-heap value; `leak` of a `shared`; `free`/`leak` of a non-binding |
| E0208 | write to an outer binding inside `parallel` |
| E0209 | module not found |
| E0210 | `self` outside a method |
| E0219, E0220 | no such field; no such method |
| E0223 | circular by-value type (a type that contains itself by value: through a field, `T?`, a tuple, a fixed array, an enum payload or an interface; section 6.1) |
| E0222 | mixing `Int` and `Float` |
| E0224, E0225, E0226, E0227, E0228 | non-exhaustive match; pattern arity; unreachable arm; pattern binding shadows a name; unknown variant |
| E0229 | a binding whose type cannot be inferred (`[]`, `null`, `weak null` or a variant without payload with nothing deciding its type) |
| E0230, E0231, E0232 | comptime step limit; unsupported comptime construct; comptime error |
| E0233 | bitwise operator on a non-integer |
| E0237 | method name reserved by a `pub` field accessor, or a method named `drop` (the destructor is `drop { ... }`) |
| E0238 to E0245 | method tier violations (`readonly` writes, `pure` I/O and calls, modifier placement) |
| E0246 to E0252 | `init` rules (read before assign, unassigned field, double assign, method on partial `self`, early return, delegation, return value) |
| E0253, E0254, E0255 | patch adds a field; patch target not found; patch redefines a method |
| E0256, E0257 | `init` in an interface; tier mismatch with the interface |
| E0260 | the removed receiver form `func (r: T) method()` |
| E0262, E0264, E0265 | inline field default; `var` fields without an `init`; assigning a `val` field after its init |
| E0268, E0270, E0271, E0294, E0295, E0296 | pointer arithmetic; address of a temporary; escaping stack reference; regime errors; address of a `shared` handle |
| E0273, E0297, E0298 | `heap`/`shared`/`pool` in an invalid position |
| E0278 | I/O in a `readonly` method |
| E0840 | a written thread-safety promise fails (5.3.1) |
| E0841 | a function type or an interface type in a parameter of an `extern func`, or in a field or an enum payload of what the parameter hands over, is not `threadsafe` (5.8) |
| E0284 to E0288 | duplicate `drop`/`copy`; copy of a `nocopy` value (also a capture that is not a borrow, 6.7); `readonly drop`; early return in `drop` |
| E0289 | checked/unchecked pointer mismatch |
| E0292 | a literal or constant expression that does not fit the type it takes |
| E0293 | missing return |
| E0299, E0301, E0302 | dereferencing a `weak`; `shared` inside an arena block; `shared` applied to an optional value |
| E0303 | an `init` called on a value that exists: `x.init(args)`, `x.name(args)`, `Name.init(x, args)` (5.3) |
| <!-- unreleased -->E0304<!-- /unreleased --> |<!-- unreleased --> `impl` in a patch of a built-in type (5.4)<!-- /unreleased --> |
| E0310, E0311, E0312 | invalid cast; constant does not fit; constant index out of range |
| E0314 | possibly uninitialized `var` |
| <!-- unreleased -->E0315, E0316, E0317 | a `JsonStream` that can end without `finish()`; the result of `finish()` not used; the reader used after `finish()`, or finished by code that does not own it (section 9.11.1)<!-- /unreleased --> |
| <!-- unreleased -->E0318<!-- /unreleased --> |<!-- unreleased --> `main` with a result type (5.1)<!-- /unreleased --> |
| E0320, E0321 | private declaration used from another file, or a name private to the standard library used in a program; standalone `func Type.method` form |
| E0322, E0323, E0324, E0325, E0326 | unsupported `is`; unsupported match subject; lambda parameter type; awaited twice; thread pools |
| E0328, E0329, E0330 | implicit copy or capture of a list or an interface value; using an unordered list by position; address of a growable list element or of a field inside one |
| E0368 | invalid `//iron:align`, or over-aligned storage not supported yet |
| E0369 | a view escapes its source or a returned view has no unique source parameter |
| E0370 | a view source is not borrowable or is changed while the view is live |
| E0373 | `//iron:borrow` and `//iron:noborrow` on one declaration, a `borrow_check` that is not `"off"`, `"on"`, `"strict"` or `"changed"`, or an `elide_checks`<!-- unreleased --> or `check_overflow`<!-- /unreleased --> that is not `"off"` or `"on"` |
| E0374 | an unchecked pointer or a direct `extern` call in a borrow-checked function |
| E0375 | a resource used after a consuming call; a binding used after it was freed, or freed twice; a task handle used after `await` or `take()`; a `Box` unwrapped after `free()`, in a borrow-checked function |
| E0376 | a pointer, or a value holding one, used or returned after the storage it points to is gone, or stored in storage of the caller that outlives it, in a borrow-checked function |
| E0377 | a list added to, removed from or replaced, directly or by a function that is called, while a `for` loop over it runs or a call holds a pointer to one of its elements; a map or set losing entries in a loop over it; an operand read in place and changed by a later operand of the same call, construction, operator, interpolation, subscript or compound assignment, or lent to a call that changes it; an operand used in place through a narrowed path of fields and followed, in the same operation, by an operand that may replace the field (an error on every build); the subject of a `match` replaced while an arm reads its payload in place (an error on every build when the subject is a variable or a path of fields); an element that owns memory, or such a part of it, replaced while a `for` loop over its list or array runs (an error on every build when the body of the loop does it); a pointer into a nullable used after it was set to a value that may be null, in a borrow-checked function |
| E0378 | a value that borrows from a local stored in a global or in a `shared` object, or passed to a function that keeps its argument in such a place, in a borrow-checked function |
| E0379 | a task captures, a callee gives to a task, or a channel is sent, a value that is not safe to share between threads, or a captured `var`<!-- unreleased -->, or a value lent under another name,<!-- /unreleased --> is written while the other thread may use it, in a borrow-checked function; a turn of a parallel `for` that writes what another turn may reach (6.9.8), in every build |
| E0380 | a task writes a global, or reads one that a function writes, without a lock, or reads one that holds a value hiding state (6.9.8), in a borrow-checked function; a turn of a parallel `for` that runs a function which writes a global, or which reads a global list whose own element the turn writes, where no lock could order the turns (6.9.8), in every build |
| E0381 | a call in a function checked as `strict` can reach a function that is not verified and not enforced<!-- unreleased -->, or uses a part of an interface value and may run code that replaces the value (6.9.10)<!-- /unreleased --> |
| E0382 | `//iron:summary` outside the standard library and library stubs (summaries are inferred for Iron code and declared only by the standard library); in those, a malformed one, or one above a declaration that is not a function without an Iron body; a malformed `//iron:stamp`, or one outside a library stub; `//iron:changes` outside a library stub, or not above a function or method<!-- unreleased -->; `//iron:clashes` there, or one in a stub that cannot be read<!-- /unreleased --> |
| E0383 | pointee access or arithmetic on an opaque unchecked pointer |
| E0388 | `Void` outside a result type (of a function or of a task, `Task[Void]`), `*unchecked Void` and a type argument of an enum; a call or an `await` that gives nothing, used as a value (2.1.1) |
| E0389 | an assignment whose target is not a variable, a field or an element, or is a field of a temporary (4.3) |
| E0390 | a public function does more with what it is given than its contract in `iron.borrow` states, or has a lower stamp (6.9.17); as a note, each difference that makes the file out of date |
| E0391 | `iron.borrow` has a line the compiler does not write, cannot be read or written, or, under `iron check`, is out of date |
| E0384 | a function<!-- unreleased -->, or the initializer of a global,<!-- /unreleased --> can use a capability that its `//iron:caps`, its object's, or the package's `caps`<!-- unreleased -->, or the program's `[vendor.NAME] caps`,<!-- /unreleased --> does not allow; reported at the call that adds it |
| E0385 | a malformed `//iron:caps`, two on one declaration, one above a declaration it does not apply to, above an interface method or an `extern func`, `//iron:caps blocks` outside a library stub; a `caps` in `iron.toml` that is not a list of capabilities |
| E0386 | a lock guard kept anywhere but a local, a parameter or a temporary: in a field, an element, a tuple, an optional, a payload, a channel, a lock or a global, or returned (7.3) |
| E0387 | a lock taken while a guard of it is still held by the same code: a named guard in scope, or another unnamed guard of the same full expression (7.3) |
| E0392 | under `iron check`, fewer verified or fully verified functions than the ratchet in `iron.toml` asks (6.9.18) |
| E0393 | a `//iron:noborrow` without the reason, or the issue, the package asks for (6.9.18) |
| E0394 | under the ratchet, a `//iron:noborrow` on code the checker finds nothing in (6.9.18) |
| E0395 | a function with a `var` parameter used as a value, or a lambda with a `var` parameter (2.5, 5.2) |
| E0349 | an integer arm of an integer match subject is not a constant (4.7) |
| E0396 | the arms of a match that gives a value give different types (4.7.1) |
| E0397 | an arm of a match that gives a value ends in a statement or is empty, or no arm gives a value (4.7.1) |
| E0398 | a match gives a value where it cannot: right of `and` / `or`, a `while` or `elif` condition, a deferred expression, outside a function body (4.7.1) |
| E0399 | something a statement evaluates before a value match in it could be changed by the match (4.7.1) |
| E0335 | `break` / `continue` outside a loop, in a lambda, `defer` or `spawn` body inside one, or in a `parallel` loop |
| E0336 | `return` inside a `defer` body |
| E0337 | a local binding used after `take()` moved its value out, on every path or on some (6.8.1) |
| E0338 | `take()` of a value that cannot be moved from where it is: a parameter, a view, a binding a closure or a pointer shares, a field, an element or a global that is not optional or cannot be assigned there (6.8.1) |
| <!-- unreleased -->E0339<!-- /unreleased --> |<!-- unreleased --> `impl I` on a type of the program where a library used through its stub declares `I` (6.9.11)<!-- /unreleased --> |
| E0340, E0341 | `try` on a value that is not a `Result`; `try` on an optional (9.1.2) |
| E0342 | `try` where the error has nowhere to go: the function (the innermost lambda) does not return a `Result`, or it is `main`, an `init`, `drop` or `copy` body, a `spawn` or `parallel for` body, or a global's initializer (9.1.2) |
| E0343, E0344 | `try` on a `Result` whose error type is not the one the function returns; `try` in a `defer` body (9.1.2) |
| E0346 | a `for` loop body adds to, removes from or replaces the list it iterates (replacing an element that owns memory is `E0377`, section 4.6) |
| E0347 | `try` in a position that is not available yet, or after an operand that the tried call could change; reported when the program is built (9.1.2) |
| E0348 | a field or method of `T` used on a binding that `x is T` does not narrow: a global `var`, a `var` a closure captures, or a `var` parameter (3.9) |
| E0350, E0351 | static function called on a value; method called through the type name |
| E0352, E0353 | implementor's function static where the interface's is not (or the reverse); implementor's parameters or result differ from the interface signature |
| E0354 | static function, or method built from `Self`, called through an interface value |
| E0355 | `T.f()` on a type parameter whose constraint declares no static function `f` |
| E0356 | `__fields`, reserved for code the compiler generates |
| E0357 to E0361 | reflection outside expansion; non-object reflection target; non-constant `comptime if`; unmatched `comptime match`; field builder cannot initialize a type |
| E0331, E0332, E0333, E0334 | list extension with a body; refutable nested pattern; `Channel.new(4)` and the other `.new` constructor spellings; interpolating a value with no text form |
| E0345 | initialization cycle between globals |
| E0501 | `await` on the web target |
| E0700 to E0703 | web main loop rules |
| W0601, W0604, W0605, W0606 | narrowing cast; spawn data race; arena skips `drop`; heap value never freed |
| W0611, W0613, W0614 | unused import <!-- unreleased -->(standard modules that require an import)<!-- /unreleased --><!-- released: (defined, but no compiler pass reports it yet) -->; `var` never reassigned; `var` parameter never reassigned |
| W0616, W0619 | comparing a value that is never null with `null`; reading a list known to be empty after `take()` or `clear()` |
| W0617 | unknown `//iron:` compiler hint, or one on a declaration it does not apply to; a library stub whose borrow-check lines are in a newer format than the compiler reads |
| W0618 | `//iron:fusible` on a function that has an effect or can panic (reported by `build` and `run`) |
| W0620 | a `Result` used as a statement<!-- unreleased -->, returned by a task that nothing awaits or held by a name that is never read<!-- /unreleased -->, so that its `Err` is dropped (4.12) |
| <!-- unreleased -->W0621<!-- /unreleased --> |<!-- unreleased --> a statement that is an expression with no effect, such as `x == y` (4.12)<!-- /unreleased --> |
| W0625 | `iron.borrow` is out of date, under `iron build`, `run` and `test` (6.9.17) |
| W0631 | `//iron:inline` cannot be honored because the function is recursive |

`docs/dev/diagnostic-codes.md` lists every code with its message.

---

## 12. Not yet implemented

Settled design decisions that the compiler does not implement yet, listed
so that older material is not mistaken for the current language:

- Reading and writing a primitive through a pointer (`*p`).
- Lambda parameter inference outside a function-typed parameter position.
- `String`, `Bool` and `Float` subjects in `match`.
- raylib in Linux cross builds: it needs the system's OpenGL, which a
  static musl executable cannot load.
- over-aligned interface, closure and spawned-task storage;
  stack, field, fixed-array and list storage already honor `//iron:align`.

---

## 13. Complete syntax of Iron

This section gives the syntax of Iron in extended BNF, one production per
construct, as implemented by the parser in `src/parser/parser.c`.
`{ x }` means zero or more repetitions of `x`, `[ x ]` means optional,
`( x | y )` groups alternatives and `'x'` is a literal token. `IDENT`,
`INT`, `FLOAT` and `STRING` are the lexical tokens of section 1; `STRING`
covers plain, multi-line and interpolated strings. `NAME` is an identifier
or one of the keywords allowed in name position. Newlines and comments are
not part of the grammar: the parser skips them between any two tokens (see
section 1.6). The grammar is checked against the fixture corpus by
`scripts/grammar_check.py`.

<!-- unreleased -->
The decimal digits of a float and its exponent (section 1.4) form one
token, with no whitespace between them.

```text
FLOAT          ::= digits ( '.' digits [ exponent ] | exponent )
exponent       ::= ( 'e' | 'E' ) [ '+' | '-' ] digits
digits         ::= digit { digit }
digit          ::= '0'..'9'
```
<!-- /unreleased -->
Comments are lexical (section 1.2):

```text
comment        ::= '//' { any character except newline }
directive      ::= '//' KEY ':' { any character except newline }
KEY            ::= 'a'..'z' { 'a'..'z' | '0'..'9' | '_' }
doc_run        ::= { own-line comment, one per line, no blank line between }
                   (documents the declaration, field, enum variant or
                    interface method on the next line)
```

The `iron` directive values include `fusible`, `inline`, `noinline`, `cold`,
`align=N|cacheline`, `target=CPU`, and `multiversion=CPU,...`. The
[SIMD guide](simd.md) lists target names and dispatch options. Function directives attach to
the following declaration. `align` may also precede an object, field or
local binding. Directives are lexical comments, so they add no grammar
production.

`--` and `///` are transitional spellings of `//`, and `@fusible` of the
directive `//iron:fusible` (section 1.2).

```ebnf
program        ::= { decl }

decl           ::= import_decl
                 | [ 'pub' ] ( val_decl | var_decl )
                 | [ 'pub' ] [ 'threadsafe' ] [ 'nocopy' ] object_decl
                 | [ 'pub' ] ( func_decl | extern_decl | patch_decl | interface_decl | enum_decl | array_ext_decl )
                 | test_decl

import_decl    ::= 'import' IDENT { '.' IDENT }
func_decl      ::= [ '@' 'fusible' ] 'func' IDENT [ generic_params ] param_list [ '->' type ] block
test_decl      ::= 'test' STRING block
extern_decl    ::= 'extern' 'func' IDENT param_list [ '->' type ]
array_ext_decl ::= [ '@' 'fusible' ] 'func' '[' IDENT ']' '.' NAME [ generic_params ] param_list [ '->' type ] block
generic_params ::= '[' generic_param { ',' generic_param } [ ',' ] ']'
generic_param  ::= IDENT [ ':' IDENT ]
param_list     ::= '(' [ param { ',' param } [ ',' ] ] ')'
param          ::= [ 'val' | 'var' ] NAME [ ':' type ]

object_decl    ::= 'object' IDENT [ generic_params ] [ impl_clause ] '{' { member } '}'
impl_clause    ::= 'impl' IDENT { ',' IDENT }
member         ::= [ 'pub' ] [ 'readonly' | 'pure' ] ( field | method | init_decl | 'copy' block | 'drop' block )
                 | [ 'pub' ] 'static' method
field          ::= ( 'val' | 'var' ) IDENT ':' ( type | 'threadsafe' non_func_type )
method         ::= 'func' NAME [ generic_params ] param_list [ '->' type ] block
init_decl      ::= 'init' [ IDENT ] param_list block

patch_decl     ::= 'patch' 'object' IDENT [ impl_clause ] '{' { patch_member } '}'
patch_member   ::= [ 'pub' ] [ 'readonly' | 'pure' ] ( method | init_decl | 'copy' block | 'drop' block )
                 | [ 'pub' ] 'static' method

interface_decl ::= [ 'threadsafe' ] 'interface' IDENT '{' { iface_method } '}'
iface_method   ::= [ 'static' | 'readonly' | 'pure' ] 'func' IDENT param_list [ '->' type ] [ block ]

enum_decl      ::= 'enum' IDENT [ generic_params ] '{' [ variant { ',' variant } [ ',' ] ] '}'
variant        ::= IDENT [ '(' type { ',' type } [ ',' ] ')' | '=' INT ]

val_decl       ::= 'val' ( binding [ ':' type ] [ '=' init_expr ]
                         | '(' binding { ',' binding } [ ',' ] ')' [ ':' type ] '=' expr )
var_decl       ::= 'var' binding [ ':' type ] [ '=' init_expr ]
binding        ::= IDENT | '_'
init_expr      ::= spawn_expr | expr

block          ::= '{' { stmt } '}'
stmt           ::= val_decl | var_decl | return_stmt | if_stmt | while_stmt | for_stmt
                 | match_stmt | defer_stmt | free_stmt | leak_stmt | in_arena_stmt
                 | comptime_for_stmt | comptime_if_stmt | comptime_match_stmt
                 | 'break' | 'continue'
                 | spawn_expr | block | expr_stmt
return_stmt    ::= 'return' [ expr ]
if_stmt        ::= 'if' expr block { 'elif' expr block } [ 'else' block ]
while_stmt     ::= 'while' expr block
for_stmt       ::= 'for' ( IDENT | '(' IDENT ',' IDENT ')' ) 'in' expr
                   [ 'parallel' [ '(' expr ')' ] ] block
match_stmt     ::= 'match' expr '{' { match_arm } [ 'else' '->' arm_body ] '}'
match_arm      ::= pattern '->' arm_body
arm_body       ::= block | stmt
comptime_for_stmt ::= 'comptime' 'for' IDENT 'in' 'fields' '(' type ')' block
comptime_if_stmt ::= 'comptime' 'if' expr block
                     { 'elif' expr block } [ 'else' block ]
comptime_match_stmt ::= 'comptime' 'match' type '{'
                        { type '->' arm_body }
                        [ 'else' '->' arm_body ] '}'
pattern        ::= [ IDENT '.' ] IDENT [ '(' [ sub_pattern { ',' sub_pattern } [ ',' ] ] ')' ]
                 | expr
sub_pattern    ::= '_' | IDENT '.' IDENT [ '(' [ sub_pattern { ',' sub_pattern } [ ',' ] ] ')' ] | IDENT
defer_stmt     ::= 'defer' ( 'free' expr | block | stmt )
free_stmt      ::= 'free' expr
leak_stmt      ::= 'leak' expr
in_arena_stmt  ::= 'in' expr block
spawn_expr     ::= 'spawn' '(' STRING [ ',' expr ] ')' block
expr_stmt      ::= expr [ assign_op expr ]
assign_op      ::= '=' | '+=' | '-=' | '*=' | '/=' | '<<=' | '>>=' | '&=' | '|=' | '^='

expr           ::= unary { binary_op unary | 'is' IDENT }
binary_op      ::= 'or' | 'and' | '|' | '^' | '&' | '==' | '!=' | '<' | '>' | '<=' | '>='
                 | '<<' | '>>' | '+' | '-' | '*' | '/' | '%'
unary          ::= '-' unary | 'not' unary | '~' unary
                 | 'heap' [ heap_opts ] unary | 'shared' unary | 'weak' ( 'null' | unary )
                 | 'comptime' unary | 'await' unary
```

```ebnf
                 | 'try' unary
```

```ebnf
                 | postfix
heap_opts      ::= '(' heap_opt { ',' heap_opt } ')'
heap_opt       ::= 'in' ':' expr | 'allow_drop_skip' ':' ( 'true' | 'false' )
postfix        ::= primary { '.' NAME [ type_args ] [ call_args ]
                           | '.' ( 'weak' | 'shared' ) call_args
                           | '.' '(' IDENT ')'
                           | '[' expr [ '..' [ expr ] ] ']'
                           | '[' elem { ',' elem } ']'
                           | call_args }
elem           ::= expr | type
call_args      ::= '(' [ expr { ',' expr } [ ',' ] ] ')'
type_args      ::= '[' type { ',' type } ']'
primary        ::= INT | FLOAT | STRING | 'true' | 'false' | 'null' | IDENT | 'self'
                 | '(' expr ')'
                 | '(' elem ',' elem { ',' elem } [ ',' ] ')'
                 | '[' type ';' expr ']'
                 | '[' [ elem { ',' elem } [ ',' ] ] ']'
                 | lambda
```

```ebnf
                 | match_expr
match_expr     ::= 'match' expr '{' { match_arm } [ 'else' '->' arm_body ] '}'
```

```ebnf
lambda         ::= 'func' param_list [ '->' type ] block

type           ::= func_type | non_func_type
non_func_type  ::= 'weak' type
                 | 'shared' type
                 | [ '?' ] ptr_type
                 | tuple_type
                 | list_type
                 | reflected_type
                 | named_type
reflected_type ::= IDENT '.' 'type'
ptr_type       ::= '*' [ 'unchecked' ] type
tuple_type     ::= '(' type ',' type { ',' type } ')' [ '?' ]
list_type      ::= '[' elem_type { ',' list_attr } [ ';' [ '<=' ] expr ] ']' [ '?' ]
elem_type      ::= func_type | 'shared' type | 'weak' type | list_type | ptr_type | tuple_type | named_type
```

<!-- unreleased -->
```ebnf
                 | '?' ptr_type
```
<!-- /unreleased -->

```ebnf
list_attr      ::= 'layout' ':' ( 'soa' | 'aos' ) | 'unordered' | 'align' ':' ( INT | 'cacheline' )
func_type      ::= [ 'threadsafe' ] 'func' [ '(' [ type { ',' type } ] ')' ] '->' type
named_type     ::= IDENT '?' [ type_args ] | IDENT [ type_args ] [ '?' ]
                 | ( 'Simd' | 'Mask' ) '[' type ',' INT ']' [ '?' ]

NAME           ::= IDENT | 'init' | 'copy' | 'drop' | 'null' | 'free'
```

Operator precedence is given in section 3.1: `expr` is parsed by
precedence climbing over the flat sequence of `unary` operands and
operators, with every binary operator left associative and `is` binding
loosest of all. In `postfix`, `X.Y(args)` and `X.Y` where `X` and `Y` both
start with an uppercase letter denote an enum variant construction, and
`x.m[T](args)` is only read as a generic method call when the token after
`[` is a type name starting with an uppercase letter, `[`, or a token that
starts a `type` by the rule below, and a `(` follows the `]`. Between the
brackets of `postfix` and of a list `primary`, and between the parentheses
of a tuple `primary`, an element is read as a `type` when

- it starts with `?` or `*`: no expression does (there is no prefix `*`
  operator), so `Set[*Node]()` and `Channel[?*Node](1)` hold types;
- it starts with `func`, gives the return type after `->`, and has no body.
  For example, `Channel[func(Int) -> Int](4)` and
  `Map[String, func(func(Int) -> Int) -> Int]()` hold function types.
  The braces in `[func() { }]` give the lambda its body, so the expression
  constructs a list containing one function of type `func() -> Void`.
  `[func(x: Int) -> Int { return x }]` and `[func(x) { return x }]` also
  contain lambdas;
- it starts with `shared` or `weak` (other than the expression
  `weak null`) between the brackets of `postfix`, where nothing is
  indexed by a handle (`Box[shared Node](n)`, `Channel[weak Node](8)`). In
  a list or a tuple `shared x` is an element (`[shared p, shared Node(1)]`), so there
  such an element is a `type` only when what follows the `shared` is one by
  this rule (`[shared func(Int) -> Int]`, `[shared *Node]`, `[shared Node?]`); `[shared
  Node]` stays a `shared` expression and reads as the list type where a type
  is expected (`Map[String, [shared Node]]()`);
- it contains `?` outside parentheses (`Map[String, Int?]()`,
  `Map[String, [Int?]]()`).

Every other element is an `expr`; one that names a type (`Int`,
`Map[String, Int]`, `[Int]`, `(Int, String)`) is taken as that type where
a type argument is expected. In `pattern`,
the first alternative is used when the arm starts with `IDENT '.'` or with
an uppercase identifier followed by `(`, and `expr` otherwise. The
standalone forms `func (r: T) method()` and `func Type.method()` are
recognized only to report `E0260` and `E0321`; the standard library is held
to the same rule. `array_ext_decl` (`func [T].method()`) declares the
standard library's list methods; in a program one with a body is an error
(`E0331`). `patch object` is how a program adds methods and `static`
functions to a type.
