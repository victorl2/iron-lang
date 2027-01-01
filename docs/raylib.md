<!-- doctest-imports: raylib -->
<!-- doctest-build-only: examples open a graphical window and need user input -->
# Raylib

Iron's standard library binds [raylib 6.0](https://www.raylib.com/): every
2D primitive, 3D camera, texture, font, sound and shader of upstream raylib
is callable as idiomatic Iron (`Draw.rectangle(...)`, `Texture.load(...)`,
`Camera3D(...)`). Native (`iron build`) and web (`iron build --target=web`)
programs compile against the same binding, and raylib itself is compiled
into your program: there is no raylib to install. On Linux the program
links against the system's X11 and OpenGL libraries (the development
packages are listed in [INSTALL.md](../INSTALL.md)), and the web target
needs Emscripten (`emcc` on the `PATH`).

Every Iron example in this guide is compiled in CI. The
binding is organized in fourteen categories, each with a reference page:
[Types](https://ironlang.dev/raylib/reference/types.html),
[Enums](https://ironlang.dev/raylib/reference/enums.html),
[Window](https://ironlang.dev/raylib/reference/window.html),
[Input](https://ironlang.dev/raylib/reference/input.html),
[2D Drawing](https://ironlang.dev/raylib/reference/draw2d.html),
[Collision](https://ironlang.dev/raylib/reference/coll.html),
[Textures](https://ironlang.dev/raylib/reference/tex.html),
[Text](https://ironlang.dev/raylib/reference/text.html),
[Audio](https://ironlang.dev/raylib/reference/audio.html),
[3D Drawing](https://ironlang.dev/raylib/reference/draw3d.html),
[Models](https://ironlang.dev/raylib/reference/model.html),
[Shaders](https://ironlang.dev/raylib/reference/shader.html),
[Math](https://ironlang.dev/raylib/reference/math.html) and
[Files](https://ironlang.dev/raylib/reference/file.html). Every entry there
lists the signature, a short example and links to the raylib cheatsheet,
the Iron source and a test that uses it or a related page.

## Your first window

Install Iron (see [INSTALL.md](../INSTALL.md) or
[ironlang.dev/install](https://ironlang.dev/install/)), then put this in
`hello.iron`:

<!-- unreleased -->
```iron
import raylib

func main() {
    Window.init(800, 600, "first window").expect("Window.init")
    Window.set_target_fps(60)

    while not Window.should_close() {
        Draw.begin()
        Draw.clear(BLACK)
        Draw.text("Hello, Iron + raylib", Int32(200), Int32(280), Int32(24), WHITE)
        Draw.end()
    }

    Window.close()
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import raylib

func main() {
    Window.init(800, 600, "first window")
    Window.set_target_fps(60)

    while not Window.should_close() {
        Draw.begin()
        Draw.clear(BLACK)
        Draw.text("Hello, Iron + raylib", Int32(200), Int32(280), Int32(24), WHITE)
        Draw.end()
    }

    Window.close()
}
```
-->

`iron run hello.iron` opens a window with the text and exits cleanly on
ESC or when the window is closed. Every raylib program has this shape:

- `Window.init(width, height, title)` opens the window; raylib handles the
  platform specifics.
- `Window.set_target_fps(60)` caps the main loop at 60 frames per second;
  delta time is handled internally.
- `while not Window.should_close()` loops until the user closes the window
  or presses ESC.
- `Draw.begin()` and `Draw.end()` bracket every frame's render commands;
  `Draw.clear(BLACK)` wipes the framebuffer. `BLACK`, `WHITE`, `RED` and
  the other raylib color constants come with the binding.
- `Draw.text(text, x, y, size, color)` draws with the default font. raylib's
  C ABI takes `int`, so arguments that are not literals are written as
  `Int32(...)`; integer literals narrow on their own. The conversion warns
  (`W0601`) only when the compiler does not know that the value fits: a
  constant (`val W = 800`, `Int32(W / 2)`), a loop counter or a value
  compared with its bounds converts without a warning, and a position
  that changes every frame goes through one function that checks the
  range, like `i32` in `examples/pong` and `examples/trading_ui` (manual
  section 2.9).
- `Window.close()` releases the GL context and the window.

## Pong, a complete 2D game

[examples/pong/pong.iron](../examples/pong/pong.iron) exercises the whole
2D surface: a state machine, paddles, a ball, collision and audio. It is
the best small reference game in the repository for seeing how the pieces
fit together.

### State and setup

The top of the file sets up the title, play and game-over state machine,
the colors, the key bindings and the starting positions:

<!-- unreleased -->
```iron
import raylib

enum GameState {
    TITLE    = 0,
    PLAYING  = 1,
    GAME_OVER = 2,
}

func main() {
    val title: String = "Iron Pong"
    val bg: Color = BLACK
    val fg: Color = WHITE
    val accent: Color = RED
    val divider: Color = DARKGRAY
    val ball_origin: Vector2 = Vector2(Float32(400.0), Float32(300.0))
    val start_key: KeyboardKey = KeyboardKey.SPACE
    val left_up: KeyboardKey    = KeyboardKey.W
    val left_down: KeyboardKey  = KeyboardKey.S
    val right_up: KeyboardKey   = KeyboardKey.UP
    val right_down: KeyboardKey = KeyboardKey.DOWN
    val initial_state: GameState = GameState.TITLE

    Window.init(800, 600, title).expect("Window.init")
    Window.set_target_fps(60)
    Window.close()
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import raylib

enum GameState {
    TITLE    = 0,
    PLAYING  = 1,
    GAME_OVER = 2,
}

func main() {
    val title: String = "Iron Pong"
    val bg: Color = BLACK
    val fg: Color = WHITE
    val accent: Color = RED
    val divider: Color = DARKGRAY
    val ball_origin: Vector2 = Vector2(Float32(400.0), Float32(300.0))
    val start_key: KeyboardKey = KeyboardKey.SPACE
    val left_up: KeyboardKey    = KeyboardKey.W
    val left_down: KeyboardKey  = KeyboardKey.S
    val right_up: KeyboardKey   = KeyboardKey.UP
    val right_down: KeyboardKey = KeyboardKey.DOWN
    val initial_state: GameState = GameState.TITLE

    Window.init(800, 600, title)
    Window.set_target_fps(60)
    Window.close()
}
```
-->

Scores are formatted with `to_string()` and `pad_left(3, " ")` so the
scoreboard keeps its width as they grow:

<!-- unreleased -->
```iron
val left_score = 7
val right_score = 12
val left_str = left_score.to_string().pad_left(3, " ")
val right_str = right_score.to_string().pad_left(3, " ")

Window.init(800, 600, "scores").expect("Window.init")
Draw.begin()
Draw.text(left_str, Int32(200), Int32(20), Int32(40), WHITE)
Draw.text(right_str, Int32(600), Int32(20), Int32(40), WHITE)
Draw.end()
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
val left_score = 7
val right_score = 12
val left_str = left_score.to_string().pad_left(3, " ")
val right_str = right_score.to_string().pad_left(3, " ")

Window.init(800, 600, "scores")
Draw.begin()
Draw.text(left_str, Int32(200), Int32(20), Int32(40), WHITE)
Draw.text(right_str, Int32(600), Int32(20), Int32(40), WHITE)
Draw.end()
Window.close()
```
-->

### The ball and the paddles

The ball's position is a `Vector2`; its velocity is integrated each frame
and it is drawn as a filled rectangle. `Vector2` takes `Float32`
components, raylib is float-first at the ABI boundary:

<!-- unreleased -->
```iron
val ball_origin: Vector2 = Vector2(Float32(400.0), Float32(300.0))
Window.init(800, 600, "ball").expect("Window.init")
Draw.begin()
Draw.rectangle(0, 250, 10, 100, WHITE)
Draw.line(400, 0, 400, 600, DARKGRAY)
Draw.end()
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
val ball_origin: Vector2 = Vector2(Float32(400.0), Float32(300.0))
Window.init(800, 600, "ball")
Draw.begin()
Draw.rectangle(0, 250, 10, 100, WHITE)
Draw.line(400, 0, 400, 600, DARKGRAY)
Draw.end()
Window.close()
```
-->

Input is polled with `Keyboard.is_down` (held) and `Keyboard.is_pressed`
(edge), using the `KeyboardKey` enum:

<!-- unreleased -->
```iron
Window.init(800, 600, "input").expect("Window.init")
val start: Bool      = Keyboard.is_pressed(KeyboardKey.SPACE)
val left_up: Bool    = Keyboard.is_down(KeyboardKey.W)
val left_down: Bool  = Keyboard.is_down(KeyboardKey.S)
val right_up: Bool   = Keyboard.is_down(KeyboardKey.UP)
val right_down: Bool = Keyboard.is_down(KeyboardKey.DOWN)
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
Window.init(800, 600, "input")
val start: Bool      = Keyboard.is_pressed(KeyboardKey.SPACE)
val left_up: Bool    = Keyboard.is_down(KeyboardKey.W)
val left_down: Bool  = Keyboard.is_down(KeyboardKey.S)
val right_up: Bool   = Keyboard.is_down(KeyboardKey.UP)
val right_down: Bool = Keyboard.is_down(KeyboardKey.DOWN)
Window.close()
```
-->

In the game loop these drive the paddles' `y` positions, and the SPACE
press moves `GameState.TITLE` to `PLAYING`. Paddles are drawn with
`Draw.rectangle(x, y, w, h, color)`, the same primitive as the ball.

### Collision

Pong bounces the ball off the paddles and walls with axis-aligned
rectangle intersection:

```iron
val paddle = Rectangle(Float32(0), Float32(250), Float32(10), Float32(100))
val ball   = Rectangle(Float32(395), Float32(295), Float32(10), Float32(10))

if Rectangle.collides(paddle, ball) {
    println("bounce")
}
```

The [Collision reference](https://ironlang.dev/raylib/reference/coll.html)
has the full set: rectangle against rectangle, rectangle against circle,
circle against circle, point in rectangle, and the 3D sphere, box and ray
tests.

### Audio

Audio is two steps: initialize the device, then load and play sounds:

<!-- unreleased -->
```iron
Window.init(800, 600, "audio").expect("Window.init")
Audio.init().expect("Audio.init")
match Sound.load("tests/assets/bounce.wav") {
    Result.Ok(bounce) -> {
        val played = bounce.play()
        bounce.unload()
    }
    Result.Err(e) -> { println("no sound: {e}") }
}

Audio.close()
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
Window.init(800, 600, "audio")
Audio.init()
val bounce: Sound = Sound.load("tests/assets/bounce.wav")

if Sound.is_valid(bounce) {
    val _ = Sound.play(bounce)
}

Sound.unload(bounce)
Audio.close()
Window.close()
```
-->

<!-- unreleased -->
A missing `bounce.wav`, or a machine without a sound device, need not end
the game: `examples/pong` keeps its sound as a `Sound?` and plays in silence
without one. See [When something fails](#when-something-fails).
<!-- /unreleased -->
<!-- released:
The `Sound.is_valid` guard is the pattern for "the asset did not load"
(missing file, wrong format, a headless machine): a missing `bounce.wav`
must not crash the game. For music streams and the mixer see the
-->
<!-- unreleased -->
For music streams and the mixer see the
<!-- /unreleased -->
[Audio reference](https://ironlang.dev/raylib/reference/audio.html).

## Rotating cube, a first 3D scene

[examples/rotating_cube/rotating_cube.iron](../examples/rotating_cube/rotating_cube.iron)
is the Iron version of raylib's "hello 3D": a window, an orbital camera,
a cube with a wireframe over a grid, in about sixty lines. It is the
cleanest template for any 3D program.

A `Camera3D` is built from a position, a target, an up vector, the field of
view and the projection. It is a `var`: the orbital update rebinds it every
frame:

<!-- unreleased -->
```iron
var cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0),  Float32(0.0),  Float32(0.0)),
    Vector3(Float32(0.0),  Float32(1.0),  Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val size   = Float32(2.0)

Window.init(800, 600, "Rotating Cube").expect("Window.init")
Window.set_target_fps(60)
while not Window.should_close() {
    cam = Camera3D.update(cam, CameraMode.ORBITAL)

    Draw.begin()
    Draw.clear(SKYBLUE)
    Draw.begin_mode_3d(cam)

    Draw.cube(origin, size, size, size, RED)
    Draw.cube_wires(origin, size, size, size, BLACK)
    Draw.grid(Int32(10), Float32(1.0))

    Draw.end_mode_3d()
    Draw.end()
}
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
var cam = Camera3D(
    Vector3(Float32(10.0), Float32(10.0), Float32(10.0)),
    Vector3(Float32(0.0),  Float32(0.0),  Float32(0.0)),
    Vector3(Float32(0.0),  Float32(1.0),  Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))
val size   = Float32(2.0)

Window.init(800, 600, "Rotating Cube")
Window.set_target_fps(60)
while not Window.should_close() {
    cam = Camera3D.update(cam, CameraMode.ORBITAL)

    Draw.begin()
    Draw.clear(SKYBLUE)
    Draw.begin_mode_3d(cam)

    Draw.cube(origin, size, size, size, RED)
    Draw.cube_wires(origin, size, size, size, BLACK)
    Draw.grid(Int32(10), Float32(1.0))

    Draw.end_mode_3d()
    Draw.end()
}
Window.close()
```
-->

3D drawing is bracketed by `Draw.begin_mode_3d(cam)` and
`Draw.end_mode_3d()` inside the normal frame; between them every `Draw.*`
call renders in 3D space. `Camera3D.update(cam, CameraMode.ORBITAL)`
supplies the rotation, so there is no angle math to write; `Draw.grid`
takes no color, raylib draws it in a fixed gray. Build and run it with:

```sh
iron build examples/rotating_cube/rotating_cube.iron
./rotating_cube
```

For cylinders, capsules, planes, rays and the other camera modes see the
[3D Drawing reference](https://ironlang.dev/raylib/reference/draw3d.html).

## Post-FX, the shader pipeline

[examples/post_fx/post_fx.iron](../examples/post_fx/post_fx.iron) renders a
3D scene into an offscreen texture and draws that texture through a
fragment shader: the blueprint for screen-space effects, bloom, color
grading and any post-processing. SPACE toggles between a grayscale and an
invert shader at run time; the shaders are in
[tests/assets/shaders](../tests/assets/shaders/).

Raylib resources have one owner. Calls borrow them, and `unload()` ends
their lifetime. Draw with a render target’s texture in place, then unload
the render target after its last use.

Two `Shader` resources are loaded at startup; each frame renders the scene
into the `RenderTexture`, then draws that texture full screen with the
active shader:

<!-- unreleased -->
```iron
var cam = Camera3D(
    Vector3(Float32(4.0), Float32(4.0), Float32(4.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))

Window.init(800, 600, "post fx").expect("Window.init")
val rt = RenderTexture.load(Int32(800), Int32(600)).expect("RenderTexture.load")

-- An empty vertex shader path uses raylib's default full-screen quad stage.
val fx_grayscale = Shader.load("", "tests/assets/shaders/grayscale.fs").expect("Shader.load")
val fx_invert    = Shader.load("", "tests/assets/shaders/invert.fs").expect("Shader.load")
var invert = false

while not Window.should_close() {
    if Keyboard.is_pressed(KeyboardKey.SPACE) {
        invert = not invert
    }

    -- Pass 1: the 3D scene into the offscreen render texture.
    Draw.begin_texture_mode(rt)
    Draw.clear(RAYWHITE)
    Draw.begin_mode_3d(cam)
    Draw.cube(origin, Float32(2.0), Float32(2.0), Float32(2.0), RED)
    Draw.end_mode_3d()
    Draw.end_texture_mode()

    -- Pass 2: the render texture through the active shader. The negative
    -- height flips it: a render texture's origin is bottom left in OpenGL.
    Draw.begin()
    Draw.clear(BLACK)
    if invert {
        Draw.begin_shader_mode(fx_invert)
    } else {
        Draw.begin_shader_mode(fx_grayscale)
    }
    Texture.draw_rec(
        rt.texture,
        Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0)),
        Vector2(Float32(0.0), Float32(0.0)),
        WHITE
    )
    Draw.end_shader_mode()
    Draw.end()
}
fx_invert.unload()
fx_grayscale.unload()
rt.unload()
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
var cam = Camera3D(
    Vector3(Float32(4.0), Float32(4.0), Float32(4.0)),
    Vector3(Float32(0.0), Float32(0.0), Float32(0.0)),
    Vector3(Float32(0.0), Float32(1.0), Float32(0.0)),
    Float32(45.0),
    CameraProjection.PERSPECTIVE
)
val origin = Vector3(Float32(0.0), Float32(0.0), Float32(0.0))

Window.init(800, 600, "post fx")
val rt = RenderTexture.load(Int32(800), Int32(600))

-- An empty vertex shader path uses raylib's default full-screen quad stage.
val fx_grayscale = Shader.load("", "tests/assets/shaders/grayscale.fs")
val fx_invert    = Shader.load("", "tests/assets/shaders/invert.fs")
var invert = false

while not Window.should_close() {
    if Keyboard.is_pressed(KeyboardKey.SPACE) {
        invert = not invert
    }

    -- Pass 1: the 3D scene into the offscreen render texture.
    Draw.begin_texture_mode(rt)
    Draw.clear(RAYWHITE)
    Draw.begin_mode_3d(cam)
    Draw.cube(origin, Float32(2.0), Float32(2.0), Float32(2.0), RED)
    Draw.end_mode_3d()
    Draw.end_texture_mode()

    -- Pass 2: the render texture through the active shader. The negative
    -- height flips it: a render texture's origin is bottom left in OpenGL.
    Draw.begin()
    Draw.clear(BLACK)
    if invert {
        Draw.begin_shader_mode(fx_invert)
    } else {
        Draw.begin_shader_mode(fx_grayscale)
    }
    Texture.draw_rec(
        rt.texture,
        Rectangle(Float32(0.0), Float32(0.0), Float32(800.0), Float32(-600.0)),
        Vector2(Float32(0.0), Float32(0.0)),
        WHITE
    )
    Draw.end_shader_mode()
    Draw.end()
}
fx_invert.unload()
fx_grayscale.unload()
rt.unload()
Window.close()
```
-->

<!-- unreleased -->
A resource used after it was freed stops the program, in a build without the
borrow checker as well: `iron: Texture.draw uses a Texture that was freed`.
`is_valid()` answers `false` for it. What frees a resource:

- its `unload()`. The parts go with it: the texture of a font or of a render
  texture, the stream of a sound, the mesh a model was made from
  (`Model.from_mesh`), the textures a material was given
  (`Material.set_texture`).
- a method that gives back a changed `Image` or `Wave`, such as `resize` or
  `format`: raylib frees the old pixels or samples, so go on with the result.
  The drawing methods (`draw_pixel`, `clear_background`) and `alpha_clear`
  write into the pixels the image has, and the image they were called on stays
  good.

raylib's default font and default shader are its own: `unload()` leaves them
alone, and the font ends when the window closes.

A sound and its aliases play the same samples. Unload each of them once, in
any order: `unload()` and `unload_alias()` do the same, and the samples are
freed with the last sound that plays them. A music from
`Music.load_from_memory` keeps a copy of the bytes until its `unload()`, so
the list it was loaded from may change or end while it plays.
<!-- /unreleased -->

Shader uniforms are resolved by name once at load time and written per
frame with `Shader.set_value`. The invert shader takes a `u_intensity`
float, passed as its little-endian IEEE-754 bytes:

<!-- unreleased -->
```iron
Window.init(800, 600, "uniforms").expect("Window.init")
val fx_invert = Shader.load("", "tests/assets/shaders/invert.fs").expect("Shader.load")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")

-- Float32(1.0) is 0x3F800000: [0x00, 0x00, 0x80, 0x3F] little endian.
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]

-- The location is null when the shader does not use that uniform.
if loc_intensity != null {
    Shader.set_value(fx_invert, loc_intensity, intensity_bytes, ShaderUniformDataType.FLOAT)
}
Window.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
Window.init(800, 600, "uniforms")
val fx_invert = Shader.load("", "tests/assets/shaders/invert.fs")
val loc_intensity = Shader.get_location(fx_invert, "u_intensity")

-- Float32(1.0) is 0x3F800000: [0x00, 0x00, 0x80, 0x3F] little endian.
val intensity_bytes: [UInt8] = [UInt8(0), UInt8(0), UInt8(128), UInt8(63)]

-- raylib ignores the write when the uniform was not found (location -1).
if loc_intensity >= Int32(0) {
    Shader.set_value(fx_invert, loc_intensity, intensity_bytes, ShaderUniformDataType.FLOAT)
}
Window.close()
```
-->

Matrix uniforms, texture samplers and the full `ShaderUniformDataType`
enum are in the [Shader reference](https://ironlang.dev/raylib/reference/shader.html).

<!-- unreleased -->
## When something fails

What raylib, the file system, the graphics driver or the sound device can
refuse returns a `Result` whose error is a `RaylibError`: opening the window
and the sound device, every loader, every writer, `play()` of a sound or a
music. A value in `Result.Ok` is good to use.

```iron
import raylib

func why(e: RaylibError) -> String {
    return match e {
        RaylibError.File(cause) -> "the file: {cause}"
        RaylibError.Unsupported(path, kind) -> "{path}: no reader for {kind}"
        RaylibError.Decode(path, what) -> "{path} is damaged: {what}"
        RaylibError.ShaderCompile(stage, log) -> "the {stage} shader: {log}"
        else -> "{e}"
    }
}

func main() {
    match Image.load("hero.png") {
        Result.Ok(hero) -> {
            println("{hero.width} x {hero.height}")
            hero.unload()
        }
        Result.Err(e) -> { println(why(e)) }
    }
}
```

| `RaylibError` | what happened |
|---|---|
| `File(IOError)` | a file could not be read or written; it may be one that the file asked for names, such as the picture of a `.fnt` |
| `Unsupported(path, type)` | no reader or writer for that extension or type |
| `Decode(path, what)` | the bytes are not a valid file of their type |
| `Empty` | there is nothing to work on: an image without pixels, a wave without samples |
| `Gpu(message)` | the driver refused a texture, a framebuffer or a mesh |
| `ShaderCompile(stage, log)`, `ShaderLink(log)` | the driver's log; the stage is `"vertex"` or `"fragment"` |
| `Platform(number, description, step)` | the window could not be opened: what GLFW said, and the step |
| `Rejected(what)` | what was asked for is not possible |
| `AudioDeviceNotReady` | `Audio.init` was not called or did not succeed |
| `AudioDeviceInit(step, number)` | what `Audio.init` was doing, and miniaudio's number |
| `AudioBuffer(message)` | the buffer of a sound, a music or a stream could not be made |
| `NoFreeSlot` | 16 sounds and music are playing |

The path is empty when the bytes came from memory. A loader does not put
something else in the place of what failed: a shader that does not compile is
an error, not raylib's default shader, and a font that cannot be read is not
the default font. One thing is not an error: a model whose texture or `.mtl`
file is missing loads with the default material.

`Material.load` and `ModelAnimation.load` give an empty list for a file that
is read and has no material or animation. `Image.load_anim` returns the image
and its number of frames.

What the standard library does is not in the binding a second time. Files are
read, written, listed and asked about with `IO` (`import io`), base64
is `Base64` of `import encoding`, and text is split, joined, compared and
converted by `String` itself. `Files` has what only raylib has: the files
dropped on the window (`Files.load_dropped()` returns their paths and ends the
drop), DEFLATE, checksums, and the working directory of the program.
<!-- /unreleased -->

## Without a window

raylib keeps its OpenGL state, its window handle and its built-in font only
while a window is open. A call that needs them when none is open (before
`Window.init`, after `Window.close`, or after a `Window.init` that could
not open a window because the machine has no display) stops the program
and names the call:

```text
iron: Draw.rectangle needs a window, and none is open
  hint: call it after Window.init() and before Window.close(); Window.is_ready() is false when the window could not be opened
```

That covers everything under `Draw`, drawing a texture, a font or a model,
`Text.measure` (it uses the built-in font), generating a mesh, loading a
model or a material,<!-- unreleased --> loading a texture, a render texture or a shader,<!-- /unreleased --> reading and writing shader uniforms, reading the
screen back, and the calls that change the window or the pointer
(`Window.set_title`, `Window.set_size`, `Mouse.set_position`,
`Window.wait_time`, ...).

What does not need the window keeps working without one: math, collision,
`Image` (generation, drawing into an image, files), `Wave`, `Sound`,
`Music` and `Audio`, the `Text` helpers, `Files`. And three kinds of call
are left to raylib, which answers without touching what is gone:

- queries: `Window.is_ready()` is false, `Window.should_close()` is true
  (so the usual main loop does not run), sizes, monitors, keys and the
  pointer read as zero<!-- unreleased -->, `Window.is_focused()` is false<!-- /unreleased -->;
- loading a <!-- unreleased -->font: it loads with its glyphs, so it can draw
  text into an `Image` (`Image.text_ex`, `Image.draw_text_ex`), but it has
  no texture: drawn to the screen once a window is open, the text comes in
  the built-in font. Load a font that is drawn after `Window.init`<!-- /unreleased --><!-- released: texture, a render texture, a shader or a font: the handle is
  invalid, as it is for a missing file (`is_valid()`) -->;
- `unload()`, and `Window.close()` itself: unloading after the window
  closed releases what is left, and closing twice does nothing.

A window can be opened again after it was closed.

<!-- unreleased -->
## Files that are not what they say

A font, a picture, a sound or a 3D model that is short, damaged or something else
altogether is `RaylibError.Decode`. That holds for a file and for a list
given to a `load_from_memory`, and nothing outside the bytes of the file is
read, whatever its header says.

- A font with an offset that leaves the file, a glyph made of itself, no
  height, or none of the characters asked for is not loaded. A font size is
  1 to 32767.
- A sound has at least 1000 frames a second. One that states fewer is
  converted to the rate of the device for the whole of its time, which for a
  damaged number is gigabytes from a small file.
- A `.dds` file holds every mipmap level its header counts, in one of the
  formats raylib reads: 16, 24 and 32 bits a pixel, DXT1, DXT3 and DXT5.
- A wave has the frames that could be decoded, when a file that was cut
  promises more. A music plays silence where nothing can be decoded.
  A music of more than 768000 frames a second is not loaded.
- A module (`.mod`, `.xm`) whose song names a pattern the file does not have,
  or patterns without rows, is not loaded. A sample that was cut plays as far
  as it goes, and a loop that leaves its sample ends with it.

- A model (`.obj`, `.gltf`, `.glb`, `.iqm`, `.vox`, `.m3d`) with a corner, a triangle,
  a joint or an array the file does not have is not loaded, and an animation
  file like that is an error. An `.obj` whose normal or texture corner
  is missing loads without it. A face may have any number of corners: it is cut
  into triangles from its first corner.
<!-- /unreleased -->

## Numbers outside a range

raylib indexes its own tables, and reads the lists and texts it is given,
with the numbers that come with them, and checks few of them. The binding
<!-- unreleased -->
checks them before raylib sees them, so a number a program computed wrongly
is never a read or a write outside a table, a list or a text.

An index or an offset outside its range is a mistake in the program and
stops it, as the index of a list does, with the call, the argument and the
range:

```text
iron: Gamepad.get_name with gamepad outside 0 to 3
  gamepad: 4
```

- **An index of one of raylib's tables.** A gamepad is 0 to 3, a touch point
  0 to 7, the vertex buffer of `Mesh.update_buffer` 0 to 6, a monitor given
  to `Window.set_monitor` one there is, and `Model.set_mesh_material` takes a
  mesh and a material of the model. A gamepad in the table that is not
  connected is an ordinary answer: `Gamepad.is_available` and the button
  queries are false, `get_axis_count` is 0, `get_axis_movement` is the
  resting value.
- **An offset into a text.** `Text.codepoint_at`, `codepoint_next` and
  `codepoint_previous` take a byte offset in 0..length, and `Text.insert` a
  position in it. `codepoint_previous` at offset 0 returns `(0, 0)`, no
  codepoint and no bytes consumed.
- **A place in an image or a wave.** `Image.get_color` takes a pixel of the
  image, `Image.crop` and `Image.from_rectangle` a rectangle that has a pixel
  on it, `Wave.crop` a range with a frame that lies in the wave.
- **A format.** `Text.format_i`, `format_f` and `format_s` take a format with
  at most one conversion, of the type of the value.
- **A count of different values.** `Random.load_sequence` gives values that
  are all different, so the count is at most the size of the range.

A question that may have no answer returns `null`: the clipboard, a monitor
that is not there, the name of a key or a gamepad, `Shader.get_location`,
`Text.find_index`, a glyph the font does not have, a number that is no
codepoint.

The other numbers have an answer:

<!-- /unreleased -->
<!-- released:
checks them before raylib sees them, so a number a program computed wrongly
is never a read or a write outside a table, a list or a text. What such a
call answers is what the function answers when there is nothing there:

- **An index of one of raylib's tables.** A gamepad outside 0..3 is a
  gamepad that is not connected: `Gamepad.is_available` and the button
  queries are false, `get_name` is empty, `get_axis_count` is 0,
  `get_axis_movement` is the resting value. A touch point outside 0..7 is
  at `(-1, -1)` with id -1. `Mesh.update_buffer` does nothing for a vertex
  buffer outside 0..6, and `Model.set_mesh_material` returns the model as
  it was for a mesh or a material the model does not have.
- **An offset into a text.** `Text.codepoint_at`, `codepoint_next` and
  `codepoint_previous` take a byte offset in 0..length; outside it they
  return `(0, 0)`, no codepoint and no bytes consumed, and so does
  `codepoint_previous` at offset 0.
-->
- **A count or a size that comes with a list.** The count is held to the
  length of the list: `Draw.triangle_fan`, `triangle_strip`, `line_strip`,
  the five `Draw.spline_*` and `Draw.triangle_strip_3d` (points),
  `Image.draw_triangle_fan` and `draw_triangle_strip`,
  `Mesh.draw_instanced` (transforms), `Shader.set_value_v` (values of the
  uniform's type), `Sound.update` and `AudioStream.update` (frames), and
  the `data_size` of<!-- released:  `Image.load_from_memory`,
  `Image.load_anim_from_memory`, `Wave.load_from_memory`,
  `Music.load_from_memory`, `Font.from_memory`, `Font.load_data` and-->
  `Mesh.update_buffer`. A list too short for the request does nothing<!-- released:  or
  loads nothing: `Shader.set_value` with fewer bytes than the uniform has,
  `Image.kernel_convolution` with a `kernel_size` larger than the kernel.--><!-- unreleased -->:
  `Image.kernel_convolution` with a `kernel_size` larger than the kernel.
  `Shader.set_value` with fewer bytes than the uniform has stops the
  program.<!-- /unreleased -->
- **The pixels of a texture.** `Texture.update` and `update_rec` take the
  pixels as a list of bytes and need the whole texture's, or the whole
  rectangle's, in the texture's format
  (`Color.pixel_data_size(width, height, format)` bytes). Here a mistake
  is not answered quietly: a shorter list, or a rectangle that is not
  inside the texture, stops the program with a message that names the
  call and the two sizes.
- **A size raylib computes a buffer from.** An image has at least one
  pixel and at most 536870911 (four bytes each fit `Int32`): the `Image`
  generators return the empty image for any other size<!-- released: , as a load that
  failed does-->, and `Image.resize`, `resize_nn` and `resize_canvas` return
  the image as it was. `Image.checked` and `Image.cellular` need a check
  and a tile size of at least 1. `Image.blur_gaussian` holds its size to
  the image and does nothing for a negative one; `Image.load_palette`
  <!-- unreleased -->is an error<!-- /unreleased --><!-- released: returns no colours--> for a size below 1; `Image.dither` takes the three
  splits of 16 bits raylib has a format for (5-6-5-0, 5-5-5-1, 4-4-4-4).
  The mesh generators return the empty mesh for a count too large to
  address (65536 points for the sphere, hemisphere, torus, knot and plane,
  4096 slices for the cylinder and the cone, 1048576 sides for the
  polygon), as raylib does for one too small. `Wave.format` and
  `AudioStream.load` take 8, 16 or 32 bits a sample;
  `AudioStream.set_buffer_size_default` takes 0 to 1048576 frames.
<!-- unreleased -->
- **A count of segments.** The sectors, rings, polygons, rounded rectangles,
  cylinders and capsules of `Draw` take at most 4096 segments or sides, the
  spheres and the capsules 1024 rings and 1024 slices, and `Draw.grid` 65536
  slices. A larger count draws the shape with that many.
- **A wave of any length.** `Wave.copy`, `crop` and `load_samples` take a wave
  as long as memory holds. `Sound.from_wave` and `Wave.to_sound` are an error
  for a sound of 4 GiB or more once it is in the device's format and for a
  wave of fewer than 1000 frames a second, and
  `Wave.export` for a file of 2 GiB or more.
- **A range of random values.** `Random.get_value` and `load_sequence` take
  any two `Int32`, in either order.
- **A rectangle or a point beside an image.** `Image.from_rectangle`, `crop`
  and `draw` use the part of a rectangle that lies on its image, in whole
  pixels. With no part left (or a NaN) `draw` returns the image as it was,
  and the other two stop the program. A shape is drawn where it
  meets the image, whatever its coordinates. `Image.rotate` and `to_pot`
  return the image as it was when the new size is one no image can have, and
  `Image.text_ex` returns the empty image for such a font size or spacing.
- **The levels and the format of an image.** An operation that replaces the
  pixels (`crop`, `resize`, `rotate`, `flip_vertical`, `color_tint`, ...)
  makes the first level only, and the result has `mipmaps` 1: call
  `mipmaps()` last. `format` and `color_grayscale` make the levels again.
  The operations on pixels do nothing to an image in a compressed format,
  `from_rectangle` returns the empty image for it, and `load_colors` and
  `export_to_memory` are errors; it can be copied, made a texture, and exported to `.ktx` or `.raw`.
  `Texture.load_cubemap` is an error for an image that does not have the
  shape of the layout.
<!-- /unreleased -->
<!-- unreleased -->
- **An empty font**, which only `Font.default()` before a window gives: it
  has no glyphs, and `Font.draw_codepoint` and `draw_codepoints` draw with
  the default font.
<!-- /unreleased -->
<!-- released:
- **A handle of a load that failed.** `Font.get_glyph_info` and
  `get_glyph_atlas_rec` return the zero glyph and rectangle,
  `Font.draw_codepoint` and `draw_codepoints` draw with the default font,
  `Sound.alias` returns a sound that is not valid, and `Music.seek` and
  the stream processors do nothing.
-->

<!-- unreleased -->
How the rest of the library reports what fails is in
[failure-convention.md](failure-convention.md).
<!-- /unreleased -->
<!-- released:
These answers are the ones the functions already gave for a number too
large where raylib did check. Reporting them as failures instead, by the
convention of [failure-convention.md](failure-convention.md), is the
subject of #1888.
-->

## Running without a person

A program with the usual `while not Window.should_close()` loop can be run
by a test or on a build machine with<!-- released:  two--> environment variables, read when
the window opens:

- `IRON_RAYLIB_EXIT_AFTER_FRAMES=N` makes `Window.should_close()` true once
  `N` frames have been drawn (`Draw.end()` counts them).
- `IRON_RAYLIB_SCREENSHOT=path.png` writes frame `N` to that file, exactly
  as the program drew it; with no frame count it is the first frame.
<!-- unreleased -->
- `IRON_RAYLIB_FRAME_COUNT=path` keeps the number of frames drawn so far in
  that file. A script that sends keys and clicks to the program waits for
  the number to grow by three between a press and its release, and before the
  next step: a wait in milliseconds is too short on a busy machine, where one
  frame may see the press and the release together, or neither.
<!-- /unreleased -->

With <!-- unreleased -->none<!-- /unreleased --><!-- released: neither--> set nothing changes. On a machine without a screen, Xvfb with
Mesa's software OpenGL is a complete display:

```sh
iron build examples/pong/pong.iron
IRON_RAYLIB_SCREENSHOT=pong.png xvfb-run -a -s "-screen 0 1280x800x24 -noreset" ./pong
```

<!-- unreleased -->
`IRON_RAYLIB_AUDIO=null`, read by `Audio.init`, plays to a device that
discards the sound, on a machine with a sound card or without one. It takes
the sound at the speed of a real device, so plays end, streams ask for more
and audio callbacks run as they do for a person who listens.
<!-- /unreleased -->

This is how the binding itself is tested (`tests/raylib/run.sh`): every
example below is run this way and its first frame compared with the
picture shown here, and programs under `tests/raylib/window/` check the
window, keyboard, mouse and text input (with real X events), drawing,
fonts, textures, shaders, timing and resource lifetimes. The first frame
is the one compared because raylib's frame time is zero on it, so nothing
that moves with time has moved yet.

## Examples

Six programs under [examples/](../examples/) exercise every category of
the binding. Each builds with `iron build examples/<name>/<name>.iron` and
runs natively and on the web target. The pictures are the first frame of
each, taken by the test suite under software OpenGL.

![pong](https://ironlang.dev/raylib/examples/screenshots/pong.png)

[pong](../examples/pong/pong.iron): a two-player paddle game. W and S move
the left paddle, the arrow keys the right one, collisions play a bounce
sound, and one main loop moves through the title, play and game-over
states. Window, input, 2D drawing, collision, audio.

![rotating_cube](https://ironlang.dev/raylib/examples/screenshots/rotating_cube.png)

[rotating_cube](../examples/rotating_cube/rotating_cube.iron): an orbital
`Camera3D` over a colored cube with a wireframe on a 10 by 10 grid. A
compact 3D starting point. Window, 3D drawing, math.

![model_viewer](https://ironlang.dev/raylib/examples/screenshots/model_viewer.png)

[model_viewer](../examples/model_viewer/model_viewer.iron): loads a 3D
model with a procedural fallback when the asset is missing, draws its
bounding box and lets the camera orbit it. Models, 3D drawing, files.

![post_fx](https://ironlang.dev/raylib/examples/screenshots/post_fx.png)

[post_fx](../examples/post_fx/post_fx.iron): the shader pipeline above,
with a render texture, the two shaders toggled with SPACE and a uniform.
Shaders, textures.

![raylib_showcase](https://ironlang.dev/raylib/examples/screenshots/raylib_showcase.png)

[raylib_showcase](../examples/raylib_showcase/raylib_showcase.iron): a
single file touching the whole binding, useful as a lookup of real call
sites.

![trading_ui](https://ironlang.dev/raylib/examples/screenshots/trading_ui_candles.png)

[trading_ui](../examples/trading_ui/trading_ui.iron): the screen of a
trading tool on made-up data. A watchlist whose rows change every tick,
filtered by a text field and selected with the mouse; a chart of 50,000
points as a line or as candles, zoomed with the wheel and panned by
dragging; buttons and a status line. The chart draws one span per pixel
column (or one candle per eight), so its cost follows the width of the
window and the points in view, not the length of the history; the history
is a ring, so the newest point replaces the oldest and memory stays flat.
There is no widget library in the binding (raygui is not bound): a button
here is fifteen lines of `Draw` and `Mouse`. Window, input, 2D drawing,
text.

```sh
iron build examples/pong/pong.iron && ./pong
iron build --target=web examples/pong/pong.iron    # dist/web/index.html
```

What of raylib's API is bound and what is not is listed in
[docs/dev/raylib-coverage.md](dev/raylib-coverage.md).

## Contributing to the binding

The binding is `src/stdlib/raylib.iron` (the Iron declarations) with the C
shim in `src/stdlib/iron_raylib.c` and `iron_raylib.h`. When a function
is added, its category's reference page under
`docs/site/content/raylib-reference/` gets an entry with the signature, a short
description, an example and the three links (the raylib cheatsheet, the
Iron source line, a test); a function worth a tutorial gets a section in this guide,
and a showcase-level feature gets an example and a screenshot under
`docs/site/public/raylib/examples/screenshots/`.
