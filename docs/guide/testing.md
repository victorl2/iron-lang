# Testing

<!-- doctest-flags: --borrow-check=on -->

Tests are blocks beside the code. `iron test` runs them all, each in its own process.

## A test

- `test "name" { ... }` at the top level of a file. Other builds leave it out.
- `assert(cond)`, `assert(cond, "message")`, `assert_eq(actual, expected)`, `assert_ne(a, b)`. A failure prints the line, and `assert_eq` both values.
- A test in a file of `src/` can call the private functions of that file. A file in `tests/` sees what is `pub`.

<!-- doctest-test -->
```iron
func median(xs: [Int]) -> Int? {
    if xs.len() == 0 { return null }
    var sorted = xs.copy()
    sorted.sort()
    return sorted[sorted.len() / 2]
}

test "median of an odd count" {
    val m = median([9, 1, 5])
    assert(m != null and m == 5)
}

test "median of nothing" {
    assert(median([]) == null)
}
```

## Running

| Command | Does |
|---|---|
| `iron test` | the whole package |
| `iron test median` | the tests with `median` in the name |
| `ironc test file.iron` | one file |

- The status is 1 when a test fails. The others still run.
- `main` is not run, and a file with only tests needs none. A file `tests/test_x.iron` with its own `func main()` is a program of its own: it passes when it ends with status 0.
- Tests run at the same time: give each its own temporary file.

## Comparing

- `assert_eq` takes values that have `==` and print: numbers, `Bool`, strings, enums. Test an optional for `null` first: `assert(m != null and m == 5)`. For an object, compare its fields. For a list, compare its text or loop.
- Floats: `assert(Math.abs(a - b) < 0.000001)`, or compare `a.to_fixed(6)`.

<!-- doctest-test -->
```iron
object Point {
    val x: Int
    val y: Int
}

func move(p: Point, by: Int) -> Point { return Point(p.x + by, p.y + by) }

func text(xs: [Int]) -> String {
    return ",".join(xs.map(func(x) -> String { return "{x}" }))
}

test "an object by its fields" {
    val p = move(Point(1, 2), 10)
    assert_eq(p.x, 11)
    assert_eq(p.y, 12)
}

test "a list by its text" {
    assert_eq(text([1, 2].map(func(x) -> Int { return x * 3 })), "3,6")
}
```

## Failures and errors

- `f().expect("why")` fails the test on an `Err` and gives the value otherwise.
- For an error that is expected, `match` on it, with `assert(false, "...")` in the arm that must not run.
- `try` does not work in a test: it returns nothing.
- A stop (an index out of range) cannot be caught, so a test cannot expect one. Return a `Result` where you want to test it.

<!-- doctest-test -->
```iron
enum AgeError { NotANumber, Negative(Int) }

func age(text: String) -> Result[Int, AgeError] {
    val n = match text.to_int() {
        Result.Ok(n) -> n
        Result.Err(_) -> return Result.Err(AgeError.NotANumber)
    }
    if n < 0 { return Result.Err(AgeError.Negative(n)) }
    return Result.Ok(n)
}

test "a good age" {
    assert_eq(age("31").expect("31 is an age"), 31)
}

test "a negative age says which" {
    match age("-2") {
        Result.Ok(_) -> assert(false, "accepted -2")
        Result.Err(e) -> {
            match e {
                AgeError.Negative(n) -> assert_eq(n, -2)
                else -> assert(false, "the wrong error")
            }
        }
    }
}
```

## The three most common mistakes

Comparing objects with `==`: compare fields.

<!-- doctest-expect-error: E0202 -->
```iron
object Point { val x: Int }

func main() { assert_eq(Point(1), Point(1)) }
```

`try` in a test: use `expect`.

<!-- doctest-expect-error: E0342 -->
```iron
test "a number" {
    assert_eq(try "12".to_int(), 12)
}

func main() {}
```

A `Result` compared with its value: `assert_eq("12".to_int().expect("a number"), 12)`.

<!-- doctest-expect-error: E0202 -->
```iron
func main() { assert_eq("12".to_int(), 12) }
```

## More

In the [manual](../language_definition.md): 10.2.1 for test blocks, 9.1 for the assertions.
