<!-- doctest-imports: raylib io -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Text reference**
>
> Font loading, drawing, measurement, glyph lookup, UTF-8 + codepoint utilities, string helpers. Everything raylib's `rtext.c` ships.

## Font loading {#font-load}

### `Font.default() -> Font` {#font-default}

Category: [Loading](#font-load) · raylib: `GetFontDefault`

raylib's built-in bitmap font. Always available, no load failure.

```iron
val font = Font.default()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1669) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.load(filePath: String) -> Font` {#font-load}

Category: [Loading](#font-load) · raylib: `LoadFont`

Load TTF/OTF/FNT. Check `Font.is_valid(f)`; unload with `Font.unload(f)`.<!-- unreleased --> `is_valid` is false for a file that is not there and for one that is not a font. Returns `Result[Font, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val font = Font.load("tests/assets/fonts/roboto.ttf").expect("Font.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("tests/assets/fonts/roboto.ttf")
```
-->

<!-- unreleased -->
A font loaded with no window open is valid, since its glyphs are there for `Image.text_ex` and `Image.draw_text_ex`, but it has no texture, and text drawn to the screen with it comes in the built-in font: load a font that is drawn after `Window.init`.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1671) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.load_ex(filePath: String, fontSize: Int32, codepoints: [Int32]) -> Font` {#font-load-ex}

Category: [Loading](#font-load) · raylib: `LoadFontEx`

Load font with specific pixel size + subset of codepoints (smaller atlas). Empty codepoints loads 95 printable ASCII.<!-- unreleased --> Returns `Result[Font, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val font = Font.load_ex("roboto.ttf", Int32(32), []).expect("Font.load_ex")
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load_ex("roboto.ttf", Int32(32), [])
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1673) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.from_image(image: Image, keyColor: Color, firstChar: Int32) -> Font` {#font-from-image}

Category: [Loading](#font-load) · raylib: `LoadFontFromImage`

Build font from an atlas image — `keyColor` pixels separate glyphs.<!-- unreleased --> Returns `Result[Font, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val atlas = Image.load("assets/font_atlas.png").expect("Image.load")
val font = Font.from_image(atlas, MAGENTA, Int32(32)).expect("Font.from_image")
```
<!-- /unreleased -->
<!-- released:
```released iron
val atlas = Image.load("assets/font_atlas.png")
val font = Font.from_image(atlas, MAGENTA, Int32(32))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1675) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.from_memory(file_type, data: [UInt8], data_size, font_size, codepoints: [Int32]) -> Font` {#font-from-memory}

Category: [Loading](#font-load) · raylib: `LoadFontFromMemory`

Load font from in-memory byte buffer (e.g. embedded resource).<!-- unreleased --> Returns `Result[Font, RaylibError]`, and takes no `data_size`: the list knows its length.<!-- /unreleased -->

> **In-memory font bytes**
>
> Use this when the font bytes already live in memory, such as embedded assets or data loaded with <!-- unreleased -->`IO.read_file`<!-- /unreleased --><!-- released: `Files.load_data` -->.

<!-- unreleased -->
```iron
var data = IO.read_file("assets/font.ttf").expect("IO.read_file")
val bytes = data.bytes().to_list()
val font = Font.from_memory(".ttf", bytes, Int32(32), []).expect("Font.from_memory")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bytes = Files.load_data("assets/data.bin")
val font = Font.from_memory(".ttf", bytes, Int32(bytes.len()), Int32(32), [])
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1717) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.is_valid(font) -> Bool / Font.unload(font)` {#font-is-valid}

Category: [Loading](#font-load) · raylib: `IsFontValid / UnloadFont`

Validity guard + release.

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
if Font.is_valid(font) { Font.unload(font) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
if Font.is_valid(font) { Font.unload(font) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1676) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## Font export + atlas {#font-export}

### `Font.export_as_code(font, filePath: String) -> Bool / Font.gen_image_atlas(glyphs, fontSize, padding, packMethod) / Font.unload_data(glyphs)` {#font-export-code}

Category: [Export](#font-export) · raylib: `ExportFontAsCode / GenImageFontAtlas / UnloadFontData`

Dump font as C source; pack glyphs into a new atlas image; free glyph table. `Font.load_data(file_data, data_size, font_size, codepoints, type)` loads that glyph table (`[GlyphInfo]`) from the bytes of a font file.<!-- unreleased --> `export_as_code` returns `Result[Void, RaylibError]`; `load_data` returns `Result[[GlyphInfo], RaylibError]` and takes no `data_size`.<!-- /unreleased -->

`gen_image_atlas` returns the empty image and no rectangles when there is nothing it can pack: no glyphs, a `fontSize` below 1, a negative `padding`, a `packMethod` other than 0 and 1, or sizes whose atlas would not fit raylib's arithmetic (more than 32768 by 16384 pixels).

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
Font.export_as_code(font, "embedded_font.h").expect("Font.export_as_code")
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
Font.export_as_code(font, "embedded_font.h")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1680) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## Text draw {#text-draw}

### `Draw.text(text, posX, posY, fontSize: Int32, color: Color)` {#draw-text}

Category: [Draw](#text-draw) · raylib: `DrawText`

Default-font text draw. For loaded fonts use `font.draw_ex`.

```iron
Draw.text("Hello", Int32(200), Int32(280), Int32(24), WHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2587) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Font.draw_ex(font, text, position, fontSize, spacing, tint)` {#font-draw-ex}

Category: [Draw](#text-draw) · raylib: `DrawTextEx`

Draw with specific loaded font at float position + spacing.

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
val pos = Vector2(Float32(100.0), Float32(100.0))
Font.draw_ex(font, "hi", pos, Float32(32.0), Float32(2.0), WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
val pos = Vector2(Float32(100.0), Float32(100.0))
Font.draw_ex(font, "hi", pos, Float32(32.0), Float32(2.0), WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1682) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.draw_pro(font, text, position, origin, rotation, fontSize, spacing, tint)` {#font-draw-pro}

Category: [Draw](#text-draw) · raylib: `DrawTextPro`

Draw with rotation around an origin point.

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
val pos = Vector2(Float32(100.0), Float32(100.0))
val origin = Vector2(Float32(0.0), Float32(0.0))
Font.draw_pro(font, "ROTATE", pos, origin, Float32(45.0), Float32(32.0), Float32(0.0), RED)
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
val pos = Vector2(Float32(100.0), Float32(100.0))
val origin = Vector2(Float32(0.0), Float32(0.0))
Font.draw_pro(font, "ROTATE", pos, origin, Float32(45.0), Float32(32.0), Float32(0.0), RED)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1686) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Font.draw_codepoint(font, codepoint, position, fontSize, tint) / draw_codepoints(font, codepoints: [Int32], ...)` {#font-draw-codepoint}

Category: [Draw](#text-draw) · raylib: `DrawTextCodepoint / Codepoints`

Single codepoint or explicit array (skip UTF-8 decoding).

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
val pos = Vector2(Float32(100.0), Float32(100.0))
Font.draw_codepoint(font, Int32(0x1F600), pos, Float32(64.0), WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
val pos = Vector2(Float32(100.0), Float32(100.0))
Font.draw_codepoint(font, Int32(0x1F600), pos, Float32(64.0), WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1690) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## Text measure {#text-measure}

### `Text.measure(text: String, fontSize: Int32) -> Int32 / Font.measure_ex(font, text, fontSize, spacing) -> Vector2 / Text.set_line_spacing(spacing: Int32)` {#text-measure}

Category: [Measure](#text-measure) · raylib: `MeasureText / MeasureTextEx / SetTextLineSpacing`

Default-font width; loaded-font Vector2; line-height override.

```iron
val w = Text.measure("PLAY", Int32(48))
```

<!-- unreleased -->
`Font.measure_codepoints(font, codepoints: [Int32], fontSize, spacing) -> Vector2` (`MeasureTextCodepoints`) is the size of what `draw_codepoints` draws. It is zero for a font that did not load.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1742) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## Glyph lookup {#glyph}

### `Font.get_glyph_index / get_glyph_info / get_glyph_atlas_rec` {#font-glyph}

Category: [Glyph](#glyph) · raylib: `GetGlyphIndex / GetGlyphInfo / GetGlyphAtlasRec`

Per-codepoint metadata: slot in atlas, full `GlyphInfo` struct, source rectangle in the atlas texture. The returned glyph owns its image. Call `info.image.unload()` after using it.<!-- unreleased --> They return `Int32?`, `GlyphInfo?` and `Rectangle?`: `null` for a codepoint the font has no glyph of.<!-- /unreleased -->

A font whose load failed has no glyphs: the index is 0, the glyph and the rectangle are zero.

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
val info = Font.get_glyph_info(font, Int32(0x41))
if info != null { println("{info.advanceX}") }
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
val info = Font.get_glyph_info(font, Int32(0x41))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1710) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## UTF-8 + codepoints {#utf8}

### `Text.load_codepoints(text: String) -> [Int32] / Text.load_utf8(codepoints: [Int32]) -> String` {#text-codepoints-load}

Category: [UTF-8](#utf8) · raylib: `LoadCodepoints / LoadUTF8`

Decode UTF-8 string into codepoint array; encode codepoints back to UTF-8.

```iron
val cps = Text.load_codepoints("héllo")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1744) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.codepoint_count(text: String) -> Int32 / codepoint_to_utf8(codepoint: Int32) -> String` {#text-codepoint-count}

Category: [UTF-8](#utf8) · raylib: `GetCodepointCount / CodepointToUTF8`

Count logical characters (grapheme count ≈ codepoint count); single-codepoint → UTF-8 string.<!-- unreleased --> `codepoint_to_utf8` returns `String?`: `null` for a number that is no codepoint.<!-- /unreleased -->

```iron
val n = Text.codepoint_count("こんにちは")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1747) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.codepoint_at / codepoint_next / codepoint_previous(text, offset) -> (Int32, Int32)` {#text-codepoint-iter}

Category: [UTF-8](#utf8) · raylib: `GetCodepoint / Next / Previous`

Cursor-style UTF-8 iteration. Returns (codepoint, byteCount-consumed).<!-- unreleased --> An offset outside 0 to the length of the text stops the program.<!-- /unreleased -->

`offset` is a byte offset in 0..length. At `length`, `codepoint_at` and `codepoint_next` read the end of the text and give `(0, 1)`. An offset outside 0..length gives `(0, 0)`: nothing was read. `codepoint_previous` at offset 0 gives `(0, 0)` as well.

```iron
val text = "Hello, Iron"
val (cp, n) = Text.codepoint_next(text, Int32(0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1748) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## String helpers {#strings}

### `Text.copy / is_equal / length` {#text-copy}

Category: [Strings](#strings) · raylib: `TextCopy / IsEqual / Length`

Basic string primitives.<!-- unreleased --> Removed: a `String` is a value, `==` compares two and `byte_len()` counts the bytes.<!-- /unreleased -->

<!-- unreleased -->
```iron
val a = "iron"
val b = "iron"
if a == b { }
```
<!-- /unreleased -->
<!-- released:
```released iron
val a = "iron"
val b = "iron"
if Text.is_equal(a, b) { }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1751) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.format_i / format_f / format_s` {#text-format}

Category: [Strings](#strings) · raylib: `TextFormat`

printf-style formatters for Int32, Float32, String. `fmt` holds at most one conversion, of the kind of the value: `%d %i %u %x %X %o %c` for `format_i`, `%f %e %g %a` for `format_f`, `%s` for `format_s`, with optional flags, width and precision as numbers below 1024 (`%04d`, `%8.3f`, `%-8s`); `%%` is a percent sign. <!-- unreleased -->Any other format stops the program, the numbers have at most seven digits, and the result is as long as it needs to be.<!-- /unreleased --><!-- released: Any other format gives the empty string. -->

```iron
val score = 42
val s = Text.format_i("score: %i", Int32(score))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1754) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.subtext / replace / insert / find_index` {#text-subtext}

Category: [Strings](#strings) · raylib: `TextSubtext / Replace / Insert / FindIndex`

Substring extraction / replace / insertion / index search.<!-- unreleased --> `find_index` returns `Int32?`, `null` when the text does not occur; `insert` stops the program for a position outside the text. `subtext` and `replace` are removed: `substring` (or `byte_slice`) and `replace` of `String`.<!-- /unreleased -->

<!-- unreleased -->
`insert(text, insert, position)` puts `insert` before the byte at `position` and keeps all of `text`; at the length of the text it appends. Positions count bytes.
<!-- /unreleased -->

<!-- unreleased -->
```iron
val text = "Hello, Iron"
val part = text.byte_slice(0, 5)
```
<!-- /unreleased -->
<!-- released:
```released iron
val text = "Hello, Iron"
val part = Text.subtext(text, Int32(0), Int32(5))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1757) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.join(parts: [String], delimiter: String) / split(text, delimiter) -> [String]` {#text-split}

Category: [Strings](#strings) · raylib: `TextJoin / Split`

Collection ↔ string conversions.<!-- unreleased --> Removed: `split` and `join` of `String`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val parts = "a,b,c".split(",")
```
<!-- /unreleased -->
<!-- released:
```released iron
val parts = Text.split("a,b,c", ",")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1760) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.to_upper / to_lower / to_pascal / to_snake / to_camel` {#text-case}

Category: [Strings](#strings) · raylib: `TextToUpper / Lower / Pascal / Snake / Camel`

Case conversions (identifier-friendly for code generators).<!-- unreleased --> `to_upper` and `to_lower` are removed: `upper` and `lower` of `String`.<!-- /unreleased -->

<!-- unreleased -->
They change ASCII letters only. `to_pascal` and `to_camel` drop each `_` after the first character and write what follows it as a capital: `some_Name_2` gives `SomeName2` and `someName2`.
<!-- /unreleased -->

```iron
val id = Text.to_snake("HelloWorld")  -- "hello_world"
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1763) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

### `Text.to_integer(text) -> Int32 / to_float(text) -> Float32` {#text-numbers}

Category: [Strings](#strings) · raylib: `TextToInteger / TextToFloat`

String → numeric. Returns 0 on parse failure.<!-- unreleased --> Removed: `to_int` and `to_float` of `String`, which return a `Result`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val n = "42".to_int().expect("a number")
```
<!-- /unreleased -->
<!-- released:
```released iron
val n = Text.to_integer("42")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1768) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## See also {#see-also}

- [Font](/raylib/reference/types.html#font), [GlyphInfo](/raylib/reference/types.html#glyphinfo) types.
- [FontType enum](/raylib/reference/enums.html#fonttype).
- [2D Drawing → Text](/raylib/reference/draw2d.html#text) for `Draw.text` / `Draw.fps`.
