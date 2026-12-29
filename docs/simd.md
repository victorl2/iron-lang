# Scanning bytes with SIMD

Use a vector when the same operation applies independently to consecutive values.
A byte scanner can compare 64 bytes at once and count the matching lanes.

```iron
func count_commas(input: Bytes) -> Int {
    var count = 0
    var i = 0
    while i < input.len() {
        val block = Simd[UInt8, 64].load_or(input, i, 0)
        count += (block == 44).count()
        i += 64
    }
    return count
}

func main() {
    println("{count_commas("red,green,blue")}")
}
```

```output
2
```

Save this as `commas.iron` and run `iron run commas.iron`. It prints `2`.
A String argument lends its bytes for the call. The final block fills missing lanes
with zero, which cannot match a comma. To count zero bytes, use a nonzero fill.

Use `for block in input.blocks[Simd[UInt8, 64]](0)` to traverse a view without maintaining
an index. The loop evaluates the view and fill once. An empty view produces no
blocks, an exact multiple produces only full blocks, and a partial final block
uses the fill for its missing lanes.

## Types and operations

`Simd[T, N]` holds N numeric lanes. T is a fixed-width signed or unsigned integer,
`Float32`, or `Float64`. N is a power of two. The total vector size can be 8, 16,
32, or 64 bytes. Byte lanes also support 128 bytes. A comparison of two
`Simd[T, N]` values yields a `Mask[T, N]`.

The type is always written out, and it needs no import. It goes wherever a type
goes, including before a constructor and as a type argument:
`Simd[UInt8, 64].load(src, i)`, `Simd[UInt8, 8](1, 2, 3, 4, 5, 6, 7, 8)`,
`Mask[UInt8, 16].from_bits(b)`, `input.blocks[Simd[UInt8, 64]](0)`. There are no
short names for vector types.

| Expression | Result |
| --- | --- |
| `Simd[UInt8, 16].zero()`, `Simd[UInt8, 16].splat(x)`, `Simd[UInt8, 16].iota()` | Zeroes, copies of x, or lanes numbered from zero |
| `Simd[UInt8, 16].load(src, i)` | A checked full block starting at element i |
| `Simd[UInt8, 16].load_or(src, i, fill)` | A block starting at a valid index with missing lanes filled |
| `v.store(dst, i)` | Write a full block to a writable view |
| `v[i]`, `v.with(i, x)` | Read a checked lane or return a vector with that lane replaced |
| `a + b`, `a - b`, `a * b` | Lane-wise arithmetic, wrapping for integers |
| `a / b` | Lane-wise floating-point division |
| `a.add_sat(b)`, `a.sub_sat(b)` | Integer arithmetic clamped to the lane type |
| `a & b`, `a \| b`, `a ^ b`, `~a` | Bitwise operations on integer vectors or masks |
| `a == b`, `a < b` and other comparisons | A `Mask[T, N]` with one result per lane |
| `m.any()`, `m.all()`, `m.none()`, `m.count()` | Test or count set lanes |
| `m.bits()` | Pack up to 64 lanes into a UInt64, or 128 byte lanes into a pair of UInt64 words |
| `Mask[UInt8, 128].from_bits((lo, hi))` | Restore mask lanes 0 through 63 from lo and lanes 64 through 127 from hi |
| `v.reduce_and()`, `v.reduce_or()`, `v.reduce_xor()` | Combine all integer lanes with the selected bitwise operation and return one scalar |
| `v.low()`, `v.high()` | Read the first or second half of the vector in lane order |
| `m.select(a, b)` | Select a lane from a where set and b where clear |
| `table.lookup(indices)` | For a `Simd[UInt8, 16]` table, select each result byte with the low four bits of its index |

A fitting integer literal beside a vector broadcasts to every lane. For a variable
use `Simd[UInt8, 64].splat(x)`. A comparison yields a mask, so test `(a == b).all()` when
every lane must match.

`Hint.prefetch(input, i)` hints that the element at index `i` in a view will
be read soon. An index outside the view has no effect, so a scanner can
prefetch ahead on its final iteration.

A list of vectors such as `[Simd[UInt8, 64]]` automatically aligns storage for its
elements. For a byte buffer that also needs an aligned base address, declare
`var bytes: [UInt8, align: 64] = []`. The allocation keeps that alignment
when the list grows. Slicing at a byte offset can change the alignment of the
view. Checked vector loads work with either alignment.

## Targets

The compiler emits Clang extended vectors. The logical lane count stays the same
on x86-64 and arm64 even when the target lowers a 64-byte operation to several
narrower instructions. The checked loads and stores accept unaligned views and
copy only bytes inside the view. Table lookup uses NEON table lookup on arm64 and SSSE3 byte shuffles in
capable x86 clones. Each operation has a portable fallback.

