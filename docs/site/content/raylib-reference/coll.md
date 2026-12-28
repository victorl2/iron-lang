<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Collision reference**
>
> 11 2D + 8 3D collision functions exposed as receiver methods on `Rectangle`, `Vector2`, `Ray`, `BoundingBox`, or via the `Collision` namespace for symmetric tests.

## 2D collision {#2d}

### `Rectangle.collides(rect: Rectangle, other: Rectangle) -> Bool` {#rectangle-collides}

Category: [2D](#2d) · raylib: `CheckCollisionRecs`

Axis-aligned rect/rect overlap test. Workhorse for tile games, platformers, paddles.

```iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
val ball = Rectangle(Float32(5.0), Float32(295.0), Float32(10.0), Float32(10.0))
if Rectangle.collides(paddle, ball) {
    -- reverse velocity
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2841) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Rectangle.intersection(rect: Rectangle, other: Rectangle) -> Rectangle` {#rectangle-intersection}

Category: [2D](#2d) · raylib: `GetCollisionRec`

Overlap rectangle between two rects. Returns zero-sized rect if no overlap.

```iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
val ball = Rectangle(Float32(5.0), Float32(295.0), Float32(10.0), Float32(10.0))
val overlap = Rectangle.intersection(paddle, ball)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2842) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Rectangle.contains_point(rect: Rectangle, point: Vector2) -> Bool` {#rectangle-contains-point}

Category: [2D](#2d) · raylib: `CheckCollisionPointRec`

Point-in-rectangle test. Common for mouse hover / click regions.

```iron
val button = Rectangle(Float32(300.0), Float32(200.0), Float32(200.0), Float32(60.0))
if Rectangle.contains_point(button, Mouse.get_position()) {
    -- hover
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2843) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Rectangle.collides_circle(rect: Rectangle, center: Vector2, radius: Float32) -> Bool` {#rectangle-collides-circle}

Category: [2D](#2d) · raylib: `CheckCollisionCircleRec`

Circle-vs-rectangle overlap. Useful for circular hitboxes interacting with tile geometry.

```iron
val wall = Rectangle(Float32(0.0), Float32(0.0), Float32(20.0), Float32(600.0))
val ball_center = Vector2(Float32(15.0), Float32(300.0))
if Rectangle.collides_circle(wall, ball_center, Float32(5.0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2844) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Vector2.inside_triangle(point: Vector2, p1, p2, p3: Vector2) -> Bool` {#vector2-inside-triangle}

Category: [2D](#2d) · raylib: `CheckCollisionPointTriangle`

Point-in-triangle test.

```iron
val cursor = Mouse.get_position()
val a = Vector2(Float32(100.0), Float32(300.0))
val b = Vector2(Float32(200.0), Float32(300.0))
val c = Vector2(Float32(150.0), Float32(200.0))
if Vector2.inside_triangle(cursor, a, b, c) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1106) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Vector2.inside_polygon(point: Vector2, points: [Vector2]) -> Bool` {#vector2-inside-polygon}

Category: [2D](#2d) · raylib: `CheckCollisionPointPoly`

Ray-casting point-in-polygon algorithm. Works for any simple polygon.

```iron
val cursor = Mouse.get_position()
val hex_vertices: [Vector2] = [
    Vector2(Float32(140.0), Float32(100.0)), Vector2(Float32(120.0), Float32(135.0)), Vector2(Float32(80.0), Float32(135.0)),
    Vector2(Float32(60.0), Float32(100.0)), Vector2(Float32(80.0), Float32(65.0)), Vector2(Float32(120.0), Float32(65.0))
]
if Vector2.inside_polygon(cursor, hex_vertices) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1107) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Vector2.on_line(point: Vector2, p1, p2: Vector2, threshold: Int32) -> Bool` {#vector2-on-line}

Category: [2D](#2d) · raylib: `CheckCollisionPointLine`

Point-near-line-segment test. Threshold is pixel distance.

```iron
val cursor = Mouse.get_position()
val start = Vector2(Float32(100.0), Float32(100.0))
val finish = Vector2(Float32(300.0), Float32(200.0))
if Vector2.on_line(cursor, start, finish, Int32(5)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1108) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Collision.circles(c1: Vector2, r1: Float32, c2: Vector2, r2: Float32) -> Bool` {#collision-circles}

Category: [2D](#2d) · raylib: `CheckCollisionCircles`

Circle-circle intersection test. Symmetric; uses `Collision` namespace.

```iron
val a_pos = Vector2(Float32(100.0), Float32(100.0))
val b_pos = Vector2(Float32(106.0), Float32(100.0))
if Collision.circles(a_pos, Float32(5.0), b_pos, Float32(5.0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2858) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Collision.circle_line(center: Vector2, radius: Float32, p1, p2: Vector2) -> Bool` {#collision-circle-line}

Category: [2D](#2d) · raylib: `CheckCollisionCircleLine`

Circle vs. line-segment intersection.

```iron
val ball = Vector2(Float32(400.0), Float32(300.0))
val wall_a = Vector2(Float32(0.0), Float32(0.0))
val wall_b = Vector2(Float32(0.0), Float32(600.0))
if Collision.circle_line(ball, Float32(5.0), wall_a, wall_b) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2859) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Collision.point_circle(point: Vector2, center: Vector2, radius: Float32) -> Bool` {#collision-point-circle}

Category: [2D](#2d) · raylib: `CheckCollisionPointCircle`

Point-in-circle test.

```iron
val cursor = Mouse.get_position()
val center = Vector2(Float32(400.0), Float32(300.0))
if Collision.point_circle(cursor, center, Float32(20.0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2860) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Collision.lines(start_a, end_a, start_b, end_b: Vector2) -> (Bool, Vector2)` {#collision-lines}

Category: [2D](#2d) · raylib: `CheckCollisionLines`

Line-segment vs line-segment intersection. Returns (hit, intersection-point).

```iron
val a1 = Vector2(Float32(0.0), Float32(0.0))
val a2 = Vector2(Float32(100.0), Float32(100.0))
val b1 = Vector2(Float32(0.0), Float32(100.0))
val b2 = Vector2(Float32(100.0), Float32(0.0))
val (hit, point) = Collision.lines(a1, a2, b1, b2)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2861) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

## 3D collision {#3d}

### `BoundingBox.collides(box: BoundingBox, other: BoundingBox) -> Bool` {#boundingbox-collides}

Category: [3D](#3d) · raylib: `CheckCollisionBoxes`

AABB overlap. First-line broad-phase test for 3D worlds.

```iron
val player_bbox = BoundingBox(Vector3(Float32(0.0), Float32(0.0), Float32(0.0)), Vector3(Float32(1.0), Float32(2.0), Float32(1.0)))
val enemy_bbox = BoundingBox(Vector3(Float32(0.5), Float32(0.0), Float32(0.5)), Vector3(Float32(1.5), Float32(2.0), Float32(1.5)))
if BoundingBox.collides(player_bbox, enemy_bbox) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2876) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `BoundingBox.collides_sphere(box: BoundingBox, center: Vector3, radius: Float32) -> Bool` {#boundingbox-collides-sphere}

Category: [3D](#3d) · raylib: `CheckCollisionBoxSphere`

AABB vs sphere overlap.

```iron
val box = BoundingBox(Vector3(Float32(-1.0), Float32(-1.0), Float32(-1.0)), Vector3(Float32(1.0), Float32(1.0), Float32(1.0)))
val pos = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
if BoundingBox.collides_sphere(box, pos, Float32(1.0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2877) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Collision.spheres(c1: Vector3, r1: Float32, c2: Vector3, r2: Float32) -> Bool` {#collision-spheres}

Category: [3D](#3d) · raylib: `CheckCollisionSpheres`

Sphere-sphere overlap.

```iron
val a_pos = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val b_pos = Vector3(Float32(1.5), Float32(0.0), Float32(0.0))
if Collision.spheres(a_pos, Float32(1.0), b_pos, Float32(1.0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2862) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Ray.hit_sphere(ray: Ray, center: Vector3, radius: Float32) -> RayCollision` {#ray-hit-sphere}

Category: [3D](#3d) · raylib: `GetRayCollisionSphere`

Ray vs sphere intersection — `RayCollision{ hit, distance, point, normal }`.

```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val enemy = Vector3(Float32(5.0), Float32(0.0), Float32(5.0))
val hit = Ray.hit_sphere(ray, enemy, Float32(1.0))
if hit.hit { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2884) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Ray.hit_box(ray: Ray, box: BoundingBox) -> RayCollision` {#ray-hit-box}

Category: [3D](#3d) · raylib: `GetRayCollisionBox`

Ray vs axis-aligned bounding box.

<!-- unreleased -->
```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val model = Model.load("assets/ship.obj").expect("Model.load")
val hit = Ray.hit_box(ray, Model.bounding_box(model))
```
<!-- /unreleased -->
<!-- released:
```released iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val model = Model.load("assets/ship.obj")
val hit = Ray.hit_box(ray, Model.bounding_box(model))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2885) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Ray.hit_mesh(ray: Ray, mesh: Mesh, transform: Matrix) -> RayCollision` {#ray-hit-mesh}

Category: [3D](#3d) · raylib: `GetRayCollisionMesh`

Ray vs per-triangle mesh test with world transform. Expensive — usually gated on BBox test first.

```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val mesh = Mesh.cube(Float32(1.0), Float32(1.0), Float32(1.0))
val hit = Ray.hit_mesh(ray, mesh, Matrix.identity())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2886) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Ray.hit_triangle(ray: Ray, p1, p2, p3: Vector3) -> RayCollision` {#ray-hit-triangle}

Category: [3D](#3d) · raylib: `GetRayCollisionTriangle`

Ray vs triangle.

```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val a = Vector3(Float32(-1.0), Float32(0.0), Float32(0.0))
val b = Vector3(Float32(1.0), Float32(0.0), Float32(0.0))
val c = Vector3(Float32(0.0), Float32(1.0), Float32(0.0))
val hit = Ray.hit_triangle(ray, a, b, c)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2887) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

### `Ray.hit_quad(ray: Ray, p1, p2, p3, p4: Vector3) -> RayCollision` {#ray-hit-quad}

Category: [3D](#3d) · raylib: `GetRayCollisionQuad`

Ray vs quad (4 vertices). Raylib splits internally into two triangles.

```iron
val ray = Ray(Vector3(Float32(0.0), Float32(10.0), Float32(0.0)), Vector3(Float32(0.0), Float32(-1.0), Float32(0.0)))
val tl = Vector3(Float32(-1.0), Float32(1.0), Float32(0.0))
val tr = Vector3(Float32(1.0), Float32(1.0), Float32(0.0))
val br = Vector3(Float32(1.0), Float32(-1.0), Float32(0.0))
val bl = Vector3(Float32(-1.0), Float32(-1.0), Float32(0.0))
val hit = Ray.hit_quad(ray, tl, tr, br, bl)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2888) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/collision_smoke.iron)

## See also {#see-also}

- [Ray](/raylib/reference/types.html#ray), [RayCollision](/raylib/reference/types.html#raycollision), [BoundingBox](/raylib/reference/types.html#boundingbox) type references.
- [2D Drawing](/raylib/reference/draw2d.html) — render the shapes being tested.
- [3D Drawing](/raylib/reference/draw3d.html) — `Camera3D.screen_to_world_ray` to build rays from mouse clicks.
- [Model reference](/raylib/reference/model.html) — `Model.bounding_box` / `Mesh.bounding_box`.
