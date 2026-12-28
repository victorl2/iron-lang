<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Model reference**
>
> Model loading, mesh generation, material setup, skeletal animation, billboards, bounding boxes. The 45 model, mesh, material, animation and billboard methods of the binding.

## Model lifecycle {#lifecycle}

### `Model.load(file_name: String) -> Model` {#model-load}

Category: [Lifecycle](#lifecycle) · raylib: `LoadModel`

Load .obj / .gltf / .glb / .iqm / .vox / .m3d. Check with `Model.is_valid`; pair with `unload`.<!-- unreleased --> Returns `Result[Model, RaylibError]`. A texture or `.mtl` file that is missing is not an error: the model has the default material.<!-- /unreleased -->

<!-- unreleased -->
```iron
val model = Model.load("tests/assets/models/cube.obj").expect("Model.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("tests/assets/models/cube.obj")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3343) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

### `Model.from_mesh(mesh: Mesh) -> Model` {#model-from-mesh}

Category: [Lifecycle](#lifecycle) · raylib: `LoadModelFromMesh`

Wrap a procedurally generated `Mesh` in a `Model`. Useful as a fallback when `Model.load` fails.

```iron
val fallback = Model.from_mesh(Mesh.cube(Float32(2.0), Float32(2.0), Float32(2.0)))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3345) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

### `Model.is_valid(model) -> Bool / Model.unload(model)` {#model-is-valid}

