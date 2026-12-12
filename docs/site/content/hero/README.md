# Hero program stages

`subset_sum.c.txt` and `subset_sum.asm.txt` are excerpts of what the compiler
produces for `docs/examples/native_subset_sum.iron`, shown in the hero of the
landing page, and `marks.json` holds the lines each highlight marks in them.
They are snapshots: regenerate them when the example or the generated code
changes. On Linux x86-64 with the pinned LLVM toolchain:

```sh
cp docs/examples/native_subset_sum.iron subset_sum.iron
iron build subset_sum.iron --emit-c                # .iron-build/subset_sum.c
iron build subset_sum.iron --release -o subset_sum
objdump -d --no-show-raw-insn -M intel --disassemble=Iron_main subset_sum > main.asm
objdump -d --no-show-raw-insn -M intel \
    --disassemble=iron__simd_Iron_count_exact_2 subset_sum > kernel.asm
python3 docs/site/scripts/hero_excerpts.py .iron-build/subset_sum.c main.asm kernel.asm
```

What the script keeps:

- C: the two `Iron_g_SUMS` definitions (the array cut to its first three
  values), the AVX2 copy of `count_exact` (without its block label and
  source-position lines) and the fused loop of `Iron_main`, with its
  indentation taken back one level.
- Assembly: the vector instructions of the AVX2 copy of `count_exact`, and
  the fused loop of `Iron_main`.

The lines marked in the Iron source are written in
`src/components/HeroProgram.tsx`.
