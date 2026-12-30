# Changes since v10.0.0-alpha

## Breaking changes

| Before | What to write now |
|---|---|
| `import simd` | Remove the import. The standard module is gone (E0209). Write `Simd[UInt8, 16].splat(3)` or `Mask[UInt8, 16].from_bits(1)` directly. |
| A top-level declaration such as `object View` or `val Mask = [1, 2]` | Rename it and its uses, for example to `object CellView` or `val mask_bits = [1, 2]`. Built-in type names are reserved at top level including on private declarations (E0201, manual 1.3). Local bindings, fields and enum variants are unaffected. |
