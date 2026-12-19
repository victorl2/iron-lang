# Binding a Windows library that calls back on its own threads

This guide shows how an Iron program for 64-bit Windows loads a foreign DLL
at run time, calls its exports and receives the callbacks the DLL fires
from threads it owns, and how to run that program under Wine on Linux. It
is the pattern for a market-data or order-routing library that ships only
as a Windows DLL.

Everything here is exercised by a test in the repository:
[tests/windows/broker](../tests/windows/broker/README.md) holds a stand-in
library, the adapter, the Iron program and a harness that builds and runs
them. Copy from it.

## What you need

| | |
|---|---|
| `ironc` and `iron` | with the toolchain they pin (`ironc toolchain path`) |
| the Windows runtime | downloaded by `ironc` on the first `--target=windows-x86_64` build of a released version |
| Wine | a 64-bit Wine; the test uses Wine 9.0 |

You do not need the Windows SDK, Visual Studio or a Windows machine. You
need a MinGW-w64 compiler only if you build a DLL of your own, as the test
does for its stand-in.

## The three parts

A binding has three parts, and each has one job.

1. **The adapter**, a C file you write. It is the only code that knows the
   library's C interface and Iron's. It loads the DLL, looks up its
   exports, gives the library C callback functions, and turns each callback
   into one call of an Iron function value. It converts text and reads the
   library's records.
2. **The binding module**, an Iron file. It declares the adapter's
   functions with `extern func` and wraps them in an object marked
   `//iron:noborrow`. Every raw call lives here.
3. **The application**, ordinary checked Iron. It registers a handler and
   reads events from a channel. It needs no annotation.

Iron cannot do the adapter's work itself today: it cannot call a function
pointer it got from `GetProcAddress`, an Iron function value is not a C
function pointer, and it has no declaration for a packed record or a
UTF-16 string.<!-- unreleased --> For the adapter, the runtime header converts
UTF-16 text (rule 5 below).<!-- /unreleased -->

## The adapter

Start from [adapter.c](../tests/windows/broker/adapter.c). It includes the
library's header and Iron's runtime header, and declares the handful of
Win32 functions it calls itself, so it compiles without any system header.

### Loading the library

<!-- unreleased -->
The runtime header has a helper for this (`iron_library_open`): give it
the path and a table of the exports, each with the variable that receives
it, and it loads the DLL and binds the whole table in one call.

```c
static Iron_Library g_library;                     /* static, never freed */
static SbInitializeFn g_initialize;
static SbFinalizeFn g_finalize;
static const Iron_LibraryExport g_exports[] = {
    IRON_LIBRARY_EXPORT("SbInitialize", g_initialize),
    IRON_LIBRARY_EXPORT("SbFinalize", g_finalize),
};

int rc = iron_library_open(&g_library, utf8_path, g_exports, 2);
if (rc != IRON_LIBRARY_OK) { /* report iron_library_error(&g_library) */ }
```

Every name is looked up before any variable is written. If one is
missing, nothing stays loaded, every variable is null, and the text names
each missing export: `the library has no export SbCancelOrder (Windows
error 127)`, or `the library has no exports SbCancelOrder, SbGetStats
(Windows error 127)` for two. A file that cannot be loaded gives `cannot
load absent.dll (Windows error 126)`. `IRON_LIBRARY_EXPORT` does not
compile for a variable that is not the size of a function pointer.
Return a code to Iron and let the Iron program decide what to do; the
test's program prints the reason and exits with status 3.

The helper loads with `LoadLibraryW`, so the search order below is
Windows'. It exists only for Windows; on other targets
`iron_library_open` answers `IRON_LIBRARY_UNSUPPORTED`.
<!-- /unreleased -->
<!-- released:
```c
g_module = LoadLibraryW(wide_path);
if (!g_module) { /* report GetLastError(): 126 is "module not found" */ }
initialize = (SbInitializeFn)GetProcAddress(g_module, "SbInitialize");
if (!initialize) { /* report the name: 127 is "procedure not found" */ }
```

