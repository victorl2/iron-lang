# Vendored libraries

Third-party C code that Iron builds itself. Each directory holds the files
of one release, unchanged, with its licence. A change to one of them is an
update to another release, done as described here, never an edit.

| Directory | Library | Release | Licence | Used by |
|---|---|---|---|---|
| `zstd/` | Zstandard | 1.6.0 | BSD 3-clause (`zstd/LICENSE`; upstream also offers GPLv2, not taken) | `import compress` |
| `lz4/` | LZ4 | 1.11.1 | BSD 2-clause (`lz4/LICENSE`) | `import compress` |
| `zlib/` | zlib | 1.4 | zlib licence (`zlib/LICENSE`) | `import compress` |
| `raylib/` | raylib | see `raylib/iron_raylib_digest.h` | zlib licence | `import raylib` |
| `yyjson/` | yyjson | see `yyjson/yyjson.h` | MIT | the language server |
| `stb_ds.h` | stb_ds | see the file | MIT or public domain | the compiler and the runtime |

## The compression libraries (#2694)

They are compiled into a program that imports `compress`, through the
units `src/stdlib/iron_compress_*.c`, with the settings of
`src/stdlib/iron_compress_config.h`: zlib with the `z_` prefix and
without its file layer, lz4's xxHash under its own names, and every
symbol hidden, so that a program can also link a zlib, zstd or lz4 of its
own. Nothing in these directories is edited.

**zstd 1.6.0.** From `zstd-1.6.0.tar.gz` of the release
(`https://github.com/meta/zstd/releases/tag/v1.6.0`, sha256
`2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8`).
`zstd.c` is the single-file library the release's own script writes:

```sh
cd zstd-1.6.0/build/single_file_libs
python3 combine.py -r ../../lib -x legacy/zstd_legacy.h -o zstd.c zstd-in.c
```

with `lib/zstd.h`, `lib/zstd_errors.h` and `LICENSE` beside it. The
single file leaves out the formats older than 0.8 and the assembly
version of the Huffman decoder.

**lz4 1.11.1.** From `lz4-1.11.1.tar.gz`
(`https://github.com/lz4/lz4/releases/tag/v1.11.1`, sha256
`683fed08a844ad012196381e40badf80c0bbe4962959761416d41c9e67d77ec7`): of
`lib/`, `lz4.c`, `lz4.h`, `lz4hc.c`, `lz4hc.h`, `lz4frame.c`,
`lz4frame.h`, `lz4frame_static.h`, `xxhash.c`, `xxhash.h` and `LICENSE`.

**zlib 1.4.** From `zlib-1.4.tar.gz`
(`https://github.com/madler/zlib/releases/tag/v1.4`, sha256
`02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584`): the
checksums, deflate and inflate (`adler32.c`, `crc32.c`, `crc32.h`,
`deflate.c`, `deflate.h`, `inffast.c`, `inffast.h`, `inffixed.h`,
`inflate.c`, `inflate.h`, `inftrees.c`, `inftrees.h`, `trees.c`,
`trees.h`, `zutil.c`, `zutil.h`, `zconf.h`, `zlib.h`) and `LICENSE`. The
`gz*` file layer is not taken.

**Updating one.** Replace the files with those of the new release, the
same list made the same way; change the release and the hash here; run
`ctest -R compress` (the fixtures written by the reference tools, both
directions against the tools when they are installed, and the decoders on
changed archives) and the long run of `docs/dev/fuzzing.md` under the
sanitizers. `iron_compress.c` tells a wrong gzip or zlib checksum from other bad
data by zlib's message text: `test_compress_ops` fails if a release
changes those texts.
