# JSON

`import json` gives Iron a JSON value type, a strict parser, a serializer
and a streaming writer. The public API lives in `src/stdlib/json.iron`.
The kernels in `src/stdlib/kernels/json.iron` handle byte classification,
UTF-8 sequence widths, escape decoding and binary64 conversion. The eager
reader and tape scanner use the same Iron kernel to decode backslash escapes
and combine UTF-16 surrogate pairs. The compact and streaming writers also
share an Iron routine to quote strings.
It writes whole characters and escapes into a bounded buffer and returns
the first unread byte when the native builder needs to allocate more space.
The diagnostic tape scanner also uses Iron kernels to check container grammar,
classify numeric tokens and locate errors. Its native driver owns the opener
stack and tape, converts the classified numbers and formats diagnostics.
Eager record readers share Iron kernels for finding unescaped closing quotes,
skipping values in a validated example and consuming member separators.
The compact writer walks the mutable tree in Iron. Native helpers borrow its
live lists, reserve output space and write consecutive scalars or records in
batches. Every example below is compiled and run by `scripts/test_doc_examples.sh`.

<!-- doctest-imports: json -->

<!-- unreleased -->
```iron
import json

func main() {
    match Json.parse("""\{"user": \{"id": 42, "name": "Ann"}, "tags": ["a", "b"]}""") {
        Result.Err(e) -> println("bad JSON: {Json.describe(e)}")
        Result.Ok(doc) -> {
            val user = doc.get("user")
            if user != null {
                println("{user.get_string("name")} {user.get_int("id")}")
            }
            val tags = doc.get("tags")
            if tags != null {
                tags.push(Json.str("c"))
            }
            doc.set("ok", Json.bool(true))
            println(doc.to_string())
        }
    }
}
```

```output
Ann 42
{"user":{"id":42,"name":"Ann"},"tags":["a","b","c"],"ok":true}
```
<!-- /unreleased -->

A `{` in an Iron string starts an interpolation, so JSON written as an Iron
literal escapes its opening braces: `"\{\"a\": 1}"`. Text read from a file
or an HTTP body needs nothing.

## Parsing

<!-- unreleased -->
The module reports failure the way the rest of the standard library does
([the failure convention](failure-convention.md)): parsing returns a
`Result` whose error says why the text is not JSON, a lookup that finds
nothing returns `null`, and misuse of a value or a writer panics.
<!-- /unreleased -->
<!-- released:
`Json.parse(text)` returns a `JsonResult`:
-->

<!-- unreleased -->
`Json.parse(text)` returns a `Result[Json, JsonError]`: `Result.Ok(value)`
with the document, or `Result.Err(error)`. There is no document to read
when parsing failed. `match` takes it apart; `r.is_ok()`, `r.is_err()`,
`r.value_or(default)` and `r.expect(message)` (which stops the program on
an error, for a text the program wrote itself) cover the short cases.
<!-- /unreleased -->
<!-- released:
| Field | Meaning |
|---|---|
| `value: Json` | the document (a JSON null when parsing failed) |
| `error: Int` | 0 on success, otherwise one of the codes below |
| `error_message: String` | what is wrong and where: `trailing comma before closing bracket at line 1, column 6` |
| `line`, `column: Int` | 1-based position of the problem (the column counts characters) |
| `offset: Int` | 0-based byte offset of the problem |
-->

<!-- unreleased -->
The parser implements RFC 8259 strictly: it
rejects trailing commas, leading zeros, comments, single quotes, `NaN` and
`Infinity`, unescaped control characters, invalid escapes, `\u` escapes
that do not pair surrogates, ill-formed UTF-8 (overlong forms, encoded
surrogates, code points above U+10FFFF), a byte order mark, numbers too
large for a 64-bit float (`1e400`) and anything after the top-level value.
Any value may be the top-level value.
<!-- /unreleased -->
<!-- released:
`r.ok()` is `r.error == 0`. The parser implements RFC 8259 strictly: it
rejects trailing commas, leading zeros, comments, single quotes, `NaN` and
`Infinity`, unescaped control characters, invalid escapes, `\u` escapes
that do not pair surrogates, ill-formed UTF-8 (overlong forms, encoded
surrogates, code points above U+10FFFF), a byte order mark, numbers too
large for a 64-bit float (`1e400`) and anything after the top-level value.
Any value may be the top-level value.
-->

