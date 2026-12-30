<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **DRAW2D-01..16 reference**
>
> Every 2D primitive raylib exposes — pixels, lines, circles, ellipses, rings, rectangles, triangles, polygons, splines — plus the frame / camera / texture / shader / blend / scissor mode brackets.

## Frame (DRAW2D-01) {#frame}

### `Draw.begin() / Draw.end()` {#draw-begin}

Category: [Frame](#frame) · raylib: `BeginDrawing / EndDrawing`

Bracket every frame's render commands. `Draw.end` presents the framebuffer.

```iron
Draw.begin()
Draw.clear(BLACK)
-- primitives here
Draw.end()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2460) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Draw.clear(color: Color)` {#draw-clear}

Category: [Frame](#frame) · raylib: `ClearBackground`

Wipe the framebuffer to a solid color. Call inside `Draw.begin / end`.

```iron
Draw.clear(RAYWHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2464) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

## Modes (DRAW2D-02..06) {#modes}

### `Draw.begin_mode_2d(camera: Camera) / end_mode_2d()` {#draw-mode-2d}

Category: [Modes](#modes) · raylib: `BeginMode2D / EndMode2D`

Apply a `Camera2D` view transform to subsequent 2D draws.

```iron
val cam2 = Camera(Vector2(Float32(400.0), Float32(300.0)), Vector2(Float32(0.0), Float32(0.0)), Float32(0.0), Float32(1.0))
Draw.begin_mode_2d(cam2)
Draw.rectangle(10, 10, 50, 50, BLUE)
Draw.end_mode_2d()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2466) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Camera.world_to_screen(position: Vector2) -> Vector2 / screen_to_world(position) / matrix() -> Matrix` {#camera-2d-space}

Category: [Modes](#modes) · raylib: `GetWorldToScreen2D / GetScreenToWorld2D / GetCameraMatrix2D`

Where a world position lands on the screen under a 2D camera, and back: which point of a chart or a map that pans and zooms is under the pointer. Arithmetic on the camera only; no window is needed.

```iron
val cam2 = Camera(Vector2.of(Float32(400.0), Float32(300.0)), Vector2.zero(), Float32(0.0), Float32(2.0))
val under_pointer = cam2.screen_to_world(Mouse.get_position())
val on_screen = cam2.world_to_screen(under_pointer)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3237) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/raylib/nowindow/static_methods.iron)

### `Draw.begin_texture_mode(target: RenderTexture) / end_texture_mode()` {#draw-texture-mode}

Category: [Modes](#modes) · raylib: `BeginTextureMode / EndTextureMode`

Route subsequent draws to an offscreen `RenderTexture`. Core pattern for post-FX pipelines.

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

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2470) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Draw.begin_shader_mode(shader: Shader) / end_shader_mode()` {#draw-shader-mode}

Category: [Modes](#modes) · raylib: `BeginShaderMode / EndShaderMode`

Subsequent draws go through `shader`'s fragment stage. See [Shaders](/raylib/reference/shader.html).

<!-- unreleased -->
```iron
val fx = Shader.load("", "assets/effect.fs").expect("Shader.load")
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")
val src_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0))
val pos = Vector2(Float32(100.0), Float32(100.0))
Draw.begin_shader_mode(fx)
Texture.draw_rec(rt.texture, src_rec, pos, WHITE)
Draw.end_shader_mode()
```
<!-- /unreleased -->
<!-- released:
```released iron
val fx = Shader.load("", "assets/effect.fs")
val rt = RenderTexture.load(Int32(800), Int32(600))
val src_rec = Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0))
val pos = Vector2(Float32(100.0), Float32(100.0))
Draw.begin_shader_mode(fx)
Texture.draw_rec(rt.texture, src_rec, pos, WHITE)
Draw.end_shader_mode()
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2474) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/post_fx/post_fx.iron)

### `Draw.begin_blend_mode(mode: BlendMode) / end_blend_mode()` {#draw-blend-mode}

