# Borrow checking: the standard library's runtime stubs

Several thousand functions of the standard library are implemented in C.
They are stamped `foreign` and nothing is claimed about their safety
(`docs/dev/BORROW-CHECK.md`). What a caller is told about each of them is
its summary: the default (it uses its arguments during the call and keeps,
ends and changes nothing) or what `//iron:summary` above the stub declares.
This file records the review of each stub against the default, with the C
that implements it as the source of truth.

## Per module

"Foreign" records the module's count at review time in `tests/integration/borrow_stdlib/baseline.txt`:
every stub, plus the initializers and `drop` blocks the compiler fills in. "Read closely" is
the number of those whose signature has anything but numbers, strings and
booleans in it (a list, a pointer, a view, a function value, a `var`
parameter, an object), which are the only ones a non-default summary can
apply to; the rest were checked by signature.

| Module | Foreign | Read closely | Declared | Reviewed | Notes |
|---|---|---|---|---|---|
| `string` | 27 | 3 | 0 | #969, 2026-12-06 | `split`, `chars` and `join` build new values. The other methods are compiler built-ins (below) |
| `list` | 6 | 6 | 5 | #969, 2026-12-06; #1763, 2026-12-17 | `map`, `filter`, `reduce`, `sort_by` (#1819) and `forEach`: each calls its function during the call, which the summary now says (`calls(f)`); `sum` reads |
| `map`, `set`, `hashable` | 0 | 0 | 0 | #969, 2026-12-06 | no stubs: built-ins and an interface |
| `int`, `float`, `math`, `hint` | 26 | 0 | 0 | #969, 2026-12-06 | numbers in, numbers out |
| `io`, `filehandle` | 32 | 14 | 0 | #969, 2026-12-06 | results are new values; `FileHandle.close` leaves a handle that later calls reject (fd -1) |
| `os`, `time`, `log`, `encoding` | 33 | 5 | 0 | #969, 2026-12-06 | `Log.set_level` writes a level kept in C as an atomic, not an Iron global |
| `url` | 0 | 0 | 0 | #969, 2026-12-06 | all Iron |
| `json` | 39 | 10 | 4 | #969, 2026-12-06; `small_object`, `take_object`, `number_pair` 2026-12-06 after #978 | `own_array`, `own_object`, `take_object` take the elements of the lists they are given; `small_object` takes its four arguments. `ascii_string`, `copy_string`, `decoded_string` copy the bytes. The writer (`w_*`) is an `Int` handle |
| `channel` | 9 | 8 | 6 | #969, 2026-12-06; #3348 and #3611, 2026-12-28 | `close` keeps nothing; `next` and `recv_timeout` (#1401) carry what they receive. `send`, `recv`, and the two that a request to stop ends, `send_or_stop` and `recv_or_stop`: a value that was sent stays in the channel, one that was not is dropped |
| `mutex` | 6 | 4 | 4 | #969, 2026-12-06 | `new`, `lock`, guard `get` and `set` |
| `rwlock` | 9 | 6 | 6 | #969, 2026-12-06 | `new`, `read`, `write`, the guards' `get` and `set` |
| `atomic` | 8 | 0 | 0 | #969, 2026-12-06 | `Int` handles to atomics; every operation synchronizes |
| `arena` | 7 | 4 | 2 | #969, 2026-12-06 | `reset`, `restore` |
| `concurrency` | 11 | 9 | 0 | #969, 2026-12-06; #3348, 2026-12-28 | two `extern` functions open and close the worker pool, called by the vouched `Pool.init` and `Pool.drop`; the pool's threads run only what is submitted to them. Nine serve `TaskGroup` and `Tasks`, whose methods are vouched: they keep pointers of the runtime and the tickets of tasks, and no Iron value |
| `box` | 6 | 3 | 2 | #969, 2026-12-06 | `new`, `unwrap`. `free` ends the box: B2 knows it by name (`E0375`) |
| `ptr` | 1 | 1 | 1 | #969, 2026-12-06 | `of` |
| `net` | 36 | 19 | 0 | #969, 2026-12-06, #1854 | both `_port` methods read a bound address and keep nothing. sockets are file descriptors held by value; a closed one fails with an error. `lookup_host` uses a worker of the runtime's own pool and waits for it |
| `http` | 54 | 42 | 0 | #969, 2026-12-06 | servers, connections and clients are descriptors or `Int` handles; requests and responses are new values. The poller is an `Int` handle |
| `websocket` | 19 | 19 | 0 | #969, 2026-12-06 | as `http` |
| `crypto` | 28 | 12 | 0 | #969, 2026-12-06; #1886 | 27 stubs and `Crypto.init`. The results are new values. A hasher is an `Int` handle |
| `mysql` | 51 | 25 | 0 | #969, 2026-12-06; #1885, 2026-12-17 | connections, statements, results and pools are `Int` handles; parameters are read during the call. The failure records (`MysqlFailure`) and the `(value, status)` pairs of the readers are new values |
| `raylib` | 690 | 679 | 328 | #969, 2026-12-06; threads 2026-12-07 | the three calls that keep an audio callback, and the 265 that must run on the main thread: see "raylib and threads", where every binding is classified from the C. 72 stubs consume a resource: see "Handles" |
| `ml` | not counted | 2 | 2 | #2176, 2026-12-30 | a program has the stubs of the operators it names. `function_apply` runs `forward` and `optimizer_step_closure` runs its closure during the call. The `backward` of the first and the hook of `register_hook` run later, in `Tensor.backward`, and the rest of the module has not been read |