`Json.parse_with(text, JsonLimits(max_depth, max_bytes))` bounds untrusted
input: nesting deeper than `max_depth` arrays and objects and input longer
than `max_bytes` (`-1` for no limit) are errors. `Json.parse` uses
`Json.default_limits()`, depth 512 and 64 MiB. Higher depth limits are
capped at 4096. Serialization, `equals` and `clone` use iterative walks
that also handle deeper trees built in code.

<!-- unreleased -->
A `JsonError` says which failure it was and keeps what the parser knew.
A `JsonPosition` has the 0-based byte `offset` and the 1-based `line` and
`column` (the column counts characters, not bytes).
<!-- /unreleased -->

<!-- unreleased -->
| Variant | Cause | What it keeps |
|---|---|---|
| `Expected(String, Int?, JsonPosition)` | a token other than the one the grammar needs | what was expected (`a value`, `a string key`, `':' after object key`, `',' or '}'`, `',' or ']'`, `end of input after the top-level value`), the byte found (`null` at the end of the input), where |
| `Syntax(String, JsonPosition)` | another grammar error | its name (`empty input`, `invalid literal`, `trailing comma before closing bracket`, `trailing comma before closing brace`, `unterminated string`, positioned at the opening quote), where |
| `TooDeep(Int, JsonPosition)` | nesting deeper than the limit | the limit, where the container that exceeds it opens |
| `TooLarge(Int, Int)` | input larger than the limit | the size of the input and the limit, in bytes |
| `BadUtf8(JsonPosition)` | ill-formed UTF-8 in a string | where |
| `BadString(String, JsonPosition)` | a string that is not valid JSON | its name (`control character`, `invalid escape`, `\u needs four hex digits`, `lone high surrogate`, `lone low surrogate`), where |
| `BadNumber(String, JsonPosition)` | a number that is not valid JSON or does not fit a 64-bit float | its name (`leading zero`, `no digit after '-'`, `no digit after '.'`, `no digit in the exponent`, `out of range`), where the number starts |

`Json.describe(error)` is the error as one line of text, for a log or a
message to a person.

```iron
func show(r: Result[Json, JsonError]) {
    match r {
        Result.Ok(v) -> println("ok {v}")
        Result.Err(e) -> {
            match e {
                JsonError.Expected(what, found, at) -> println("Expected {at.line}:{at.column} {Json.describe(e)}")
                JsonError.Syntax(what, at) -> println("Syntax {at.line}:{at.column} {Json.describe(e)}")
                JsonError.TooDeep(limit, at) -> println("TooDeep {limit} {Json.describe(e)}")
                JsonError.BadString(what, at) -> println("BadString {at.offset} {Json.describe(e)}")
                JsonError.BadNumber(what, at) -> println("BadNumber {at.offset} {Json.describe(e)}")
                else -> println(Json.describe(e))
            }
        }
    }
}

func main() {
    for text in ["[1, 2,]", "\{\"a\" 1}", "[01]", "\"\\ud800\"", "\{\"k\":\n  [1 2]}", "[1, 2"] {
        show(Json.parse(text))
    }
    show(Json.parse_with("[[[[1]]]]", JsonLimits(3, 1024)))
    show(Json.parse_with("[1, 2, 3]", JsonLimits(3, 4)))
}
```

```output
Syntax 1:6 trailing comma before closing bracket at line 1, column 6
Expected 1:6 expected ':' after object key, found '1' at line 1, column 6
BadNumber 1 invalid number (leading zero) at line 1, column 2
BadString 1 lone high surrogate in string at line 1, column 2
Expected 2:6 expected ',' or ']', found '2' at line 2, column 6
Expected 1:6 expected ',' or ']', found end of input at line 1, column 6
TooDeep 3 nesting is deeper than the depth limit of 3 at line 1, column 4
input of 9 bytes is larger than the size limit of 4 bytes
```
<!-- /unreleased -->
<!-- released:
| Code | Name (`iron_errors.h`) | Cause |
|---|---|---|
| 4000 | `IRON_ERR_JSON_SYNTAX` | malformed JSON |
| 4001 | `IRON_ERR_JSON_DEPTH` | nesting deeper than the limit |
| 4002 | `IRON_ERR_JSON_TOO_LARGE` | input larger than the limit |
| 4003 | `IRON_ERR_JSON_BAD_UTF8` | ill-formed UTF-8 |
| 4004 | `IRON_ERR_JSON_BAD_STRING` | bad escape, control character, lone surrogate |
| 4005 | `IRON_ERR_JSON_BAD_NUMBER` | malformed or out-of-range number |
-->

