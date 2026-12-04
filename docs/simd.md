# Scanning bytes with SIMD

Use a vector when the same operation applies independently to consecutive values.
A byte scanner can compare 64 bytes at once and count the matching lanes.

```iron
import simd

func count_commas(input: Bytes) -> Int {
    var count = 0
    var i = 0
    while i < input.len() {
        val block = U8x64.load_or(input, i, 0)
        count += (block == 44).count()
        i += 64
    }
    return count
}

func main() {
    println("{count_commas("red,green,blue")}")
}
```

Save this as `commas.iron` and run `iron run commas.iron`. It prints `2`.
A String argument lends its bytes for the call. The final block fills missing lanes
with zero, which cannot match a comma. To count zero bytes, use a nonzero fill.

Use `for block in input.blocks[U8x64](0)` to traverse a view without maintaining
an index. The loop evaluates the view and fill once. An empty view produces no
blocks, an exact multiple produces only full blocks, and a partial final block
uses the fill for its missing lanes.

## Types and operations

`Simd[T, N]` holds N numeric lanes. T is a fixed-width signed or unsigned integer,
`Float32`, or `Float64`. N is a power of two. The total vector size can be 8, 16,
32, or 64 bytes. Byte lanes also support 128 bytes. `import simd` provides short
names such as `U8x64`, `I16x8`, and `F32x4`.

| Expression | Result |
| --- | --- |
| `U8x16.zero()`, `U8x16.splat(x)`, `U8x16.iota()` | Zeroes, copies of x, or lanes numbered from zero |
| `U8x16.load(src, i)` | A checked full block starting at element i |
| `U8x16.load_or(src, i, fill)` | A block starting at a valid index with missing lanes filled |
| `v.store(dst, i)` | Write a full block to a writable view |
| `v[i]`, `v.with(i, x)` | Read a checked lane or return a vector with that lane replaced |
| `a + b`, `a - b`, `a * b` | Lane-wise arithmetic, wrapping for integers |
| `a / b` | Lane-wise floating-point division |
| `a.add_sat(b)`, `a.sub_sat(b)` | Integer arithmetic clamped to the lane type |
| `a & b`, `a \| b`, `a ^ b`, `~a` | Bitwise operations on integer vectors or masks |
| `a == b`, `a < b` and other comparisons | A `Mask[T, N]` with one result per lane |
| `m.any()`, `m.all()`, `m.none()`, `m.count()` | Test or count set lanes |
| `m.bits()` | Pack up to 64 lanes into a UInt64, starting at bit zero |
| `m.select(a, b)` | Select a lane from a where set and b where clear |
| `table.lookup(indices)` | For a U8x16 table, select each result byte with the low four bits of its index |

A fitting integer literal beside a vector broadcasts to every lane. For a variable
use `U8x64.splat(x)`. A comparison yields a mask, so test `(a == b).all()` when
every lane must match.

`Hint.prefetch(input, i)` hints that the element at index `i` in a view will
be read soon. An index outside the view has no effect, so a scanner can
prefetch ahead on its final iteration.

## Targets

The compiler emits Clang extended vectors. The logical lane count stays the same
on x86-64 and arm64 even when the target lowers a 64-byte operation to several
narrower instructions. The checked loads and stores accept unaligned views and
copy only bytes inside the view. Table lookup and mask packing have portable
lane-wise implementations.