At `605d27f5f` the full baseline, including the generated ml operators, records
3,684 foreign functions. The library declares 362 summaries. The rows above
record individual reviews and cover a subset of the baseline. The two
summaries of `ml` were declared after that count. The count of foreign
functions is reported (`--report-borrow`), never driven down.

`tests/integration/borrow_stdlib_summaries.sh` pins the number of stubs
that declare a summary and the text of the main ones, so a declaration
that is added or removed without a review here fails a test. A stub added
to the library gets a row entry: read its C, and either leave it at the
default or declare what differs and add its fixture.

## Values given to a task

Format 4 carries `task(a)` for an argument and `task(T)` for a type
parameter. Iron bodies infer these facts, including through a chain of
calls. A C entry point that invokes its callback on another thread must
declare the fact. The three raylib audio callbacks both keep the function
and run it on the audio thread, so each has `escapes(cb), task(cb)` and a
`threadsafe func` parameter. The signature checks captures on every build.

`task-field(O.f)` and `task-interface(I)` record the field and interface
facts for the borrow report. A class-wide fact alone cannot distinguish
instances shared with tasks from other instances.

Format 14 adds the objects a task left running reaches (#2555):
`task-reads(T)`, `task-writes(T)`, `task-locked(T)`, and the same with
`result-` for the task whose handle the function returns. A call of such
a function is checked as a `spawn` (manual 6.9.8).
`tests/integration/stub_task_objects.sh` compares the verdicts through a
stub with those from source.

## Built-ins

The methods of lists, maps, sets, views, `String` and `StringBuilder` have
no declaration to put a hint above. The rules model them directly (a
structural method of a list in B3, `view()` and `bytes()` in B1), and
`src/analyzer/borrow_builtins.c` holds their summaries as one table
(`tests/unit/test_borrow_builtins.c`). They are not declared a second time.

## A fixture per declaration

`tests/compile_fail/borrow/stdlib/` has, for each declared summary, a
program the checker rejects because of that declaration: with the
declaration removed it would be accepted, and it then reaches the run-time
check (or the memory error) the declaration stands for.

| Declaration | Fixture |
|---|---|
| `[T].map` `self>result, f>result, calls(f)` | `list_map`, `list_map_closure` |
| `[T].filter` `self>result, calls(f)` | `list_filter` |
| `[T].reduce` `self>result, init>result, f>result, calls(f)` | `list_reduce` |
| `[T].sort_by` `calls(key)` | `list_sort_by_calls_key` |
| `[T].forEach` `calls(f)`, and the `calls(f)` of the three above (#1763): the method runs the function it is given, so what that function changes is changed where the method is called, and a function that hands its parameter to the method calls it | `list_method_calls_function`; in a task, `../thread_unfollowed_list_method` |
| ml `optimizer_step_closure` `calls(closure)`, reached by `MlOptimizer.step_with` (#2176) | `ml_step_with` |
| `Channel.send` `value>self` | `channel_send` |
| `Channel.recv` `self>result` | `channel_recv` |
| `Channel.next` `self>result` | `channel_next` |
| `Channel.recv_timeout` `self>result` | `channel_recv_timeout` |
| `Channel.send_or_stop` `value>self` | `channel_send_or_stop` |
| `Channel.recv_or_stop` `self>result` | `channel_recv_or_stop` |
| `Mutex.new` `value>result` | `mutex_new` |
| `Mutex.lock` `self>result` | `mutex_lock` |
| `MutexGuard.get` `self>result` | `mutex_guard_get` |
| `MutexGuard.set` `value>self` | `mutex_guard_set` |
| `RWLock.new` `value>result` | `rwlock_new` |
| `RWLock.read`, `RWLock.write` `self>result` | `rwlock_read`, `rwlock_write` |
| `RWReadGuard.get`, `RWWriteGuard.get` `self>result` | `rwlock_read_guard_get`, `rwlock_write_guard_get` |
| `RWWriteGuard.set` `value>self` | `rwlock_write_guard_set` |
| `Box.new` `value>result` | `box_new` |
| `Arena.reset` `resets(self)`, `Arena.restore` `resets(point)` | `arena_reset`, `arena_restore` |
| `JsonNative.own_array` | `json_own_array` |
| `JsonNative.own_object` | `json_own_object` |
| `JsonNative.take_object` | `json_take_object` |
| raylib `Audio.attach_mixed_processor`, `AudioStream.set_callback`, `AudioStream.attach_processor` `escapes(cb), task(cb)` | `raylib_audio_mixed_processor`, `raylib_stream_callback`, `raylib_stream_processor` |
| raylib `consumes(self)` on resource cleanup and ownership transfers | `raylib_after_unload` |
| raylib `main-thread` (265 stubs; one fixture per kind: drawing, input, a GPU upload, and a function that calls one) | `raylib_task_draws`, `raylib_task_polls_input`, `raylib_task_loads_texture`, `raylib_task_calls_painter` |

Built without enforcement, each of these but the three of raylib (which
need an audio device) and `box_new` was run: the arena ones stop at the
stale pointer check, the two JSON list ones and `json_take_object` at the
list pin, and the rest at the dangling pointer check. `box_new` leaves the
dangling pointer in the box and does not read it: reading takes
`unwrap()`, which is raw memory.

Four declarations have no fixture, because no checked program can misuse
them:

- ml `function_apply` (`calls(forward)`, #2176) is given one function, the
  closure `Ml.apply` makes. What it runs, the `forward` of an interface
  value, is in the summary of `Ml.apply` with or without the declaration: a
  task that applies a function which writes a global is `E0380` either way.
- `Box.unwrap` (`&self>result`) and `Ptr.of` (`&x>result`) return an
  unchecked pointer. A borrow-checked function that calls either is
  rejected by the raw memory rule (`E0374`) before any loan matters, and in
  a `//iron:noborrow` function no rule runs. The declarations are read by
  inference, for the summary of a vouched function that returns such a
  pointer converted to a checked one.
- `JsonNative.small_object` (`k1>result, v1>result, k2>result, v2>result`)
  takes two strings and two `Json` values, none of which can hold a
  pointer. The declaration records where the arguments go.

A guard (`MutexGuard`, `RWReadGuard`, `RWWriteGuard`) cannot be returned,
stored or passed by value, so it cannot outlive its lock; `lock`, `read`
and `write` therefore declare the carried form, `self>result`, and not a
borrow of the lock (`&self>result`). With the borrow form every value read
through a guard counted as a pointer into the lock, and a pointer read
out of a `Mutex[*T]` was reported as dangling once the mutex went out of
scope (`tests/integration/borrow_accept/stdlib_summaries_near_misses.iron`
holds that program).

What is stored through a guard (`g.set(x)` with a pointer element) is followed in that guard,
not back into the lock: a later `lock().get()` does not carry it. The
run-time dangling pointer check covers that case.

## Handles

Hashers, HTTP pollers, MySQL connections, statements, results and pools,
and JSON writers are C objects that Iron code holds as an `Int`. An item
for "this call ends its argument" (`consumes(a)`, read by B2 as `free` is)
is unnecessary on their `close` and `free` stubs, for three
reasons found in the C and in the wrappers:

1. **Every `free` stub is called from one place, a `drop` block.**
   `Crypto._hasher_free`, `JsonNative.w_free`, `HttpPollerNative.free`,
   `NetPollerNative.free`,
   `MysqlNative.conn_free`, `stmt_free`, `res_free` and `pool_free` are each
   called by the `drop` of the object that owns the handle (`Hasher`,
   `JsonBuffer`, the poller's core, `MysqlConn`, `MysqlStmt`, `MysqlResult`,
   `MysqlPool`), and once more by `MysqlPool.run` on a result it has just
   made. Since #1885 the four MySQL stubs have one more caller each: the
   function that turns a handle into a `Result` (`MysqlFailure.of_conn`,
   `of_result`, `of_pool` and `MysqlConn.prepare`) frees the
   handle of a failed operation and returns the `Err`, so no object is ever
   built around it and no `drop` runs for it. The language already runs a
   `drop` once, after the last use. There is no binding left to mark as
   consumed.
2. **Every public `close` leaves a value that is safe to use.**
   `MysqlConn.close`, `MysqlStmt.close`, `MysqlPool.close` and
   `HttpPoller.close` shut the connection down and keep the C object until
   the `drop`; later calls return an error (for MySQL an `Err` of
   `MysqlError.Closed`, `StatementClosed` or `PoolClosed`). `FileHandle.close` sets the
   descriptor to -1. Sockets, listeners and servers are descriptors held
   by value, and a closed one fails with an error. Code is written against
   this: `poller.closed()` after `poller.close()`, and closing a listener
   from one task to wake another blocked in `accept` (the shutdown pattern
   of the networking guide). `consumes(self)` on any of them would reject
   those programs, and none of them is a memory error.
3. **An `Int` is copied freely.** A rule on the binding would miss every
   copy of the handle and would report a handle that is only printed after
   the close.

Raylib resource handles are `nocopy`. A stub declares `consumes(a)` above
its signature when it frees the resource in `a` or transfers ownership.
B2 checks the receiver (`self`) and each named argument after evaluating
the call. A later use before reassignment is E0375, including when only
one branch consumed the resource.

All 13 resource types declare `consumes(self)` on `unload()`.
`Sound.unload_alias` ends an alias, and `Font.unload_data` and
`ModelAnimation.unload_all` end the resources in their lists.
Iron still owns the list buffers. Image and wave transforms that return the
updated handle transfer the receiver to the result, as do texture
mipmap generation, mesh upload and tangent generation, the music
looping setter, and the model's mesh-material setter.
`Model.from_mesh` takes ownership of the mesh. `Material.set_texture`
transfers the material and texture into the returned material. Replacing
a texture releases the previous one on the graphics thread.

These rules are the checker's. A build without it stops at run time (#3118):
each resource ends with `_held`, the number of an entry in the table of
`iron_raylib.c`, and a shim that takes a resource reads it through `RL_USE`,
which panics when the entry is gone, or `RL_TAKE`, which removes it. A new
shim uses one of them for every resource among its arguments and gives what
raylib returns through `hold_x`. The run-time rule is narrower than
`consumes`: it ends a value when raylib frees its memory, so the receiver of a
call that changes the resource in place can still be used.

## raylib and threads

raylib is not thread-safe, and the vendored version (6.0, desktop GLFW
platform, `src/vendor/raylib`) was read to say which bindings that
matters for. Each of the 698 function stubs of `raylib.iron` was followed
through its shim (`iron_raylib.c`) into the raylib functions it calls, and
those through the functions they call, noting every use of raylib's
file-level state: `CORE` and the GLFW calls (window, input, timing),
`RLGL` and the GL calls (the graphics context), `AUDIO`, the random
generator's state, the default font, the log level, and every `static`
local. A GLFW or GL call counts as a use whatever it does, since both
belong to one thread.

| Class | Stubs | Declared |
|---|---|---|
| Window, input and timing state (`CORE`, GLFW) | 105 | `main-thread` |
| Graphics context (`RLGL`, GL): drawing, and loading or unloading a texture, shader, font, mesh or model | 145 | `main-thread` |
| Both (`Draw.begin`, `Draw.end`, `Window.init`, `Window.take_screenshot`, ...) | 14 | `main-thread` |
| `Window.get_clipboard_image`, which goes to the window system through a path the scan does not follow | 1 | `main-thread` |
| No shared state: the vector, matrix, quaternion and color math, collision tests, `Image` and `Wave` decoding and processing, file reading and writing, UTF-8 helpers and the 26 bindings with per-call storage below | 362 | nothing |
| Reads only what `Window.init` sets once (the default font, the default shader and texture ids): `Font.default`, `Font.measure_ex`, `Text.measure`, `Image.text_ex`, `Image.draw_text_ex`, `Material.default`, `Model.from_mesh`, `Window.is_ready` | 8 | nothing |
| Audio (see below) | 54 | nothing |
| Shared state without a lock, not tied to a thread (see below) | 9 | nothing |

`main-thread` is the right statement for the first four rows, not a
pseudo-global: GLFW and the GL context serve the thread that opened the
window, a task is never that thread, and the program has a way to comply
(make the call on the main thread). The input queries (`Keyboard.is_down`,
`Mouse.get_position`, `Window.get_frame_time`, `Window.should_close`) only
read, but what they read is rewritten by the main thread every frame, in
`Draw.end`. The reading functions that need the screen size have a
variant that takes it and is free to call from a task
(`Camera3D.screen_to_world_ray_ex`, `Camera3D.world_to_screen_ex`).
`Window.get_time` and `Window.wait_time` only read the clock, which GLFW
documents as callable from any thread, and are not declared.

**Safe from worker threads.** Each of these 18 bindings uses per-call
storage for its text, path, digest or generated C source:

`Text.format_i`, `format_f`, `format_s`,
`insert`, `to_pascal`, `to_snake`, `to_camel`, `codepoint_to_utf8`,
`load_utf8`; `Files.stem`, `working_directory`,
`application_directory`, `compute_md5`, `compute_sha1`,
`export_data_as_code`; `Image.export_as_code`, `Wave.export_as_code`,
`Mesh.export_as_code`.

`Files.compute_crc32` also uses a read-only lookup table. The font loaders
`Font.load`, `Font.load_ex` and `Font.from_memory` still use raylib scratch
buffers and carry the existing `main-thread` requirement.

Of the 54 audio bindings, 51 can be called
on an initialized device. The shim serializes `Sound.play`, `Sound.stop`,
`Music.play`, `Music.stop` and `Audio.detach_all` and exposes their count
through `Audio.active_slot_count`. It also serializes
`Audio.attach_mixed_processor`, `Audio.detach_mixed_processor`,
`AudioStream.attach_processor`, `AudioStream.detach_processor` and
`AudioStream.set_callback`. The mixer reads immutable callback slots.
The program still coordinates the lifetime of each sound or stream.

**Not declared, and why.** These touch state every caller shares, with no
lock, and the checker says nothing about them:

- **The random generator** (5): `Random.get_value`, `Random.set_seed`,
  `Random.load_sequence`, `Image.white_noise`, `Image.cellular`.
- **Set by one call, read by many** (3): `Text.set_line_spacing` (read by
  every text measure and draw), `Window.set_trace_log_level` (read by
  every function that logs), and `Files.change_directory` (the process's
  working directory, read by every relative path).
- **`Image.draw_text`**: loads the default font when there is none, which
  only happens before `Window.init`.
- **Audio device state**: coordinate `Audio.init`, `Audio.close`, and
  `AudioStream.set_buffer_size_default` with other users of the device.

A summary could name each of these as a global (`globals(w: ...)`), and B7
would then report every task that calls one. That would reject correct
programs: a lone worker that draws random numbers shares
the state with nobody, and a program that takes its own lock around the
calls has no way to show the checker. The rule for an Iron global is the
same and is accepted there because the fix is at hand (put the global in
a `Mutex`); here there is none.

Not followed by the scan: the decoders raylib embeds (stb_image, dr_wav,
stb_vorbis and the others), taken to keep their state in the object they
are given, and `TraceLog`, which every loader calls and which reads the
log level.

The requirement holds on the two other platforms raylib supports here:
on the web there is one thread, and on any desktop the GL context is
current on one thread at a time.