## Validation and tape-backed access

`Json.validate(text)` returns a Boolean. `Json.validate_with(text, limits)`
accepts the same limits as `Json.parse_with`. For example,
`Json.validate_with(body, JsonLimits(32, 1048576))` accepts a complete
document up to 32 levels deep and one MiB in size. It checks grammar,
UTF-8, escape sequences and numeric range without building a tree or tape.
For large inputs with frequent repeated containers, the validator indexes
previously checked values during the call. It compares all bytes and checks
the depth at the new location. This index uses at most 32 KiB. When repeated
container prefixes are farther apart, the validator can also reuse byte ranges
following a comma in the same enclosing array and object stack. It compares
the entire range before restoring a previously verified grammar state. This
index uses at most 48 KiB during the call.
Large documents made up of nested objects and string values can track nesting
with a depth counter. If the scanner encounters another value type, it checks
the document with the full grammar.

<!-- unreleased -->
Use `Json.parse` or `JsonDoc.parse` when you also need to know why.
<!-- /unreleased -->
<!-- released:
Use `Json.parse` or `JsonDoc` when you also need a diagnostic.
-->

Both validation calls select the SIMD scanner automatically on x86 with
SSE2, Arm with NEON and WebAssembly with SIMD128 for inputs of at least
64 bytes. Shorter documents and `--simd=off` builds use the scalar scanner.

<!-- unreleased -->
`JsonDoc.parse(text)` returns a `Result[JsonDoc, JsonError]`; a `JsonDoc`
keeps the scanner's tape. Its `get(key)` and `at(index)`
methods scan the current container and return an optional child that shares
ownership of the tape. An object lookup returns the last matching member.
Use `kind()`, `int()`, `float()`, `bool()` and `string()` to read the
selected value, or `value()` to build an independent `Json` subtree.
A present JSON null has kind `JsonKind.Null`. An absent member returns null.
`JsonDoc.vector(text)` and `JsonDoc.vector_with_limits(text, limits)` use
the Iron SIMD structural scanner and tape builder. They expose the same
navigation and the same errors as `JsonDoc.parse(text)`. Their relative speed varies
with the document's mix of strings, numbers and punctuation. Stage one is
compiled into the runtime bundle from `src/stdlib/kernels/json.iron` and
dispatches to x86-64-v2, x86-64-v3 or arm64+aes when available. Stage
two runs in `src/stdlib/json.iron`. Malformed documents use the native
diagnostic path so the error and its position match the default.
Both scanners use the bundled Iron Eisel-Lemire conversion for wider
decimal significands. The tree and streaming writers share the bundled Iron float formatter. It
selects the shortest decimal in the binary64 rounding interval and uses Ryu
for ambiguous boundaries. The formatter writes long significands in groups
of four digits using a shared 40,000-byte read-only table.
<!-- /unreleased -->
<!-- released:
`JsonDoc(text)` keeps the scanner's tape. Its `get(key)` and `at(index)`
methods scan the current container and return an optional child that shares
ownership of the tape. An object lookup returns the last matching member.
Use `kind()`, `int()`, `float()`, `bool()` and `string()` to read the
selected value, or `value()` to build an independent `Json` subtree.
A present JSON null has kind `JsonKind.Null`. An absent member returns null.
`JsonDoc.vector(text)` and `JsonDoc.vector_with_limits(text, limits)` use
the Iron SIMD structural scanner and tape builder. They expose the same
navigation and diagnostics as `JsonDoc(text)`. Their relative speed varies
with the document's mix of strings, numbers and punctuation. Stage one is
compiled into the runtime bundle from `src/stdlib/kernels/json.iron` and
dispatches to x86-64-v2, x86-64-v3 or arm64+aes when available. Stage
two runs in `src/stdlib/json.iron`. Malformed documents use the native
diagnostic path so offsets, messages and error precedence match the default.
Both scanners use the bundled Iron Eisel-Lemire conversion for wider
decimal significands. The tree and streaming writers share the bundled Iron float formatter. It
selects the shortest decimal in the binary64 rounding interval and uses Ryu
for ambiguous boundaries. The formatter writes long significands in groups
of four digits using a shared 40,000-byte read-only table.
-->

On the web target the default build uses WebAssembly SIMD128. Compile
with `--target=web --simd=off` to use scalar operations with the same API.

