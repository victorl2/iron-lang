<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **DRAW3D-01..04 reference**
>
> 3D camera mode, 3 camera helpers (`update`, `update_pro`, `matrix`), 4 screen↔world conversions, 21 3D primitives (cube, sphere, cylinder, capsule, plane, ray, grid, ...).

## 3D mode (DRAW3D-01) {#mode}

### `Draw.begin_mode_3d(camera: Camera3D) / Draw.end_mode_3d()` {#draw-begin-mode-3d}

Category: [3D mode](#mode) · raylib: `BeginMode3D / EndMode3D`

Nest inside `Draw.begin / end`. Subsequent `Draw.*` primitives render in 3D using `camera`'s view/projection matrices.

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
Draw.begin()
Draw.clear(SKYBLUE)
Draw.begin_mode_3d(cam)
-- 3D primitives
Draw.end_mode_3d()
Draw.end()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2573) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

## Camera (DRAW3D-02) {#camera}

### `Camera3D.update(camera: Camera3D, mode: CameraMode) -> Camera3D` {#camera3d-update}

Category: [Camera](#camera) · raylib: `UpdateCamera`

Auto-update camera based on mode + current mouse/keyboard. Orbital, free, first-person, third-person. Returns the updated camera; bind it back with `var`.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3215) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `Camera3D.update_pro(camera, movement: Vector3, rotation: Vector3, zoom: Float32) -> Camera3D` {#camera3d-update-pro}

<!-- released: `Camera3D.update_pro` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late. `Camera3D.update` is not affected. -->

Category: [Camera](#camera) · raylib: `UpdateCameraPro`

Explicit movement/rotation/zoom inputs (no auto-sampling from input). Use for custom control schemes.

```iron
var cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val move = Vector3(Float32(0.1), Float32(0.0), Float32(0.0))
cam = Camera3D.update_pro(cam, move, Vector3.zero(), Float32(0.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3221) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Camera3D.matrix(camera: Camera3D) -> Matrix` {#camera3d-matrix}

Category: [Camera](#camera) · raylib: `GetCameraMatrix`

Extract current view matrix for custom projection math.

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val view = Camera3D.matrix(cam)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3220) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

## Screen ↔ world (DRAW3D-03) {#screen-world}

### `Camera3D.screen_to_world_ray(camera, position: Vector2) -> Ray` {#screen-to-world-ray}

Category: [Screen ↔ World](#screen-world) · raylib: `GetScreenToWorldRay`

Build a 3D world-space ray from a 2D screen pixel (mouse picking).

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val ray = Camera3D.screen_to_world_ray(cam, Mouse.get_position())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3217) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Camera3D.screen_to_world_ray_ex(camera, position, width, height: Int32) -> Ray` {#screen-to-world-ray-ex}

<!-- released: `Camera3D.screen_to_world_ray_ex` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late (the ray's direction is NaN). `Camera3D.screen_to_world_ray` is not affected. -->

Category: [Screen ↔ World](#screen-world) · raylib: `GetScreenToWorldRayEx`

As above but with explicit viewport dimensions (for split-screen etc).

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val pos = Vector2(Float32(100.0), Float32(100.0))
val ray = Camera3D.screen_to_world_ray_ex(cam, pos, Int32(400), Int32(300))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3222) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Camera3D.world_to_screen(camera, position: Vector3) -> Vector2 / world_to_screen_ex(camera, position, width, height)` {#world-to-screen}

<!-- released: `Camera3D.world_to_screen_ex` compiles but returns a wrong value in v8.0.0-alpha: its arguments arrive one place late (the point is NaN). -->

Category: [Screen ↔ World](#screen-world) · raylib: `GetWorldToScreen / GetWorldToScreenEx`

Project 3D world point to 2D screen pixel (for HUD overlays).

```iron
val cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val enemy_pos = Vector3(Float32(5.0), Float32(0.0), Float32(5.0))
val screen_pos = Camera3D.world_to_screen(cam, enemy_pos)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L3219) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

## 3D primitives (DRAW3D-04) {#primitives}

### `Draw.line_3d(start, end: Vector3, color)` {#draw-line-3d}

Category: [Primitives](#primitives) · raylib: `DrawLine3D`

3D line between two world points.

```iron
Draw.line_3d(Vector3.zero(), Vector3(Float32(1.0), Float32(0.0), Float32(0.0)), RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2577) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.point_3d(position: Vector3, color)` {#draw-point-3d}

Category: [Primitives](#primitives) · raylib: `DrawPoint3D`

Single world-space point.

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.point_3d(origin, YELLOW)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2579) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.circle_3d(center, radius, rotation_axis, rotation_angle, color)` {#draw-circle-3d}

Category: [Primitives](#primitives) · raylib: `DrawCircle3D`

Circle in 3D space with arbitrary rotation axis.

```iron
val center = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val axis = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val angle = Float32(90.0)
Draw.circle_3d(center, Float32(1.0), axis, angle, GREEN)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2581) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.triangle_3d(v1, v2, v3: Vector3, color) / triangle_strip_3d(points: [Vector3], count, color)` {#draw-triangle-3d}

Category: [Primitives](#primitives) · raylib: `DrawTriangle3D / DrawTriangleStrip3D`

Single 3D triangle or strip-batched 3D triangles.

```iron
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val c = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
Draw.triangle_3d(a, b, c, RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2583) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.cube(position: Vector3, width, height, length: Float32, color: Color)` {#draw-cube}

Category: [Primitives](#primitives) · raylib: `DrawCube`

Filled 3D box with independent dimensions.

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.cube(origin, Float32(2.0), Float32(2.0), Float32(2.0), RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2587) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `Draw.cube_v / cube_wires / cube_wires_v` {#draw-cube-variants}

Category: [Primitives](#primitives) · raylib: `DrawCubeV / Wires / WiresV`

Vector3 size (`_v`); wireframe-only (`_wires`); combo (`_wires_v`).

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.cube_wires(origin, Float32(2.0), Float32(2.0), Float32(2.0), BLACK)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2589) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `Draw.sphere(center, radius, color) / sphere_ex(center, radius, rings, slices, color) / sphere_wires(...)` {#draw-sphere}

Category: [Primitives](#primitives) · raylib: `DrawSphere / Ex / Wires`

Filled or wireframe sphere with configurable tesselation.

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.sphere(origin, Float32(1.0), BLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2595) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.cylinder(position, radius_top, radius_bottom, height, slices: Int32, color)` {#draw-cylinder}

Category: [Primitives](#primitives) · raylib: `DrawCylinder`

Cylinder (frustum if top/bottom radii differ).

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.cylinder(origin, Float32(0.5), Float32(0.5), Float32(2.0), Int32(16), MAROON)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2601) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.cylinder_ex / cylinder_wires / cylinder_wires_ex` {#draw-cylinder-variants}

Category: [Primitives](#primitives) · raylib: `DrawCylinderEx / Wires / WiresEx`

Start-end Vector3 endpoints (`_ex`); wireframe variants.

```iron
val start = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val finish = Vector3(Float32(0.0), Float32(2.0), Float32(0.0))
Draw.cylinder_ex(start, finish, Float32(0.5), Float32(0.5), Int32(16), RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2603) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.capsule(start, end: Vector3, radius, slices, rings: Int32, color) / capsule_wires(...)` {#draw-capsule}

Category: [Primitives](#primitives) · raylib: `DrawCapsule / CapsuleWires`

Cylinder with hemispherical caps. Common character-collision volume.

```iron
val start = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val finish = Vector3(Float32(0.0), Float32(2.0), Float32(0.0))
Draw.capsule(start, finish, Float32(0.5), Int32(16), Int32(8), PURPLE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2609) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.plane(center: Vector3, size: Vector2, color)` {#draw-plane}

Category: [Primitives](#primitives) · raylib: `DrawPlane`

XZ-aligned ground plane.

```iron
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
Draw.plane(origin, Vector2(Float32(10.0), Float32(10.0)), LIME)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2613) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.ray(ray: Ray, color)` {#draw-ray}

Category: [Primitives](#primitives) · raylib: `DrawRay`

Visualize a Ray. Useful for debug-rendering picking rays.

```iron
val mouse_ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
Draw.ray(mouse_ray, YELLOW)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2615) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/draw3d_smoke.iron)

### `Draw.grid(slices: Int32, spacing: Float32)` {#draw-grid}

Category: [Primitives](#primitives) · raylib: `DrawGrid`

XZ ground grid — no color parameter, raylib renders in a fixed gray.

```iron
Draw.grid(Int32(10), Float32(1.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v8.0.0-alpha/src/stdlib/raylib.iron#L2617) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

## See also {#see-also}

- [Camera3D](/raylib/reference/types.html#camera3d), [Ray](/raylib/reference/types.html#ray), [BoundingBox](/raylib/reference/types.html#boundingbox).
- [CameraMode](/raylib/reference/enums.html#cameramode), [CameraProjection](/raylib/reference/enums.html#cameraprojection) enums.
- [Models & Meshes](/raylib/reference/model.html) — load full 3D models.
- [3D Collision](/raylib/reference/coll.html#3d) — ray hit tests on spheres, boxes, meshes.
- [Guide → Rotating cube](/raylib/#rotating-cube-a-first-3d-scene) for a working 3D scene walkthrough.
