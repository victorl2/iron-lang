# Strings and bytes

<!-- doctest-flags: --borrow-check=on -->

Text, numbers in text, and binary data. A `String` never changes, is cheap to copy, and also holds bytes that are not text.

## Building text

- `"{expression}"` inserts a value: numbers, `Bool`, strings, enums without payload, objects with `to_string()`. A literal brace is `\{`.
- `a + b` joins; `s += t` adds to a `var`. `"""` starts a text over several lines.
- A float prints as the shortest text that reads back: `3.0` prints `3`. For columns: `x.to_fixed(2)`, `s.pad_left(8, " ")`, `s.pad_right(8, " ")`.
- For a long text built piece by piece, use a `StringBuilder`.

```iron
func main() {
    val price = 12.5
    println("[{price}] [{price.to_fixed(2).pad_left(8, " ")}] [{"ab".pad_right(4, ".")}]")
    var b = StringBuilder.new()
    for i in range(3) {
        b.push_int(i)
        b.push_str(";")
    }
    println(b.finish())
}
```

```output
[12.5] [   12.50] [ab..]
0;1;2;
```

## Reading text

- `len()` counts characters, `byte_len()` bytes. `s[i]` is a one-character `String` (there is no `Char`), `s[a..b]` a part, `for c in s` visits the characters.
- `contains`, `starts_with`, `ends_with`, `trim`, `upper`, `lower`, `replace(old, new)`, `repeat(n)`, `split(sep)`, `count(sub)`.
- `index_of(sub)` is an `Int?`: `null` when it does not occur, never `-1`.
- Join with the separator first: `", ".join(parts)`.
- An index outside the string stops the program.

```iron
func title(word: String) -> String {
    if word.len() == 0 { return word }
    return word[0].upper() + word[1..]
}

func main() {
    var out: [String] = []
    for w in "  the iron guide ".trim().split(" ") { out.push(title(w)) }
    println(" ".join(out))
    val line = "key: value"
    val at = line.index_of(":")
    if at != null { println("[{line[0..at]}] [{line[at + 1..].trim()}]") }
}
```

```output
The Iron Guide
[key] [value]
```

## Numbers in text

- `s.to_int()` is a `Result[Int, ParseError]`, `s.to_float()` a `Result[Float, ParseError]`. `s.to_int_or(0)` and `s.to_float_or(0.0)` take a fallback.
- `ParseError` is `Empty`, `Invalid(position)` or `OutOfRange`. Spaces around the number are accepted, nothing else is.
- A float read from outside may be `inf` or `NaN`: test `x.is_finite()`.

```iron
func main() {
    match "12x".to_int() {
        Result.Ok(n) -> println("{n}")
        Result.Err(e) -> {
            match e {
                ParseError.Invalid(at) -> println("bad character {at}")
                else -> println("empty or too large")
            }
        }
    }
    println("{" 42 ".to_int_or(0) + 1} {"2.50".to_float_or(0.0)}")
}
```

```output
bad character 2
43 2.5
```

## Characters by class

There is no `is_digit` or `is_alpha`. Compare strings, which are ordered by character: `c >= "0" and c <= "9"`. In a scanner, work on bytes: `s.byte_at(i)` is an `Int`, and `s.byte_at_or(i, -1)` answers past the end.

```iron
func is_digit(b: Int) -> Bool { return b >= 48 and b <= 57 }

func numbers(s: String) -> [Int] {
    var out: [Int] = []
    var i = 0
    while i < s.byte_len() {
        if not is_digit(s.byte_at(i)) {
            i += 1
            continue
        }
        val start = i
        while is_digit(s.byte_at_or(i, -1)) { i += 1 }
        out.push(s.byte_slice(start, i).to_int_or(0))
    }
    return out
}

func main() {
    println("{numbers("a12 b7, 300").sum()}")
}
```

```output
319
```

## Bytes

- A file, a socket and a digest give binary data as a `String`. Use `byte_len`, `byte_at` and `byte_slice(a, b)` on it, never `len` and `s[a..b]`, which count characters.
- `String.from_byte(b)` is one byte; `"\xFF"` writes one in a literal.
- `s.bytes()` is a view of the bytes, for a loop or a call; it cannot be kept. `String.from_utf8(view)` is a `String?`.
- `import encoding`: `Hex.encode(s)`, `Base64.encode(s)`.

```iron
import encoding

func checksum(data: String) -> Int {
    var sum = 0
    for b in data.bytes() { sum = (sum + Int(b)) % 65536 }
    return sum
}

func main() {
    val data = "\xFF\x01" + String.from_byte(65)
    println("{data.byte_len()} {data.byte_at(0)} {checksum(data)} {Hex.encode(data)}")
}
```

```output
3 255 321 ff0141
```

## JSON

`import json`: `Json.parse(text)` is a `Result[Json, JsonError]`.

- A key: `doc.get_int("id")`, `get_float`, `get_string`, `get_bool` give `T?`; `doc.find("items")` gives a `Json?`. `get_float` takes a whole number too.
- An array: `for x in doc.items()`, `doc.len()`, `doc.at(i)` (a `Json?`). An element as a value: `x.as_int()`, `as_float`, `as_string`, `as_bool`, each a `T?`.
- `Json.obj()`, `set` and `push` build a document.

In Iron source, `{` in a string is written `\{`. See the [JSON guide](../json.md).

```iron
import json

func main() {
    val doc = Json.parse("\{\"id\": 7, \"name\": \"fig\"}").expect("the text above is JSON")
    val id = doc.get_int("id")
    if id != null { println("{id + 1}") }
}
```

```output
8
```

## The three most common mistakes

Treating a parsed number as a number: `to_int()` is a `Result`.

<!-- doctest-expect-error: E0202 -->
```iron
func main() {
    val n: Int = "12".to_int()
    println("{n}")
}
```

Comparing `index_of` with `-1`: it is an `Int?`, compare it with `null`.

<!-- doctest-expect-error: E0204 -->
```iron
func main() {
    if "a=b".index_of("=") == -1 { println("none") }
}
```

A method of another language: the compiler names what the type has.

<!-- doctest-expect-error: E0220 -->
```iron
func main() {
    println("abc".to_upper())
}
```

## More

In the [manual](../language_definition.md): 1.4 for literals and escapes, 3.3 for interpolation, 9.2 for every method, 9.3.1 for `StringBuilder`, 2.3.1 for views.
