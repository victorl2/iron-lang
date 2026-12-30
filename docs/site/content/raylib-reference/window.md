<!-- doctest-imports: raylib -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Window reference**
>
> Every raylib window/system function bound to the `Window` namespace. Covers lifecycle, state toggles, properties, monitor enumeration, clipboard, events, cursor, frame loop, and misc utilities.

## Lifecycle {#lifecycle}

### `Window.init(w: Int32, h: Int32, title: String)` {#window-init}

Category: [Lifecycle](#lifecycle) · raylib: `InitWindow(w, h, title)`

Opens the window, creates the GL context. Must be called once at program start.<!-- unreleased --> Returns `Result[Void, RaylibError]`: `Platform(number, description, step)` when the window cannot be opened.<!-- /unreleased -->

<!-- unreleased -->
```iron
Window.init(800, 600, "Iron Pong").expect("Window.init")
```
<!-- /unreleased -->
<!-- released:
```released iron
Window.init(800, 600, "Iron Pong")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1928) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Window.close()` {#window-close}

Category: [Lifecycle](#lifecycle) · raylib: `CloseWindow()`

Releases the GL context, audio device, window handle.

```iron
Window.close()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1930) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Window.should_close() -> Bool` {#window-should-close}

Category: [Lifecycle](#lifecycle) · raylib: `WindowShouldClose()`

True if user clicked X, pressed ESC (unless `set_exit_key(KEY_NULL)`), or OS requested close.

```iron
while not Window.should_close() {
    -- frame loop
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1932) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/rotating_cube/rotating_cube.iron)

### `Window.is_ready() -> Bool` {#window-is-ready}

Category: [Lifecycle](#lifecycle) · raylib: `IsWindowReady()`

True once `Window.init` finished successfully.

```iron
if Window.is_ready() {
    -- GL context valid
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1933) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## State queries {#state}

### `Window.is_fullscreen() -> Bool` {#window-is-fullscreen}

Category: [State](#state) · raylib: `IsWindowFullscreen()`

True if window is currently fullscreen.

```iron
if not Window.is_fullscreen() { Window.toggle_fullscreen() }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1935) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.is_hidden / is_minimized / is_maximized / is_focused / is_resized() -> Bool` {#window-state-queries}

Category: [State](#state) · raylib: `IsWindowHidden / Minimized / Maximized / Focused / Resized`

Per-state predicates. `is_resized()` is true for exactly one frame after a resize.<!-- unreleased --> `is_focused()` is false when no window is open.<!-- /unreleased -->

```iron
if Window.is_resized() {
    -- rebuild framebuffer
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1937) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## State toggles {#state-toggles}

### `Window.toggle_fullscreen()` {#window-toggle-fullscreen}

Category: [State toggles](#state-toggles) · raylib: `ToggleFullscreen()`

Flip fullscreen state on current monitor.

```iron
if Keyboard.is_pressed(KeyboardKey.F11) { Window.toggle_fullscreen() }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1947) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.toggle_borderless_windowed / maximize / minimize / restore()` {#window-state-toggles}

Category: [State toggles](#state-toggles) · raylib: `ToggleBorderlessWindowed / MaximizeWindow / MinimizeWindow / RestoreWindow`

Imperative transitions between window states. `Window.set_focused()` gives the window the input focus.

```iron
Window.maximize()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1949) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_state(flags) / clear_state(flags) / is_state(flag)` {#window-state-flags}

Category: [State toggles](#state-toggles) · raylib: `SetWindowState / ClearWindowState / IsWindowState`

<!-- unreleased -->Set or clear a list of `ConfigFlags` at runtime; the others stay as they are. `is_state` asks for one flag.<!-- /unreleased --><!-- released: Set or clear one or more `ConfigFlags` bits at runtime. -->

<!-- released:
```released iron
Window.set_state(ConfigFlags.WINDOW_RESIZABLE)
```
-->

<!-- unreleased -->
```iron
Window.set_state([ConfigFlags.WINDOW_RESIZABLE, ConfigFlags.WINDOW_TOPMOST])
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
Window.set_state([ConfigFlags.WINDOW_RESIZABLE, ConfigFlags.WINDOW_TOPMOST])
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1957) · [ConfigFlags reference](/raylib/reference/enums.html#configflags)

## Properties {#properties}

### `Window.set_icon(image: Image)` {#window-set-icon}

Category: [Properties](#properties) · raylib: `SetWindowIcon`

Set the window title bar icon. Image format must be `UNCOMPRESSED_R8G8B8A8`.

<!-- unreleased -->
```iron
val icon = Image.load("icon.png").expect("Image.load")
Window.set_icon(icon)
```
<!-- /unreleased -->
<!-- released:
```released iron
val icon = Image.load("icon.png")
Window.set_icon(icon)
```
-->

<!-- unreleased -->
`Window.set_icons(images: [Image])` (`SetWindowIcons`) gives the same icon in several sizes, 16 to 256 pixels wide, and the system takes the one that fits the title bar, the task bar or the window switcher. Images of another format, or that did not load, are left out; with none left the window has its default icon.
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1963) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_title(title: String)` {#window-set-title}

Category: [Properties](#properties) · raylib: `SetWindowTitle`

Change window title at runtime (e.g. display FPS or score).

```iron
Window.set_title("Score: 100")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1965) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_position(x: Int32, y: Int32)` {#window-set-position}

Category: [Properties](#properties) · raylib: `SetWindowPosition`

Set window position in screen pixels.

```iron
Window.set_position(Int32(100), Int32(100))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1967) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_size / set_min_size / set_max_size(w: Int32, h: Int32)` {#window-set-size}

Category: [Properties](#properties) · raylib: `SetWindowSize / SetWindowMinSize / SetWindowMaxSize`

Resize the window or constrain its future resize range.

```iron
Window.set_min_size(Int32(400), Int32(300))
Window.set_size(Int32(1280), Int32(720))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1975) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_opacity(opacity: Float32)` {#window-set-opacity}

Category: [Properties](#properties) · raylib: `SetWindowOpacity`

Alpha from 0.0 (transparent) to 1.0 (opaque). Requires `WINDOW_TRANSPARENT` config flag on some platforms.

```iron
Window.set_opacity(Float32(0.9))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1977) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_monitor(monitor: Int32)` {#window-set-monitor}

Category: [Properties](#properties) · raylib: `SetWindowMonitor`

Move window to monitor index (0-based).<!-- unreleased --> A number that is no monitor stops the program.<!-- /unreleased -->

```iron
Window.set_monitor(Int32(1))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1969) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Screen geometry {#geometry}

### `Window.get_screen_width / get_screen_height() -> Int32` {#window-get-screen}

Category: [Geometry](#geometry) · raylib: `GetScreenWidth / GetScreenHeight`

Current window inner size in pixels.

```iron
val w = Window.get_screen_width()
val h = Window.get_screen_height()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1981) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.get_render_width / get_render_height() -> Int32` {#window-get-render}

Category: [Geometry](#geometry) · raylib: `GetRenderWidth / GetRenderHeight`

Framebuffer size (may differ from screen size on HiDPI).

```iron
val fbw = Window.get_render_width()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1985) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.get_window_position / get_window_scale_dpi() -> Vector2` {#window-get-position}

Category: [Geometry](#geometry) · raylib: `GetWindowPosition / GetWindowScaleDPI`

Top-left corner in screen pixels / DPI scale vector.

```iron
val p = Window.get_window_position()
val dpi = Window.get_window_scale_dpi()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1989) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Monitor enumeration {#monitors}

### `Window.get_monitor_count() -> Int32` {#window-get-monitor-count}

Category: [Monitors](#monitors) · raylib: `GetMonitorCount`

Number of attached monitors. `Window.get_current_monitor()` is the number of the one the window is on.

```iron
val n = Window.get_monitor_count()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1993) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.get_monitor_* (position / width / height / physical_* / refresh_rate / name)` {#window-get-monitor-info}

Category: [Monitors](#monitors) · raylib: `GetMonitor*`

Per-monitor metadata by index. `get_monitor_position` returns `Vector2`; physical w/h are in mm; refresh rate in Hz.<!-- unreleased --> Each returns an optional value, `null` for a number that is no monitor and for what the system does not know.<!-- /unreleased -->

```iron
val pos = Window.get_monitor_position(Int32(0))
val name = Window.get_monitor_name(Int32(0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L1997) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Clipboard {#clipboard}

### `Window.get_clipboard_text / set_clipboard_text / get_clipboard_image()` {#window-clipboard}

Category: [Clipboard](#clipboard) · raylib: `GetClipboardText / SetClipboardText / GetClipboardImage`

OS clipboard access. Text is UTF-8; image is a screenshot-style `Image` that must be `Image.unload(...)`'d after use.<!-- unreleased --> `get_clipboard_text` returns `String?` and `get_clipboard_image` returns `Image?`: `null` when the clipboard holds nothing of the kind.<!-- /unreleased -->

```iron
Window.set_clipboard_text("copied!")
val current = Window.get_clipboard_text()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2011) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Events + cursor {#events}

### `Window.enable_event_waiting / disable_event_waiting()` {#window-event-waiting}

Category: [Events](#events) · raylib: `EnableEventWaiting / DisableEventWaiting`

When enabled, main loop blocks on events instead of polling — low-power mode for GUI apps.

```iron
Window.enable_event_waiting()  -- wait for input
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2024) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.show_cursor / hide_cursor / is_cursor_hidden / enable_cursor / disable_cursor / is_cursor_on_screen / set_mouse_cursor` {#window-cursor}

Category: [Cursor](#events) · raylib: `ShowCursor / HideCursor / EnableCursor / DisableCursor / SetMouseCursor`

Cursor visibility + FPS-style locking. `disable_cursor` hides and locks cursor to window center (for FPS controls).

```iron
Window.set_mouse_cursor(MouseCursor.CROSSHAIR)
Window.hide_cursor()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2028) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.set_config_flags(flags: ConfigFlags) / set_trace_log_level(level: TraceLogLevel)` {#window-config-flags}

Category: [Config](#events) · raylib: `SetConfigFlags / SetTraceLogLevel`

Window hints to apply on next `Window.init()`.<!-- unreleased --> Calls add up.<!-- /unreleased --> Trace log threshold (default `INFO`).

<!-- released:
```released iron
Window.set_config_flags(ConfigFlags.MSAA_4X_HINT)
Window.set_trace_log_level(TraceLogLevel.WARNING)
```
-->

<!-- unreleased -->
```iron
Window.set_config_flags([ConfigFlags.MSAA_4X_HINT, ConfigFlags.WINDOW_HIGHDPI])
Window.set_trace_log_level(TraceLogLevel.WARNING)
```
<!-- /unreleased -->

<!-- unreleased -->
```iron
Window.set_config_flags([ConfigFlags.MSAA_4X_HINT, ConfigFlags.WINDOW_HIGHDPI])
Window.set_trace_log_level(TraceLogLevel.WARNING)
```
<!-- /unreleased -->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2021) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Frame loop {#frame-loop}

### `Window.set_target_fps(fps: Int32)` {#window-set-target-fps}

Category: [Frame loop](#frame-loop) · raylib: `SetTargetFPS`

Cap main-loop rate. 0 = uncapped. Delta-time still correct via `get_frame_time()`.

```iron
Window.set_target_fps(60)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2042) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Window.get_fps() -> Int32` {#window-get-fps}

Category: [Frame loop](#frame-loop) · raylib: `GetFPS`

Measured frames per second (averaged).

```iron
Draw.fps(Int32(10), Int32(10))  -- shortcut for Draw.text(get_fps())
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2044) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.get_frame_time() -> Float32` {#window-get-frame-time}

Category: [Frame loop](#frame-loop) · raylib: `GetFrameTime`

Seconds elapsed since last frame — use as delta-time for velocity integration.

```iron
var pos = Vector2(Float32(100.0), Float32(100.0))
val velocity = Vector2(Float32(120.0), Float32(0.0))
val dt = Window.get_frame_time()
pos = Vector2(pos.x + velocity.x * dt, pos.y)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2047) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Window.get_time() -> Float` {#window-get-time}

Category: [Frame loop](#frame-loop) · raylib: `GetTime`

Seconds since `Window.init()`. Double-precision; usable for animation phase.

```iron
val t = Window.get_time()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2049) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.wait_time(seconds: Float)` {#window-wait-time}

Category: [Frame loop](#frame-loop) · raylib: `WaitTime`

High-precision sleep. Used by raylib internally for the FPS cap; exposed for manual pacing.

```iron
Window.wait_time(0.016)  -- 16 ms (~60 FPS)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2052) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## Misc {#misc}

### `Window.take_screenshot(filename: String)` {#window-take-screenshot}

Category: [Misc](#misc) · raylib: `TakeScreenshot`

Save current framebuffer to a PNG file.<!-- unreleased --> Returns `Result[Void, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
if Keyboard.is_pressed(KeyboardKey.F12) {
    Window.take_screenshot("screen.png").expect("Window.take_screenshot")
}
```
<!-- /unreleased -->
<!-- released:
```released iron
if Keyboard.is_pressed(KeyboardKey.F12) {
    Window.take_screenshot("screen.png")
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2017) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.load_image_from_screen() -> Image` {#window-load-image-from-screen}

Category: [Misc](#misc) · raylib: `LoadImageFromScreen`

Capture framebuffer as an in-memory `Image`. Remember to `Image.unload(img)`.<!-- unreleased --> Returns `Result[Image, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val shot = Window.load_image_from_screen().expect("Window.load_image_from_screen")
Image.unload(shot)
```
<!-- /unreleased -->
<!-- released:
```released iron
val shot = Window.load_image_from_screen()
Image.unload(shot)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2019) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

### `Window.open_url(url: String)` {#window-open-url}

Category: [Misc](#misc) · raylib: `OpenURL`

Open URL in the system default browser.<!-- unreleased --> Returns `Result[Void, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
Window.open_url("https://ironlang.dev/raylib/").expect("Window.open_url")
```
<!-- /unreleased -->
<!-- released:
```released iron
Window.open_url("https://ironlang.dev/raylib/")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2050) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/integration/raylib/win/win_test.iron)

## See also {#see-also}

- [ConfigFlags enum](/raylib/reference/enums.html#configflags) — window hints for `set_config_flags`.
- [TraceLogLevel enum](/raylib/reference/enums.html#tracelog-level) — used by `set_trace_log_level`.
- [Input reference](/raylib/reference/input.html) — keyboard / mouse / gamepad / gestures.
- [2D Drawing](/raylib/reference/draw2d.html) — `Draw.begin / end` frame bracketing used inside the Window.should\_close loop.
