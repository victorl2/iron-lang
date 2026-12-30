# Handling failure

Iron has no exceptions. An operation that can fail returns a value that
says so, and the caller cannot read the result without having looked at
whether there is one. Three pieces of the language work together for
this: the type `Result[T, E]`, which a function returns; `try`, which
passes a failure up to the caller in one word; and `match`, which takes
a `Result` apart where the program decides what to do about the failure.

This guide teaches them as one design, in the order a program needs them.
The reference is the manual: [section 9.1.1](language_definition.md#911-result-and-how-the-library-reports-failure)
for `Result` and its methods, [section 9.1.2](language_definition.md#912-try)
for every rule of `try`, and [section 4.7](language_definition.md#47-match)
for `match`.


## Absent, failed or broken: which one a function reports

A function that cannot always give its result reports that in one of
three ways. Which one it uses tells the caller what kind of thing
happened.

| What happened | The function returns | The caller |
|---|---|---|
| Nothing is there, and that is an ordinary outcome: the end of the input, a variable that is not set, a key that is not in the table | `T?`: the value or `null` | tests it: `if line != null { ... }` |
| The operation failed, for a reason the caller may need: a file that cannot be read, a text that is not a number | `Result[T, E]`: `Ok(value)` or `Err(error)` | passes the error up with `try`, or handles it with `match` |
| The program broke one of its own rules: an index out of range, `pop()` on an empty list, an integer division by zero | nothing: it panics, and the program stops with the source line | fixes the program |

Two things follow. No function reports failure as a value that is also a
valid success: a text that is not a number does not parse as `0`, and a
file that cannot be read does not read as `""`. And no result can be read
without its failure having been looked at: there is no record with a
`data` field next to an `error` field.

An optional says only that the value is missing. When the caller could do
something different depending on *why*, the function returns a `Result`.

```iron
import io
import os

func main() {
    -- absent: an ordinary outcome, tested
    val editor = OS.env("IRON_GUIDE_NO_SUCH_VARIABLE")
    if editor == null {
        println("no editor is set")
    }

    -- failed: the error says why
    match IO.read_file("no_such_file.txt") {
        Result.Ok(text) -> println("{text.len()} characters")
        Result.Err(e) -> {
            match e {
                IOError.NotFound(path) -> println("{path} is not there")
                else -> println("the file cannot be read")
            }
        }
    }
}
```

```output
no editor is set
no_such_file.txt is not there
```

## Returning a `Result`

`Result` is declared for every program, without an import:

```text
enum Result[T, E] {
    Ok(T),
    Err(E),
}
```

A function that can fail names both types in its result and returns
`Result.Ok(value)` or `Result.Err(error)`. A function that only succeeds
or fails returns `Result[Void, E]`, whose `Ok` carries nothing:
`return Result.Ok()`.

```iron
func percent(text: String) -> Result[Int, String] {
    val n = text.to_int_or(-1)
    if n < 0 or n > 100 {
        return Result.Err("'{text}' is not a percentage")
    }
    return Result.Ok(n)
}

func check(text: String) -> Result[Void, String] {
    if text.len() == 0 {
        return Result.Err("nothing to check")
    }
    return Result.Ok()
}

func main() {
    println("{percent("40").is_ok()} {percent("140").is_ok()} {check("").is_err()}")
}
```

```output
true false true
```

A `Result` is not its value. Using one where the value is expected is a
type error, and the help says what to do:

<!-- doctest-expect-error: E0202 -->
```iron
func main() {
    val n: Int = "12".to_int()
    println("{n + 1}")
}
```

```text
error[E0202]: type mismatch: expected 'Int', got 'Result[Int, ParseError]'
  = help: a Result is the value or an error: `match` on it, or use value_or(default) or expect(message)
```

Nor is a `Result` dropped unnoticed. A call that returns one, written as
a statement of its own, warns (`W0620`), because its `Err` would vanish
there. Handle it, or say that it is ignored on purpose:
`val _ = IO.<!-- unreleased -->remove<!-- /unreleased --><!-- released: delete_file -->(path)`.

<!-- unreleased -->
The same warning finds the two other places where an `Err` can vanish.
One is a name that is never read: `val sent = send(order)` with no later
use of `sent`. The other is a task that returns a `Result` nobody awaits:

```iron
func handle(request: Int) -> Result[Void, String] {
    if request < 0 { return Result.Err("request {request} is not valid") }
    return Result.Ok()
}

func main() {
    spawn("lost") { return handle(-1) }           -- W0620

    -- A detached task reports its own failure.
    spawn("request") {
        match handle(-1) {
            Result.Ok(_) -> {}
            Result.Err(why) -> println("request failed: {why}")
        }
    }

    -- Or somebody awaits it.
    val task = spawn("request") { return handle(1) }
    println("{(await task).is_ok()}")
}
```

`val _ = send(order)` and `val _ = spawn("request") { ... }` drop the
result on purpose.
<!-- /unreleased -->

## `try`: passing a failure to the caller

Most functions that call something fallible cannot do anything about the
failure themselves: the function that reads a field does not know what
the program wants to do about a bad file. `try` says exactly that.
`try e`, for an `e` of type `Result[T, E]`, is the value of the `Ok`; when
`e` is an `Err`, the function returns that `Err` to its caller at once.

```iron
func field(row: String, index: Int) -> Result[String, String] {
    val fields = row.split(",")
    if index >= fields.len() {
        return Result.Err("'{row}' has no field {index + 1}")
    }
    return Result.Ok(fields[index].trim())
}

func number(row: String, index: Int) -> Result[Int, String] {
    val text = try field(row, index)
    val n = text.to_int_or(-1)
    if n < 0 {
        return Result.Err("'{text}' is not a quantity")
    }
    return Result.Ok(n)
}

func cost(row: String) -> Result[Int, String] {
    return Result.Ok(try number(row, 1) * try number(row, 2))
}

func main() {
    for row in ["ES, 2, 50", "ES, 2", "ES, two, 50"] {
        match cost(row) {
            Result.Ok(n) -> println("{n}")
            Result.Err(why) -> println(why)
        }
    }
}
```

```output
100
'ES, 2' has no field 3
'two' is not a quantity
```

The early return is an ordinary `return`: the bindings in scope are
dropped and the `defer` blocks run, so a file opened earlier in the
function is closed on the way out.

`try` returns the error *as it is*, so it may stand only where that is
possible: in a function, a method or a lambda whose own result is a
`Result` with the same error type. The value type may differ, as in
`cost` above, which tries a `Result[Int, String]` twice and returns
another. On a `Result[Void, E]`, `try` is a statement of its own:
`try check(text)`.

`try` is a prefix operator, like `-` and `not`. It takes the calls,
fields and indexes that follow it and stops at a binary operator, so
`try f() + 1` adds one to the value, and a method of the value needs
parentheses: `(try f()).len()`.

The value moves out of the `Result` that a call returned, so `try` works
for a list, a map or any other value that is never copied implicitly.
The rules for every position, and the few positions that are not
available yet, are in [section 9.1.2](language_definition.md#912-try)
of the manual.

## `match`: handling a failure

Where the program can do something about a failure, it takes the
`Result` apart with `match`. Both variants must have an arm, so the
failure cannot be forgotten, and the error is an enum of its own that a
second `match` tells apart.

```iron
func show(text: String) {
    match text.to_int() {
        Result.Ok(n) -> println("{n} lots")
        Result.Err(e) -> {
            match e {
                ParseError.Empty -> println("no quantity")
                ParseError.Invalid(at) -> println("'{text}' is not a number at character {at + 1}")
                ParseError.OutOfRange -> println("'{text}' does not fit in an Int")
            }
        }
    }
}

func main() {
    show("250")
    show("25o")
    show("")
}
```

```output
250 lots
'25o' is not a number at character 3
no quantity
```

A `match` that starts a statement, as above, is a statement. A `match`
written where a value is expected gives the value of the arm that runs
([section 4.7.1](language_definition.md#471-a-match-that-gives-a-value)):
each arm ends in its value, or leaves with `return`, `break` or
`continue`. That is the form for a failure the function replaces by
something else, and for turning an error into text:

```iron
func lots(text: String) -> Int {
    val n = match text.to_int() {
        Result.Ok(n) -> n
        Result.Err(_) -> return 0
    }
    return n / 100
}

func reason(e: ParseError) -> String {
    return match e {
        ParseError.Empty -> "empty"
        ParseError.Invalid(at) -> "bad character {at + 1}"
        ParseError.OutOfRange -> "too large"
    }
}

func main() {
    println("{lots("250")} {lots("x")}")
    val label = match "12a".to_int() {
        Result.Ok(n) -> "{n}"
        Result.Err(e) -> "not a number: {reason(e)}"
    }
    println(label)
}
```

```output
2 0
not a number: bad character 3
```

The value of an arm is stored as an assignment stores it. A string or a
number is copied; a list, a map or an interface value is never copied
implicitly, so an arm that gives one writes `.copy()`. When the copy is
not wanted, keep the statement form and use the value inside the `Ok`
arm, which lends it, or use `try`, which moves it.

## Handling some errors and passing the rest

Often a function can deal with one failure and not with the others. The
`Err` arm is where it decides: it gives a value for the case it handles
and returns the error for the rest.

```iron
import io

-- The saved notes, or none when nothing was saved yet. Any other failure
-- (a directory, no permission) is the caller's to report.
func saved_notes(path: String) -> Result[String, IOError] {
    return match IO.read_file(path) {
        Result.Ok(text) -> Result.Ok(text)
        Result.Err(e) -> match e {
            IOError.NotFound(_) -> Result.Ok("")
            else -> Result.Err(e)
        }
    }
}

func main() {
    match saved_notes("no_such_notes.txt") {
        Result.Ok(text) -> println("{text.len()} characters of notes")
        Result.Err(_) -> println("the notes cannot be read")
    }
    match saved_notes(".") {
        Result.Ok(text) -> println("{text.len()} characters of notes")
        Result.Err(_) -> println("the notes cannot be read")
    }
}
```

```output
0 characters of notes
the notes cannot be read
```

The same shape passes an error up *changed*: the `Err` arm returns the
caller's error, built from the one received. This is what to write where
`try` does not apply because the two error types differ (the section on a
module's own error enum shows it).

## A fallback

When any failure means "use this instead", ask for the fallback by name.
It shows where the program reads, and nothing fails silently somewhere
else.

| Written | Gives |
|---|---|
| `r.value_or(default)` | the value of the `Ok`, or `default` |
| `text.to_int_or(0)`, `text.to_float_or(0.0)` | the number, or the fallback when the text is not one |
| `n.to_int32_or(0)`, `n.to_uint8_or(255)` | the integer in the narrower type, or the fallback when it does not fit |
| `r.expect("message")` | the value; on an `Err` the program stops with the message |
| `r.is_ok()`, `r.is_err()` | which of the two it is, for a condition |

```iron
func main() {
    val retries = "3".to_int().value_or(1)
    val width = "wide".to_int_or(80)
    val known = "64".to_int().expect("64 is a number")
    println("{retries} {width} {known}")
}
```

```output
3 80 64
```

`expect` is for a failure that would mean the program itself is wrong: a
constant that must parse, a file the program wrote a line earlier. For
anything that comes from outside the program, decide with `match` or
pass it up with `try`. `value_or` and `expect` give a copy of the value, so
they are not available for a list, a map or another value that is never
copied implicitly: use `match` or `try` there.

That limit is for a `Result` kept in a binding, which goes on owning its
value. On the call itself nothing is copied: the value moves out of the
call's `Result`, whatever its type, so `IO.read_lines(path).expect("the
file is read")` gives the list and `FileHandle.open(path,
mode).expect("the log opens")` the open file. A `match` that gives a value
does the same for the value of the `Ok` arm, with the `Err` arm free to
return an error of the function's own type:

```iron
import io

enum AppError {
    Config(IOError),
}

func first_line(path: String) -> Result[String, AppError] {
    val lines = match IO.read_lines(path) {
        Result.Ok(all) -> all
        Result.Err(e) -> return Result.Err(AppError.Config(e))
    }
    if lines.len() == 0 {
        return Result.Ok("")
    }
    return Result.Ok(lines[0])
}

func main() {
    println("{first_line("/nonexistent/iron.conf").is_err()}")
}
```

```output
true
```

## A number that may not fit

`Int32(x)` converts an `Int` the program knows to fit; for a value that
does not fit, the manual does not say what the result is, and the compiler
warns (`W0601`) where nothing shows that it does. When the value comes from
outside (a quantity, a count, a length handed to a 32-bit field of a wire
format or of a C structure), convert it with a checked conversion. Every
integer type has `to_int32()`, `to_uint8()` and the same for each of the
other integer types, which return a `Result` whose error is a
`RangeError` (`TooSmall` or `TooLarge`), and `to_int32_or(default)` and
its like for a fallback:

| Written | Gives |
|---|---|
| `try n.to_int32()` | the `Int32`, or the `RangeError` goes to the caller |
| `n.to_int32().expect("the quantity fits")` | the `Int32`; the program stops with the message when it does not fit |
| `n.to_int32_or(0)` | the `Int32`, or the fallback |
| `match n.to_int32() { ... }` | both cases, with `RangeError.TooSmall` and `RangeError.TooLarge` told apart |

```iron
enum OrderError {
    Quantity(Int),
    Price(Int),
}

-- What goes on the wire: two 32-bit fields.
object WireOrder {
    val quantity: Int32
    val price_cents: Int32
}

-- A quantity that wrapped would be another order, so each field says when
-- it cannot hold its value.
func encode(quantity: Int, price_cents: Int) -> Result[WireOrder, OrderError] {
    match quantity.to_int32() {
        Result.Err(_) -> return Result.Err(OrderError.Quantity(quantity))
        Result.Ok(q) -> {
            match price_cents.to_int32() {
                Result.Err(_) -> return Result.Err(OrderError.Price(price_cents))
                Result.Ok(p) -> return Result.Ok(WireOrder(q, p))
            }
        }
    }
}

func main() {
    match encode(100, 2550) {
        Result.Ok(order) -> println("quantity {order.quantity} at {order.price_cents}")
        Result.Err(_) -> println("not sent")
    }
    match encode(5000000000, 2550) {
        Result.Ok(_) -> println("sent")
        Result.Err(e) -> {
            match e {
                OrderError.Quantity(n) -> println("the quantity {n} does not fit the order format")
                OrderError.Price(n) -> println("the price {n} does not fit the order format")
            }
        }
    }
    -- A colour channel: a fallback is what the program means.
    val level = 300
    println("{level.to_uint8_or(255)}")
}
```

```output
quantity 100 at 2550
the quantity 5000000000 does not fit the order format
255
```

Use `expect` only where a value that does not fit would be a bug in the
program (a coordinate the layout computed), and `to_..._or` only where the
fallback is a correct answer (a colour that saturates). For a quantity or
a price, return the error.

## A module's own error enum

A module declares one enum for everything that can go wrong in it, with a
variant for each failure a caller would tell apart, and in the variant
what is known at the point of failure: the path, the line, the text, the
error received from below. A `String` as the error type is enough for a
small program; an enum is what lets a caller `match` on the cause instead
of reading a message.

```iron
enum SettingError {
    -- The name is not one the program knows.
    Unknown(String),
    -- The value is not a number (name, the text, why).
    BadNumber(String, String, ParseError),
    -- The number is outside what the setting accepts (name, least, most).
    OutOfRange(String, Int, Int),
}

func port(text: String) -> Result[Int, SettingError] {
    match text.to_int() {
        Result.Ok(n) -> {
            if n < 1 or n > 65535 {
                return Result.Err(SettingError.OutOfRange("port", 1, 65535))
            }
            return Result.Ok(n)
        }
        Result.Err(why) -> return Result.Err(SettingError.BadNumber("port", text, why))
    }
}

func main() {
    match port("99999") {
        Result.Ok(n) -> println("port {n}")
        Result.Err(e) -> {
            match e {
                SettingError.Unknown(name) -> println("unknown setting '{name}'")
                SettingError.BadNumber(name, text, _) -> println("{name}: '{text}' is not a number")
                SettingError.OutOfRange(name, least, most) -> println("{name} must be between {least} and {most}")
            }
        }
    }
}
```

```output
port must be between 1 and 65535
```

The library's own errors are such enums: `ParseError` for a number,
`IOError` for a file, `NetError` for a socket. A module that calls the
library keeps the library's error inside its own, as `BadNumber` keeps the
`ParseError`, so that nothing known about the failure is lost on the way
up.

`port` receives a `ParseError` and returns a `SettingError`. That is a
conversion, and a conversion is always written out, in the `Err` arm of a
`match`. With a `match` that gives a value the rest of the function stays
flat:

```iron
enum SettingError {
    BadNumber(String, String, ParseError),
    OutOfRange(String, Int, Int),
}

func port(text: String) -> Result[Int, SettingError] {
    val n = match text.to_int() {
        Result.Ok(n) -> n
        Result.Err(why) -> return Result.Err(SettingError.BadNumber("port", text, why))
    }
    if n < 1 or n > 65535 {
        return Result.Err(SettingError.OutOfRange("port", 1, 65535))
    }
    return Result.Ok(n)
}

func main() {
    println("{port("8080").value_or(0)} {port("http").is_err()}")
}
```

```output
8080 true
```

`try` on it is rejected, and the diagnostic names both types:

<!-- doctest-expect-error: E0343 -->
```iron
enum SettingError {
    BadNumber(String, String, ParseError),
}

func port(text: String) -> Result[Int, SettingError] {
    val n = try text.to_int()
    return Result.Ok(n)
}

func main() {
    println("{port("8080").is_ok()}")
}
```

```text
error[E0343]: 'try' on a 'Result[Int, ParseError]' in 'port', which returns 'Result[Int, SettingError]': the error types 'ParseError' and 'SettingError' differ
  = help: 'try' returns the Err as it is; `match` on the Result and return `Result.Err(...)` with a 'SettingError' built from the 'ParseError'
```

## What does not exist, and what to write instead

| Not in Iron | Write |
|---|---|
| Exceptions, `throw`, `catch`, `finally` | a `Result` as the function's result; `match` where the failure is handled; `defer` for what must run on every way out |
| `unwrap()` | `expect("why this cannot fail")`, which says why; or `match` |
| A `?` operator | `try`, in front of the expression |
| `try` on an optional | test it: `if x == null { return ... }`. A missing value is not an error, so there is no error to pass up (`E0341`) |
| `try` in `main`, or in a function that does not return a `Result` | `match` on the `Result` there, or `expect(message)`; or give the function a `Result` type (`E0342`) |
| `try` in a `spawn` body or a `parallel for` | the task returns the `Result`, and the function that awaits it writes `try await handle` |
| Conversion between error types by `try`, `map_err` | the `Err` arm of a `match` builds the caller's error (`E0343`) |
| `if` as a value | a `match` that gives a value, or a `var` assigned in each branch |
| A function that never returns, as the value of an arm | the arm leaves with `return`, `break` or `continue` |

An optional is tested, not tried:

<!-- doctest-expect-error: E0341 -->
```iron
import os

func home() -> Result[String, String] {
    val dir = try OS.env("HOME")
    return Result.Ok(dir)
}

func main() {
    println("{home().is_ok()}")
}
```

```text
error[E0341]: 'try' takes a Result, and this is an optional 'String?'
  = help: a missing value is not an error: test it with `if x != null { ... }`, or return early with `if x == null { return ... }`
```

And `main` has no caller to hand an error to:

<!-- doctest-expect-error: E0342 -->
```iron
func main() {
    val n = try "12".to_int()
    println("{n}")
}
```

```text
error[E0342]: 'try' in main: main has no caller to return the error to
  = help: handle the failure here with `match`, or stop the program with `.expect("message")`
```

## Where to handle errors: at the edge

A program reads best when its inner functions only report, and one place
at the edge decides. The functions that parse, validate and load return a
`Result` and pass failures up with `try`; each adds what it alone knows
(the line number, the field name) when it builds its error. `main`, or
the function that owns the user's request, has the one `match` that
turns the error into a message, an exit status, a retry or a default.
Nothing in between prints, exits or substitutes a value.

The program below reads a file of orders, one `symbol, quantity, price`
row per line, and prints their total value. Everything that can be wrong
with the file is a different error, reported with its line.

<!-- unreleased -->
```iron
import io

object Order {
    val symbol: String
    val quantity: Int
    val price: Float
}

enum OrderError {
    -- The file could not be read: why, as the io module reports it.
    Unreadable(IOError),
    -- A row that does not have three fields (line number, fields found).
    WrongFieldCount(Int, Int),
    -- A field that is not a number (line number, field name, its text, why).
    BadNumber(Int, String, String, ParseError),
    -- A number the desk does not accept (line number, what is required).
    Refused(Int, String),
}

-- A ParseError becomes an OrderError here: the Err arm adds the line and
-- the field, which only this function knows.
func quantity(line: Int, text: String) -> Result[Int, OrderError] {
    val n = match text.to_int() {
        Result.Ok(n) -> n
        Result.Err(why) -> return Result.Err(OrderError.BadNumber(line, "quantity", text, why))
    }
    if n <= 0 { return Result.Err(OrderError.Refused(line, "a quantity above 0")) }
    return Result.Ok(n)
}

func price(line: Int, text: String) -> Result[Float, OrderError] {
    val p = match text.to_float() {
        Result.Ok(p) -> p
        Result.Err(why) -> return Result.Err(OrderError.BadNumber(line, "price", text, why))
    }
    if p <= 0.0 { return Result.Err(OrderError.Refused(line, "a price above 0")) }
    return Result.Ok(p)
}

-- The errors of quantity and price are already OrderErrors: try.
func parse_row(line: Int, row: String) -> Result[Order, OrderError] {
    val fields = row.split(",")
    if fields.len() != 3 {
        return Result.Err(OrderError.WrongFieldCount(line, fields.len()))
    }
    val q = try quantity(line, fields[1].trim())
    val p = try price(line, fields[2].trim())
    return Result.Ok(Order(fields[0].trim(), q, p))
}

-- The rows are a list, which is not copied: the Ok arm lends it and the
-- loop runs inside the arm.
func load(path: String) -> Result[[Order], OrderError] {
    var orders: [Order] = []
    match IO.read_lines(path) {
        Result.Err(why) -> return Result.Err(OrderError.Unreadable(why))
        Result.Ok(rows) -> {
            var line = 0
            for row in rows {
                line += 1
                if row.trim().len() == 0 { continue }
                orders.push(try parse_row(line, row))
            }
        }
    }
    return Result.Ok(orders.take())
}

func total(path: String) -> Result[Float, OrderError] {
    var sum = 0.0
    for o in try load(path) {
        sum += Float(o.quantity) * o.price
    }
    return Result.Ok(sum)
}

func why_not(e: ParseError) -> String {
    return match e {
        ParseError.Empty -> "is empty"
        ParseError.Invalid(at) -> "is not a number at character {at + 1}"
        ParseError.OutOfRange -> "is out of range"
    }
}

func describe(e: OrderError) -> String {
    return match e {
        OrderError.Unreadable(why) -> match why {
            IOError.NotFound(path) -> "{path}: no such file"
            IOError.PermissionDenied(path) -> "{path}: permission denied"
            else -> "the file cannot be read"
        }
        OrderError.WrongFieldCount(line, found) -> "line {line}: 3 fields expected, {found} found"
        OrderError.BadNumber(line, name, text, why) -> "line {line}: {name} '{text}' {why_not(why)}"
        OrderError.Refused(line, required) -> "line {line}: needs {required}"
    }
}

-- The edge: the one place that decides what a failure means to the user.
func report(path: String) {
    match total(path) {
        Result.Ok(sum) -> println("total {sum}")
        Result.Err(e) -> println("orders rejected: {describe(e)}")
    }
}

func main() {
    val path = "orders_example.csv"
    val files = [
        "ES, 2, 5000.25\nNQ, 1, 17500.5\n",
        "ES, 2, 5000.25\nNQ, 1\n",
        "ES, 2, 5000.25\nNQ, 1o, 17500.5\n",
        "ES, 0, 5000.25\n",
        "ES, 2, \n",
    ]
    for content in files {
        IO.write_file(path, content).expect("the example writes its own file")
        report(path)
    }
    IO.remove(path).expect("the example deletes its own file")
    report("no_such_orders.csv")
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

object Order {
    val symbol: String
    val quantity: Int
    val price: Float
}

enum OrderError {
    -- The file could not be read: why, as the io module reports it.
    Unreadable(IOError),
    -- A row that does not have three fields (line number, fields found).
    WrongFieldCount(Int, Int),
    -- A field that is not a number (line number, field name, its text, why).
    BadNumber(Int, String, String, ParseError),
    -- A number the desk does not accept (line number, what is required).
    Refused(Int, String),
}

-- A ParseError becomes an OrderError here: the Err arm adds the line and
-- the field, which only this function knows.
func quantity(line: Int, text: String) -> Result[Int, OrderError] {
    val n = match text.to_int() {
        Result.Ok(n) -> n
        Result.Err(why) -> return Result.Err(OrderError.BadNumber(line, "quantity", text, why))
    }
    if n <= 0 { return Result.Err(OrderError.Refused(line, "a quantity above 0")) }
    return Result.Ok(n)
}

func price(line: Int, text: String) -> Result[Float, OrderError] {
    val p = match text.to_float() {
        Result.Ok(p) -> p
        Result.Err(why) -> return Result.Err(OrderError.BadNumber(line, "price", text, why))
    }
    if p <= 0.0 { return Result.Err(OrderError.Refused(line, "a price above 0")) }
    return Result.Ok(p)
}

-- The errors of quantity and price are already OrderErrors: try.
func parse_row(line: Int, row: String) -> Result[Order, OrderError] {
    val fields = row.split(",")
    if fields.len() != 3 {
        return Result.Err(OrderError.WrongFieldCount(line, fields.len()))
    }
    val q = try quantity(line, fields[1].trim())
    val p = try price(line, fields[2].trim())
    return Result.Ok(Order(fields[0].trim(), q, p))
}

-- The rows are a list, which is not copied: the Ok arm lends it and the
-- loop runs inside the arm.
func load(path: String) -> Result[[Order], OrderError] {
    var orders: [Order] = []
    match IO.read_lines(path) {
        Result.Err(why) -> return Result.Err(OrderError.Unreadable(why))
        Result.Ok(rows) -> {
            var line = 0
            for row in rows {
                line += 1
                if row.trim().len() == 0 { continue }
                orders.push(try parse_row(line, row))
            }
        }
    }
    return Result.Ok(orders.take())
}

func total(path: String) -> Result[Float, OrderError] {
    var sum = 0.0
    for o in try load(path) {
        sum += Float(o.quantity) * o.price
    }
    return Result.Ok(sum)
}

func why_not(e: ParseError) -> String {
    return match e {
        ParseError.Empty -> "is empty"
        ParseError.Invalid(at) -> "is not a number at character {at + 1}"
        ParseError.OutOfRange -> "is out of range"
    }
}

func describe(e: OrderError) -> String {
    return match e {
        OrderError.Unreadable(why) -> match why {
            IOError.NotFound(path) -> "{path}: no such file"
            IOError.PermissionDenied(path) -> "{path}: permission denied"
            else -> "the file cannot be read"
        }
        OrderError.WrongFieldCount(line, found) -> "line {line}: 3 fields expected, {found} found"
        OrderError.BadNumber(line, name, text, why) -> "line {line}: {name} '{text}' {why_not(why)}"
        OrderError.Refused(line, required) -> "line {line}: needs {required}"
    }
}

-- The edge: the one place that decides what a failure means to the user.
func report(path: String) {
    match total(path) {
        Result.Ok(sum) -> println("total {sum}")
        Result.Err(e) -> println("orders rejected: {describe(e)}")
    }
}

func main() {
    val path = "orders_example.csv"
    val files = [
        "ES, 2, 5000.25\nNQ, 1, 17500.5\n",
        "ES, 2, 5000.25\nNQ, 1\n",
        "ES, 2, 5000.25\nNQ, 1o, 17500.5\n",
        "ES, 0, 5000.25\n",
        "ES, 2, \n",
    ]
    for content in files {
        IO.write_file(path, content).expect("the example writes its own file")
        report(path)
    }
    IO.delete_file(path).expect("the example deletes its own file")
    report("no_such_orders.csv")
}
```
-->

```output
total 27501
orders rejected: line 2: 3 fields expected, 2 found
orders rejected: line 2: quantity '1o' is not a number at character 2
orders rejected: line 1: needs a quantity above 0
orders rejected: line 1: price '' is empty
orders rejected: no_such_orders.csv: no such file
```

Reading it from the top: `quantity` and `price` convert, so they
`match`; `parse_row`, `load` and `total` only pass on, so they `try`;
`describe` turns an error into text with a `match` that gives a value;
and `report` is the only function that prints. The two `expect` calls
are on operations whose failure would mean the example itself is broken.

`examples/config_loader` and `examples/backtester` in the repository are
longer programs written the same way.