<!-- unreleased -->
`JsonDoc.with_limits(text, limits)` accepts custom limits. All four
constructors return the `JsonError` that `Json.parse_with` returns for the
same text: a `JsonDoc` that exists is a parsed document.
<!-- /unreleased -->
<!-- released:
`JsonDoc.with_limits(text, limits)` accepts custom limits. Check `error()`
before reading. On failure, `error_message()`, `line()`, `column()` and
`offset()` provide the same details as `Json.parse_with`.
-->

<!-- unreleased -->
```iron
import json

func main() {
    match JsonDoc.vector("""\{"name":"Ada","notes":["first","last"]}""") {
        Result.Err(e) -> println(Json.describe(e))
        Result.Ok(doc) -> {
            val name = doc.get("name")
            if name != null { println("{name.string()}") }
        }
    }
}
```

```output
Ada
```
<!-- /unreleased -->

## Values

A `Json` holds one `JsonNode`:

<!-- unreleased -->
```iron
-- (declared in json.iron)
-- enum JsonNode {
--     Null, Bool(Bool), Int(Int), Float(Float), Str(String),
--     Arr(shared [Json]), Obj(shared JsonObject),
-- }
func main() {
    val v = Json.parse("[1, 2.5, \"three\", null]").expect("a constant document")
    for item in v.items() {
        match item.node {
            JsonNode.Int(i) -> println("int {i}")
            JsonNode.Float(f) -> println("float {f}")
            JsonNode.Str(s) -> println("string {s}")
            else -> println(item.type_name())
        }
    }
}
```

```output
int 1
float 2.5
string three
null
```
<!-- /unreleased -->

- A number without a fraction or exponent that fits in 64 bits is an `Int`
  and keeps its exact value (`9223372036854775807` survives a round trip;
  `-0` is the Int `0`). Every other number, including a larger integer, is
  rounded to the nearest `Float`, with ties rounded to even. Parsing uses
  the JSON decimal point under every numeric locale and preserves the caller’s
  floating-point rounding mode and exception flags. `-0.0` keeps its sign.
  A number that rounds to zero, such as `1e-400`, also keeps its sign.
- Strings are stored decoded, as UTF-8 Iron strings.
- An object keeps its members in the order they were written or added.
  Parsed objects keep duplicate keys as written; lookups return the last
  one, as `JSON.parse` and Python's `json` do.
- Arrays and objects live behind `shared`: copying a `Json` is cheap and the
  copy refers to the same container, so a change made through one copy is
  visible through every other. `v.clone()` makes an independent deep copy.

`v.kind()` returns a `JsonKind` (`Null`, `Bool`, `Int`, `Float`, `String`,
`Array`, `Object`) and `v.type_name()` the same as text; `is_null()`,
`is_bool()`, `is_int()`, `is_float()`, `is_number()`, `is_string()`,
`is_array()` and `is_object()` test one kind.

## Reading values

<!-- unreleased -->
| Method | Result |
|---|---|
| `as_bool()`, `as_int()`, `as_string()` | the value, or `null` when it has another type |
| `as_float()` | a Float, or an Int converted to Float, or `null` |
| `bool_or(d)`, `int_or(d)`, `float_or(d)`, `string_or(d)` | the value, or `d` |
| `get(key)`, `find(key)` | member `key` of an object, or `null` (`Json?`) when there is none or this is not an object |
| `has(key)` | whether this is an object with member `key` |
| `at(i)` | element `i` of an array (negative counts from the end), or `null` when out of range or not an array |
| `get_string(k)`, `get_int(k)`, `get_float(k)`, `get_bool(k)` | member `k` as that type, or `null` when it is absent or has another type |
| `len()` | elements of an array, members of an object, 0 otherwise |
| `keys()`, `items()` | the keys of an object; the elements of an array or the values of an object |
| `key_at(i)`, `value_at(i)` | the key and the value of member `i` of an object by position (`value_at` also element `i` of an array), or `null` when out of range |
| `pointer(p)` | RFC 6901 JSON Pointer (`"/users/0/name"`, `~1` for `/`, `~0` for `~`), or `null` |
| `path(p)` | dotted path (`"users.0.name"`), or `null` |
| `equals(other)` | deep equality; members in any order (the last of duplicate keys counts), an Int equals a Float of exactly the same value |
<!-- /unreleased -->
<!-- released:
| Method | Result |
|---|---|
| `as_bool()`, `as_int()`, `as_string()` | the value, or `null` when it has another type |
| `as_float()` | a Float, or an Int converted to Float, or `null` |
| `bool_or(d)`, `int_or(d)`, `float_or(d)`, `string_or(d)` | the value, or `d` |
| `get(key)` | member `key` of an object, or a JSON null (so lookups chain) |
| `find(key)` | member `key`, or `null` (`Json?`) |
| `has(key)` | whether this is an object with member `key` |
| `at(i)` | element `i` of an array (negative counts from the end), or a JSON null |
| `get_string(k)`, `get_int(k)`, `get_float(k)`, `get_bool(k)` | `get(k)` then `as_...()` |
| `len()` | elements of an array, members of an object, 0 otherwise |
| `keys()`, `items()` | the keys of an object; the elements of an array or the values of an object |
| `key_at(i)`, `value_at(i)` | member `i` of an object by position |
| `pointer(p)` | RFC 6901 JSON Pointer (`"/users/0/name"`, `~1` for `/`, `~0` for `~`), or `null` |
| `path(p)` | dotted path (`"users.0.name"`), or `null` |
| `equals(other)` | deep equality; members in any order (the last of duplicate keys counts), an Int equals a Float of exactly the same value |
-->

