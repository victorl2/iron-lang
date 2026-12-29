<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Files reference**
>
> File I/O, filesystem queries, directory listing, compression, hashing, base64, random. `Files.*` namespace binds raylib's `rcore.c` file API; `Random.*` binds `SetRandom*`.

## Raw data I/O {#io}

### `Files.load_data(path: String) -> [UInt8]` {#files-load-data}

Category: [I/O](#io) · raylib: `LoadFileData`

Load file contents as a byte array.

```iron
val bytes = Files.load_data("assets/data.bin")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2354) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.save_data(path: String, data: [UInt8]) -> Bool / export_data_as_code(data, path) -> Bool` {#files-save-data}

Category: [I/O](#io) · raylib: `SaveFileData / ExportDataAsCode`

Write bytes to file; embed as C source.<!-- unreleased --> `export_data_as_code` returns `Result[Void, RaylibError]`.<!-- /unreleased -->

```iron
val bytes = Files.load_data("assets/data.bin")
Files.save_data("save.bin", bytes)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2355) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Text I/O {#text-io}

### `Files.load_text(path: String) -> String / save_text(path, text) -> Bool` {#files-load-text}

Category: [Text I/O](#text-io) · raylib: `LoadFileText / SaveFileText`

Text file round-trip.

```iron
val config = Files.load_text("config.json")
Files.save_text("out.txt", "hello")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2357) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Filesystem queries {#fs}

### `Files.exists(path) -> Bool / directory_exists(path) -> Bool / is_file(path) -> Bool` {#files-exists}

Category: [Filesystem](#fs) · raylib: `FileExists / DirectoryExists / IsPathFile`

Path-type predicates.

```iron
if Files.exists("tests/assets/bounce.wav") { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2359) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.is_extension(path, ext: String) -> Bool / extension(path) -> String / basename(path) / stem(path)` {#files-is-extension}

Category: [Filesystem](#fs) · raylib: `IsFileExtension / GetFileExtension / GetFileName / GetFileNameWithoutExt`

Extension match + parsing.

```iron
val ext = Files.extension("sprite.png")  -- ".png"
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2362) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.directory(path) -> String / parent_directory(path) -> String / working_directory() / application_directory()` {#files-directory}

Category: [Filesystem](#fs) · raylib: `GetDirectoryPath / GetPrevDirectoryPath / GetWorkingDirectory / GetApplicationDirectory`

Path parts + process directories.

```iron
val cwd = Files.working_directory()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2371) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.change_directory(path) -> Bool / make_directory(path) -> Int32 / is_valid_name(path) -> Bool / mod_time(path) -> Int64 / length(path) -> Int32` {#files-change-dir}

Category: [Filesystem](#fs) · raylib: `ChangeDirectory / MakeDirectory / IsFileNameValid / GetFileModTime / GetFileLength`

Mutations + metadata.

```iron
Files.make_directory("saves")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2376) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Directory listing {#listing}

### `Files.list(path: String) -> FilePathList / list_ex(path, filter, scan_subdirs: Bool) / unload_list(list)` {#files-list}

Category: [Listing](#listing) · raylib: `LoadDirectoryFiles / LoadDirectoryFilesEx / UnloadDirectoryFiles`

Scan directory (flat or recursive, with optional extension filter). Pair with `unload_list`.

```iron
val list = Files.list("tests/assets")
Files.unload_list(list)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2382) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Data utilities {#data-util}

### `Files.compress(data: [UInt8]) -> [UInt8] / decompress(data: [UInt8]) -> [UInt8]` {#files-compress}

Category: [Compression](#data-util) · raylib: `CompressData / DecompressData`

DEFLATE compress / decompress.<!-- unreleased --> `decompress` returns `Result[[UInt8], RaylibError]`: `Decode` for bytes that are damaged or end too early.<!-- /unreleased -->

<!-- unreleased -->
```iron
val bytes = Files.load_data("assets/data.bin")
val packed = Files.compress(bytes)
val unpacked = Files.decompress(packed).expect("Files.decompress")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bytes = Files.load_data("assets/data.bin")
val packed = Files.compress(bytes)
val unpacked = Files.decompress(packed)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2386) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.encode_base64(data: [UInt8]) -> String / decode_base64(b64: String) -> [UInt8]` {#files-base64}

Category: [Base64](#data-util) · raylib: `EncodeDataBase64 / DecodeDataBase64`

Base64 round-trip.

```iron
val bytes = Files.load_data("assets/data.bin")
val b64 = Files.encode_base64(bytes)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2390) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.compute_crc32(data: [UInt8]) -> UInt32` {#files-hash-crc32}

Category: [Hashing](#data-util) · raylib: `ComputeCRC32`

CRC32 checksum (ISO 3309 polynomial). Canonical vector: `"123456789"` → `0xcbf43926`.

```iron
val bytes = Files.load_data("assets/data.bin")
val crc = Files.compute_crc32(bytes)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2394) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.compute_md5(data: [UInt8]) -> [UInt8]` {#files-hash-md5}

Category: [Hashing](#data-util) · raylib: `ComputeMD5`

16-byte MD5 digest (RFC 1321). Canonical vector: `"abc"` → `900150983cd24fb0d6963f7d28e17f72`.

```iron
val bytes = Files.load_data("assets/data.bin")
val digest = Files.compute_md5(bytes)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2396) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Files.compute_sha1(data: [UInt8]) -> [UInt8]` {#files-hash-sha1}

Category: [Hashing](#data-util) · raylib: `ComputeSHA1`

20-byte SHA-1 digest (FIPS 180-1). Canonical vector: `"abc"` → `a9993e364706816aba3e25717850c26c9cd0d89d`.

```iron
val bytes = Files.load_data("assets/data.bin")
val digest = Files.compute_sha1(bytes)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2398) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Random {#random}

### `Random.set_seed(seed: UInt32)` {#random-set-seed}

Category: [Random](#random) · raylib: `SetRandomSeed`

Seed the PRNG for reproducible sequences.

```iron
Random.set_seed(UInt32(42))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3571) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Random.get_value(min, max: Int32) -> Int32` {#random-get-value}

Category: [Random](#random) · raylib: `GetRandomValue`

Inclusive random integer in `[min, max]`.

```iron
val d6 = Random.get_value(Int32(1), Int32(6))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3572) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

### `Random.load_sequence(count: UInt32, min: Int32, max: Int32) -> [Int32] / unload_sequence(seq)` {#random-load-sequence}

Category: [Random](#random) · raylib: `LoadRandomSequence / UnloadRandomSequence`

Generate a non-repeating shuffled sequence (Fisher-Yates). `unload_sequence` does nothing in Iron: the sequence is an ordinary list, freed with its owner.<!-- unreleased --> A count larger than the range stops the program.<!-- /unreleased -->

```iron
val deal = Random.load_sequence(UInt32(52), Int32(0), Int32(51))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3573) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## See also {#see-also}

- [FilePathList type](/raylib/reference/types.html#filepathlist).
- [Window.wait\_time](/raylib/reference/window.html#window-wait-time) — high-precision sleep.
- [Input → File drop](/raylib/reference/input.html#filedrop) — `Files.is_dropped` / `load_dropped`.
