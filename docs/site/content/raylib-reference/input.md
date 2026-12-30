<!-- doctest-imports: raylib io -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Input reference**
>
> Every raylib input binding across the `Keyboard`, `Mouse`, `Gamepad`, `Touch`, `Gestures`, and `Files` (drop) namespaces.

## Keyboard {#keyboard}

### `Keyboard.is_pressed(key: KeyboardKey) -> Bool` {#keyboard-is-pressed}

Category: [Keyboard](#keyboard) · raylib: `IsKeyPressed(key)`

True for exactly one frame on the key-down edge.

```iron
if Keyboard.is_pressed(KeyboardKey.SPACE) {
    -- start game
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2167) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Keyboard.is_pressed_repeat(key: KeyboardKey) -> Bool` {#keyboard-is-pressed-repeat}

Category: [Keyboard](#keyboard) · raylib: `IsKeyPressedRepeat`

True on the key-down edge *and* on OS-driven key-repeat events. Useful for text editing.

```iron
if Keyboard.is_pressed_repeat(KeyboardKey.BACKSPACE) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2169) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Keyboard.is_down / is_released / is_up(key: KeyboardKey) -> Bool` {#keyboard-is-down}

Category: [Keyboard](#keyboard) · raylib: `IsKeyDown / IsKeyReleased / IsKeyUp`

`is_down`: held. `is_released`: just released (edge). `is_up`: not held.

```iron
var paddle_y = 250
val speed = 5
if Keyboard.is_down(KeyboardKey.W) { paddle_y = paddle_y - speed }
if Keyboard.is_down(KeyboardKey.S) { paddle_y = paddle_y + speed }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2171) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Keyboard.get_pressed() -> KeyboardKey` {#keyboard-get-pressed}

Category: [Keyboard](#keyboard) · raylib: `GetKeyPressed`

Pops one key from the pressed-queue. Returns `KEY_NULL = 0` when queue empty.

```iron
val k = Keyboard.get_pressed()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2177) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Keyboard.get_char_pressed() -> Int32` {#keyboard-get-char-pressed}

Category: [Keyboard](#keyboard) · raylib: `GetCharPressed`

Pops one Unicode codepoint from the character-queue (respects keyboard layout, shift, IME). Returns 0 when empty.

```iron
val c = Keyboard.get_char_pressed()
```

<!-- unreleased -->
`Keyboard.get_name(key: KeyboardKey) -> String?` (`GetKeyName`) is what a key types on the keyboard layout in use: `"q"` for `KeyboardKey.A` on an AZERTY keyboard. Show it when you tell a player which key to press. It is `null` for a key that types nothing, such as Enter, on the web, and with no window open.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2179) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Keyboard.set_exit_key(key: KeyboardKey)` {#keyboard-set-exit-key}

Category: [Keyboard](#keyboard) · raylib: `SetExitKey`

Which key makes `Window.should_close()` return true (default ESC). Pass `KEY_NULL = 0` to disable.

```iron
Keyboard.set_exit_key(KeyboardKey.Q)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2181) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## Mouse {#mouse}

### `Mouse.is_button_pressed / is_button_down / is_button_released / is_button_up(button: MouseButton) -> Bool` {#mouse-is-button-pressed}

Category: [Mouse](#mouse) · raylib: `IsMouseButton*`

Edge vs held predicates for each MouseButton.

```iron
if Mouse.is_button_pressed(MouseButton.LEFT) {
    -- on click
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2201) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Mouse.get_x / get_y / get_position / get_delta` {#mouse-position}

Category: [Mouse](#mouse) · raylib: `GetMouseX / Y / Position / Delta`

Current mouse position in window space; `get_delta` is the frame-to-frame delta.

```iron
val pos = Mouse.get_position()
val d = Mouse.get_delta()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2209) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Mouse.set_position(x: Int32, y: Int32) / set_offset(x, y) / set_scale(x, y)` {#mouse-set-position}

Category: [Mouse](#mouse) · raylib: `SetMousePosition / SetMouseOffset / SetMouseScale`

Warp cursor; apply coordinate offset / scale (useful when window has letterboxing).

```iron
Mouse.set_position(Int32(400), Int32(300))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2217) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Mouse.get_wheel_move() -> Float32` {#mouse-wheel}

Category: [Mouse](#mouse) · raylib: `GetMouseWheelMove`

Vertical wheel delta for this frame. `get_wheel_move_v()` returns Vector2 for 2D wheels.

```iron
var zoom = Float32(1.0)
zoom = zoom + Mouse.get_wheel_move() * Float32(0.1)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2223) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Mouse.set_cursor(cursor: MouseCursor)` {#mouse-set-cursor}

Category: [Mouse](#mouse) · raylib: `SetMouseCursor`

Change cursor shape. See [MouseCursor enum](/raylib/reference/enums.html#mousecursor).

```iron
Mouse.set_cursor(MouseCursor.CROSSHAIR)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2227) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## Gamepad {#gamepad}

### `Gamepad.is_available(gamepad: Int32) -> Bool` {#gamepad-is-available}

Category: [Gamepad](#gamepad) · raylib: `IsGamepadAvailable`

True if gamepad at slot `gamepad` (0-3) is connected.

```iron
if Gamepad.is_available(Int32(0)) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2258) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.get_name(gamepad: Int32) -> String` {#gamepad-get-name}

Category: [Gamepad](#gamepad) · raylib: `GetGamepadName`

Human-readable gamepad name from OS/SDL mapping database.<!-- unreleased --> Returns `String?`: `null` for a gamepad that is not connected. A gamepad outside 0 to 3 stops the program, here and in the calls below.<!-- /unreleased -->

```iron
val name = Gamepad.get_name(Int32(0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2260) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.is_button_pressed / is_button_down / is_button_released / is_button_up(gamepad, button)` {#gamepad-buttons}

Category: [Gamepad](#gamepad) · raylib: `IsGamepadButton*`

Edge + held predicates per gamepad slot and `GamepadButton`.

```iron
if Gamepad.is_button_pressed(Int32(0), GamepadButton.RIGHT_FACE_DOWN) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2262) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.get_button_pressed() -> GamepadButton` {#gamepad-get-button-pressed}

Category: [Gamepad](#gamepad) · raylib: `GetGamepadButtonPressed`

Pops one button from the pressed-queue. Useful for rebind-UI.

```iron
val b = Gamepad.get_button_pressed()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2270) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.get_axis_count(gamepad) / get_axis_movement(gamepad, axis)` {#gamepad-axis}

Category: [Gamepad](#gamepad) · raylib: `GetGamepadAxisCount / GetGamepadAxisMovement`

Stick / trigger values in \[-1, 1] (sticks) or \[0, 1] (triggers).

A gamepad number outside 0..3 is a gamepad that is not connected for every `Gamepad` function: `is_available` and the button queries are false, `get_name` is empty, `get_axis_count` is 0 and `get_axis_movement` is the resting value (-1 for a trigger, 0 for a stick).

```iron
val lx = Gamepad.get_axis_movement(Int32(0), GamepadAxis.LEFT_X)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2272) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.set_mappings(mappings: String) -> Int32` {#gamepad-set-mappings}

Category: [Gamepad](#gamepad) · raylib: `SetGamepadMappings`

Load SDL\_GameControllerDB strings (multiple mappings separated by newlines). Returns count loaded.<!-- unreleased --> Returns `Result[Void, RaylibError]`, not a count.<!-- /unreleased -->

<!-- unreleased -->
```iron
val db_string = IO.read_file("assets/gamecontrollerdb.txt").expect("IO.read_file")
Gamepad.set_mappings(db_string).expect("Gamepad.set_mappings")
```
<!-- /unreleased -->
<!-- released:
```released iron
val db_string = Files.load_text("assets/gamecontrollerdb.txt")
Gamepad.set_mappings(db_string)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2276) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gamepad.set_vibration(gamepad, left_motor, right_motor, duration)` {#gamepad-vibration}

Category: [Gamepad](#gamepad) · raylib: `SetGamepadVibration`

Rumble both motors at \[0..1] intensity for `duration` seconds.

```iron
Gamepad.set_vibration(Int32(0), Float32(1.0), Float32(1.0), Float32(0.25))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2277) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## Touch {#touch}

### `Touch.get_x / get_y / get_position(index) / get_point_id(index) / get_point_count` {#touch-position}

Category: [Touch](#touch) · raylib: `GetTouchX / Y / Position / PointId / PointCount`

Multi-touch state (mobile + touch-enabled desktops). Indexed 0..point\_count-1.<!-- unreleased --> An index outside 0 to 7 stops the program.<!-- /unreleased -->

raylib tracks 8 touch points. For an index outside 0..7 `get_position` is `(-1, -1)` and `get_point_id` is -1.

```iron
val n = Touch.get_point_count()
val p = Touch.get_position(Int32(0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2289) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## Gestures {#gestures}

### `Gestures.set_enabled(flags: Gesture)` {#gestures-set-enabled}

Category: [Gestures](#gestures) · raylib: `SetGesturesEnabled`

<!-- unreleased -->The gestures to detect, in place of those enabled before. All are enabled until the first call; an empty list enables none.<!-- /unreleased --><!-- released: The `Gesture` to detect. One per call: Iron enum values do not combine with `|`. -->

<!-- released:
```released iron
Gestures.set_enabled(Gesture.TAP)
```
-->

<!-- unreleased -->
```iron
Gestures.set_enabled([Gesture.TAP, Gesture.DRAG])
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
Gestures.set_enabled([Gesture.TAP, Gesture.DRAG])
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2322) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gestures.is_detected(gesture: Gesture) -> Bool / Gestures.get_detected() -> Gesture` {#gestures-is-detected}

Category: [Gestures](#gestures) · raylib: `IsGestureDetected / GetGestureDetected`

Query if a specific gesture fired this frame, or get the current one.

```iron
if Gestures.is_detected(Gesture.SWIPE_RIGHT) { }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2324) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Gestures.get_hold_duration / get_drag_vector / get_drag_angle / get_pinch_vector / get_pinch_angle` {#gestures-drag}

Category: [Gestures](#gestures) · raylib: `GetGestureHoldDuration / DragVector / DragAngle / PinchVector / PinchAngle`

Gesture-specific continuous data (hold time in seconds, drag Vector2, angles in radians).

```iron
val drag = Gestures.get_drag_vector()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2328) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## File drop {#filedrop}

### `Files.is_dropped() -> Bool` {#files-is-dropped}

Category: [File drop](#filedrop) · raylib: `IsFileDropped`

True if the user dragged-and-dropped one or more files onto the window this frame.

```iron
if Files.is_dropped() {
    -- handle drop
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2349) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Files.load_dropped() -> FilePathList` {#files-load-dropped}

Category: [File drop](#filedrop) · raylib: `LoadDroppedFiles`

Get the dropped paths. Access via `FilePathList.get(list, index)`; remember to `Files.unload_dropped(list)`.<!-- unreleased --> Returns `[String]`, a list of the program's own, and ends the drop: there is nothing to unload.<!-- /unreleased -->


<!-- unreleased -->
```iron
for path in Files.load_dropped() { println(path) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val list = Files.load_dropped()
Files.unload_dropped(list)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2351) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

### `Files.unload_dropped(list: FilePathList)` {#files-unload-dropped}

Category: [File drop](#filedrop) · raylib: `UnloadDroppedFiles`

Release memory held by `Files.load_dropped`. Always pair.<!-- unreleased --> Removed: `load_dropped` ends the drop.<!-- /unreleased -->

<!-- unreleased -->
```iron
val paths = Files.load_dropped()
```
<!-- /unreleased -->
<!-- released:
```released iron
val list = Files.load_dropped()
Files.unload_dropped(list)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2353) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/input/input_test.iron)

## See also {#see-also}

- [KeyboardKey enum](/raylib/reference/enums.html#keyboardkey) — 108 keys.
- [MouseButton / MouseCursor / GamepadButton / GamepadAxis / Gesture enums](/raylib/reference/enums.html#mousebutton).
- [Window reference](/raylib/reference/window.html) — `Window.set_exit_key` / `set_mouse_cursor` alternatives.
- [Files reference](/raylib/reference/file.html) — broader filesystem operations beyond drag-drop.