Look up every export before calling any of them, and report the first one
that is missing by name. Return a code to Iron and let the Iron program
decide what to do; the test's program prints the reason and exits with
status 3.
-->

### The handler

An Iron function value is two words, `Iron_Closure { void *env; void (*fn)(void *); }`.
To call it, cast `fn` to the real signature, which takes the environment
first and then the parameters in order. The manual specifies this calling
convention (section 5.8, "Function values given to C"):

| Iron parameter | C parameter |
|---|---|
| `Int` | `int64_t` |
| `Int32`, `UInt8` and the other sized integers | `int32_t`, `uint8_t`, ... |
| `Float` | `double` |
| `Bool` | `bool` |
| `String` | `Iron_String`, by value, lent for the call |

Keep a handler to these: for any other type the convention is not
specified. Pass `env` also when it is null.

<!-- unreleased -->
```c
/* threadsafe func(Int, Int, Float, String) -> Void */
typedef void (*Handler)(void *env, int64_t kind, int64_t sequence, double price, Iron_String text);

/* The library's UTF-16 text: `units` code units, no terminator needed. */
Iron_String s;                         /* an owned copy; the empty string on failure */
if (!iron_string_from_utf16(&s, text, units)) g_convert_failed++;
((Handler)(void *)g_handler.fn)(g_handler.env, kind, sequence, price, s);
iron_string_release(&s);
```
<!-- /unreleased -->
<!-- released:
```c
/* threadsafe func(Int, Int, Float, String) -> Void */
typedef void (*Handler)(void *env, int64_t kind, int64_t sequence, double price, Iron_String text);

Iron_String s = iron_string_from_cstr(utf8, byte_count);   /* copies */
((Handler)(void *)g_handler.fn)(g_handler.env, kind, sequence, price, s);
iron_string_release(&s);
```
-->