Category: [Lifecycle](#lifecycle) · raylib: `IsModelValid / UnloadModel`

Validity guard + release meshes + materials.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
if Model.is_valid(model) { Model.unload(model) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
if Model.is_valid(model) { Model.unload(model) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3346) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Model query {#model-query}

### `Model.bounding_box(model: Model) -> BoundingBox` {#model-bounding-box}

Category: [Query](#model-query) · raylib: `GetModelBoundingBox`

Axis-aligned bounding box covering all meshes.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3352) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

## Model draw {#model-draw}

### `Model.draw(model, position, scale, tint) / draw_ex(model, position, rotation_axis, rotation_angle, scale: Vector3, tint)` {#model-draw}

Category: [Draw](#model-draw) · raylib: `DrawModel / DrawModelEx`

Render filled model. `_ex` takes axis-angle rotation + per-axis scale.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Model.draw(model, origin, Float32(1.0), WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Model.draw(model, origin, Float32(1.0), WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3356) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

### `Model.draw_wires / draw_wires_ex` {#model-draw-wires}

Category: [Draw](#model-draw) · raylib: `DrawModelWires / DrawModelWiresEx`

Wireframe renders with matching `_ex` rotation/scale variants.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Model.draw_wires(model, origin, Float32(1.0), BLACK)
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Model.draw_wires(model, origin, Float32(1.0), BLACK)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3358) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

## Mesh operations {#mesh-ops}

### `Mesh.upload(mesh, dynamic: Bool) -> Mesh / update_buffer(mesh, index, data: [UInt8], data_size, offset)` {#mesh-upload}

Category: [Operations](#mesh-ops) · raylib: `UploadMesh / UpdateMeshBuffer`

Create GPU VBO/VAO; update buffer contents (dynamic meshes).<!-- unreleased --> `update_buffer` stops the program for an index outside 0 to 6 or a negative offset.<!-- /unreleased -->

```iron
val mesh = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
var m = Mesh.upload(mesh, false)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3384) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Mesh.unload(mesh) / export(mesh, file_name) -> Bool / export_as_code(mesh, file_name) -> Bool` {#mesh-unload}

Category: [Operations](#mesh-ops) · raylib: `UnloadMesh / ExportMesh / ExportMeshAsCode`

Release + write mesh to .obj or embed as C source.<!-- unreleased --> `export` and `export_as_code` return `Result[Void, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val cube = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
Mesh.export(cube, "cube.obj").expect("export")
```
<!-- /unreleased -->
<!-- released:
```released iron
val cube = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
Mesh.export(cube, "cube.obj")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3386) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Mesh.bounding_box(mesh) -> BoundingBox / gen_tangents(mesh) -> Mesh` {#mesh-bounding-box}

Category: [Operations](#mesh-ops) · raylib: `GetMeshBoundingBox / GenMeshTangents`

Compute AABB; generate tangent vectors (required for normal-mapped materials).

```iron
val mesh = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
var m = Mesh.gen_tangents(mesh)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3389) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Mesh draw {#mesh-draw}

### `Mesh.draw(mesh, material, transform: Matrix)` {#mesh-draw}

Category: [Mesh draw](#mesh-draw) · raylib: `DrawMesh`

Draw a single mesh with explicit material + world transform. Low-level alternative to `Model.draw`.

```iron
val cube_mesh = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
val mat = Material.default()
Mesh.draw(cube_mesh, mat, Matrix.identity())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3399) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Mesh.draw_instanced(mesh, material, transforms: [Matrix], instances: Int32)` {#mesh-draw-instanced}

Category: [Mesh draw](#mesh-draw) · raylib: `DrawMeshInstanced`

Instanced draw — one mesh, many transforms per drawcall.

```iron
val mesh = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
val mat = Material.default()
val transforms: [Matrix] = [
    Matrix.translate(Float32(0.0), Float32(0.0), Float32(0.0)),
    Matrix.translate(Float32(2.0), Float32(0.0), Float32(0.0))
]
Mesh.draw_instanced(mesh, mat, transforms, Int32(transforms.len()))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3403) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Mesh generation {#mesh-gen}

### `Mesh.cube(width, height, length: Float32) -> Mesh` {#mesh-cube}

Category: [Generation](#mesh-gen) · raylib: `GenMeshCube`

Procedural box mesh.

```iron
val cube = Mesh.cube(Float32(2.0), Float32(2.0), Float32(2.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3405) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

### `Mesh.poly(sides: Int32, radius: Float32) / plane(width, length, res_x, res_z) / sphere(radius, rings, slices) / hemi_sphere(...)` {#mesh-poly}

Category: [Generation](#mesh-gen) · raylib: `GenMeshPoly / Plane / Sphere / HemiSphere`

Flat polygons, planes, full + half spheres.

```iron
val sphere = Mesh.sphere(Float32(1.0), Int32(16), Int32(32))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3407) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Mesh.cylinder(radius, height, slices) / cone(...) / torus(radius, size, rad_seg, sides) / knot(...)` {#mesh-cylinder}

Category: [Generation](#mesh-gen) · raylib: `GenMeshCylinder / Cone / Torus / Knot`

Tube, conic, torus, trefoil knot generators.

```iron
val torus = Mesh.torus(Float32(1.0), Float32(0.3), Int32(16), Int32(32))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3415) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Mesh.heightmap(heightmap: Image, size: Vector3) / cubicmap(cubicmap: Image, cube_size: Vector3)` {#mesh-heightmap}

Category: [Generation](#mesh-gen) · raylib: `GenMeshHeightmap / Cubicmap`

Height-field terrain from a grayscale image; Minecraft-style voxel map from a color image.

<!-- unreleased -->
```iron
val heightmap_img = Image.load("assets/heightmap.png").expect("Image.load")
val terrain = Mesh.heightmap(heightmap_img, Vector3(Float32(16.0), Float32(4.0), Float32(16.0)))
```
<!-- /unreleased -->
<!-- released:
```released iron
val heightmap_img = Image.load("assets/heightmap.png")
val terrain = Mesh.heightmap(heightmap_img, Vector3(Float32(16.0), Float32(4.0), Float32(16.0)))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3423) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Material {#material}

### `Material.load(file_name: String) -> [Material]` {#material-load}

Category: [Material](#material) · raylib: `LoadMaterials`

Load materials from .mtl. Returns a list (.obj can reference multiple).<!-- unreleased --> Returns `Result[[Material], RaylibError]`; the list is empty for a file that is read and names no material.<!-- /unreleased -->

<!-- unreleased -->
```iron
val mats = Material.load("scene.mtl").expect("Material.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val mats = Material.load("scene.mtl")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3451) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Material.default() -> Material / is_valid(material) / unload(material)` {#material-default}

Category: [Material](#material) · raylib: `LoadMaterialDefault / IsMaterialValid / UnloadMaterial`

Default passthrough material + validity + release.

```iron
val mat = Material.default()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3452) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Material.set_texture(material, map_type: MaterialMapIndex, texture: Texture) -> Material` {#material-set-texture}

Category: [Material](#material) · raylib: `SetMaterialTexture`

Assign texture to a material channel (albedo, normal, roughness, ...).

<!-- unreleased -->
```iron
val tex = Texture.load("assets/player.png").expect("Texture.load")
val mat = Material.default()
var textured = Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
<!-- /unreleased -->
<!-- released:
```released iron
val tex = Texture.load("assets/player.png")
val mat = Material.default()
var textured = Material.set_texture(mat, MaterialMapIndex.ALBEDO, tex)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3457) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Model.set_mesh_material(model, mesh_id, material_id: Int32) -> Model` {#model-set-mesh-material}

Category: [Material](#material) · raylib: `SetModelMeshMaterial`

Associate a loaded material with one of the model's meshes.<!-- unreleased --> A mesh or a material the model does not have stops the program.<!-- /unreleased -->

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
var m = Model.set_mesh_material(model, Int32(0), Int32(0))
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
var m = Model.set_mesh_material(model, Int32(0), Int32(0))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3360) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Animation {#animation}

### `ModelAnimation.load(file_name: String) -> [ModelAnimation]` {#modelanimation-load}

Category: [Animation](#animation) · raylib: `LoadModelAnimations`

Load skeletal animation clips from .iqm / .gltf / .m3d.<!-- unreleased --> Returns `Result[[ModelAnimation], RaylibError]`; the list is empty for a model that is not animated.<!-- /unreleased -->

<!-- unreleased -->
```iron
val anims = ModelAnimation.load("character.iqm").expect("ModelAnimation.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val anims = ModelAnimation.load("character.iqm")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3473) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Model.animation_valid(model, anim) -> Bool` {#model-animation-valid}

Category: [Animation](#animation) · raylib: `IsModelAnimationValid`

Check that animation's bone structure is compatible with this model.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
val anims = ModelAnimation.load("assets/robot.glb").expect("ModelAnimation.load")
if Model.animation_valid(model, anims[0]) { }
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
val anims = ModelAnimation.load("assets/robot.glb")
if Model.animation_valid(model, anims[0]) { }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3361) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Model.update_animation(model, anim, frame: Float32) / update_animation_ex(model, anim_a, frame_a, anim_b, frame_b, blend)` {#model-update-animation}

Category: [Animation](#animation) · raylib: `UpdateModelAnimation / UpdateModelAnimationEx`

Apply a single animation at a fractional frame or blend two animations directly using the raylib 6 extended update path.

<!-- unreleased -->
```iron
val model = Model.load("assets/robot.glb").expect("Model.load")
val anims = ModelAnimation.load("assets/robot.glb").expect("ModelAnimation.load")
val frame = 0
Model.update_animation(model, anims[0], Float32(frame))
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/robot.glb")
val anims = ModelAnimation.load("assets/robot.glb")
val frame = 0
Model.update_animation(model, anims[0], Float32(frame))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3363) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `ModelAnimation.unload(anim) / unload_all(anims: [ModelAnimation])` {#modelanimation-unload}

Category: [Animation](#animation) · raylib: `UnloadModelAnimation / UnloadModelAnimations`

Release single anim or full list.

<!-- unreleased -->
```iron
val anims = ModelAnimation.load("assets/robot.glb").expect("ModelAnimation.load")
ModelAnimation.unload_all(anims)
```
<!-- /unreleased -->
<!-- released:
```released iron
val anims = ModelAnimation.load("assets/robot.glb")
ModelAnimation.unload_all(anims)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3475) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Billboards {#billboard}

### `Draw.billboard(camera, texture, position: Vector3, size: Float32, tint: Color)` {#draw-billboard}

Category: [Billboards](#billboard) · raylib: `DrawBillboard`

Screen-facing textured quad. Classic particle / tree-imposter primitive.

<!-- unreleased -->
```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val tex = Texture.load("assets/player.png").expect("Texture.load")
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
Draw.billboard(cam, tex, pos, Float32(2.0), WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val tex = Texture.load("assets/player.png")
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
Draw.billboard(cam, tex, pos, Float32(2.0), WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2635) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

### `Draw.billboard_rec(camera, texture, source: Rectangle, position, size, tint) / billboard_pro(...)` {#draw-billboard-rec}

Category: [Billboards](#billboard) · raylib: `DrawBillboardRec / DrawBillboardPro`

Source-rect crop (`_rec`); explicit up/origin/rotation (`_pro`) for oriented-particle effects.

<!-- unreleased -->
```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val tex = Texture.load("assets/player.png").expect("Texture.load")
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val size = Vector2(Float32(2.0), Float32(2.0))
Draw.billboard_rec(cam, tex, src, pos, size, WHITE)
```
<!-- /unreleased -->
<!-- released:
```released iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val tex = Texture.load("assets/player.png")
val src = Rectangle(Float32(0.0), Float32(0.0), Float32(64.0), Float32(64.0))
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val size = Vector2(Float32(2.0), Float32(2.0))
Draw.billboard_rec(cam, tex, src, pos, size, WHITE)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2637) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/models_smoke.iron)

## Bounding box draw {#bbox}

### `Draw.bounding_box(box: BoundingBox, color: Color)` {#draw-bounding-box}

Category: [Bounding box](#bbox) · raylib: `DrawBoundingBox`

Wireframe box draw. Pair with `Model.bounding_box` / `Mesh.bounding_box`.

<!-- unreleased -->
```iron
val model = Model.load("assets/ship.obj").expect("Model.load")
Draw.bounding_box(Model.bounding_box(model), GREEN)
```
<!-- /unreleased -->
<!-- released:
```released iron
val model = Model.load("assets/ship.obj")
Draw.bounding_box(Model.bounding_box(model), GREEN)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2641) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/model_viewer/model_viewer.iron)

## See also {#see-also}

- [Shaders](/raylib/reference/shader.html) — assign custom shaders to materials.
- [Math](/raylib/reference/math.html) — Matrix composition for transforms.
- [3D Drawing](/raylib/reference/draw3d.html) — primitives + Camera3D setup.
- [3D Collision](/raylib/reference/coll.html#3d) — `Ray.hit_mesh` / `hit_box`.