## Building and dispatching a kernel

Put the directive above the function that processes the whole input. Each
supported level gets a separately compiled copy. The first call picks a copy
for the running CPU and caches its address. Later calls reuse that choice.

```iron
//iron:multiversion=x86-64-v3,x86-64-v2,arm64+aes
func scan(input: Bytes) -> Int {
    if input.len() == 0 { return 0 }
    return (Simd[UInt8, 64].load_or(input, 0, 0) == 97).count()
}

func main() {
    println("{scan("banana")}")
}
```

```output
3
```

Save this example as `scan.iron` and run `iron run scan.iron`. The function counts ASCII `a` in the first 64 bytes. On a short view the
zero-filled lanes compare false. On x86-64 the dispatcher tries v3, then v2,
then the program baseline. On arm64 the optional AES/PMULL copy requires OS
support. Other architectures use the baseline. Add `x86-64-v4` to request
an AVX-512 copy. Use `IRON_CPU=baseline` when running a binary to test its
baseline copy. The override can cap the detected CPU capabilities.

For x86 kernels that use `prefix_xor` or `carryless_mul`, add
`x86-64-v3+pclmul` to the function's target list. That copy can use AVX2
and the PCLMULQDQ instruction. Include `x86-64-v3` to give v3 processors
without PCLMULQDQ an AVX2 implementation. A portable build can exercise the
two copies on a capable host with `IRON_CPU=x86-64-v3+pclmul` and
`IRON_CPU=x86-64-v3`.

```sh
iron build --simd=dispatch scan.iron
iron build --simd=baseline scan.iron
iron build --simd=off scan.iron
iron build --target-cpu=native scan.iron
```

Dispatch is the default. Baseline mode emits one version per kernel. Off mode
uses scalar lane arrays and loops, which can help compare results during
development. A program-wide target such as `--target-cpu=x86-64-v2` sets a
minimum CPU requirement for the binary. `native` targets the build machine.
Cross-compilation accepts the explicit CPU names for the destination.
Web builds use WebAssembly SIMD128 by default. Select `--simd=off` for a
scalar web build. Manifest builds accept the same settings.

```toml
[build]
target_cpu = "x86-64-v2"
simd = "dispatch"
```

`Target.cacheline` is the alignment used by `//iron:align=cacheline` in bytes
(128 on Apple arm64 and 64 on other targets).

Inside a kernel, `Target.simd_bytes` is the register width in bytes
(16, 32 or 64) and `Target.has(CpuFeature.Avx2)` is a constant for each
compiled copy. Supported queries are `Sse2`, `Ssse3`, `Avx2`, `Avx512bw`,
`Neon`, `Pmull`, `Pclmul`, and `Simd128`. The scalar mode reports 16 for
logical block sizing and clears all feature bits.

A direct `//iron:target=x86-64-v3` helper requires an equally capable caller.
Use a multiversion function as the public entry point. Pass views to specialized
functions so vector register widths stay local to a compiled copy.

A call between two functions with the same `//iron:multiversion` target list
uses the caller's selected implementation directly. Give a helper the same
list when it uses target-dependent operations such as byte-table lookup or
`Target.has`. Function values still refer to the public dispatcher.

<!-- unreleased -->
Vectors of more than 16 bytes can be arguments and results of such a call,
since both sides are compiled for the same processor:

```iron
//iron:inline
//iron:multiversion=x86-64-v3,x86-64-v2
func halfway(a: Simd[UInt8, 32], b: Simd[UInt8, 32]) -> Simd[UInt8, 32] {
    return (a & b) + ((a ^ b) >> 1)
}

//iron:multiversion=x86-64-v3,x86-64-v2
func mix(a: Bytes, b: Bytes, out: ViewMut[UInt8]) {
    halfway(Simd[UInt8, 32].load(a, 0), Simd[UInt8, 32].load(b, 0)).store(out, 0)
}

func main() {
    val a = fill(32, UInt8(10))
    val b = fill(32, UInt8(20))
    var out = fill(32, UInt8(0))
    mix(a, b, out.view_mut())
    println("{out[31]}")
}
```

```output
15
```

A function with such a signature can be called only from a function with the
same list. It has no dispatcher, so it cannot be used as a function value.
<!-- /unreleased -->

## Working with lanes

Build a vector with one argument per lane, or load a fixed array with
`Simd[UInt8, 8].from_array(a)`. `to_array()` returns a fixed array of the same length.