<!-- unreleased -->You do not have to write that typedef: the header of the binding
([below](#the-header-of-the-binding)) spells it from the Iron declaration,
as `IronExtern_sbOpen_handler` for the parameter `handler` of `sbOpen`.
<!-- /unreleased --><!-- released: Nothing checks the C typedef against the Iron declaration: write the Iron
type next to the typedef, as above. -->

### Rules for the adapter

Each rule below is there because breaking it failed in the test or would
corrupt memory silently.

1. **Retain the handler before the library can call it, release it after
   the library has stopped.** Call `iron_closure_retain` before the
   library's initialise call, because callbacks begin before that call
   returns. Call `iron_closure_release` only after the library's finalise
   call has returned, and only if the library promises that no callback
   arrives after it.
2. **Adopt every thread.** Call `iron_thread_adopt()` at the start of every
   callback and do not enter Iron when it returns false. It is one
   thread-local test after the first call on a thread.
3. **Keep nothing the library lent you.** A string or record passed to a
   callback belongs to the library and is valid until the callback returns.
   Convert or copy it before calling the handler.
4. **Read the library's records in C.** A record declared under
   `#pragma pack` has fields at offsets an Iron `object` cannot describe.
   Read the fields in the adapter and pass scalars on. Put a
   `_Static_assert` on `sizeof` and on each `offsetof` you rely on. A
   naturally aligned record can be mirrored by an Iron `object` with the
   same fields in the same order, passed by value or read through
   `*unchecked T`<!-- unreleased -->, and the header of the binding
   ([below](#the-header-of-the-binding)) makes the C compiler verify the
   match.<!-- /unreleased --><!-- released: , but nothing verifies the match. -->
5. <!-- unreleased -->**Convert text at the boundary with the runtime's functions.** Iron
   strings are UTF-8. `runtime/iron_runtime.h` has one function for each
   direction. Both treat text that is not valid as an error and never
   replace anything with U+FFFD.
   - `bool iron_string_from_utf16(Iron_String *out, const uint16_t *units, int64_t count)`
     makes an owned Iron string. It returns false for an unpaired
     surrogate, and `*out` is then the empty string; release `*out` either
     way. You decide what a failure delivers: the stand-in adapter counts
     it and delivers the empty string.
   - `int64_t iron_utf16_from_utf8(const char *utf8, int64_t bytes, bool terminate, uint16_t *out, int64_t capacity)`
     writes into your buffer and returns the units the result needs, or
     `-1` for text that is not well-formed UTF-8. With `terminate` it writes
     a zero unit after the text and counts it, and a zero byte inside the
     text is an error, because the library would stop there.

   Pass the unit or byte count for a counted buffer, or
   `IRON_NUL_TERMINATED` for text that ends at its first zero. A zero unit
   inside a counted buffer is kept as a zero byte, and a zero byte as a
   zero unit. **A result greater than `capacity` means nothing was
   written**: test `n < 0 || n > capacity`, never `n <= 0`, and note that
   `0` is the successful conversion of the empty text. To size a buffer,
   call once with `NULL, 0` and again with a buffer of the size returned.
   For a buffer the library fills, ask the library for the size, then pass
   exactly that size, and use the result only if the library filled that
   many units.
   A `String` passed to an `extern func` arrives as a NUL-terminated
   `const char *`. A string with a zero byte in it would be cut short
   there, so passing one stops the program at the call (`iron: a String
   that holds a zero byte was passed to an extern func`, with the line,
   the position of the zero byte and the length). Text that may hold one
   is checked in Iron before the call, with `contains("\0")`.<!-- /unreleased --><!-- released: **Convert text at the boundary.** Iron strings are UTF-8. Use
   `WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, ...)` on the way in
   and `MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, ...)` on the way
   out, and decide what a failed conversion does. Pass the unit count for
   a counted buffer and `-1` for a NUL-terminated one. For a buffer the
   library fills, ask for the size, then pass exactly that size, and use
   the result only if the library filled that many units.
   A `String` passed to an `extern func` arrives as a NUL-terminated
   `const char *`, so a string with a zero byte in it is cut short there. -->
<!-- unreleased -->
6. **Guard every call into the library.** A callback may call back into
   the library before your open function has returned, and another Iron
   thread may call into it while, or after, you close it. Bracket every
   call with `iron_library_enter` and `iron_library_leave`; when enter
   answers false, return an error instead of calling, which would jump
   into unmapped code:

   ```c
   if (!iron_library_enter(&g_library)) return SB_ERR_STATE;
   int32_t rc = g_cancel_order(id);
   iron_library_leave(&g_library);
   ```

   The library is open for guarded calls as soon as `iron_library_open`
   has bound it, so a callback during the initialise call can use it. The
   guard is a count, not a lock: a callback inside a guarded call can make
   another guarded call, and nothing blocks while the library is open.
7. **Close in order.** Call the library's finalise function (inside the
   guard, so another thread's close cannot unload under it), then
   `iron_library_close`. Close refuses new calls, waits until every call
   in flight has left, writes null into each variable of the table and
   unloads the DLL; a call that never returns therefore blocks it. Release
   the handler only after close has returned `IRON_LIBRARY_OK` (or
   `IRON_LIBRARY_UNLOAD_FAILED`, which also means closed): of two closes
   at once only one gets it, so the handler is released once. Never close
   from one of the library's callbacks: the unload would remove the code
   the callback returns into. Set a thread-local flag while your handler
   runs and refuse close while it is set, and refuse it too when
   `iron_library_in_call()` answers true, both before the finalise call,
   which cannot be undone. Run your open and close functions one at a
   time under a lock of your own, which callbacks never take: the
   handler and the library's initialise and finalise calls belong
   together.
<!-- /unreleased -->
<!-- released:
6. **Open the door before the library starts and close it before the DLL
   is unloaded.** A callback may call back into the library before your
   open function has returned. Another Iron thread may call into the
   library while, or after, you close it. Guard every call with a
   reader lock and a flag: set the flag before the initialise call, clear
   it under the writer lock after the finalise call, and only then call
   `FreeLibrary`. A call that finds the flag clear returns an error instead
   of jumping into unmapped code.
7. **Do not hold that lock across the finalise call.** The library waits
   there for callbacks that may be inside a call you guard.
-->

### What is legal inside a callback

A library usually forbids some calls inside a callback (placing an order,
subscribing, finalising) and allows others only there. The handler runs
inside the callback, on the library's thread. So:

- call what is only legal inside a callback directly from the handler;
- send everything else through a channel to a thread of your own, and make
  the forbidden calls from that thread.

## The binding module

<!-- doctest-skip: Declares functions of the adapter. tests/windows/broker/run.py builds and runs the full program. -->
```iron
extern func sbOpen(path: String,
                   handler: threadsafe func(Int, Int, Float, String) -> Void) -> Int
extern func sbClose() -> Int

//iron:noborrow: The adapter holds its own share of the handler from open until close has joined every library thread.
pub object Broker {
    pub static func open(path: String,
                         handler: threadsafe func(Int, Int, Float, String) -> Void) -> Int {
        return sbOpen(path, handler)
    }
    pub static func close() -> Int { return sbClose() }
}
```

<!-- unreleased -->
The handler parameter of an `extern func` must be `threadsafe func`; a
plain `func` there is an error (`E0841`), because the library may call the
handler from any thread. The compiler then rejects a handler that captures
a `var` or another value that is not safe to use from several threads
(`E0840`), and a plain function value passed on from elsewhere, whose
captures nobody checked. Declare the binding's own parameter `threadsafe`
too, as above, so the check happens in the application, where the handler
is written.
<!-- /unreleased -->
<!-- released:
Declare the handler parameter as `threadsafe func`. The compiler then
rejects a handler that captures a `var` or another value that is not safe
to use from several threads (`E0840`). With a plain `func` parameter it
accepts such a handler, and the program has a data race the moment the
library calls it from a second thread.
-->

<!-- unreleased -->
The same holds for a library that takes a record of callbacks. A function
in a field of an object passed to an `extern func`, by value or behind a
pointer, or in the payload of an enum, must be `threadsafe func` as well;
the error (`E0841`) is reported at the `extern func` and names the field.

An interface value hands the library whatever the object behind it holds,
and its type does not say what that is. So an interface type that a
parameter of an `extern func` hands over, written in the parameter or
reached through a field or a payload, must be a `threadsafe interface`
(`E0841` otherwise): every object that implements it is then checked where
it is declared, and one with a plain `func` field is rejected (`E0840`).
A field can make the promise instead, `val listener: threadsafe Listener`,
and each value stored in it is checked. To hand the library a value it
only gives back unchanged, pass a `*unchecked Void`.
<!-- /unreleased -->

The comment after `//iron:noborrow:` is your statement of why the raw
calls are sound. The borrow checker takes your word for it.

<!-- unreleased -->
## The header of the binding

The adapter defines in C what the binding module declares in Iron, and
the two must agree: a parameter of another width, or a record with a
field in another place, passes or reads the wrong bytes without any
error. `check` writes a C header that makes the C compiler hold them
together:

```sh
iron check --extern-header=build/broker_extern.h      # in the package
ironc check --extern-header=build/broker_extern.h main.iron
```

The header holds, for the package's own code (the standard library's
`extern func`s are not listed):

- **the prototype of every `extern func`**, with the C types of the table
  in the manual (section 5.8). Include the header in the adapter and a
  function defined with another parameter, result or parameter count is
  `error: conflicting types for 'sbCancelOrder'`;
- **the C type of every handler**: for a parameter `handler` of `sbOpen`
  whose type is `threadsafe func(Int, String) -> Void`, the typedef
  `IronExtern_sbOpen_handler`, a `void (*)(void *env, int64_t,
  Iron_String)`. Call `handler.fn` through it;
- **layout assertions for every object the signatures hand to C**, by
  value, behind a `*unchecked` pointer, in a field of such an object or
  in a parameter of a handler. For each one the header declares a struct
  with the layout the compiled program gives the object, and asserts
  that the C type of the same name has the same size and alignment, and
  each field of the same name the same offset, the same size and the
  same kind: a scalar is signed, unsigned, floating or `bool` as the
  Iron field is, a nested record is the C record of that name, a
  `String` an `Iron_String`, a function an `Iron_Closure`, a pointer to
  a mirrored object a pointer to the C record of that name (or a
  `void *`), and any other pointer a pointer.

<!-- doctest-skip: Declares a function of the adapter. tests/windows/broker/run.py builds and runs the full program. -->
```iron
-- binding.iron: mirrors SbOrderState of the library's header
pub object SbOrderState {
    pub val order_id: Int
    pub val state: Int32
    pub val filled: Int32
    pub val average_price: Float
    pub val sequence: Int
}
extern func sbLastOrder() -> SbOrderState
```

```c
/* adapter.c */
#include "standin.h"                 /* the library: declares SbOrderState */
#include "runtime/iron_runtime.h"
#include "broker_extern.h"           /* written by check --extern-header */

SbOrderState sbLastOrder(void) { return g_last_order; }
```

Declare `filled` as `Int` in the binding and the adapter stops compiling:
`static assertion failed ...: the field filled of the C type SbOrderState
does not have the size of the Iron field`. The assertions are evaluated by
the C compiler for the target the adapter is built for, so one header
serves every target.

Rules for the C side:

- Each mirrored object must be a C type **of the same name, with fields
  of the same names**, before the header is included. When the library
  calls the record something else, write `typedef LibName Name;` first;
  when its fields have other names, the record is not mirrored: read it
  in the adapter.
- For a record that only the Iron program declares, write
  `typedef struct IronExtern_Name Name;` before the include. The header
  completes that struct, so the adapter uses the Iron layout itself.
- A pointer parameter or result is `Name *`, never `const Name *`, and a
  `String` parameter is `const char *`: define the adapter's functions
  with exactly the types of the prototypes. The prototypes name no
  parameter; the Iron declaration is in the comment above each.
- `Int` is `int64_t`, which is `long long` on Windows and `long` on
  Linux. A library function declared with the other of the two has the
  same width and is still reported as a conflict there.
- A field the library declares as a C `enum` is the integer type the
  target's compiler gives the enum: `Int32` for 64-bit Windows. Where
  the compiler makes it unsigned (clang and gcc on Linux, for an enum
  without negative values) the same field needs `UInt32`.
- Include the header where no packing is in force. After a
  `#pragma pack(push, 1)` without its `pop`, or under `-fpack-struct`,
  the header's own structs would be packed too and prove nothing, so it
  refuses to compile there.
- The header is C (C11). An adapter written in C++ keeps the functions
  it gives Iron in a C file.

Two things the assertions cannot see: a field the C record has where
the Iron object has padding, and what a `void *` or a pointer to a
scalar points to. An integer of the size of a pointer (a handle) where
the Iron field is a pointer gets the C compiler's warning, not an error.
A nested record the library declares without a name
(`struct { double x, y; } origin;`) has no type to compare with: name it
first, `typedef __typeof__(((Outer *)0)->origin) Point;`.

What has no C form is written into the header as a comment that says
why, and `check` prints how many there are:

- an object with a field that is not a scalar, a `*unchecked` pointer, a
  `String`, a function or another such object (a list, a fixed-size array
  `[T; N]`, an optional, an interface value, an enum) gets no assertion.
  The header declares its name as a type C can only point to, so an
  adapter that declares a record of that name with fields gets a
  conflict instead of a silent mismatch. When the library has a type of
  that name which Iron only passes around by pointer (a handle), define
  `IRON_EXTERN_HAVE_Name` before the include and the header leaves the
  name alone;
- an `extern func` that takes or returns such an object by value, or a
  list, an interface value or another type without a C declaration, gets
  no prototype. Neither does a second `extern func` that names a C
  function already declared (`init_window` and `InitWindow`).

`check` writes the header only for a program without errors, and leaves
the file untouched when its text would not change, so a build that
depends on it is not rerun. Write the header before compiling the
adapter, as the first step of the build. It writes over a file only if
`check --extern-header` wrote that file.
<!-- /unreleased -->

## The application

<!-- doctest-skip: Needs the binding above and its adapter. tests/windows/broker/run.py builds and runs the full program. -->
```iron
object Event {
    val kind: Int
    val seq: Int
    val price: Float
    val text: String
}

func consume(q: shared Channel[shared Event]) -> Int {
    var received = 0
    while true {
        val e: shared Event = q.recv()
        if e.kind == -1 { break }
        received += 1
    }
    return received
}

func main() {
    val q = shared Channel[shared Event](4096)
    val consumer = spawn("consumer") { return consume(q) }
    val rc = Broker.open("vendor.dll", func(kind: Int, seq: Int, price: Float, text: String) {
        q.send(shared Event(kind, seq, price, text))
    })
    assert(rc == 0, "open")
    -- ... run ...
    assert(Broker.close() == 0, "close")
    q.send(shared Event(-1, 0, 0.0, ""))
    println("received {await consumer}")
}
```

Three things matter here.

- **The channel is bounded and `send` blocks.** When the consumer falls
  behind, the library's threads wait inside their callbacks. Nothing is
  dropped and nothing is reordered within a thread; the cost is that the
  library is held up. If the library must never be held up, the handler
  has to drop or coalesce instead, and that is a decision about your data.
- **Keep the consumer running until close has returned.** Callbacks arrive
  during the finalise call. If the consumer has stopped reading and the
  channel is full, a library thread blocks in `send`, the library waits
  for that thread, and the program hangs.
- **Send the stop message after close.** Then everything the library sent
  is in the channel before it.

A failed `assert`, an index out of bounds or any other panic inside the
handler ends the process, on a library thread as on the main thread.

## Building

The adapter, with the pinned clang and no system headers. `<iron>` is the
directory that holds `bin/ironc`; in a source checkout use `-I src`.

<!-- unreleased -->
```sh
(cd client && iron check --extern-header=../build/broker_extern.h)
TC="$(ironc toolchain path)/bin"
"$TC/clang" --target=x86_64-pc-windows-msvc -std=gnu17 -O2 -nostdinc \
    -isystem "$("$TC/clang" -print-resource-dir)/include" -I <iron>/lib \
    -I build -c adapter.c -o adapter.obj
"$TC/llvm-ar" rcs adapter.lib adapter.obj
```
<!-- /unreleased -->
<!-- released:
```sh
TC="$(ironc toolchain path)/bin"
"$TC/clang" --target=x86_64-pc-windows-msvc -std=gnu17 -O2 -nostdinc \
    -isystem "$("$TC/clang" -print-resource-dir)/include" -I <iron>/lib \
    -c adapter.c -o adapter.obj
"$TC/llvm-ar" rcs adapter.lib adapter.obj
```
-->

The Windows runtime's `kernel32` import library carries the functions an
adapter needs to load a library at run time, whether or not the runtime
itself calls them: `LoadLibraryW`, `LoadLibraryExW`, `GetProcAddress`,
`FreeLibrary`, `GetLastError`, `MultiByteToWideChar`, `WideCharToMultiByte`,
`QueryPerformanceCounter`, `QueryPerformanceFrequency`, `InitializeSRWLock`,
`AcquireSRWLockExclusive`, `AcquireSRWLockShared`, `ReleaseSRWLockExclusive`,
`ReleaseSRWLockShared`, `TryAcquireSRWLockExclusive`, `TryAcquireSRWLockShared`,
`GetCurrentProcess`, `GetCurrentProcessId`, `GetProcessHandleCount`,
`K32GetProcessMemoryInfo` and `Sleep`. Declare them and nothing more is needed.<!-- unreleased -->
The UTF-16 conversions of rule 5 are part of the runtime and need no import.<!-- /unreleased -->

Any other Win32 function needs an import library of its own: list it in a
`.def` file and make the library with `llvm-dlltool`. The stand-in's adapter
does this for `NtQuerySystemInformation` from `ntdll.dll`
([ntapi.def](../tests/windows/broker/ntapi.def)), then adds `-lsbntapi` to
the build below:

```sh
"$TC/llvm-dlltool" -m i386:x86-64 -d ntapi.def -l sbntapi.lib
```

The Iron package, from the directory that holds `iron.toml`:

```sh
iron build --release --borrow-check=strict --target=windows-x86_64 \
    -L/path/to/libs -ladapter -o broker.exe
```

`-L` and `-l` are one joined word each. The linker looks in each `-L`
directory for `adapter.lib`, then `libadapter.a`.

If you have the Windows SDK headers (an `xwin` splat on Linux, a Developer
prompt on Windows) the adapter can include `<windows.h>` instead of
declaring Win32 functions itself; [tests/windows/callbacks](../tests/windows/callbacks/README.md)
is built that way.

## Running under Wine

```sh
export WINEPREFIX=$HOME/.wine-broker WINEDEBUG=-all
wine broker.exe
```

- The DLL is found the way Windows finds it. A bare file name passed to
  `LoadLibraryW` is looked for in the program's directory, the system
  directories and then the working directory. Pass a full path to be
  sure; in a default prefix `Z:\` is the Linux root.
- `WINEDEBUG=-all` turns off Wine's own diagnostics. They are expensive at
  high callback rates.
- The first program run in a new prefix creates it, which can take tens
  of seconds. Wine's server and services then stay for a few seconds after
  the last program exits; `wineserver -k` stops them. When you start the
  program from another program, create the prefix first
  (`wine wineboot --init`) with no pipe attached, or Wine's services
  inherit your pipes and hold them open.
- Wine 9.0 reports 0 for the process's private bytes and for
  `GetProcessHandleCount`. Use the working set, the resident size the
  Linux kernel reports for the process, and the system handle table.
- A killed program (`kill -9`, or the machine going down) leaves nothing
  behind in the prefix. The library gets no finalise call.

## What is checked and what is not

| | Checked by the compiler | On you |
|---|---|---|
| A handler's captures are safe on several threads | <!-- unreleased -->yes: a function type in a parameter of an `extern func`, and in a field or an enum payload of an object or enum the parameter hands over, must be `threadsafe` (`E0841`), and the handler is checked where it is made (`E0840`) | nothing<!-- /unreleased --><!-- released: yes, when the parameter is `threadsafe func` | declaring it `threadsafe` --> |
| <!-- unreleased -->A function inside an interface value passed to C is safe on several threads | yes: an interface type the parameter hands over must be a `threadsafe interface`, or the type of a field written `threadsafe` (`E0841`), and the object behind the value is checked where it is declared or stored (`E0840`) | nothing<!-- /unreleased --> |
| <!-- unreleased -->A function stored through a raw pointer is safe on several threads | no | passing the function as a parameter or in a `threadsafe` field<!-- /unreleased --><!-- released: A function hidden from the declaration (a field of an object passed to C, a function stored through a raw pointer) is safe on several threads | no | declaring the field `threadsafe`, or passing the function as a parameter --> |
| The handler outlives the registration | no | retain and release in the adapter |
| The C signature of the handler matches the Iron one | <!-- unreleased -->the header of `check --extern-header` spells the C type | calling the handler through that type<!-- /unreleased --><!-- released: no | the typedef in the adapter --> |
| An `extern func` declaration matches the C function | <!-- unreleased -->by the C compiler, against the prototypes of `check --extern-header` | including that header in the file that defines the functions, and writing it before each build<!-- /unreleased --><!-- released: no | the declaration --> |
| A mirrored record has the C layout | <!-- unreleased -->by the C compiler, against the assertions of `check --extern-header`: size, alignment, and each field's offset, size and kind | including that header after the library's; reading packed records in C<!-- /unreleased --><!-- released: no | `_Static_assert` in C; read packed records in C --> |
| Text is valid and complete | no | <!-- unreleased -->testing the result of each conversion function<!-- /unreleased --><!-- released: the conversion flags in the adapter --> |
| No call reaches the DLL after it is unloaded | no | <!-- unreleased -->bracketing every call with `iron_library_enter` and `iron_library_leave`<!-- /unreleased --><!-- released: the lock in the adapter --> |
| The library's rules about callbacks | no | where you make each call |
