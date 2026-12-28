# Hero program stages

`subset_sum.c.txt` and `subset_sum.asm.txt` are excerpts of what the compiler
produces for `docs/examples/native_subset_sum.iron`, shown under “native code” on the
landing page, and `marks.json` holds the lines each highlight marks in them.
They are snapshots of what the latest release produces: regenerate them with
the released compiler when the example changes and when a release is cut
(`scripts/check_site_release.sh` compares them on Linux x86-64, addresses
aside). On Linux x86-64 with the pinned LLVM toolchain:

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
- Assembly: the vector instructions of the AVX2 copy of `count_exact`; from
  `Iron_main` the instruction that loads the address of `Iron_g_SUMS__items`
  and the fused loop, from the `xor` that clears its counter to the `jmp`
  back after its two calls. When the table is loaded well before the loop
  (it is pinned and copied first since v9.0.0-alpha), one `...` line stands
  for the instructions between them.

The lines marked in the Iron source are found by their text in
`src/components/HeroProgram.tsx`, so they follow an edit of the example.
