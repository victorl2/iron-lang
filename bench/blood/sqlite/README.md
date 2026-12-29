# The reading cells of Blood's SQLite suite

[Blood](https://blood-lang.org) has an SQLite engine written in Blood and
measures it against SQLite 3.45.1 (`benches/bsqlite` of its benchmark
repository). These are the cells of that suite that only read a file in
rollback mode or an image in memory, on `import sqlite` of Iron's standard
library, which is written in Iron without unsafe code. The
other 21 write, if only to fill a database in memory first, or use a WAL
file. The module does not write yet, so they are missing.

```sh
IRONC=build/ironc bench/blood/sqlite/run.sh
IRONC=build/ironc bench/blood/sqlite/run.sh --only top10 --rounds 40 --count
```

`build.sh` fetches Blood's C program (`bench_cell.c`, commit `0e90979c`) and
the sources of SQLite 3.45.1 into `~/.cache/iron-sqlite-cells`
(`SQLITE_CELLS_DIR`), builds both sides for x86-64-v3 with the same clang,
and makes the databases with `fixtures.py`. `measure.py` runs the two one
after the other, in an order that turns round, and prints the medians.
`--count` adds instructions counted by callgrind. Nothing here is a test; it
is run by hand.

| cell | statement | times |
|---|---|---:|
| img_pk_scatter_1 | `SELECT val FROM items WHERE id = ?1`, 10,000 rows, from memory | 200,000 |
| del_ro_count | `SELECT COUNT(*) FROM items`, 100,000 rows here and below | 5,000 |
| del_ro_sum | `SELECT SUM(val) FROM items` | 40 |
| del_ro_filt_agg | `SELECT COUNT(*), SUM(val) FROM items WHERE kind=3 AND score>50` | 40 |
| del_ro_group_by | `SELECT kind, COUNT(*), SUM(val) FROM items GROUP BY kind` | 10 |
| top10 | `SELECT id, val FROM items WHERE kind=3 ORDER BY score DESC LIMIT 10` | 30 |
| order_by_10k | `SELECT id, val FROM items WHERE id <= 10000 ORDER BY score` | 30 |
| in_subq_100k | `SELECT COUNT(*) FROM items WHERE kind IN (SELECT k FROM keys)` | 20 |
| join_10k_1k | `SELECT COUNT(*), SUM(a.val) FROM a JOIN b ON a.kind = b.k` | 50 |
| indexed_eq_100 | `SELECT id, val FROM items_idx WHERE kind = ?1`, 100 rows by an index | 2,000 |

Both programs fold every value they read into a digest, and nothing is timed
before the digests agree. They are also the digests of Blood's receipt, for
every cell but the join.

## What is not the same

- **Blood is not run here.** The source of its engine is not public. The last
  column of the table is from its own receipt
  (`results/v0.0.17/bsqlite.json`), on another machine: how many times fewer
  instructions than SQLite 3.45.1 it needs. SQLite needs as many
  instructions here as in that receipt, within 1.3 per cent, so the two
  ratios can be laid side by side; the times cannot.
- **The database of the join is a guess.** The program does not make the
  databases, it opens them, and the receipt does not describe them. For nine
  cells `fixtures.py` makes one with the digest of the receipt. For
  `join_10k_1k` the digest is another, and SQLite needs half as many
  instructions as in the receipt, so no ratio of Blood is given there.
- **The cache** is 64 MiB on both sides, as in Blood's runs. The databases
  fit in it.

## Results

One thread, x86-64, 20 rounds, on a machine that was doing other work (load 7 to 8),
so the instructions say more than the times.

| cell | wall, SQLite | wall, Iron | processor, SQLite | processor, Iron | SQLite / Iron | instructions, SQLite | instructions, Iron | SQLite / Iron | SQLite / Blood, published |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| img_pk_scatter_1 | 55 ms | 116 ms | 55 ms | 116 ms | 0.47 | 653 M | 1,344 M | 0.49 | 0.91 |
| del_ro_count | 49 ms | 39 ms | 49 ms | 38 ms | 1.28 | 498 M | 452 M | 1.10 | 1.15 |
| del_ro_sum | 75 ms | 42 ms | 75 ms | 42 ms | 1.78 | 1,770 M | 1,022 M | 1.73 | 1.46 |
| del_ro_filt_agg | 68 ms | 65 ms | 68 ms | 64 ms | 1.05 | 1,351 M | 1,646 M | 0.82 | 1.26 |
| del_ro_group_by | 106 ms | 36 ms | 106 ms | 36 ms | 2.95 | 2,340 M | 604 M | 3.87 | 2.99 |
| top10 | 52 ms | 57 ms | 51 ms | 57 ms | 0.90 | 1,018 M | 1,325 M | 0.77 | 0.92 |
| order_by_10k | 39 ms | 89 ms | 39 ms | 88 ms | 0.44 | 718 M | 1,078 M | 0.67 | 0.82 |
| in_subq_100k | 61 ms | 31 ms | 61 ms | 30 ms | 1.99 | 1,311 M | 639 M | 2.05 | 1.34 |
| join_10k_1k | 22 ms | 175 ms | 22 ms | 174 ms | 0.13 | 376 M | 2,228 M | 0.17 | - |
| indexed_eq_100 | 50 ms | 184 ms | 50 ms | 184 ms | 0.27 | 453 M | 1,883 M | 0.24 | 0.79 |

A ratio above 1 means that Iron is ahead of SQLite. Laid beside Blood's ratio,
Iron needs 1.53 times fewer instructions than Blood in `in_subq_100k`, 1.30
times in `del_ro_group_by` and 1.19 times in `del_ro_sum`. Blood is ahead in
the other six that have one.

`img_pk_scatter_1`, `join_10k_1k` and `indexed_eq_100` find single rows, by
rowid or by an index, and there SQLite is two to six times ahead. About a
fifth of Iron's instructions in the first two are pins: a method call on a
part of a list element pins the list each time (#3756).
