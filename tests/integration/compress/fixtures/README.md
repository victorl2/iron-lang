# Fixtures of tests/integration/compress

Archives written by the reference tools, so that the test reads what they
write on every machine, with or without the tools installed. Written on
Linux x86_64 with zstd 1.6.0, gzip 1.12 and lz4 1.11.1.

`text.txt` is the data (60 rows, one line ending in CR LF, an empty line, a
line of 300 bytes, no line ending after the last line); `empty.txt` is empty.

| File | Command |
|---|---|
| `text.txt.zst` | `zstd -3 text.txt` |
| `text-19.zst` | `zstd -19 text.txt -o text-19.zst` |
| `text-nocheck.zst` | `zstd --no-check text.txt -o text-nocheck.zst` |
| `empty.txt.zst` | `zstd empty.txt` |
| `two-frames.zst` | `cat text.txt.zst text.txt.zst` |
| `skippable.zst` | a skippable frame (magic `53 2A 4D 18`, 11 bytes), `text.txt.zst`, the skippable frame again |
| `text-dict.zst` | `zstd -D dict text.txt`, with a dictionary trained by `zstd --train` (the dictionary is not kept: the test expects `Unsupported`) |
| `text.txt.gz` | `gzip -c text.txt` (the header holds the name and the time) |
| `text-n9.gz` | `gzip -n -9 -c text.txt` |
| `empty.txt.gz` | `gzip -c empty.txt` |
| `two-members.gz` | `cat text.txt.gz text-n9.gz` |
| `text.txt.lz4` | `lz4 text.txt` |
| `text-hc.lz4` | `lz4 -9 text.txt text-hc.lz4` |
| `text-bd.lz4` | `lz4 -BD -B4 --content-size text.txt text-bd.lz4` |
| `empty.txt.lz4` | `lz4 empty.txt` |
| `two-frames.lz4` | `cat text.txt.lz4 text-hc.lz4` |
| `skippable.lz4` | as `skippable.zst`, around `text.txt.lz4` |
| `legacy.lz4` | `lz4 -l text.txt legacy.lz4` (the legacy format: the test expects `NotThisFormat`) |
| `text.txt.zz` | `zlib.compress(text, 6)` in Python, zlib 1.2.12 |
| `empty.txt.zz` | `zlib.compress(b"", 6)` |
| `text-dict.zz` | `zlib.compressobj(9, zdict=text[:200])` (the test expects `Unsupported`) |