<!-- unreleased -->
```iron
func main() {
    val doc = Json.parse("""\{"users": [\{"name": "Ann", "age": 31}, \{"name": "Bo", "age": null}], "a/b": 1}""").expect("a constant document")
    val first = doc.pointer("/users/0/name")
    val slash = doc.pointer("/a~1b")
    if first != null and slash != null {
        println("{first.as_string()} {slash.as_int()}")
    }
    val bo = doc.path("users.1")
    if bo != null {
        val age = bo.get("age")
        println("{bo.get_string("name")} {bo.get_int("age")} {age != null and age.is_null()} {bo.get("email") == null}")
    }
    val users = doc.get("users")
    if users != null {
        println("{users.at(-1) != null} {users.at(2) == null} {doc.path("users.5") == null}")
    }
}
```

```output
Ann 1
Bo null true true
true true true
```

A lookup returns `null` when nothing is there, and a `Json` that
`is_null()` when the document holds a JSON `null` at that place: the two
are different answers. A lookup through several levels is one call to
`path` or `pointer`, or one narrowing per level.
<!-- /unreleased -->

## Building and changing values

`Json.null()`, `Json.bool(b)`, `Json.int(i)`, `Json.float(f)`,
`Json.str(s)`, `Json.array()`, `Json.obj()`, and `Json.array_of(items)`,
`Json.strings(items)`, `Json.ints(items)` from Iron lists build values.
`set(key, v)` replaces a member in place or appends it, `push(v)`,
`insert(i, v)` and `set_at(i, v)` change arrays, `remove(key)` and
`remove_at(i)` take things out and `clear()` empties a container. The
mutators work on a `val` because they change the shared container, not the
`Json` value; calling one on the wrong kind (`push` on an object) is a
programming error and panics.

<!-- unreleased -->
```iron
func main() {
    val order = Json.obj()
    order.set("id", Json.int(7))
    order.set("items", Json.strings(["tea", "jam"]))
    val items = order.get("items")
    if items != null {
        items.push(Json.str("bread"))
    }
    val snapshot = order.clone()
    order.set("id", Json.int(8))
    println(order.to_string())
    println(snapshot.to_string())
}
```

```output
{"id":8,"items":["tea","jam","bread"]}
{"id":7,"items":["tea","jam","bread"]}
```
<!-- /unreleased -->

## Serializing

`to_string()` gives compact JSON (it is also what `"{v}"` interpolates),
`pretty()` indents by two spaces, and `format(indent, sort_keys)` chooses
the indentation (0 for compact) and whether object keys are sorted;
otherwise members keep their order, so output is deterministic either way.

