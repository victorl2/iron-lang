<!-- doctest-imports: raylib io -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Textures reference**
>
> Images (CPU), Textures (GPU), RenderTextures, cubemaps, n-patches, 26-color palette, color math. Every function from raylib's `rtextures.c` exposed as idiomatic Iron.

## Image loading {#image-load}

### `Image.load(path: String) -> Image` {#image-load}

Category: [Image loading](#image-load) · raylib: `LoadImage`

Load image from PNG/JPG/TGA/BMP/GIF/QOI/PSD/DDS/HDR/KTX/PIC/PVR/PKM/ASTC. Returns invalid-shaped Image on failure; check with `Image.is_valid`.<!-- unreleased --> Returns `Result[Image, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("sprite.png").expect("Image.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("sprite.png")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1371) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.is_valid(img: Image) -> Bool / Image.unload(img: Image)` {#image-is-valid}

Category: [Image loading](#image-load) · raylib: `IsImageValid / UnloadImage`

Runtime validity guard + pixel-buffer release.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
if Image.is_valid(img) {
    -- process
    Image.unload(img)
}
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
if Image.is_valid(img) {
    -- process
    Image.unload(img)
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1374) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.load_raw(file_name, width, height, format: Int32, header_size: Int32) -> Image` {#image-load-raw}

Category: [Image loading](#image-load) · raylib: `LoadImageRaw`

Load a headerless byte-plane image. `format` = `PixelFormat` variant ordinal.<!-- unreleased --> Returns `Result[Image, RaylibError]`; a file shorter than the pixels asked for is `Decode`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load_raw("data.raw", Int32(256), Int32(256), Int32(4), Int32(0)).expect("Image.load_raw")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load_raw("data.raw", Int32(256), Int32(256), Int32(4), Int32(0))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1548) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.load_anim(path: String) -> Image` {#image-load-anim}

Category: [Image loading](#image-load) · raylib: `LoadImageAnim`

Load animated image (GIF) as a sequence of concatenated frames. `Image.load_anim_from_memory(file_type, file_data, data_size)` does the same from bytes and returns the image with its frame count.<!-- unreleased --> Both return `Result[(Image, Int32), RaylibError]`, the image and its number of frames, and `load_anim_from_memory` takes no `data_size`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val anim = Image.load_anim("walk.gif").expect("Image.load_anim")
```
<!-- /unreleased -->
<!-- released:
```released iron
val anim = Image.load_anim("walk.gif")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1528) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.load_from_memory(file_type: String, file_data: [UInt8], data_size: Int32) -> Image` {#image-from-memory}

Category: [Image loading](#image-load) · raylib: `LoadImageFromMemory`

Load image from in-memory byte buffer. `file_type` is the extension including dot (".png").<!-- unreleased --> Returns `Result[Image, RaylibError]`, and takes no `data_size`: the list knows its length.<!-- /unreleased -->

<!-- unreleased -->
```iron
var data = IO.read_file("assets/data.bin").expect("IO.read_file")
val bytes = data.bytes().to_list()
val img = Image.load_from_memory(".png", bytes).expect("Image.load_from_memory")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bytes = Files.load_data("assets/data.bin")
val img = Image.load_from_memory(".png", bytes, Int32(bytes.len()))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1549) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.from_texture(tex: Texture) -> Image / Image.from_screen()` {#image-from-texture}

Category: [Image loading](#image-load) · raylib: `LoadImageFromTexture / LoadImageFromScreen`

Read back GPU texture to CPU Image; capture current framebuffer. `Image.copy(img)`, `Image.from_rectangle(img, rec)` and `Image.from_channel(img, channel)` make a new image from one already loaded.<!-- unreleased --> `from_texture` and `from_screen` return `Result[Image, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val tex = Texture.load("assets/player.png").expect("Texture.load")
val img = Image.from_texture(tex).expect("Image.from_texture")
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("assets/player.png")
val img = Image.from_texture(tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1531) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Image generation {#image-gen}

### `Image.color(width, height: Int32, color: Color) -> Image` {#image-color}

Category: [Generation](#image-gen) · raylib: `GenImageColor`

Solid-color procedural image.

```iron
val bg = Image.color(Int32(64), Int32(64), RAYWHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1535) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.gradient_linear / gradient_radial / gradient_square` {#image-gradient}

Category: [Generation](#image-gen) · raylib: `GenImageGradient*`

Linear, radial, square gradients between two colors.

```iron
val g = Image.gradient_linear(Int32(256), Int32(256), Int32(0), RED, BLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1536) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.checked(width, height, checks_x, checks_y: Int32, c1, c2: Color) -> Image` {#image-checked}

Category: [Generation](#image-gen) · raylib: `GenImageChecked`

Checkerboard pattern. Used by `raylib_showcase.iron` for the TEX demo.

```iron
val red = RED
val white = WHITE
val board = Image.checked(Int32(256), Int32(256), Int32(16), Int32(16), red, white)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1539) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Image.white_noise / perlin_noise / cellular` {#image-noise}

Category: [Generation](#image-gen) · raylib: `GenImageWhiteNoise / PerlinNoise / Cellular`

Procedural noise textures. Perlin uses offset + scale; cellular uses tile size.

```iron
val noise = Image.perlin_noise(Int32(256), Int32(256), Int32(0), Int32(0), Float32(8.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1541) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.text(width, height: Int32, text: String) -> Image / Image.text_ex(font, text, fontSize, spacing, tint)` {#image-text}

Category: [Generation](#image-gen) · raylib: `ImageText / ImageTextEx`

Render text into a new Image (default font or user-loaded Font).

```iron
val label = Image.text(Int32(128), Int32(32), "hello")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1545) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Image export {#image-export}

### `Image.export(img: Image, path: String) -> Bool / export_as_code / export_to_memory` {#image-export}

Category: [Export](#image-export) · raylib: `ExportImage / ExportImageAsCode / ExportImageToMemory`

Write image to disk (auto-detects format by extension); embed as C source; export to byte buffer.<!-- unreleased --> `export` and `export_as_code` return `Result[Void, RaylibError]`, `export_to_memory` returns `Result[[UInt8], RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
Image.export(img, "out.png").expect("Image.export")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
Image.export(img, "out.png")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1376) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Image transforms {#image-transforms}

### `image.crop / resize / resize_nn / resize_canvas / to_pot` {#image-crop}

Category: [Transforms](#image-transforms) · raylib: `ImageCrop / Resize / ResizeNN / ResizeCanvas / ToPOT`

Region crop, resample resize (linear or nearest-neighbour), pad canvas, next-power-of-2 pad.<!-- unreleased --> `crop` stops the program for a rectangle that has no pixel on the image.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
var resized = Image.resize(img, Int32(512), Int32(512))
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
var resized = Image.resize(img, Int32(512), Int32(512))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1413) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `image.flip_vertical / flip_horizontal / rotate / rotate_cw / rotate_ccw` {#image-flip}

Category: [Transforms](#image-transforms) · raylib: `ImageFlip / Rotate*`

Flip and rotate in CPU. `rotate` accepts arbitrary degrees; `rotate_cw` / `_ccw` are 90° shortcuts.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
var flipped = Image.flip_vertical(img)
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
var flipped = Image.flip_vertical(img)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1435) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `image.color_tint / color_invert / color_grayscale / color_contrast / color_brightness / color_replace` {#image-color-ops}

Category: [Transforms](#image-transforms) · raylib: `ImageColor*`

Per-pixel color operations on CPU. Chainable.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
var gray = Image.color_grayscale(img)
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
var gray = Image.color_grayscale(img)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1445) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `image.alpha_crop / alpha_clear / alpha_mask / alpha_premultiply / blur_gaussian / dither / mipmaps / format / kernel_convolution` {#image-alpha}

Category: [Transforms](#image-transforms) · raylib: `ImageAlpha* / BlurGaussian / Dither / Mipmaps / Format / KernelConvolution`

Alpha/gaussian/dither/mip/format/kernel ops. `alpha_mask` uses another Image as alpha source.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
var blurred = Image.blur_gaussian(img, Int32(4))
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
var blurred = Image.blur_gaussian(img, Int32(4))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1415) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Image extraction {#image-extract}

### `Image.load_colors(img: Image) -> [Color] / load_palette / get_alpha_border / get_color` {#image-load-colors}

Category: [Extraction](#image-extract) · raylib: `LoadImageColors / LoadImagePalette / GetImageAlphaBorder / GetImageColor`

Extract all pixel colors; quantize palette; alpha bounding rect; pick single pixel.<!-- unreleased --> `load_colors` and `load_palette` return `Result[[Color], RaylibError]`. `get_color` stops the program for a pixel outside the image.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
val colors = Image.load_colors(img).expect("Image.load_colors")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
val colors = Image.load_colors(img)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1380) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Image CPU draw {#image-draw}

### `image.draw_pixel / draw_line / draw_circle / draw_rectangle / draw_triangle / draw / draw_text` {#image-draw-pixel}

Category: [CPU draw](#image-draw) · raylib: `ImageDraw*`

Rasterize into an Image in CPU — same primitive set as GPU `Draw.*` but pixel-exact, useful for atlases / offline baking. The other shapes: `clear_background`, `draw_pixel_v`, `draw_line_v`, `draw_line_ex`, `draw_circle_v`, `draw_circle_lines`, `draw_circle_lines_v`, `draw_rectangle_v`, `draw_rectangle_rec`, `draw_rectangle_lines`, `draw_triangle_ex`, `draw_triangle_lines`, `draw_triangle_fan`, `draw_triangle_strip`, `draw_text_ex`. Each takes the image and returns it.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
var labelled = Image.draw_text(img, "label", Int32(10), Int32(10), Int32(20), BLACK)
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
var labelled = Image.draw_text(img, "label", Int32(10), Int32(10), Int32(20), BLACK)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1480) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Texture loading {#texture-load}

### `Texture.load(path: String) -> Texture` {#texture-load}

Category: [Texture loading](#texture-load) · raylib: `LoadTexture`

Load image from file and upload to GPU in one step. `Texture.is_valid(tex)` tells whether it loaded; `Texture.unload(tex)` releases it.<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[Texture, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val tex = Texture.load("sprite.png").expect("Texture.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("sprite.png")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1581) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Image.to_texture(img: Image) -> Texture` {#image-to-texture}

Category: [Texture loading](#texture-load) · raylib: `LoadTextureFromImage`

Upload an existing `Image` (CPU) to the GPU as a `Texture`.<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[Texture, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
val tex = Image.to_texture(img).expect("Image.to_texture")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
val tex = Image.to_texture(img)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1523) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Texture.load_cubemap(img: Image, layout: CubemapLayout) -> Texture` {#texture-load-cubemap}

Category: [Texture loading](#texture-load) · raylib: `LoadTextureCubemap`

Unpack 6-face cubemap from a single Image using `CubemapLayout`.<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[Texture, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
val cube = Texture.load_cubemap(img, CubemapLayout.CROSS_FOUR_BY_THREE).expect("Texture.load_cubemap")
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
val cube = Texture.load_cubemap(img, CubemapLayout.CROSS_FOUR_BY_THREE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1616) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `RenderTexture.load(width, height: Int32) -> RenderTexture` {#rendertexture-load}

Category: [Texture loading](#texture-load) · raylib: `LoadRenderTexture`

Allocate offscreen framebuffer. `rt.texture` is the color attachment. `RenderTexture.is_valid(rt)` tells whether it was created; `RenderTexture.unload(rt)` releases it.<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[RenderTexture, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val rt = RenderTexture.load(Int32(800), Int32(600))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1625) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

## Texture update {#texture-update}

### `Texture.update(tex, pixels) / update_rec(tex, rec, pixels)` {#texture-update}

Category: [Update](#texture-update) · raylib: `UpdateTexture / UpdateTextureRec`

Upload new pixel data to an existing texture — whole texture or a rectangle region.

`pixels` is a `[UInt8]`: the bytes of the pixels in the texture's format, row by row from the top, with no padding between rows: `width * height` pixels for `update`, the rectangle's for `update_rec` (`Color.pixel_data_size(width, height, format)` is the number of bytes). A list may be longer than that; one that is shorter stops the program, and so does a rectangle that is not inside the texture. A rectangle's coordinates are whole pixels (the fraction is dropped), and one with no pixels uploads nothing. A texture in a compressed format is not updated: raylib logs a warning.

<!-- unreleased -->
```iron
val tex = Image.to_texture(Image.color(Int32(2), Int32(2), BLACK)).expect("Image.to_texture")
-- 2 x 2 pixels of R8G8B8A8: red, green, blue, white.
val pixels: [UInt8] = [
    UInt8(255), UInt8(0), UInt8(0), UInt8(255),
    UInt8(0), UInt8(255), UInt8(0), UInt8(255),
    UInt8(0), UInt8(0), UInt8(255), UInt8(255),
    UInt8(255), UInt8(255), UInt8(255), UInt8(255)
]
Texture.update(tex, pixels)
-- The pixel at 1,1 alone.
val one: [UInt8] = [UInt8(0), UInt8(0), UInt8(0), UInt8(255)]
Texture.update_rec(tex, Rectangle(Float32(1.0), Float32(1.0), Float32(1.0), Float32(1.0)), one)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Image.to_texture(Image.color(Int32(2), Int32(2), BLACK))
-- 2 x 2 pixels of R8G8B8A8: red, green, blue, white.
val pixels: [UInt8] = [
    UInt8(255), UInt8(0), UInt8(0), UInt8(255),
    UInt8(0), UInt8(255), UInt8(0), UInt8(255),
    UInt8(0), UInt8(0), UInt8(255), UInt8(255),
    UInt8(255), UInt8(255), UInt8(255), UInt8(255)
]
Texture.update(tex, pixels)
-- The pixel at 1,1 alone.
val one: [UInt8] = [UInt8(0), UInt8(0), UInt8(0), UInt8(255)]
Texture.update_rec(tex, Rectangle(Float32(1.0), Float32(1.0), Float32(1.0), Float32(1.0)), one)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1586) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/raylib/window/texture_update.iron)

### `Texture.set_filter(tex, filter: TextureFilter) / set_wrap(tex, wrap: TextureWrap) / gen_mipmaps(tex)` {#texture-config}

Category: [Update](#texture-update) · raylib: `SetTextureFilter / SetTextureWrap / GenTextureMipmaps`

Configure texture sampler. `POINT` filter for pixel-art; `BILINEAR` for smoother.

<!-- unreleased -->
```iron
val tex = Texture.load("assets/player.png").expect("Texture.load")
Texture.set_filter(tex, TextureFilter.POINT)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("assets/player.png")
Texture.set_filter(tex, TextureFilter.POINT)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1591) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Texture draw {#texture-draw}

### `Texture.draw(tex, x, y, tint: Color)` {#texture-draw}

Category: [Draw](#texture-draw) · raylib: `DrawTexture`

Draw texture at integer screen position.

<!-- unreleased -->
```iron
val tex = Texture.load("assets/player.png").expect("Texture.load")
Texture.draw(tex, Int32(100), Int32(100), WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("assets/player.png")
Texture.draw(tex, Int32(100), Int32(100), WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1604) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Texture.draw_v / draw_ex / draw_rec / draw_pro / draw_n_patch` {#texture-draw-variants}

Category: [Draw](#texture-draw) · raylib: `DrawTextureV / Ex / Rec / Pro / NPatch`

Vector2 pos (`_v`); rotation + scale (`_ex`); source region (`_rec`); source + dest + origin + rotation (`_pro`); n-patch UI scale (`_n_patch`).

<!-- unreleased -->
```iron
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val pos = Vector2(Float32(100.0), Float32(100.0))
Texture.draw_rec(rt.texture, src, pos, WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val rt = RenderTexture.load(Int32(800), Int32(600))
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val pos = Vector2(Float32(100.0), Float32(100.0))
Texture.draw_rec(rt.texture, src, pos, WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1606) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

## Color math {#color-math}

### `Color.is_equal(c, other) -> Bool / fade(c, alpha: Float32) / to_int / to_hsv / from_hsv / from_int / tint / lerp` {#color-is-equal}


Category: [Color math](#color-math) · raylib: `ColorIsEqual / Fade / ToInt / ToHSV / FromHSV / Tint / Lerp`

Predicate, alpha fade, int hex pack/unpack, HSV roundtrip, tint/lerp between two colors.

```iron
val ghost = Color.fade(RED, Float32(0.5))
val hsv = Color.to_hsv(BLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1324) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Color.normalize(c) -> Vector4 / from_normalized(v: Vector4)` {#color-normalize}

Category: [Color math](#color-math) · raylib: `ColorNormalize / ColorFromNormalized`

Convert \[0..255] byte channels to \[0..1] float Vector4 (and back) — essential for shader uniforms.

```iron
val n = Color.normalize(RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1327) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Color.brightness(c, factor: Float32) / contrast(c, contrast: Float32) / alpha(c, alpha: Float32) / alpha_blend(dst, src, tint: Color)` {#color-brightness}

Category: [Color math](#color-math) · raylib: `ColorBrightness / Contrast / Alpha / AlphaBlend`

Single-channel adjustments + manual alpha blend.

```iron
val c = RED
val brighter = Color.brightness(c, Float32(0.2))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1330) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `Color.pixel_data_size(w, h, format)` {#color-pixel}


Category: [Color math](#color-math) · raylib: `GetPixelDataSize`

The number of bytes of `w` by `h` pixels in a format: the length of the list `Texture.update` takes. raylib's `GetPixelColor` and `SetPixelColor` read and write through a memory address and are not bound: `Image.get_color(x, y)` and `Image.draw_pixel(x, y, color)` read and write a pixel of an image.

```iron
val bytes = Color.pixel_data_size(Int32(256), Int32(256), PixelFormat.UNCOMPRESSED_R8G8B8A8)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1338) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

## Color palette {#palette}

26 predeclared color constants in `raylib.iron`:

### `LIGHTGRAY, GRAY, DARKGRAY` {#palette-grays}

Category: [Palette](#palette) · raylib: `LIGHTGRAY / GRAY / DARKGRAY`

Gray ramp. `LIGHTGRAY = Color(200, 200, 200, 255)`, `GRAY = Color(130, 130, 130, 255)`, `DARKGRAY = Color(80, 80, 80, 255)`.

```iron
Draw.clear(DARKGRAY)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1874) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `YELLOW, GOLD, ORANGE, PINK, RED, MAROON` {#palette-warm}

Category: [Palette](#palette) · raylib: `YELLOW / GOLD / ORANGE / PINK / RED / MAROON`

Warm tones. `YELLOW = Color(253, 249, 0, 255)`, `RED = Color(230, 41, 55, 255)`, `MAROON = Color(190, 33, 55, 255)`.

```iron
Draw.rectangle(0, 0, 100, 100, RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1877) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `GREEN, LIME, DARKGREEN` {#palette-greens}

Category: [Palette](#palette) · raylib: `GREEN / LIME / DARKGREEN`

Greens. `GREEN = Color(0, 228, 48, 255)`, `DARKGREEN = Color(0, 117, 44, 255)`.

```iron
Draw.circle(400, 300, Float32(30.0), LIME)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1883) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `SKYBLUE, BLUE, DARKBLUE` {#palette-blues}

Category: [Palette](#palette) · raylib: `SKYBLUE / BLUE / DARKBLUE`

Blues. `SKYBLUE = Color(102, 191, 255, 255)`, `BLUE = Color(0, 121, 241, 255)`.

```iron
Draw.clear(SKYBLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1886) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `PURPLE, VIOLET, DARKPURPLE` {#palette-purples}

Category: [Palette](#palette) · raylib: `PURPLE / VIOLET / DARKPURPLE`

Purple/violet ramp. `PURPLE = Color(200, 122, 255, 255)`.

```iron
Draw.text("title", 10, 10, 32, VIOLET)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1889) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `BEIGE, BROWN, DARKBROWN` {#palette-browns}

Category: [Palette](#palette) · raylib: `BEIGE / BROWN / DARKBROWN`

Earth tones. `BEIGE = Color(211, 176, 131, 255)`, `BROWN = Color(127, 106, 79, 255)`.

```iron
Draw.rectangle(0, 500, 800, 100, BROWN)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1892) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `WHITE, BLACK, BLANK, MAGENTA, RAYWHITE` {#palette-wb}

Category: [Palette](#palette) · raylib: `WHITE / BLACK / BLANK / MAGENTA / RAYWHITE`

Core constants. `WHITE = Color(255, 255, 255, 255)`, `BLACK = Color(0, 0, 0, 255)`, `BLANK = Color(0, 0, 0, 0)` (transparent), `MAGENTA = Color(255, 0, 255, 255)`, `RAYWHITE = Color(245, 245, 245, 255)` (raylib's signature off-white clear color).

```iron
Draw.clear(RAYWHITE)
Draw.text("hi", 10, 10, 20, BLACK)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1895) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

## See also {#see-also}

- [Image](/raylib/reference/types.html#image), [Texture](/raylib/reference/types.html#texture), [RenderTexture](/raylib/reference/types.html#rendertexture) type references.
- [PixelFormat](/raylib/reference/enums.html#pixelformat), [TextureFilter](/raylib/reference/enums.html#texturefilter), [TextureWrap](/raylib/reference/enums.html#texturewrap), [CubemapLayout](/raylib/reference/enums.html#cubemaplayout) enums.
- [2D Drawing](/raylib/reference/draw2d.html) — primitives render alongside textures.
- [Shaders](/raylib/reference/shader.html) — post-FX pipelines over RenderTextures.
