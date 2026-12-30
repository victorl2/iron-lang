# Failure

<!-- doctest-flags: --borrow-check=on -->

How a function says that it did not work, and what the caller writes. There are no exceptions, no `catch` and no error value beside a result.

## Three kinds

| What happened | The function gives | The caller writes |
|---|---|---|
| Nothing is there, and that is ordinary | `T?` | `if x != null { ... }` |
| It failed, for a reason that matters | `Result[T, E]` | `try`, or `match` |
| The program is wrong (index out of range, division by zero, `assert`) | nothing: the program stops with a message | fixes the program |

No function reports failure as `0`, `""` or `-1`.

## `T?`

- Inside `if x != null { ... }`, and after `if x == null { return }`, `x` is a `T`. In `x != null and x > 0` the right side knows it too.
- There is no `x!`, no `x?.f` and no `??`. Use `if`, or a `var` with the fallback.
- A check of a field ends at the next call. Bind the field first: `val note = self.note`, then test `note`.

```iron
object User {
    val name: String
    val email: String?
}

func domain(u: User) -> String {
    val email = u.email
    if email == null { return "none" }
    val at = email.index_of("@")
    if at == null { return "invalid" }
    return email.substring(at + 1, email.len())
}

func main() {
    println("{domain(User("Ana", "ana@iron.dev"))} {domain(User("Bo", null))}")
}
```

```output
iron.dev none
```

## `Result[T, E]`

- It is declared for every program: `Result.Ok(value)` and `Result.Err(error)`. Do not declare your own `Result`.
- Make `E` one enum per module, with a variant for each failure a caller would tell apart, and in it what is known: the line, the path, the text.
- A function that only succeeds or fails returns `Result[Void, E]` and ends with `return Result.Ok()`; its arm in a `match` is `Result.Ok(_) -> ...`.

## `try` passes the error up

- `try e` is the value of an `Ok`. On an `Err` the function returns that `Err` at once; `defer` blocks run.
- It is a prefix: `try f(x)`, `try f() + 1`, `(try f()).len()`. There is no `?` after the call.
- The function must return a `Result` with the same error type. `main` does not, so it uses `match`.

## `match` decides

- Both variants need an arm. A pattern does not nest: bind the error, then `match` it inside.
- A `match` that gives a value converts one error into another: the `Ok` arm gives the value, the `Err` arm returns.

```iron
enum ConfigError {
    Missing(String),
    BadNumber(String, ParseError),
    TooSmall(String, Int),
}

func field(text: String, name: String) -> Result[String, ConfigError] {
    for line in text.split("\n") {
        val parts = line.split("=")
        if parts.len() == 2 and parts[0].trim() == name {
            return Result.Ok(parts[1].trim())
        }
    }
    return Result.Err(ConfigError.Missing(name))
}

func number(text: String, name: String) -> Result[Int, ConfigError] {
    val raw = try field(text, name)
    val n = match raw.to_int() {
        Result.Ok(n) -> n
        Result.Err(why) -> return Result.Err(ConfigError.BadNumber(name, why))
    }
    if n < 1 { return Result.Err(ConfigError.TooSmall(name, n)) }
    return Result.Ok(n)
}

func describe(e: ConfigError) -> String {
    return match e {
        ConfigError.Missing(name) -> "{name} is missing"
        ConfigError.BadNumber(name, _) -> "{name} is not a number"
        ConfigError.TooSmall(name, n) -> "{name} is {n}, below 1"
    }
}

func main() {
    val text = "width = 80\nheight = tall\nscale = 0"
    for name in ["width", "height", "scale", "depth"] {
        match number(text, name) {
            Result.Ok(n) -> println("{name}: {n}")
            Result.Err(e) -> println(describe(e))
        }
    }
}
```

```output
width: 80
height is not a number
scale is 0, below 1
depth is missing
```

## A fallback, by name

- `text.to_int_or(0)`, `text.to_float_or(0.0)`, `r.value_or(d)`, `m.get_or(k, d)`.
- `r.expect("why this cannot fail")` stops the program on an `Err`. Use it only where a failure would be a bug.
- `r.is_ok()` and `r.is_err()` are the only other methods. There is no `unwrap`, `map` or `map_err`.
- To ignore a `Result` on purpose, write `val _ = f()`. A call on a line of its own that drops one warns (`W0620`).

<!-- unreleased -->
```iron
import io

func main() {
    IO.write_file("/tmp/iron_card.txt", "one\ntwo\n").expect("/tmp can be written")
    val lines = IO.read_lines("/tmp/iron_card.txt").expect("it was written above")
    val _ = IO.remove("/tmp/iron_card.txt")
    println("{lines.len()} {"x".to_int_or(-1)} {IO.read_file("/none").value_or("no file")}")
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import io

func main() {
    IO.write_file("/tmp/iron_card.txt", "one\ntwo\n").expect("/tmp can be written")
    val lines = IO.read_lines("/tmp/iron_card.txt").expect("it was written above")
    val _ = IO.delete_file("/tmp/iron_card.txt")
    println("{lines.len()} {"x".to_int_or(-1)} {IO.read_file("/none").value_or("no file")}")
}
```
-->

```output
2 -1 no file
```

## A `Result` that holds a list

- On the call itself the value moves out, whatever its type: `try load()`, `load().expect("...")`, or a `match` that gives a value.
- In an arm of a statement `match` the value is lent: read it there, or write `.copy()` to keep it.

## A broken invariant

`assert(cond, "message")` stops the program. It is for what the caller could have ruled out. A stop cannot be caught, and `defer` blocks do not run.

<!-- doctest-expect-stop: index out of bounds -->
```iron
func main() {
    val xs = [1, 2]
    val i = xs.len()
    println("{xs[i]}")
}
```

## The three most common mistakes

`try` where the error types differ: convert with `match`, as `number` does above.

<!-- doctest-expect-error: E0343 -->
```iron
enum AppError { Bad(ParseError) }

func load(text: String) -> Result[Int, AppError] {
    return Result.Ok(try text.to_int())
}

func main() { println("{load("1").is_ok()}") }
```

`try` in `main`: use `match` or `expect`.

<!-- doctest-expect-error: E0342 -->
```iron
func main() {
    val port = try "8080".to_int()
    println("{port}")
}
```

An optional used without a test: compare it with `null` first.

<!-- doctest-expect-error: E0204 -->
```iron
object User { val name: String }

func find(id: Int) -> User? {
    if id == 1 { return User("Ana") }
    return null
}

func main() {
    val u = find(1)
    println(u.name)
}
```

## More

[Handling failure](../handling-failure.md) teaches this with a complete program. In the [manual](../language_definition.md): 2.2 for optionals, 9.1.1 for `Result`, 9.1.2 for `try`.