Floats are written in their shortest round-trip form (the digits Python's
`repr` and JavaScript print, from the Ryu algorithm), with a `.0` on whole
values so they read back as floats and an exponent outside `1e-7 .. 1e21`.
JSON has no NaN or infinity: those are written as `null`. Strings are
escaped as JSON requires (`"`, `\`, control characters); bytes that are not
well-formed UTF-8 (an Iron string can hold any bytes) become U+FFFD so the
output is always valid JSON.

<!-- unreleased -->
```iron
func main() {
    val v = Json.parse("""\{"b": [1.0, 0.1, 1e21, 2.5e-8], "a": "tab\\there"}""").expect("a constant document")
    println(v.to_string())
    println(v.format(0, true))
    println(v.pretty())
}
```

```output
{"b":[1.0,0.1,1e+21,2.5e-8],"a":"tab\there"}
{"a":"tab\there","b":[1.0,0.1,1e+21,2.5e-8]}
{
  "b": [
    1.0,
    0.1,
    1e+21,
    2.5e-8
  ],
  "a": "tab\there"
}
```
<!-- /unreleased -->

## Streaming output: JsonWriter

`JsonWriter.compact()` and `JsonWriter.pretty(indent)` write JSON straight
into a native buffer: no tree and no intermediate strings, which makes it
the fast way to produce responses. Commas, escaping and indentation are
inserted for you; `finish()` returns the text and empties the writer for
reuse. Misuse (a value inside an object without a key, an unbalanced end,
`finish()` with something still open) panics.

| Method | Writes |
|---|---|
| `begin_object()`, `end_object()`, `begin_array()`, `end_array()` | containers |
| `key(k)` | the key of the next member |
| `string(s)`, `int(i)`, `float(f)`, `bool(b)`, `null()` | one value |
| `field_string(k, s)`, `field_int(k, i)`, `field_float(k, f)`, `field_bool(k, b)`, `field_null(k)` | `key` and value in one call |
| `value(v)`, `field_value(k, v)` | a whole `Json` tree |
| `raw(text)` | already-encoded JSON, inserted unchecked |
| `len()`, `finish()`, `reset()` | bytes so far; the text; discard |

```iron
object Product {
    val id: Int
    val name: String
    val price: Float
    val tags: [String]
}

func main() {
    var products: [Product] = []
    products.push(Product(1, "Tea", 4.5, ["drink"]))
    products.push(Product(2, "Jam \"extra\"", 3.0, []))
    val w = JsonWriter.compact()
    w.begin_object()
    w.field_int("count", products.len())
    w.key("products")
    w.begin_array()
    for p in products {
        w.begin_object()
        w.field_int("id", p.id)
        w.field_string("name", p.name)
        w.field_float("price", p.price)
        w.key("tags")
        w.begin_array()
        for t in p.tags {
            w.string(t)
        }
        w.end_array()
        w.end_object()
    }
    w.end_array()
    w.end_object()
    println(w.finish())
}
```

```output
{"count":2,"products":[{"id":1,"name":"Tea","price":4.5,"tags":["drink"]},{"id":2,"name":"Jam \"extra\"","price":3.0,"tags":[]}]}
```

With the `http` module, `Http.json_response(200, w.finish())` sends it.

## Streaming input: JsonReader

<!-- unreleased -->
`JsonReader.parse(text)` (or `JsonReader.with_limits(text, limits)`) parses
the text and returns a `Result[JsonReader, JsonError]`, with the same
error as `Json.parse` for the same text. A reader lets you walk the
document value by value, copying what you need into your own objects
without building a tree. Reading moves the reader, so it is a `var`; a
copy of a reader reads the same document from where the original stood,
with a position of its own.
<!-- /unreleased -->
<!-- released:
`JsonReader(text)` (or `JsonReader.with_limits(text, limits)`) parses the
text and lets you walk it value by value, copying what you need into your
own objects without building a tree. It has the same `error`,
`error_message`, `line` and `column` fields as a parse result. Reading
moves the reader, so it is a `var`.
-->

<!-- unreleased -->
| Method | Effect |
|---|---|
| `peek()` | the `JsonKind` of the next value |
| `begin_object()` / `next_key()` | enter an object; the next key, or `null` at its end (which leaves it) |
| `begin_array()` / `next_item()` | enter an array; whether another element follows (false at its end, which leaves it) |
| `int()`, `float()`, `string()`, `bool()` | the next value, or `null` (and the value is skipped) when it has another type |
| `int_or(d)`, `float_or(d)`, `string_or(d)`, `bool_or(d)` | the same with a fallback |
| `null()` | consume a null; false (consuming nothing) otherwise |
| `skip()` | skip the next value with everything inside it |
| `value()` | the next value as a `Json` tree, or `null` at the end of an array, of an object or of the document |
<!-- /unreleased -->
<!-- released:
| Method | Effect |
|---|---|
| `peek()` | the `JsonKind` of the next value |
| `begin_object()` / `next_key()` | enter an object; the next key, or `null` at its end (which leaves it) |
| `begin_array()` / `next_item()` | enter an array; whether another element follows (false at its end, which leaves it) |
| `int()`, `float()`, `string()`, `bool()` | the next value, or `null` (and the value is skipped) when it has another type |
| `int_or(d)`, `float_or(d)`, `string_or(d)`, `bool_or(d)` | the same with a fallback |
| `null()` | consume a null; false (consuming nothing) otherwise |
| `skip()` | skip the next value with everything inside it |
| `value()` | the next value as a `Json` tree |
-->

<!-- unreleased -->
```iron
object Line {
    val sku: String
    val qty: Int
}

func read_lines(text: String) -> [Line] {
    var out: [Line] = []
    var r = JsonReader.parse(text).expect("the order is valid JSON")
    if not r.begin_object() {
        return out
    }
    var key = r.next_key()
    while key != null {
        if key == "lines" and r.begin_array() {
            while r.next_item() {
                var sku = ""
                var qty = 0
                if r.begin_object() {
                    var k = r.next_key()
                    while k != null {
                        if k == "sku" {
                            sku = r.string_or("")
                        } elif k == "qty" {
                            qty = r.int_or(0)
                        } else {
                            r.skip()
                        }
                        k = r.next_key()
                    }
                }
                out.push(Line(sku, qty))
            }
        } else {
            r.skip()
        }
        key = r.next_key()
    }
    return out
}

func main() {
    val lines = read_lines("""\{"id": 9, "lines": [\{"sku": "A", "qty": 2, "note": \{"x": [1]}}, \{"qty": 5, "sku": "B"}]}""")
    for l in lines {
        println("{l.sku} x{l.qty}")
    }
}
```

```output
A x2
B x5
```
<!-- /unreleased -->

## Your own types

Iron has no reflection and `comptime` cannot inspect types, so there is no
automatic mapping between JSON and objects
([#455](https://github.com/victorl2/iron-lang/issues/455)). What the module
offers instead:

<!-- unreleased -->
- `interface JsonEncodable { readonly func write_json(w: JsonWriter) }`.
  Implement it once; `Json.encode(v)` and `Json.encode_list(xs)` (generic
  over `[T: JsonEncodable]`) produce text, and one type's `write_json` can
  call another's.
- `Json.decode_list(v, f) -> [T]?` decodes every element of an array with a
  function `func(Json) -> T` (null when `v` is not an array).
- The earlier form `json_encode_list(xs)` remains.
- For speed, decode with `JsonReader` as above and encode with
  `JsonWriter`: neither builds a tree.
<!-- /unreleased -->
<!-- released:
- `interface JsonEncodable { readonly func write_json(w: JsonWriter) }`.
  Implement it once; `Json.encode(v)` and `Json.encode_list(xs)` (generic
  over `[T: JsonEncodable]`) produce text, and one type's `write_json` can
  call another's.
- `Json.decode_list(v, f) -> [T]?` decodes every element of an array with a
  function `func(Json) -> T` (null when `v` is not an array).
- The earlier forms `json_encode_list(xs)` and `json_decode_list(v, f, out)
  -> Bool` (appending to `out`) remain.
- For speed, decode with `JsonReader` as above and encode with
  `JsonWriter`: neither builds a tree.
-->

<!-- unreleased -->
```iron
object Point impl JsonEncodable {
    val x: Int
    val y: Int
    readonly func write_json(w: JsonWriter) {
        w.begin_object()
        w.field_int("x", self.x)
        w.field_int("y", self.y)
        w.end_object()
    }
}

func point_from(j: Json) -> Point {
    val x = j.get_int("x")
    val y = j.get_int("y")
    if x != null and y != null {
        return Point(x, y)
    }
    return Point(0, 0)
}

func main() {
    val pts = [Point(1, 2), Point(3, 4)]
    val text = Json.encode_list(pts)
    println(text)
    val back = Json.decode_list(Json.parse(text).expect("its own output"), point_from)
    if back != null {
        println("{back.len()} {back[1].x} {Json.encode(back[0])}")
    }
}
```

```output
[{"x":1,"y":2},{"x":3,"y":4}]
2 3 {"x":1,"y":2}
```
<!-- /unreleased -->

## Conformance

`tests/json/conformance` checks the module against RFC 8259 and ECMA-404:
JSONTestSuite, the JSON_checker files, hard cases for parsing and printing
doubles (halfway points, subnormals, the int64 and double limits, huge
exponents), every escape and UTF-8 byte sequence class, structure, nesting
and size limits, against an independent model of the behaviour described
here. `tests/json/fuzz` compares it with Python's `json` and yyjson (and
simdjson when available) on random and mutated documents. Where the RFC
leaves a choice (JSONTestSuite's `i_` cases), the module:

<!-- unreleased -->
| Input | Result |
|---|---|
| integer beyond 64 bits (`-123123123123123123123123123123`) | accepted as the nearest Float |
| number that rounds to infinity (`1e400`, `-1e9999`) | rejected (`BadNumber`, `out of range`) |
| number that underflows (`123e-10000000`) | accepted as `0.0` (sign kept) |
| ill-formed UTF-8, overlong forms, encoded surrogates, above U+10FFFF | rejected (`BadUtf8`) |
| `\u` escape with an unpaired surrogate (`"\uD800"`, `"\uDC00\uD800"`) | rejected (`BadString`) |
| UTF-8 byte order mark before the value | rejected (`Expected`, a value) |
| UTF-16 or UTF-32 text | rejected |
| 500 nested arrays | accepted (default depth limit 512) |
| noncharacters (U+FFFF, U+FDD0, U+10FFFE), raw or escaped | accepted |
| duplicate keys | accepted, kept in order; lookups use the last |
<!-- /unreleased -->
<!-- released:
| Input | Result |
|---|---|
| integer beyond 64 bits (`-123123123123123123123123123123`) | accepted as the nearest Float |
| number that rounds to infinity (`1e400`, `-1e9999`) | rejected (4005) |
| number that underflows (`123e-10000000`) | accepted as `0.0` (sign kept) |
| ill-formed UTF-8, overlong forms, encoded surrogates, above U+10FFFF | rejected (4003) |
| `\u` escape with an unpaired surrogate (`"\uD800"`, `"\uDC00\uD800"`) | rejected (4004) |
| UTF-8 byte order mark before the value | rejected (4000) |
| UTF-16 or UTF-32 text | rejected |
| 500 nested arrays | accepted (default depth limit 512) |
| noncharacters (U+FFFF, U+FDD0, U+10FFFE), raw or escaped | accepted |
| duplicate keys | accepted, kept in order; lookups use the last |
-->

## Performance

Use `Json.parse(text)` when you need a mutable tree. It reads structural
positions from the SIMD scanner and builds the arrays and objects as it
consumes their members. Copies of a container still share mutations.
Inputs beyond the direct reader's stack budget use the native scanner and
the iterative tree builder. The same scanner supplies error locations.

Use `JsonDoc.vector(text)` when you want to select a field or construct just
one subtree. The parser stores opcodes in bounded pages once the string
table grows large, then joins the pages into the document's contiguous
tape. A child handle keeps that tape alive.

`value.to_string()` writes the current tree into a growing buffer. It
preserves insertion order, duplicate keys and shortest-roundtrip float
spelling. Use `JsonWriter` to stream fields as your program produces them.
The [benchmark guide](../bench/json/README.md) describes the full-tree,
tape-only and serialization measurements.

Lookups by key scan an object's members (from the end, so the last
duplicate wins): fine for the objects APIs return, linear for an object
with thousands of keys (`equals` hashes the keys, so comparing large
objects stays linear). For a large map, copy it into a `Map[String, Json]`
once.

## Runtime integration

The parsing and quoting kernels take bounded byte views. Their callers in
`src/stdlib/iron_json.c` provide storage and platform services.

- `Iron_jsonnative_builder` creates the reference-counted build context.
  Its destructor, `json_drop_builder`, seals the allocation page and releases
  retained input, decoded strings and cached object shapes. A container or
  string retained by the program can outlive the build context. On pthread
  targets a large object or array of containers can use 32 KiB pages. While
  any page of that batch survives, later documents on that thread use the
  ordinary 8 KiB pages.
- `json_compact_walk` visits each live node and controls a stack of up to 32
  frames. The native entry point owns that scratch space and output buffer.
  Deeper trees use the general iterative serializer.
- `jw_quote` reserves streaming output space with `iron_sb_reserve`.
  The compact tree writer uses `compact_grow` when it needs more room.
  Each call to the Iron quoting kernel receives a view of the available space.
  The integer formatter receives a 20-byte output view and the read-only
  four-digit table. It handles both signed limits without floating-point conversion.
- `Iron_jsonnative_begin_numbers` and `Iron_jsonnative_end_numbers` save
  and restore the caller's floating-point environment around number parsing.
  The native decimal fallback also preserves that environment across its
  call to the platform's `strtod`.