```iron
func main() {
    val v = Simd[UInt8, 8](1, 2, 3, 4, 5, 6, 7, 8)
    val wide = v.convert[Simd[UInt16, 8]]() + 249
    val bytes = wide.narrow_sat[Simd[UInt8, 8]]()
    val total = v.reduce_add()
    val tail = v.prev(2, bytes)
    val both = Simd.concat(v, bytes)
    val part = Simd.shuffle(v, bytes, [0, 8, 15, 7, 3, 11, 10, 4])
    println("{total} {tail[0]} {both[8]} {part[1]}")
}
```

```output
36 255 250 250
```

`min`, `max`, `abs`, `reverse`, `low`, and `high` operate on numeric
vectors. The low and high halves must be supported vector shapes.
`reduce_add`, `reduce_min`, and `reduce_max` combine adjacent pairs of lanes,
then pairs of results. This fixes the addition order for floating-point lanes.
Floating min and max choose the numeric input when just one input is NaN.
Integer vectors also support `reduce_and`, `reduce_or`, and `reduce_xor`.
Shifts accept an integer count or a vector of integer counts of the same
length. An out-of-range count produces zero, or the sign on a signed right shift.

`convert[D]()` converts each lane with the same lane count, including
saturating floating-point to integer conversion. `narrow_sat[D]()` clamps
integers to the destination lane's range. `bitcast[D]()` reinterprets the
same bytes, preserving the target's byte order. Use `a.blend(b, mask)` as
an alternative spelling for `mask.select(a, b)`.

`Mask[UInt8, 64].from_bits(bits)` builds a mask with its first lane in bit zero.
For 128 lanes, `bits()` returns `(low, high)`, and `from_bits` takes that
pair. `Simd.carryless_mul(a, b)` returns the polynomial product of two
`UInt64` values as `(high, low)`, matching `mul_wide`. For example,
multiplying 3 by 3 gives `(0, 5)` because overlapping bit products XOR.

## Inspecting a build

`Target.arch` and `Target.os` are strings usable in `comptime` expressions.
Architecture names are `x86_64`, `aarch64`, and `wasm32`. Operating system
names are `linux`, `macos`, `windows`, and `web`. They describe the selected
destination even when the compiler runs on a different machine.

Build with `iron build --debug` and inspect a vector in Iron DAP, LLDB, or GDB.
Vector summaries show each lane. A byte value from 32 through 126 also shows
its printable ASCII character. Mask summaries show a binary number and the
indices of set lanes, with lane zero as the rightmost bit. Visual Studio's
Iron Natvis file exposes vector, mask and view elements in the variables pane.

On x64 Windows, internal functions that accept or return vector values use
the vector calling convention. Public functions and C declarations retain
their external calling convention. Use views when passing bulk data across
CPU target boundaries.

## Parsing JSON

Use `Json.parse(text)` for a mutable tree. The eager reader selects its
SIMD kernels automatically for supported inputs and CPUs. The result is a
`Result[Json, JsonError]`: the tree is in its `Ok`. Changes through a child
handle appear in the parent's compact output.

```iron
import json

func main() {
    match Json.parse("[[1.0,0],[2.5,3]]") {
        Result.Err(e) -> println(Json.describe(e))
        Result.Ok(tree) -> {
            val first = tree.at(0)
            if first != null {
                first.set_at(1, Json.int(7))
            }
            println(tree.to_string())
        }
    }
}
```

```output
[[1.0,7],[2.5,3]]
```

Import `json` and call `JsonDoc.vector(text)` to use the vector parser. It
returns a `Result[JsonDoc, JsonError]`. Use <!-- unreleased -->`doc.find(key)`<!-- /unreleased --><!-- released: `doc.get(key)` --> or
`doc.at(index)` to read a field from the tape. Call `doc.value()` when you
need a mutable tree. The JSON guide includes a complete lookup example.
[JSON validation and tape-backed access](json.md#validation-and-tape-backed-access)

## Using the HTTP and MySQL scanners

The HTTP client and server scan request lines and headers in the transport.
`Http.header` uses the same line and field delimiter scanners when reading
a raw header block. MySQL text result rows and SQL escaping also use the
bundled Iron kernels. These paths work with the ordinary module imports.

```iron
import http
import mysql

func main() {
    val headers = "Host: example.test\r\nContent-Type: application/json\r\n"
    println("{Http.header(headers, "content-type")}")
    println(Mysql.escape("Ada's note"))
}
```

```output
application/json
Ada\'s note
```

`Mysql.escape` uses MySQL's default backslash mode. When escaping for an
open connection, `conn.escape(text)` follows that session's SQL mode.
