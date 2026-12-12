> **Shader reference**
>
> GLSL shader loading, uniform + attribute location resolution, per-type `set_value`, render-texture composition.

## Shader lifecycle {#lifecycle}

### `Shader.load(vs_path: String, fs_path: String) -> Shader` {#shader-load}

Category: [Lifecycle](#lifecycle) · raylib: `LoadShader`

Load vertex + fragment stages from files. Pass `""` for either to use raylib's built-in default stage (common for full-screen post-FX).

```iron
val fx_grayscale = Shader.load("", "tests/assets/shaders/grayscale.fs")
val fx_invert    = Shader.load("", "tests/assets/shaders/invert.fs")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3113) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.load_from_memory(vs_code: String, fs_code: String) -> Shader` {#shader-load-from-memory}

Category: [Lifecycle](#lifecycle) · raylib: `LoadShaderFromMemory`

Load shader from inline GLSL strings. Useful for embedded/codegen'd shaders.

```iron
val s = Shader.load_from_memory(vs_src, fs_src)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3114) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.is_valid(shader) -> Bool / Shader.unload(shader)` {#shader-is-valid}

Category: [Lifecycle](#lifecycle) · raylib: `IsShaderValid / UnloadShader`

Validity guard + release GL program object.

```iron
if Shader.is_valid(fx_invert) { Shader.unload(fx_invert) }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3116) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

## Locations {#location}

### `Shader.get_location(shader, uniform_name: String) -> Int32` {#shader-get-location}

Category: [Locations](#location) · raylib: `GetShaderLocation`

Resolve a uniform by name. Returns -1 if the uniform doesn't exist; raylib ignores `set_value` calls at -1.

```iron
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3121) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.get_location_attrib(shader, attrib_name: String) -> Int32` {#shader-get-location-attrib}

Category: [Locations](#location) · raylib: `GetShaderLocationAttrib`

Resolve per-vertex attribute by name (for custom mesh layouts).

```iron
val attr = Shader.get_location_attrib(shader, "a_custom")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3122) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_location(shader, index: ShaderLocationIndex, loc: Int32)` {#shader-set-location}

Category: [Locations](#location) · raylib: Iron-side helper (no raylib call)

Manually set one of the 30 built-in shader locations in `Shader.locs[]`. Rare — raylib auto-populates standard locations when you `Shader.load`.

```iron
Shader.set_location(shader, ShaderLocationIndex.MATRIX_MODEL, loc)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3126) · [ShaderLocationIndex enum](/raylib/reference/enums.html#shaderlocationindex)

## Uniform setters {#uniforms}

### `Shader.set_value(shader, loc: Int32, value: [UInt8], data_type: ShaderUniformDataType)` {#shader-set-value}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValue`

Write single uniform by byte buffer. Use `data_type` to tell raylib how to unpack (FLOAT / VEC2 / VEC3 / VEC4 / INT / IVEC2 / IVEC3 / IVEC4 / UINT / UIVEC2 / UIVEC3 / UIVEC4 / SAMPLER2D).

```iron
-- Float32(1.0) IEEE-754 LE = [0x00, 0x00, 0x80, 0x3F]
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]
Shader.set_value(fx_invert, loc_intensity, intensity_bytes, ShaderUniformDataType.FLOAT)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3131) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Shader.set_value_v(shader, loc, values: [UInt8], data_type, count: Int32)` {#shader-set-value-v}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueV`

Uniform array setter — write `count` elements of `data_type` starting at `loc`.

```iron
Shader.set_value_v(shader, loc, packed, ShaderUniformDataType.VEC4, Int32(4))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3132) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_value_matrix(shader, loc: Int32, mat: Matrix)` {#shader-set-value-matrix}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueMatrix`

Matrix-typed uniform (mat4).

```iron
Shader.set_value_matrix(shader, loc_model, Matrix.identity())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3133) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

### `Shader.set_value_texture(shader, loc: Int32, tex: Texture)` {#shader-set-value-texture}

Category: [Uniforms](#uniforms) · raylib: `SetShaderValueTexture`

Bind a sampler2D uniform to a texture handle.

```iron
Shader.set_value_texture(shader, loc_bg, background_tex)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L3134) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/shaders_smoke.iron)

## Shader mode {#mode}

### `Draw.begin_shader_mode(shader: Shader) / end_shader_mode()` {#draw-shader-mode}

Category: [Mode](#mode) · raylib: `BeginShaderMode / EndShaderMode` (cross-ref to [draw2d](/raylib/reference/draw2d.html#modes))

Route subsequent draws through `shader`'s fragment stage. Pair with `Draw.begin_texture_mode` for RenderTexture composition.

```iron
Draw.begin_shader_mode(fx_invert)
Texture.draw_rec(rt.texture, src_rec, Vector2.zero(), WHITE)
Draw.end_shader_mode()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2238) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

## Composition example {#composition}

Full post-FX pipeline — render 3D scene to an offscreen RenderTexture, then draw that texture full-screen through a fragment shader. See the [guide's post-FX tutorial](/raylib/#post-fx-the-shader-pipeline) for the step-by-step walkthrough.

```iron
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
    Rectangle.of(0.0, 0.0, 800.0, -600.0),
    Vector2.zero(),
    WHITE
)
Draw.end_shader_mode()
Draw.end()
```

GLSL fragment sources live at [tests/assets/shaders/](https://github.com/victorl2/iron-lang/tree/main/tests/assets/shaders) — grayscale.fs, invert.fs, and friends.

## See also {#see-also}

- [Shader type](/raylib/reference/types.html#shader).
- [ShaderUniformDataType](/raylib/reference/enums.html#shaderuniformdatatype), [ShaderLocationIndex](/raylib/reference/enums.html#shaderlocationindex), [ShaderAttributeDataType](/raylib/reference/enums.html#shaderattributedatatype) enums.
- [RenderTexture](/raylib/reference/tex.html#texture-load) — offscreen framebuffers.
- [2D modes](/raylib/reference/draw2d.html#modes) — `begin_shader_mode` / `end_shader_mode`.
- [Guide → Post-FX pipeline](/raylib/#post-fx-the-shader-pipeline).
