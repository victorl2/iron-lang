# Windows, drawing and sound: `raylib`

<!-- doctest-flags: --borrow-check=on -->
<!-- doctest-build-only: the programs open a window -->

A window, 2D and 3D drawing, input and sound, from raylib 6.0. It ships with the compiler: `import raylib` and build. For a game, a simulation you can watch, or a tool with a picture.

## The shape of every program

- Open the window, loop until it closes, draw between `Draw.begin()` and `Draw.end()`, close.
- Coordinates and sizes in pixels are `Int32`, positions as vectors `Float32`. A literal takes the type by itself; a variable is written `Int32(x)`.
- Move by time, not by frame: multiply a speed by `Window.get_frame_time()`.

<!-- unreleased -->
```iron
import raylib

func main() {
    Window.init(800, 450, "a ball").expect("Window.init")
    Window.set_target_fps(60)
    var x: Float32 = 100.0
    var speed: Float32 = 240.0
    while not Window.should_close() {
        x += speed * Window.get_frame_time()
        if x > 780.0 or x < 20.0 { speed = -speed }
        Draw.begin()
        Draw.clear(BLACK)
        Draw.circle_v(Vector2(x, 225.0), 20.0, RED)
        Draw.text("ESC closes", 10, 10, 20, WHITE)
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
    Window.init(800, 450, "a ball")
    Window.set_target_fps(60)
    var x: Float32 = 100.0
    var speed: Float32 = 240.0
    while not Window.should_close() {
        x += speed * Window.get_frame_time()
        if x > 780.0 or x < 20.0 { speed = -speed }
        Draw.begin()
        Draw.clear(BLACK)
        Draw.circle_v(Vector2(x, 225.0), 20.0, RED)
        Draw.text("ESC closes", 10, 10, 20, WHITE)
        Draw.end()
    }
    Window.close()
}
```
-->

## Input

- `Keyboard.is_down(KeyboardKey.LEFT)` while it is held; `Keyboard.is_pressed(...)` once.
- `Mouse.get_position()` is a `Vector2`.

<!-- unreleased -->
```iron
import raylib

func main() {
    Window.init(800, 450, "input").expect("Window.init")
    var x: Float32 = 400.0
    while not Window.should_close() {
        if Keyboard.is_down(KeyboardKey.LEFT) { x -= 4.0 }
        if Keyboard.is_down(KeyboardKey.RIGHT) { x += 4.0 }
        Draw.begin()
        Draw.clear(DARKGRAY)
        Draw.rectangle_v(Vector2(x, 400.0), Vector2(80.0, 12.0), WHITE)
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
    Window.init(800, 450, "input")
    var x: Float32 = 400.0
    while not Window.should_close() {
        if Keyboard.is_down(KeyboardKey.LEFT) { x -= 4.0 }
        if Keyboard.is_down(KeyboardKey.RIGHT) { x += 4.0 }
        Draw.begin()
        Draw.clear(DARKGRAY)
        Draw.rectangle_v(Vector2(x, 400.0), Vector2(80.0, 12.0), WHITE)
        Draw.end()
    }
    Window.close()
}
```
-->

## Pictures, sounds and other resources

- `Texture.load(path)`, `Sound.load(path)`, `Font.load(path)`: load after `Window.init`, before the loop, never inside it.<!-- unreleased --> Each returns a `Result`: `.expect("hero.png")` stops the program with the reason, `match` handles it ([when something fails](../raylib.md#when-something-fails)).<!-- /unreleased -->
- They are `nocopy`: one owner. Give them to functions, which borrow them; to keep one in two places, make it `shared`.
- Call `unload()` before `Window.close()`. A resource used after `unload()` stops the program with a message.

## State

Keep the state of the game in one object with an `update` that takes the time step, and a function that draws it. The object can then be tested without a window.

<!-- unreleased -->
```iron
import raylib

object Ball {
    var x: Float32
    var dx: Float32
    init() {
        self.x = 100.0
        self.dx = 200.0
    }
    func update(dt: Float32) {
        self.x += self.dx * dt
        if self.x > 780.0 or self.x < 20.0 { self.dx = -self.dx }
    }
}

func draw(ball: Ball) {
    Draw.begin()
    Draw.clear(BLACK)
    Draw.circle_v(Vector2(ball.x, 225.0), 20.0, RED)
    Draw.end()
}

func main() {
    Window.init(800, 450, "state").expect("Window.init")
    var ball = Ball()
    while not Window.should_close() {
        ball.update(Window.get_frame_time())
        draw(ball)
    }
    Window.close()
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import raylib

object Ball {
    var x: Float32
    var dx: Float32
    init() {
        self.x = 100.0
        self.dx = 200.0
    }
    func update(dt: Float32) {
        self.x += self.dx * dt
        if self.x > 780.0 or self.x < 20.0 { self.dx = -self.dx }
    }
}

func draw(ball: Ball) {
    Draw.begin()
    Draw.clear(BLACK)
    Draw.circle_v(Vector2(ball.x, 225.0), 20.0, RED)
    Draw.end()
}

func main() {
    Window.init(800, 450, "state")
    var ball = Ball()
    while not Window.should_close() {
        ball.update(Window.get_frame_time())
        draw(ball)
    }
    Window.close()
}
```
-->

## In a browser

`iron build --target=web` builds a page. It needs Emscripten (`emcc`).

## The three most common mistakes

A `Float32` mixed with a `Float`: declare the variable `Float32`, or convert.

<!-- doctest-expect-error: E0202 -->
```iron
import raylib

func main() {
    var x = 100.0
    x += Window.get_frame_time()
}
```

An `Int` where pixels are expected: `Int32(size)`.

<!-- doctest-expect-error: E0217 -->
```iron
import raylib

func main() {
    var size = 20
    size += 1
    Draw.text("score", 10, 10, size, WHITE)
}
```

A picture copied to a second name: keep one owner, or `shared Image.color(8, 8, RED)`.

<!-- doctest-expect-error: E0286 -->
```iron
import raylib

func main() {
    val a = Image.color(8, 8, RED)
    val b = a
    b.unload()
}
```

## More

The [raylib guide](../raylib.md) builds a game step by step. Every function, with its signature, is in `iron`'s raylib reference on the site.
