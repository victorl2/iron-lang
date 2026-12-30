<!-- doctest-imports: raylib io -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Shader reference**
>
> GLSL shader loading, uniform + attribute location resolution, per-type `set_value`, render-texture composition.

## Shader lifecycle {#lifecycle}

### `Shader.load(vs_path: String, fs_path: String) -> Shader` {#shader-load}

Category: [Lifecycle](#lifecycle) · raylib: `LoadShader`

Load vertex + fragment stages from files. Pass `""` for either to use raylib's built-in default stage (common for full-screen post-FX).<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[Shader, RaylibError]`: `ShaderCompile(stage, log)` and `ShaderLink(log)` carry the driver's log, and raylib's default shader does not stand in for one that failed.<!-- /unreleased -->

<!-- unreleased -->
```iron
val fx_grayscale = Shader.load("", "tests/assets/shaders/grayscale.fs").expect("Shader.load")
val fx_invert    = Shader.load("", "tests/assets/shaders/invert.fs").expect("Shader.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx_grayscale = Shader.load("", "tests/assets/shaders/grayscale.fs")
val fx_invert    = Shader.load("", "tests/assets/shaders/invert.fs")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3501) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.load_from_memory(vs_code: String, fs_code: String) -> Shader` {#shader-load-from-memory}

Category: [Lifecycle](#lifecycle) · raylib: `LoadShaderFromMemory`

Load shader from inline GLSL strings. Useful for embedded/codegen'd shaders.<!-- unreleased --> It needs a window: called when none is open it stops the program with a message. Returns `Result[Shader, RaylibError]`: `ShaderCompile(stage, log)` and `ShaderLink(log)` carry the driver's log, and raylib's default shader does not stand in for one that failed.<!-- /unreleased -->

<!-- unreleased -->
```iron
val vs_src = IO.read_file("assets/effect.vs").expect("IO.read_file")
val fs_src = IO.read_file("assets/effect.fs").expect("IO.read_file")
val s = Shader.load_from_memory(vs_src, fs_src).expect("Shader.load_from_memory")
```
<!-- /unreleased -->
<!-- released:
```released iron
val vs_src = Files.load_text("assets/effect.vs")
val fs_src = Files.load_text("assets/effect.fs")
val s = Shader.load_from_memory(vs_src, fs_src)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3503) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.is_valid(shader) -> Bool / Shader.unload(shader)` {#shader-is-valid}

Category: [Lifecycle](#lifecycle) · raylib: `IsShaderValid / UnloadShader`

Validity guard + release GL program object.

<!-- unreleased -->
```iron
val fx_invert = Shader.load("", "assets/invert.fs").expect("Shader.load")
if Shader.is_valid(fx_invert) { Shader.unload(fx_invert) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx_invert = Shader.load("", "assets/invert.fs")
if Shader.is_valid(fx_invert) { Shader.unload(fx_invert) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3504) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

## Locations {#location}

### `Shader.get_location(shader, uniform_name: String) -> Int32` {#shader-get-location}

Category: [Locations](#location) · raylib: `GetShaderLocation`

Resolve a uniform by name. Returns -1 if the uniform doesn't exist; raylib ignores `set_value` calls at -1.<!-- unreleased --> Returns `Int32?`: `null` for a uniform the shader does not use.<!-- /unreleased -->

<!-- unreleased -->
```iron
val fx_invert = Shader.load("", "assets/invert.fs").expect("Shader.load")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")
if loc_intensity != null { println("u_intensity is at {loc_intensity}") }
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx_invert = Shader.load("", "assets/invert.fs")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3510) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.get_location_attrib(shader, attrib_name: String) -> Int32` {#shader-get-location-attrib}

Category: [Locations](#location) · raylib: `GetShaderLocationAttrib`

Resolve per-vertex attribute by name (for custom mesh layouts).<!-- unreleased --> Returns `Int32?`: `null` for an attribute the shader does not use.<!-- /unreleased -->

<!-- unreleased -->
```iron
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val attr = Shader.get_location_attrib(shader, "a_custom")
if attr != null { println("a_custom is at {attr}") }
```
<!-- /unreleased -->
<!-- released:
```released iron
val shader = Shader.load("", "assets/effect.fs")
val attr = Shader.get_location_attrib(shader, "a_custom")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3512) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_location(shader, index: ShaderLocationIndex, loc: Int32)` {#shader-set-location}

Category: [Locations](#location) · raylib: Iron-side helper (no raylib call)

Manually set one of the 30 built-in shader locations in `Shader.locs[]`. Rare — raylib auto-populates standard locations when you `Shader.load`.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3516) · [ShaderLocationIndex enum](/raylib/reference/enums.html#shaderlocationindex)

## Uniform setters {#uniforms}

### `Shader.set_value(shader, loc: Int32, value: [UInt8], data_type: ShaderUniformDataType)` {#shader-set-value}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValue`

Write single uniform by byte buffer. Use `data_type` to tell raylib how to unpack (FLOAT / VEC2 / VEC3 / VEC4 / INT / IVEC2 / IVEC3 / IVEC4 / UINT / UIVEC2 / UIVEC3 / UIVEC4 / SAMPLER2D).

<!-- unreleased -->
```iron
val fx_invert = Shader.load("", "assets/invert.fs").expect("Shader.load")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")
-- Float32(1.0) IEEE-754 LE = [0x00, 0x00, 0x80, 0x3F]
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]
if loc_intensity != null { Shader.set_value(fx_invert, loc_intensity, intensity_bytes, ShaderUniformDataType.FLOAT) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx_invert = Shader.load("", "assets/invert.fs")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")
-- Float32(1.0) IEEE-754 LE = [0x00, 0x00, 0x80, 0x3F]
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]
Shader.set_value(fx_invert, loc_intensity, intensity_bytes, ShaderUniformDataType.FLOAT)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3521) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.set_value_v(shader, loc, values: [UInt8], data_type, count: Int32)` {#shader-set-value-v}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueV`

Uniform array setter — write `count` elements of `data_type` starting at `loc`.

<!-- unreleased -->
```iron
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val loc = Shader.get_location(shader, "u_value")
var data = IO.read_file("assets/colors.bin").expect("IO.read_file")
val packed = data.bytes().to_list()
if loc != null { Shader.set_value_v(shader, loc, packed, ShaderUniformDataType.VEC4, Int32(4)) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val shader = Shader.load("", "assets/effect.fs")
val loc = Shader.get_location(shader, "u_value")
val packed: [UInt8] = Files.load_data("assets/colors.bin")
Shader.set_value_v(shader, loc, packed, ShaderUniformDataType.VEC4, Int32(4))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3523) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_value_matrix(shader, loc: Int32, mat: Matrix)` {#shader-set-value-matrix}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueMatrix`

Matrix-typed uniform (mat4).

<!-- unreleased -->
```iron
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val loc_model = Shader.get_location(shader, "matModel")
if loc_model != null { Shader.set_value_matrix(shader, loc_model, Matrix.identity()) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val shader = Shader.load("", "assets/effect.fs")
val loc_model = Shader.get_location(shader, "matModel")
Shader.set_value_matrix(shader, loc_model, Matrix.identity())
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3525) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_value_texture(shader, loc: Int32, tex: Texture)` {#shader-set-value-texture}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueTexture`

Bind a sampler2D uniform to a texture handle.

<!-- unreleased -->
```iron
val shader = Shader.load("", "assets/effect.fs").expect("Shader.load")
val loc_bg = Shader.get_location(shader, "u_background")
val background_tex = Texture.load("assets/background.png").expect("Texture.load")
if loc_bg != null { Shader.set_value_texture(shader, loc_bg, background_tex) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val shader = Shader.load("", "assets/effect.fs")
val loc_bg = Shader.get_location(shader, "u_background")
val background_tex = Texture.load("assets/background.png")
Shader.set_value_texture(shader, loc_bg, background_tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3527) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

## Shader mode {#mode}

### `Draw.begin_shader_mode(shader: Shader) / end_shader_mode()` {#draw-shader-mode}

Category: [Mode](#mode) · raylib: `BeginShaderMode / EndShaderMode` (cross-ref to [draw2d](/raylib/reference/draw2d.html#modes))

Route subsequent draws through `shader`'s fragment stage. Pair with `Draw.begin_texture_mode` for RenderTexture composition.

<!-- unreleased -->
```iron
val fx_invert = Shader.load("", "assets/invert.fs").expect("Shader.load")
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
val src_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0))
Draw.begin_shader_mode(fx_invert)
Texture.draw_rec(rt.texture, src_rec, Vector2.zero(), WHITE)
Draw.end_shader_mode()
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx_invert = Shader.load("", "assets/invert.fs")
val rt = RenderTexture.load(Int32(800), Int32(600))
val src_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0))
Draw.begin_shader_mode(fx_invert)
Texture.draw_rec(rt.texture, src_rec, Vector2.zero(), WHITE)
Draw.end_shader_mode()
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2474) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

## Composition example {#composition}

Full post-FX pipeline — render 3D scene to an offscreen RenderTexture, then draw that texture full-screen through a fragment shader. See the [guide's post-FX tutorial](/raylib/#post-fx-the-shader-pipeline) for the step-by-step walkthrough.

<!-- unreleased -->
```iron
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val model = Model.load("assets/ship.obj").expect("Model.load")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val active_shader = Shader.load("", "assets/invert.fs").expect("Shader.load")
-- Pass 1: offscreen 3D render
Draw.begin_texture_mode(rt)
Draw.clear(RAYWHITE)
Draw.begin_mode_3d(cam)
Model.draw(model, origin, Float32(1.0), WHITE)
Draw.end_mode_3d()
Draw.end_texture_mode()

-- Pass 2: draw RenderTexture through post-FX shader
Draw.begin()
Draw.clear(BLACK)
Draw.begin_shader_mode(active_shader)
-- Y-flip via negative-height Rectangle
Texture.draw_rec(
    rt.texture,
    Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0)),
    Vector2.zero(),
    WHITE
)
Draw.end_shader_mode()
Draw.end()
```
<!-- /unreleased -->
<!-- released:
```released iron
val rt = RenderTexture.load(Int32(800), Int32(600))
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val model = Model.load("assets/ship.obj")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val active_shader = Shader.load("", "assets/invert.fs")
-- Pass 1: offscreen 3D render
Draw.begin_texture_mode(rt)
Draw.clear(RAYWHITE)
Draw.begin_mode_3d(cam)
Model.draw(model, origin, Float32(1.0), WHITE)
Draw.end_mode_3d()
Draw.end_texture_mode()

-- Pass 2: draw RenderTexture through post-FX shader
Draw.begin()
Draw.clear(BLACK)
Draw.begin_shader_mode(active_shader)
-- Y-flip via negative-height Rectangle
Texture.draw_rec(
    rt.texture,
    Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0)),
    Vector2.zero(),
    WHITE
)
Draw.end_shader_mode()
Draw.end()
```
-->

GLSL fragment sources live at [tests/assets/shaders/](https://github.com/victorl2/iron-lang/tree/main/tests/assets/shaders) — grayscale.fs, invert.fs, and friends.

## See also {#see-also}

- [Shader type](/raylib/reference/types.html#shader).
- [ShaderUniformDataType](/raylib/reference/enums.html#shaderuniformdatatype), [ShaderLocationIndex](/raylib/reference/enums.html#shaderlocationindex), [ShaderAttributeDataType](/raylib/reference/enums.html#shaderattributedatatype) enums.
- [RenderTexture](/raylib/reference/tex.html#texture-load) — offscreen framebuffers.
- [2D modes](/raylib/reference/draw2d.html#modes) — `begin_shader_mode` / `end_shader_mode`.
- [Guide → Post-FX pipeline](/raylib/#post-fx-the-shader-pipeline).
