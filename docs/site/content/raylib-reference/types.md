<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Types reference**
>
> Field order matches raylib's C structs. Pointer-bearing fields such as `Image._data`, `Font._recs`, and `Font._glyphs` carry a leading underscore and are opaque from Iron — load and unload them through the binding and do not dereference them directly.<!-- unreleased --> A resource ends with a private `_held`, the number the binding gave it: a method called on a resource that was unloaded stops the program, and `is_valid()` is `false` for it.<!-- /unreleased -->

## Math types {#math}


### `Vector2(x: Float32, y: Float32) -> Vector2` {#vector2}

Category: [Math](#math) · raylib: `struct Vector2`

2D float vector. Used everywhere raylib needs a point, screen position, size, or 2D direction.

```iron
val origin: Vector2 = Vector2(Float32(400.0), Float32(300.0))
val v = Vector2.of(1.0, 2.0)  -- constructor sugar (Float32 auto-wrap)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L110) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Vector3(x: Float32, y: Float32, z: Float32) -> Vector3` {#vector3}

Category: [Math](#math) · raylib: `struct Vector3`

3D float vector. Camera positions, world coordinates, directions, cube sizes.

```iron
val position = Vector3(Float32(10.0), Float32(10.0), Float32(10.0))
val origin = Vector3.of(0.0, 0.0, 0.0)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L116) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `Vector4(x: Float32, y: Float32, z: Float32, w: Float32) -> Vector4` {#vector4}

Category: [Math](#math) · raylib: `struct Vector4`

4D float vector. Used by color normalization (`Color.normalize` returns a Vector4 in 0..1 range) and quaternion-compatible math.

```iron
val normalized = Color.normalize(RED)  -- Vector4(0.902, 0.161, 0.216, 1.0)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L123) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/raymath_smoke.iron)

### `Quaternion(x: Float32, y: Float32, z: Float32, w: Float32) -> Quaternion` {#quaternion}

Category: [Math](#math) · raylib: `typedef Vector4 Quaternion`

Rotation quaternion. `Quaternion.identity()` for no-rotation, `Quaternion.from_axis_angle(...)` / `Quaternion.slerp(...)` for interpolation.

```iron
val q = Quaternion.identity()
val r = Quaternion.from_axis_angle(Vector3(Float32(0.0), Float32(1.0), Float32(0.0)), Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L133) · [Math reference](/raylib/reference/math.html#quaternion)

### `Matrix(m0..m15: Float32)` {#matrix}

Category: [Math](#math) · raylib: `struct Matrix` (4x4 column-major)

4x4 transform matrix. Column-major (OpenGL convention). Use `Matrix.identity()` / `Matrix.perspective(...)` / `Matrix.look_at(...)` instead of hand-constructing.

```iron
val m = Matrix.identity()
val proj = Matrix.perspective(Float32(45.0), Float32(1.333), Float32(0.1), Float32(1000.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L173) · [Math reference](/raylib/reference/math.html#matrix)

### `Rectangle(x: Float32, y: Float32, width: Float32, height: Float32) -> Rectangle` {#rectangle}

Category: [Math](#math) · raylib: `struct Rectangle`

Axis-aligned rectangle. Used for texture regions, collision detection, hit testing.

```iron
val paddle = Rectangle(Float32(0), Float32(250), Float32(10), Float32(100))
val r = Rectangle.of(0.0, 0.0, 800.0, -600.0)  -- negative-h for Y-flip
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L193) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Color(r: UInt8, g: UInt8, b: UInt8, a: UInt8) -> Color` {#color}

Category: [Math](#math) · raylib: `struct Color`

4-byte RGBA color. 26 predeclared color constants are available (see [palette](/raylib/reference/tex.html#palette)); `Color.rgb` / `Color.rgba` provide constructor sugar.

```iron
val c = Color(230, 41, 55, 255)
val red = Color.rgb(UInt8(230), UInt8(41), UInt8(55))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L201) · [Palette reference](/raylib/reference/tex.html#palette)

## Rendering types {#rendering}

### `object Image` {#image}

Category: [Rendering](#rendering) · raylib: `struct Image`

CPU-side pixel buffer. Load from file, manipulate pixels, then `image.to_texture()` to upload to GPU.

<!-- unreleased -->
```iron
val img = Image.checked(Int32(256), Int32(256), Int32(16), Int32(16), RED, WHITE)
val tex = Image.to_texture(img).expect("Image.to_texture")
Image.unload(img)
```
<!-- /unreleased -->
<!-- released:
```released iron
val img = Image.checked(Int32(256), Int32(256), Int32(16), Int32(16), RED, WHITE)
val tex = Image.to_texture(img)
Image.unload(img)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L647) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `object Texture` {#texture}

Category: [Rendering](#rendering) · raylib: `struct Texture` (aka Texture2D)

GPU texture. Loaded via `Texture.load(path)` or `Image.to_texture(img)`. Drawn with `Texture.draw*` family.

<!-- unreleased -->
```iron
val tex = Texture.load("sprite.png").expect("Texture.load")
if Texture.is_valid(tex) {
    Texture.draw(tex, Int32(100), Int32(100), WHITE)
}
Texture.unload(tex)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("sprite.png")
if Texture.is_valid(tex) {
    Texture.draw(tex, Int32(100), Int32(100), WHITE)
}
Texture.unload(tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L661) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/texture_smoke.iron)

### `object RenderTexture` {#rendertexture}

Category: [Rendering](#rendering) · raylib: `struct RenderTexture` (aka RenderTexture2D)

Offscreen framebuffer. `RenderTexture.load(w, h)` creates one; `Draw.begin_texture_mode(rt)` routes draw calls to it. Access the color buffer as `rt.texture` (OpenGL RT is Y-flipped — use negative-height Rectangle when sampling).

<!-- unreleased -->
```iron
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
Draw.begin_texture_mode(rt)
Draw.clear(RAYWHITE)
Draw.end_texture_mode()
```
<!-- /unreleased -->
<!-- released:
```released iron
val rt = RenderTexture.load(Int32(800), Int32(600))
Draw.begin_texture_mode(rt)
Draw.clear(RAYWHITE)
Draw.end_texture_mode()
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L673) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `object NPatchInfo` {#npatchinfo}

Category: [Rendering](#rendering) · raylib: `struct NPatchInfo`

Nine-patch texture metadata — source rectangle + 4 border offsets + layout. Used by `Texture.draw_n_patch` for scalable UI panels.

<!-- released:
```released iron
val source_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(source_rec, 8, 8, 8, 8, Int32(0))  -- NINE_PATCH
```
-->

<!-- unreleased -->
```iron
val source_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(source_rec, 8, 8, 8, 8, NPatchLayout.NINE_PATCH)
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
val source_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val np = NPatchInfo(source_rec, 8, 8, 8, 8, NPatchLayout.NINE_PATCH)
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L681) · [Textures reference](/raylib/reference/tex.html)

### `object GlyphInfo` {#glyphinfo}

Category: [Rendering](#rendering) · raylib: `struct GlyphInfo`

Per-glyph metadata inside a loaded `Font`: codepoint, offset X/Y, advance, image. `Font.get_glyph_info(font, codepoint)` returns a glyph with an independent image. Call `g.image.unload()` after using it.

<!-- unreleased -->
```iron
val font = Font.load("assets/font.ttf").expect("Font.load")
val g = Font.get_glyph_info(font, Int32(0x41))  -- 'A'
if g != null { println("{g.advanceX}") }
```
<!-- /unreleased -->
<!-- released:
```released iron
val font = Font.load("assets/font.ttf")
val g = Font.get_glyph_info(font, Int32(0x41))  -- 'A'
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L692) · [Text reference](/raylib/reference/text.html)

### `object Font` {#font}

Category: [Rendering](#rendering) · raylib: `struct Font`

Font atlas + glyph table. `Font.default()` for the built-in bitmap font, `Font.load(path)` for TTF/OTF/FNT.

```iron
val font = Font.default()
Draw.text("Hello", Int32(10), Int32(10), Int32(20), WHITE)
Font.unload(font)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L704) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/text_smoke.iron)

## Camera types {#camera}

### `object Camera` (aka Camera2D) {#camera}

Category: [Camera](#camera) · raylib: `struct Camera2D`

2D camera with target / offset / rotation / zoom. Used with `Draw.begin_mode_2d(camera)` to apply a view transform to 2D draw calls.

```iron
val cam2 = Camera(Vector2(Float32(0.0), Float32(0.0)), Vector2(Float32(0.0), Float32(0.0)), Float32(0.0), Float32(1.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L723) · [2D modes](/raylib/reference/draw2d.html#modes)

### `object Camera3D` {#camera3d}

Category: [Camera](#camera) · raylib: `struct Camera3D`

3D camera with position, target, up, FOV, and projection mode. Pass to `Draw.begin_mode_3d(camera)` to render 3D.

```iron
var cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),  -- position
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),     -- target
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),     -- up
    Float32(45.0), CameraProjection.PERSPECTIVE  -- fovy, projection
)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L736) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

## Model types {#models}

### `object ModelSkeleton` {#modelskeleton}

Category: [Models](#models) · raylib: `struct ModelSkeleton`

raylib 6 skeleton header: bone count + bone table + bind-pose pointer. Embedded by `Model` and used by animation validation/update.

```iron
-- Usually inspected through model.skeleton
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L791) · [Animation reference](/raylib/reference/model.html#animation)

### `object Mesh` {#mesh}

Category: [Models](#models) · raylib: `struct Mesh`

Vertex buffer (positions / texcoords / normals / colors / indices / skinning data / runtime anim buffers). Generate procedurally via `Mesh.cube`, `Mesh.sphere`, etc.; upload to GPU via `mesh.upload(dynamic)`.

```iron
val cube = Mesh.cube(Float32(2.0), Float32(2.0), Float32(2.0))
val model = Model.from_mesh(cube)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L800) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `object Shader` {#shader}

Category: [Models](#models) · raylib: `struct Shader`

GLSL program. `Shader.load(vs_path, fs_path)` for file-based; `Shader.load_from_memory(vs, fs)` for inline. Pass an empty VS path to use raylib's built-in.

<!-- unreleased -->
```iron
val fx = Shader.load("", "tests/assets/shaders/grayscale.fs").expect("Shader.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx = Shader.load("", "tests/assets/shaders/grayscale.fs")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L820) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `object MaterialMap` {#materialmap}

Category: [Models](#models) · raylib: `struct MaterialMap`

Texture slot + color tint + float value. One per `MaterialMapIndex` channel (diffuse, normal, roughness, ...).

<!-- unreleased -->
```iron
val mat = Material.default()
val tex = Texture.load("assets/player.png").expect("Texture.load")
-- Set by Material.set_texture; rarely built manually
Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
<!-- /unreleased -->
<!-- released:
```released iron
val mat = Material.default()
val tex = Texture.load("assets/player.png")
-- Set by Material.set_texture; rarely built manually
Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L826) · [Model reference](/raylib/reference/model.html)

### `object Material` {#material}

Category: [Models](#models) · raylib: `struct Material`

Shader + set of 12 MaterialMaps + 4 float params. `Material.default()` for a passthrough material.

```iron
val mat = Material.default()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L834) · [Model reference](/raylib/reference/model.html)

### `object Model` {#model}

Category: [Models](#models) · raylib: `struct Model`

Meshes + materials + embedded `ModelSkeleton` + runtime pose/matrix pointers + transform. Load from .obj/.gltf/.glb/.iqm/.vox/.m3d via `Model.load(path)`.

<!-- unreleased -->
```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val model = Model.load("tests/assets/models/cube.obj").expect("Model.load")
if Model.is_valid(model) {
    Model.draw(model, origin, Float32(1.0), WHITE)
}
```
<!-- /unreleased -->
<!-- released:
```released iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val model = Model.load("tests/assets/models/cube.obj")
if Model.is_valid(model) {
    Model.draw(model, origin, Float32(1.0), WHITE)
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L845) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

### `object ModelAnimation` {#modelanimation}

Category: [Models](#models) · raylib: `struct ModelAnimation`

Skeletal animation clip — name + bone count + keyframe-pose table. Load via `ModelAnimation.load(path)`; drive via `Model.update_animation(m, a, frame)` or `update_animation_ex(...)`.

<!-- unreleased -->
```iron
val anims: [ModelAnimation] = ModelAnimation.load("character.iqm").expect("ModelAnimation.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val anims: [ModelAnimation] = ModelAnimation.load("character.iqm")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L859) · [Animation reference](/raylib/reference/model.html#animation)

### `object Transform` {#transform}

Category: [Models](#models) · raylib: `struct Transform`

Translation Vector3 + rotation Quaternion + scale Vector3. Used per-bone in ModelAnimation frame poses.

```iron
val translation = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val rotation = Quaternion(Float32(0.0), Float32(0.0), Float32(0.0), Float32(1.0))
val scale = Vector3(Float32(1.0), Float32(1.0), Float32(1.0))
val t = Transform(translation, rotation, scale)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L745) · [Math reference](/raylib/reference/math.html)

### `object BoneInfo` {#boneinfo}

Category: [Models](#models) · raylib: `struct BoneInfo`

Bone name (fixed 32-char array) + parent index. Skeleton structure for skinned meshes.

```iron
-- BoneInfo is usually populated from loaded ModelAnimation data
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L753) · [Model reference](/raylib/reference/model.html)

## Geometry types {#geometry}

### `object Ray` {#ray}

Category: [Geometry](#geometry) · raylib: `struct Ray`

Origin + direction. Core primitive for mouse picking, raycasting collision, camera-world queries.

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val bbox = BoundingBox(Vector3(Float32(-1.0), Float32(-1.0), Float32(-1.0)), Vector3(Float32(1.0), Float32(1.0), Float32(1.0)))
val ray = Camera3D.screen_to_world_ray(cam, Mouse.get_position())
val hit = Ray.hit_box(ray, bbox)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L902) · [Collision reference](/raylib/reference/coll.html#3d)

### `object RayCollision` {#raycollision}

Category: [Geometry](#geometry) · raylib: `struct RayCollision`

Result of a ray hit test — hit/distance/point/normal.

```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val bbox = BoundingBox(Vector3(Float32(-1.0), Float32(-1.0), Float32(-1.0)), Vector3(Float32(1.0), Float32(1.0), Float32(1.0)))
val hit = Ray.hit_box(ray, bbox)
if hit.hit {
    -- inspect hit.distance, hit.point, hit.normal
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L909) · [Collision reference](/raylib/reference/coll.html#3d)

### `object BoundingBox` {#boundingbox}

Category: [Geometry](#geometry) · raylib: `struct BoundingBox`

Axis-aligned min/max Vector3 pair. Compute via `Mesh.bounding_box(mesh)` / `Model.bounding_box(model)`.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
val bbox = Model.bounding_box(model)
Draw.bounding_box(bbox, GREEN)
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
val bbox = Model.bounding_box(model)
Draw.bounding_box(bbox, GREEN)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L917) · [3D Drawing reference](/raylib/reference/draw3d.html)

## Audio types {#audio}

### `object Wave` {#wave}

Category: [Audio](#audio) · raylib: `struct Wave`

CPU-side PCM samples + metadata. `Wave.load(path)` loads from WAV/OGG/MP3/FLAC/QOA/XM/MOD. Convert to a `Sound` via `Wave.to_sound(w)`.

<!-- unreleased -->
```iron
val w = Wave.load("tests/assets/bounce.wav").expect("Wave.load")
val s = Wave.to_sound(w).expect("Wave.to_sound")
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("tests/assets/bounce.wav")
val s = Wave.to_sound(w)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L923) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `object AudioStream` {#audiostream}

Category: [Audio](#audio) · raylib: `struct AudioStream`

Low-level streaming audio — you supply samples per-frame via `AudioStream.update(stream, data, count)`. Used by Music internally; useful for synthesis.

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(16), UInt32(2)).expect("AudioStream.load")
AudioStream.play(st)
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(16), UInt32(2))
AudioStream.play(st)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L934) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `object Sound` {#sound}

Category: [Audio](#audio) · raylib: `struct Sound`

GPU-side short sound effect. `Sound.load(path)` for one-shots; `Sound.alias(source)` for independently-playing copies.

<!-- unreleased -->
```iron
val bounce = Sound.load("tests/assets/bounce.wav").expect("Sound.load")
Sound.play(bounce)
```
<!-- /unreleased -->
<!-- released:
```released iron
val bounce = Sound.load("tests/assets/bounce.wav")
val _ = Sound.play(bounce)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L943) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `object Music` {#music}

Category: [Audio](#audio) · raylib: `struct Music`

Long streaming audio (BGM). `Music.load(path)` to open, `Music.update(m)` every frame to feed the buffer.

<!-- unreleased -->
```iron
val bgm = Music.load("tests/assets/loop.ogg").expect("Music.load")
Music.play(bgm)
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("tests/assets/loop.ogg")
val _ = Music.play(bgm)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L950) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## File types {#files}

### `object FilePathList` {#filepathlist}

Category: [Files](#files) · raylib: `struct FilePathList`

Directory listing — count + path array. Returned by `Files.list` / `Files.list_ex`; remember to `Files.unload_list(list)`. `FilePathList.count(list)` is the number of paths and `FilePathList.get(list, index)` is one of them.<!-- unreleased --> Removed: `Files.load_dropped` returns `[String]`, and `IO.list_files` lists a directory.<!-- /unreleased -->


<!-- unreleased -->
```iron
val dropped: [String] = Files.load_dropped()
```
<!-- /unreleased -->
<!-- released:
```released iron
val list = Files.list("tests/assets")
Files.unload_list(list)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L960) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/files_smoke.iron)

## Float buffer types {#support}

### `object Float3` {#float3}

Category: [Support](#support) · raylib: `float v[3]` packed struct

3-float buffer for shader uniform upload. Produced by `Vector3.to_float_v(v)`.

```iron
val v = Vector3(Float32(1.0), Float32(2.0), Float32(3.0))
val packed = Vector3.to_float_v(v)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L144) · [Shader reference](/raylib/reference/shader.html)

### `object Float16` {#float16}

Category: [Support](#support) · raylib: `float v[16]` packed struct

16-float buffer for matrix uniform upload. Produced by `Matrix.to_float_v(m)`.

```iron
val m = Matrix.identity()
val packed = Matrix.to_float_v(m)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L150) · [Shader reference](/raylib/reference/shader.html)

## Constructor sugar {#constructors}

Iron's `raylib.iron` ships five ergonomic constructors that auto-wrap primitive literals in their ABI types:


### `Color.rgb(r: UInt8, g: UInt8, b: UInt8) -> Color` {#color-rgb}

Category: [Constructor sugar](#constructors) · shortcut for `Color(r, g, b, 255)`

3-component color constructor — alpha defaults to 255 (fully opaque).

```iron
val c = Color.rgb(UInt8(230), UInt8(41), UInt8(55))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1339) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Color.rgba(r: UInt8, g: UInt8, b: UInt8, a: UInt8) -> Color` {#color-rgba}

Category: [Constructor sugar](#constructors) · shortcut for `Color(r, g, b, a)`

4-component color constructor with explicit alpha.

```iron
val translucent = Color.rgba(UInt8(255), UInt8(0), UInt8(0), UInt8(128))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1340) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Vector2.of(x: Float32, y: Float32) -> Vector2` {#vector2-of}

Category: [Constructor sugar](#constructors) · shortcut for `Vector2(Float32(x), Float32(y))`

Accepts bare literals — skips the explicit `Float32(...)` wrap.

```iron
val v = Vector2.of(1.0, 2.0)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1109) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Vector3.of(x: Float32, y: Float32, z: Float32) -> Vector3` {#vector3-of}

Category: [Constructor sugar](#constructors) · shortcut for `Vector3(Float32(x), Float32(y), Float32(z))`

Accepts bare literals.

```iron
val origin = Vector3.of(0.0, 0.0, 0.0)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1162) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

### `Rectangle.of(x: Float32, y: Float32, width: Float32, height: Float32) -> Rectangle` {#rectangle-of}

Category: [Constructor sugar](#constructors) · shortcut for `Rectangle(Float32(x), Float32(y), Float32(w), Float32(h))`

Accepts bare literals.

```iron
val r = Rectangle.of(0.0, 0.0, 800.0, -600.0)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2845) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/raylib_showcase/raylib_showcase.iron)

## Design notes {#design-notes}

> **Field order matches raylib**
>
> Every Iron `object` above is a struct with fields in the same order as raylib's C definition. `sizeof(Iron_Vector2)` equals `sizeof(Vector2)`; `memcpy` at the FFI boundary is safe in both directions.

> **Opaque pointer fields**
>
> Fields like `Image.data` (`void *`), `Texture.id` (`unsigned int`), `Font.glyphs` (`GlyphInfo *`) are present in the Iron struct for ABI-identity but are opaque to Iron code — do not dereference. Use the binding's accessor methods instead (e.g., `Image.load_colors(img)` instead of poking `img.data`).

## See also {#see-also}

- [Enums](/raylib/reference/enums.html) — the 22 raylib enums used as parameters (KeyboardKey, MouseButton, PixelFormat, ShaderUniformDataType, ...).
- [Math reference](/raylib/reference/math.html) — operations on Vector2/3/4, Matrix, Quaternion.
- [Textures & Images](/raylib/reference/tex.html) — loading, generating, drawing, palette.
- [Models & Meshes](/raylib/reference/model.html) — Mesh / Material / Model / ModelAnimation operations.