Category: [Modes](#modes) · raylib: `BeginBlendMode / EndBlendMode`

Switch fragment blending for subsequent draws. See [BlendMode](/raylib/reference/enums.html#blendmode).

```iron
Draw.begin_blend_mode(BlendMode.ADDITIVE)
Draw.circle(100, 100, Float32(50.0), RED)
Draw.end_blend_mode()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2478) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.begin_scissor_mode(x, y, w, h: Int32) / end_scissor_mode()` {#draw-scissor-mode}

Category: [Modes](#modes) · raylib: `BeginScissorMode / EndScissorMode`

Clip subsequent draws to a rectangular scissor window.

```iron
Draw.begin_scissor_mode(Int32(50), Int32(50), Int32(200), Int32(200))
Draw.end_scissor_mode()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2482) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Pixels (DRAW2D-07) {#pixel}

### `Draw.pixel(x, y, color) / pixel_v(position: Vector2, color)` {#draw-pixel}

Category: [Pixels](#pixel) · raylib: `DrawPixel / DrawPixelV`

Single-pixel plot. Slow at scale — use textures for bulk plots.

```iron
Draw.pixel(Int32(10), Int32(10), RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2486) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Lines (DRAW2D-08) {#lines}

### `Draw.line(x1, y1, x2, y2: Int32, color: Color)` {#draw-line}

Category: [Lines](#lines) · raylib: `DrawLine`

1px line between two integer points.

```iron
val divider = DARKGRAY
Draw.line(400, 0, 400, 600, divider)  -- pong center divider
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2490) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Draw.line_v / line_ex / line_bezier / line_strip` {#draw-line-variants}

Category: [Lines](#lines) · raylib: `DrawLineV / Ex / Bezier / Strip`

Vector2 endpoints (`line_v`); thickness (`line_ex`); Bezier curve (`line_bezier`); connected polyline from array (`line_strip`).

```iron
val start = Vector2(Float32(100.0), Float32(100.0))
val finish = Vector2(Float32(300.0), Float32(200.0))
Draw.line_ex(start, finish, Float32(3.0), BLACK)
```

<!-- unreleased -->
`Draw.line_dashed(start, end: Vector2, dashSize, spaceSize: Int32, color)` (`DrawLineDashed`) draws dashes and leaves spaces of the given lengths in pixels. The line is solid when it is shorter than one of each, when it would have more than a million dashes, or for a dash of 0 or less.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2492) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Circles (DRAW2D-09) {#circles}

### `Draw.circle(cx, cy: Int32, r: Float32, color: Color)` {#draw-circle}

Category: [Circles](#circles) · raylib: `DrawCircle`

Filled circle.

```iron
Draw.circle(Int32(400), Int32(300), Float32(20.0), YELLOW)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2498) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.circle_sector / circle_sector_lines / circle_gradient / circle_v / circle_lines / circle_lines_v` {#draw-circle-variants}

Category: [Circles](#circles) · raylib: `DrawCircleSector / ...Gradient / ...Lines`

Sectors (pie slices); radial gradient; Vector2-center variants; outline-only variants.

```iron
Draw.circle_lines(Int32(400), Int32(300), Float32(20.0), WHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2500) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Ellipses (DRAW2D-10) {#ellipses}

### `Draw.ellipse(cx, cy: Int32, rh, rv: Float32, color) / ellipse_lines` {#draw-ellipse}

Category: [Ellipses](#ellipses) · raylib: `DrawEllipse / DrawEllipseLines`

Filled + outlined ellipse.

```iron
Draw.ellipse(Int32(200), Int32(200), Float32(40.0), Float32(20.0), BLUE)
```

<!-- unreleased -->
`Draw.ellipse_v` and `ellipse_lines_v` (`DrawEllipseV`, `DrawEllipseLinesV`) take the centre as a `Vector2`.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2512) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Rings (DRAW2D-11) {#rings}

### `Draw.ring(center, inner, outer, start, end, segments, color) / ring_lines` {#draw-ring}

Category: [Rings](#rings) · raylib: `DrawRing / DrawRingLines`

Annulus sector with explicit inner/outer radii + angular range. Great for progress meters.

```iron
val center = Vector2(Float32(400.0), Float32(300.0))
Draw.ring(center, Float32(30.0), Float32(50.0), Float32(0.0), Float32(270.0), Int32(64), GREEN)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2516) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Rectangles (DRAW2D-12) {#rectangles}

### `Draw.rectangle(x, y, w, h: Int32, color: Color)` {#draw-rectangle}

Category: [Rectangles](#rectangles) · raylib: `DrawRectangle`

Filled axis-aligned rectangle — the workhorse of 2D games.

```iron
val fg = WHITE
Draw.rectangle(0, 250, 10, 100, fg)  -- pong paddle
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2520) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Draw.rectangle_v / rectangle_rec / rectangle_pro` {#draw-rectangle-variants}

Category: [Rectangles](#rectangles) · raylib: `DrawRectangleV / Rec / Pro`

Vector2 position/size (`_v`); Rectangle input (`_rec`); origin + rotation (`_pro`).

```iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
val fg = WHITE
Draw.rectangle_rec(paddle, fg)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2522) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.rectangle_gradient_v / _h / _ex` {#draw-rectangle-gradient}

Category: [Rectangles](#rectangles) · raylib: `DrawRectangleGradient*`

Two-color vertical gradient (`_v`); horizontal (`_h`); 4-corner (`_ex`). UI background primitive.

```iron
Draw.rectangle_gradient_v(0, 0, 800, 600, SKYBLUE, DARKBLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2528) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.rectangle_lines / lines_ex` {#draw-rectangle-lines}

Category: [Rectangles](#rectangles) · raylib: `DrawRectangleLines / LinesEx`

Outline-only rectangle. `lines_ex` takes a Rectangle + line thickness.

```iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
Draw.rectangle_lines_ex(paddle, Float32(2.0), WHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2534) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.rectangle_rounded / _rounded_lines / _rounded_lines_ex` {#draw-rectangle-rounded}

Category: [Rectangles](#rectangles) · raylib: `DrawRectangleRounded*`

Rounded corners + configurable segments. UI button primitive.

```iron
val btn = Rectangle(Float32(300.0), Float32(200.0), Float32(200.0), Float32(60.0))
Draw.rectangle_rounded(btn, Float32(0.3), Int32(8), ORANGE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2538) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Triangles (DRAW2D-13) {#triangles}

### `Draw.triangle(v1, v2, v3: Vector2, color) / triangle_lines` {#draw-triangle}

Category: [Triangles](#triangles) · raylib: `DrawTriangle / DrawTriangleLines`

Single filled / outlined triangle. Winding matters for fill (CCW).

```iron
val p1 = Vector2(Float32(100.0), Float32(300.0))
val p2 = Vector2(Float32(200.0), Float32(300.0))
val p3 = Vector2(Float32(150.0), Float32(200.0))
Draw.triangle(p1, p2, p3, GREEN)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2544) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.triangle_fan / triangle_strip(points: [Vector2], count, color)` {#draw-triangle-list}

Category: [Triangles](#triangles) · raylib: `DrawTriangleFan / Strip`

Batched triangulation from a point list: fan (common-vertex) or strip (alternating).

```iron
val points: [Vector2] = [Vector2(Float32(200.0), Float32(200.0)), Vector2(Float32(150.0), Float32(300.0)), Vector2(Float32(250.0), Float32(300.0)), Vector2(Float32(300.0), Float32(200.0))]
Draw.triangle_fan(points, Int32(points.len()), BLUE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2554) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Polygons (DRAW2D-14) {#polygons}

### `Draw.poly(center: Vector2, sides: Int32, r, rotation: Float32, color)` {#draw-poly}

Category: [Polygons](#polygons) · raylib: `DrawPoly`

Regular n-gon. 3 sides = triangle, 6 = hexagon, etc.

```iron
val center = Vector2(Float32(400.0), Float32(300.0))
Draw.poly(center, Int32(6), Float32(40.0), Float32(0.0), PURPLE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2548) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.poly_lines / poly_lines_ex` {#draw-poly-lines}

Category: [Polygons](#polygons) · raylib: `DrawPolyLines / LinesEx`

Outline-only regular n-gon; `_ex` accepts line thickness.

```iron
val center = Vector2(Float32(400.0), Float32(300.0))
Draw.poly_lines_ex(center, Int32(6), Float32(40.0), Float32(0.0), Float32(2.0), WHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2550) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Splines (DRAW2D-15) {#splines}

### `Draw.spline_segment_linear / _basis / _catmull_rom / _bezier_quadratic / _bezier_cubic` {#draw-spline-segments}

Category: [Splines](#splines) · raylib: `DrawSplineSegment*`

Single-segment spline draws. Basis + Catmull-Rom need 4 points; quadratic needs 3; cubic needs 4.

```iron
val p1 = Vector2(Float32(100.0), Float32(300.0))
val c2 = Vector2(Float32(200.0), Float32(100.0))
val c3 = Vector2(Float32(300.0), Float32(500.0))
val p4 = Vector2(Float32(400.0), Float32(300.0))
Draw.spline_segment_bezier_cubic(p1, c2, c3, p4, Float32(2.0), RED)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2558) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.spline_linear / spline_basis / spline_catmull_rom / spline_bezier_quadratic / spline_bezier_cubic(points: [Vector2], ...)` {#draw-spline-full}

Category: [Splines](#splines) · raylib: `DrawSpline*`

Full-curve splines from a point list — raylib handles the segment chaining.

```iron
val waypoints: [Vector2] = [Vector2(Float32(100.0), Float32(300.0)), Vector2(Float32(250.0), Float32(100.0)), Vector2(Float32(400.0), Float32(500.0)), Vector2(Float32(550.0), Float32(300.0))]
Draw.spline_catmull_rom(waypoints, Int32(waypoints.len()), Float32(2.0), GREEN)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2575) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

### `Draw.get_spline_point_linear / _basis / _catmull_rom / _bezier_quadratic / _bezier_cubic(..., t: Float32) -> Vector2` {#draw-get-spline-point}

Category: [Splines](#splines) · raylib: `GetSplinePoint*`

Evaluate a spline at parametric `t` in \[0, 1]. Useful for driving objects along a path.

```iron
val p1 = Vector2(Float32(100.0), Float32(300.0))
val c2 = Vector2(Float32(200.0), Float32(100.0))
val c3 = Vector2(Float32(300.0), Float32(500.0))
val p4 = Vector2(Float32(400.0), Float32(300.0))
val p = Draw.get_spline_point_bezier_cubic(p1, c2, c3, p4, Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2567) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## Text (DRAW2D-16) {#text}

### `Draw.text(text: String, x, y, size: Int32, color: Color)` {#draw-text}

Category: [Text](#text) · raylib: `DrawText`

Default font text draw. For loaded fonts + measurement, see [Text reference](/raylib/reference/text.html).

```iron
Draw.text("Hello", Int32(200), Int32(280), Int32(24), WHITE)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2587) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Draw.fps(x: Int32, y: Int32)` {#draw-fps}

Category: [Text](#text) · raylib: `DrawFPS`

Shortcut for drawing the current FPS as text.

```iron
Draw.fps(Int32(10), Int32(10))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2585) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/draw2d/draw2d_test.iron)

## See also {#see-also}

- [Textures & Images](/raylib/reference/tex.html) — `Texture.draw*` family for sprite rendering.
- [Text & Fonts](/raylib/reference/text.html) — loaded fonts, measurement, codepoints.
- [Collision](/raylib/reference/coll.html) — hit-test the shapes drawn here.
- [3D Drawing](/raylib/reference/draw3d.html) — 3D primitives (cube, sphere, grid).
