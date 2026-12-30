<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Enums reference**
>
> Every Iron enum ordinal matches its raylib C constant byte-for-byte. Pass them to the methods that declare them as a parameter type; at the FFI boundary they lower to `(int)variant.ordinal`.

## Input enums {#input-enums}

### `enum KeyboardKey` {#keyboardkey}

Category: [Input](#input-enums) · raylib: `enum KeyboardKey`

110 variants covering ASCII keys (A-Z, 0-9), modifier keys, arrow keys, function keys, numpad, Android back/menu/home. Representative set: `SPACE = 32`, `A = 65`, `LEFT = 263`, `RIGHT = 262`, `UP = 265`, `DOWN = 264`, `ESCAPE = 256`, `ENTER = 257`.

```iron
if Keyboard.is_pressed(KeyboardKey.SPACE) {
    -- start game
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L259) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `enum MouseButton` {#mousebutton}

Category: [Input](#input-enums) · raylib: `enum MouseButton`

7 variants: `LEFT = 0`, `RIGHT = 1`, `MIDDLE = 2`, `SIDE = 3`, `EXTRA = 4`, `FORWARD = 5`, `BACK = 6`.

```iron
if Mouse.is_button_pressed(MouseButton.LEFT) {
    -- click
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L377) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `enum MouseCursor` {#mousecursor}

Category: [Input](#input-enums) · raylib: `enum MouseCursor`

11 variants: `DEFAULT = 0`, `ARROW`, `IBEAM`, `CROSSHAIR`, `POINTING_HAND`, `RESIZE_EW`, `RESIZE_NS`, `RESIZE_NWSE`, `RESIZE_NESW`, `RESIZE_ALL`, `NOT_ALLOWED`.

```iron
Mouse.set_cursor(MouseCursor.POINTING_HAND)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L388) · [Input reference](/raylib/reference/input.html)

### `enum GamepadButton` {#gamepadbutton}

Category: [Input](#input-enums) · raylib: `enum GamepadButton`

18 variants: `UNKNOWN`, `LEFT_FACE_UP/DOWN/LEFT/RIGHT`, `RIGHT_FACE_UP/DOWN/LEFT/RIGHT` (XYAB on Xbox; cross/circle/square/triangle on PS), `LEFT_TRIGGER_1/2`, `RIGHT_TRIGGER_1/2`, `MIDDLE_LEFT/RIGHT/CENTER`, `LEFT_THUMB`, `RIGHT_THUMB`.

```iron
if Gamepad.is_button_pressed(Int32(0), GamepadButton.RIGHT_FACE_DOWN) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L403) · [Input reference](/raylib/reference/input.html#gamepad)

### `enum GamepadAxis` {#gamepadaxis}

Category: [Input](#input-enums) · raylib: `enum GamepadAxis`

6 variants: `LEFT_X = 0`, `LEFT_Y = 1`, `RIGHT_X = 2`, `RIGHT_Y = 3`, `LEFT_TRIGGER = 4`, `RIGHT_TRIGGER = 5`.

```iron
val lx = Gamepad.get_axis_movement(Int32(0), GamepadAxis.LEFT_X)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L425) · [Input reference](/raylib/reference/input.html#gamepad)

### `enum Gesture` {#gesture}

Category: [Input](#input-enums) · raylib: `enum Gesture`

11 bit-flag variants, <!-- unreleased -->of which `Gestures.set_enabled` takes a list<!-- /unreleased --><!-- released: passed one at a time (Iron enum values do not combine with `|`) -->: `NONE = 0`, `TAP = 1`, `DOUBLETAP = 2`, `HOLD = 4`, `DRAG = 8`, `SWIPE_RIGHT = 16`, `SWIPE_LEFT = 32`, `SWIPE_UP = 64`, `SWIPE_DOWN = 128`, `PINCH_IN = 256`, `PINCH_OUT = 512`.

<!-- released:
```released iron
Gestures.set_enabled(Gesture.TAP)
if Gestures.is_detected(Gesture.TAP) { }
```
-->

<!-- unreleased -->
```iron
Gestures.set_enabled([Gesture.TAP, Gesture.DRAG])
if Gestures.is_detected(Gesture.TAP) { }
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
Gestures.set_enabled([Gesture.TAP, Gesture.DRAG])
if Gestures.is_detected(Gesture.TAP) { }
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L585) · [Input reference](/raylib/reference/input.html#gestures)

## System enums {#system-enums}

### `enum ConfigFlags` {#configflags}

Category: [System](#system-enums) · raylib: `enum ConfigFlags`

16 window/GL flags, <!-- unreleased -->of which `Window.set_config_flags`, `set_state` and `clear_state` take a list<!-- /unreleased --><!-- released: passed one at a time (Iron enum values do not combine with `|`) -->: `VSYNC_HINT`, `FULLSCREEN_MODE`, `WINDOW_RESIZABLE`, `WINDOW_UNDECORATED`, `WINDOW_HIDDEN`, `WINDOW_MINIMIZED`, `WINDOW_MAXIMIZED`, `WINDOW_UNFOCUSED`, `WINDOW_TOPMOST`, `WINDOW_ALWAYS_RUN`, `WINDOW_TRANSPARENT`, `WINDOW_HIGHDPI`, `WINDOW_MOUSE_PASSTHROUGH`, `BORDERLESS_WINDOWED_MODE`, `MSAA_4X_HINT`, `INTERLACED_HINT`.

<!-- released:
```released iron
Window.set_config_flags(ConfigFlags.VSYNC_HINT)
Window.init(800, 600, "vsynced")
```
-->

<!-- unreleased -->
```iron
Window.set_config_flags([ConfigFlags.VSYNC_HINT, ConfigFlags.WINDOW_RESIZABLE])
Window.init(800, 600, "vsynced").expect("Window.init")
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
Window.set_config_flags([ConfigFlags.VSYNC_HINT, ConfigFlags.WINDOW_RESIZABLE])
Window.init(800, 600, "vsynced")
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L224) · [Window reference](/raylib/reference/window.html)

### `enum TraceLogLevel` {#tracelog-level}

Category: [System](#system-enums) · raylib: `enum TraceLogLevel`

8 log levels: `ALL = 0`, `TRACE`, `DEBUG`, `INFO`, `WARNING`, `ERROR`, `FATAL`, `NONE = 7`.

```iron
Window.set_trace_log_level(TraceLogLevel.WARNING)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L244) · [Window reference](/raylib/reference/window.html)

## Rendering enums {#render-enums}

### `enum BlendMode` {#blendmode}

Category: [Rendering](#render-enums) · raylib: `enum BlendMode`

8 blend modes: `ALPHA = 0` (default src α over dst), `ADDITIVE`, `MULTIPLIED`, `ADD_COLORS`, `SUBTRACT_COLORS`, `ALPHA_PREMULTIPLY`, `CUSTOM`, `CUSTOM_SEPARATE`.

```iron
Draw.begin_blend_mode(BlendMode.ADDITIVE)
-- draw glows on top
Draw.end_blend_mode()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L572) · [2D modes](/raylib/reference/draw2d.html#modes)

### `enum PixelFormat` {#pixelformat}

Category: [Rendering](#render-enums) · raylib: `enum PixelFormat`

24 formats: `UNCOMPRESSED_GRAYSCALE`, `UNCOMPRESSED_GRAY_ALPHA`, `UNCOMPRESSED_R5G6B5`, `UNCOMPRESSED_R8G8B8`, `UNCOMPRESSED_R8G8B8A8`, `UNCOMPRESSED_R32`, `UNCOMPRESSED_R32G32B32A32`, `COMPRESSED_DXT1_RGB`, `COMPRESSED_DXT3_RGBA`, `COMPRESSED_ETC1_RGB`, `COMPRESSED_ASTC_4x4_RGBA`, and more.

<!-- unreleased -->
```iron
val img = Image.load("assets/player.png").expect("Image.load")
val rgba = Image.format(img, PixelFormat.UNCOMPRESSED_R8G8B8A8)
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.load("assets/player.png")
val rgba = Image.format(img, PixelFormat.UNCOMPRESSED_R8G8B8A8)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L510) · [Textures reference](/raylib/reference/tex.html)

### `enum TextureFilter` {#texturefilter}

Category: [Rendering](#render-enums) · raylib: `enum TextureFilter`

6 filtering modes: `POINT = 0` (nearest-neighbour; pixel-art friendly), `BILINEAR`, `TRILINEAR`, `ANISOTROPIC_4X`, `ANISOTROPIC_8X`, `ANISOTROPIC_16X`.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L538) · [Textures reference](/raylib/reference/tex.html)

### `enum TextureWrap` {#texturewrap}

Category: [Rendering](#render-enums) · raylib: `enum TextureWrap`

4 wrap modes: `REPEAT = 0`, `CLAMP`, `MIRROR_REPEAT`, `MIRROR_CLAMP`.

<!-- unreleased -->
```iron
val tex = Texture.load("assets/player.png").expect("Texture.load")
Texture.set_wrap(tex, TextureWrap.CLAMP)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("assets/player.png")
Texture.set_wrap(tex, TextureWrap.CLAMP)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L548) · [Textures reference](/raylib/reference/tex.html)

### `enum CubemapLayout` {#cubemaplayout}

Category: [Rendering](#render-enums) · raylib: `enum CubemapLayout`

5 layouts for unpacking cubemap faces from a single `Image`: `AUTO_DETECT`, `LINE_VERTICAL`, `LINE_HORIZONTAL`, `CROSS_THREE_BY_FOUR`, `CROSS_FOUR_BY_THREE`.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L556) · [Textures reference](/raylib/reference/tex.html)

### `enum FontType` {#fonttype}

Category: [Rendering](#render-enums) · raylib: `enum FontType`

3 glyph atlas strategies: `DEFAULT = 0` (anti-aliased), `BITMAP` (no anti-aliasing), `SDF` (signed distance field — infinitely scalable).

```iron
-- Passed to Font.load_data as `type` param
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L565) · [Text reference](/raylib/reference/text.html)

### `enum NPatchLayout` {#npatchlayout}

Category: [Rendering](#render-enums) · raylib: `enum NPatchLayout`

3 layouts: `NINE_PATCH = 0`, `THREE_PATCH_VERTICAL`, `THREE_PATCH_HORIZONTAL`. <!-- unreleased -->The type of `NPatchInfo.layout`.<!-- /unreleased --><!-- released: `NPatchInfo.layout` is an `Int32` field: it takes the number, not the variant. -->

<!-- released:
```released iron
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(src, 8, 8, 8, 8, Int32(0))  -- NINE_PATCH
```
-->

<!-- unreleased -->
```iron
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(src, 8, 8, 8, 8, NPatchLayout.NINE_PATCH)
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(src, 8, 8, 8, 8, NPatchLayout.NINE_PATCH)
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L615) · [Textures reference](/raylib/reference/tex.html)

## Material & shader enums {#material-enums}

### `enum MaterialMapIndex` {#materialmapindex}

Category: [Material](#material-enums) · raylib: `enum MaterialMapIndex`

11 PBR channels: `ALBEDO` (raylib's diffuse map), `METALNESS` (raylib's specular map), `NORMAL`, `ROUGHNESS`, `OCCLUSION`, `EMISSION`, `HEIGHT`, `CUBEMAP`, `IRRADIANCE`, `PREFILTER`, `BRDF`.

<!-- unreleased -->
```iron
val mat = Material.default()
val tex = Texture.load("assets/player.png").expect("Texture.load")
Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
<!-- /unreleased -->
<!-- released:
```released iron
val mat = Material.default()
val tex = Texture.load("assets/player.png")
Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L435) · [Model reference](/raylib/reference/model.html)

### `enum ShaderLocationIndex` {#shaderlocationindex}

Category: [Material](#material-enums) · raylib: `enum ShaderLocationIndex`

30 built-in shader location slots: `VERTEX_POSITION`, `VERTEX_TEXCOORD01`, `VERTEX_NORMAL`, `VERTEX_TANGENT`, `VERTEX_COLOR`, `MATRIX_MVP`, `MATRIX_VIEW`, `MATRIX_PROJECTION`, `MATRIX_MODEL`, `MATRIX_NORMAL`, `VECTOR_VIEW`, `COLOR_DIFFUSE`, `COLOR_SPECULAR`, `COLOR_AMBIENT`, `MAP_ALBEDO`, `MAP_METALNESS`, `MATRIX_BONETRANSFORMS`, `VERTEX_INSTANCETRANSFORM`, ...

<!-- unreleased -->
```iron
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val loc = Shader.get_location(shader, "u_value")
if loc != null { Shader.set_location(shader, ShaderLocationIndex.MATRIX_MODEL, loc) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val shader = Shader.load("", "assets/effect.fs")
val loc = Shader.get_location(shader, "u_value")
Shader.set_location(shader, ShaderLocationIndex.MATRIX_MODEL, loc)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L450) · [Shader reference](/raylib/reference/shader.html)

### `enum ShaderUniformDataType` {#shaderuniformdatatype}

Category: [Material](#material-enums) · raylib: `enum ShaderUniformDataType`

13 uniform types for `Shader.set_value(...)`: `FLOAT = 0`, `VEC2`, `VEC3`, `VEC4`, `INT`, `IVEC2`, `IVEC3`, `IVEC4`, `UINT`, `UIVEC2`, `UIVEC3`, `UIVEC4`, `SAMPLER2D`.

<!-- unreleased -->
```iron
val fx = Shader.load("", "assets/effect.fs").expect("Shader.load")
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val loc = Shader.get_location(shader, "u_value")
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]
if loc != null { Shader.set_value(fx, loc, intensity_bytes, ShaderUniformDataType.FLOAT) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx = Shader.load("", "assets/effect.fs")
val shader = Shader.load("", "assets/effect.fs")
val loc = Shader.get_location(shader, "u_value")
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]
Shader.set_value(fx, loc, intensity_bytes, ShaderUniformDataType.FLOAT)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L484) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `enum ShaderAttributeDataType` {#shaderattributedatatype}

Category: [Material](#material-enums) · raylib: `enum ShaderAttributeDataType`

4 per-vertex attribute types: `FLOAT`, `VEC2`, `VEC3`, `VEC4`.

```iron
-- Attribute layout for custom mesh uploads
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L501) · [Shader reference](/raylib/reference/shader.html)

## Camera enums {#camera-enums}

### `enum CameraMode` {#cameramode}

Category: [Camera](#camera-enums) · raylib: `enum CameraMode`

5 modes for `Camera3D.update(cam, mode)`: `CUSTOM = 0`, `FREE`, `ORBITAL`, `FIRST_PERSON`, `THIRD_PERSON`.

```iron
var cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
cam = Camera3D.update(cam, CameraMode.ORBITAL)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L600) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `enum CameraProjection` {#cameraprojection}

Category: [Camera](#camera-enums) · raylib: `enum CameraProjection`

2 projection modes: `PERSPECTIVE = 0`, `ORTHOGRAPHIC = 1`.

> **Use these values directly**
>
> Pass `CameraProjection.PERSPECTIVE` or `CameraProjection.ORTHOGRAPHIC` directly to `Camera3D(...)`.

```iron
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val tgt = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val up = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
var cam = Camera3D(pos, tgt, up, Float32(45.0), CameraProjection.PERSPECTIVE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L609) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

<!-- unreleased -->
## Errors {#errors}

### `enum RaylibError` {#rayliberror}

Category: [Errors](#errors) · Iron's (no raylib counterpart)

Why raylib, the file system, the graphics driver or the sound device refused an operation. The [raylib guide](https://ironlang.dev/raylib/) says what each variant holds: `File`, `Unsupported`, `Decode`, `Empty`, `Gpu`, `ShaderCompile`, `ShaderLink`, `Platform`, `Rejected`, `AudioDeviceNotReady`, `AudioDeviceInit`, `AudioBuffer`, `NoFreeSlot`.

```iron
match Texture.load("assets/player.png") {
    Result.Ok(player) -> { player.unload() }
    Result.Err(e) -> {
        match e {
            RaylibError.File(cause) -> { println("the file: {cause}") }
            else -> { println("{e}") }
        }
    }
}
```

[Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L640) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/raylib/nowindow/failures.iron)
<!-- /unreleased -->

## See also {#see-also}

- [Types](/raylib/reference/types.html) — the 31 struct types that use these enums as fields or parameters.
- [Input](/raylib/reference/input.html) — live usage of KeyboardKey / MouseButton / GamepadButton / Gesture.
- [Textures & Images](/raylib/reference/tex.html) — PixelFormat / TextureFilter / TextureWrap / CubemapLayout in context.
- [Shaders](/raylib/reference/shader.html) — ShaderUniformDataType & ShaderLocationIndex usage.
