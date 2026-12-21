# A stand-in market-data and order-routing library, driven from Iron

This directory proves that an Iron program for 64-bit Windows can drive a
foreign DLL of the kind a broker ships, under Wine on Linux and natively
on Windows. The DLL here is a stand-in written for the test. No vendor
library, header or service is involved.

The guide for binding such a library is
[docs/foreign-libraries.md](../../../docs/foreign-libraries.md).

| File | What |
|---|---|
| `standin.h`, `standin.c` | the library: its interface and the DLL, built with MinGW-w64 |
| `adapter.c` | the C adapter between the library and Iron; loads, binds, guards and closes the DLL with the runtime's `iron_library_*` helper; needs no Windows SDK. It includes `broker_extern.h`, which `run.py` writes from the client with `iron check --extern-header`: the prototypes of the binding's `extern func`s, the C type of the handler, and the assertion that `SbOrderState` has the layout of the Iron object that mirrors it. The test also checks that a binding that drifts (a field of another width, a parameter of another type) stops the adapter from compiling |
| `ntapi.def` | the one function the adapter imports from outside the runtime bundle (`NtQuerySystemInformation`, for the handle count) |
| `client/` | the Iron package: `binding.iron` (the raw calls) and `main.iron` (the program) |
| `run.py` | builds everything, runs the cases and, on request, the soak; on a Windows host it can build the library with MSVC or clang-cl and the program without the runtime bundle |

## What the library does

- `SbInitialize` takes a record of four callback pointers and starts the
  library's threads: up to 8 quote threads, an order thread, and a thread
  that starts a new short-lived thread for every heartbeat.
- Quote threads fire at a set rate per thread or unthrottled. Each
  callback carries a pointer to a packed 39-byte record, an 8-byte and a
  16-byte record by value, and a NUL-terminated UTF-16 symbol.
- Text callbacks carry a counted UTF-16 buffer with no terminator and a
  surrogate pair in it; the units after it are not NUL.
- `SbSubscribe` takes NUL-terminated UTF-16, `SbSetLabel` a counted buffer,
  `SbGetLabel` fills a caller's buffer.
- `SbSnapshot` is legal only inside a callback. `SbSendOrder`,
  `SbCancelOrder`, `SbSubscribe` and `SbFinalize` are legal only outside
  one. The library answers a call in the wrong place with an error and
  counts it.
- `SbSendOrder` takes a packed record and returns an id. The order thread
  reports accepted, partially filled, filled, cancelled or rejected by
  callback, with a 32-byte record by value.
- `SbFinalize` stops and joins the threads. Callbacks keep arriving while
  it runs; the last one is fired on the calling thread.
- Every thread number has its own sequence, so the receiver can tell a
  lost, duplicated or reordered callback. The library counts what it sent
  and how long its threads spent inside callbacks.

## What the program checks

Each callback becomes a `shared Event` with a heap string, sent through a
bounded `shared Channel` (4096) to one consumer task. The consumer checks,
for every event, that its thread's sequence is the next one, and checks
the packed fields, the by-value records and both kinds of text. It sends
an order for every 2000th quote of thread 0 from its own thread, cancels
every resting order when the library accepts it, and follows each order
through its states. The handler calls `SbSnapshot` inside the callback and
tries `SbSendOrder` there once, which must be refused.

The adapter converts every text with the runtime's `iron_string_from_utf16`
and `iron_utf16_from_utf8` (`src/runtime/iron_runtime.h`) and imports no
Win32 conversion function. A callback text that is not valid UTF-16 is
counted and delivered as the empty string, and the program requires that
count to be 0. Before the first session the program runs the adapter's
`sbTextSelfTest`, which checks the two functions as built for Windows: a
lone surrogate, a pair, a kept zero unit, sizing, a short buffer left
untouched, invalid UTF-8 and a zero byte with a terminator. Each session
also checks that a label longer than the library's 64 units is refused
and leaves the label as it was.

After `close` the program compares, per thread number, what it received
with what the library says it sent, and requires every order to have
reached a final state exactly once.

## Running it

```sh
python3 tests/windows/broker/run.py build/ironc                 # the cases, about 40 s
python3 tests/windows/broker/run.py build/ironc --soak 3600     # then one hour unthrottled
```

It needs Wine (on Linux), `x86_64-w64-mingw32-gcc`, and a Windows runtime
bundle that matches the checkout. `IRON_RT_DIR` names the parent of a
`windows-x86_64` bundle. Without it, `--runtime-cache CACHE` finds one
([../winrt.py](../winrt.py)):

- with `IRON_WINSDK` naming the pinned Windows SDK, the runtime is built
  from the checkout (`scripts/rt/build_windows_bundle.sh`, about 40
  seconds, kept in CACHE until the runtime sources change), so a change to
  the runtime is tested against the changed runtime;
- otherwise the development release's bundle is used when the checkout's
  runtime sources are the ones it was built from.

`scripts/toolchain/install_winsdk.sh --accept-license DIR` installs that
SDK. It is Microsoft's, under Microsoft's licence terms, which you accept
by passing the flag; it is never redistributed.

The test exits 77 (skipped) when Wine, the compiler or a runtime is
missing. With `IRON_WINDOWS_TESTS_REQUIRED=1` it fails instead; the CI
Linux runners that have all three set it, so the test never skips there.
ctest runs it as `test_windows_broker_standin`, on Linux and on Windows;
the hosted Windows job runs it natively against the runtime it builds.

On a Windows host, from an x64 Developer prompt with `IRON_RT_DIR` set as
the Windows job sets it:

```sh
python tests/windows/broker/run.py build/ironc.exe                              # MinGW-w64 DLL, program against the bundle
python tests/windows/broker/run.py build/ironc.exe --dll-compiler msvc          # the DLL by cl /MD
python tests/windows/broker/run.py build/ironc.exe --dll-compiler clang-cl --no-bundle
```

- `--dll-compiler msvc` and `--dll-compiler clang-cl` build the library
  as a vendor usually does: against MSVC's runtime library as a DLL
  (`/MD`), so `standin.dll` imports `VCRUNTIME140.dll`.
- `--no-bundle` builds the program the other way a Windows host has:
  `ironc` compiles the runtime from source against the Windows SDK and
  MSVC's linker links the program against MSVC's runtime library. The
  harness fails if a bundle was used after all.
- `--dll-dir DIR` takes the three DLLs from `DIR` instead of building
  them, on either system: an MSVC build copied from a Windows machine runs
  under Wine that way.

ctest runs two of these on Windows as well: `test_windows_broker_standin_msvc`
(the DLL by MSVC, the program against the bundle) and
`test_windows_broker_standin_no_bundle` (the DLL by clang-cl, the program
without the bundle). Both are skipped (77) outside a Developer prompt or
without the compiler on `PATH`.

The cases:

| Case | What must hold |
|---|---|
| paced | 4 threads at 25,000 quotes a second each; sent equals received; orders complete |
| unthrottled | 8 threads as fast as the consumer lets them; sent equals received |
| blocked consumer | the consumer sleeps one second; nothing is lost and the library's threads are held inside their callbacks for that time |
| teardown | 40 open, run and close cycles in one process; callbacks race every close; the handle count does not grow with the cycles |
| missing DLL | the program reports `cannot load absent.dll (Windows error 126)` and exits 3 |
| missing export | the program reports `the library has no export SbCancelOrder (Windows error 127)` and exits 3 |
| two missing exports | the program reports `the library has no exports SbCancelOrder, SbGetStats (Windows error 127)` and exits 3 |
| close race | 40 sessions; in each a second task calls the library through the guard without pause while the main thread closes it; every answer is the label or the refusal, and the process does not crash |
| killed | the process is killed mid-run; the next run passes |

The program writes its `sample` lines with `IO.write_stdout`, unbuffered,
because the harness reads them while the program runs: `println` into a
pipe is buffered until exit on a native build, and the killed case would
then wait for a line the program prints only as it ends (#2449).

A panic inside a callback is covered by
[../callbacks](../callbacks/README.md).

## Measured

On 2026-12-14, Linux x86_64 (24 processors), Wine 9.0, release build with
`--borrow-check=strict`, Windows runtime of commit d5cd5d53. The numbers
come from `run.py`; the program's own lines are quoted in pull request
#1812.

One hour, 4 quote threads unthrottled (`--soak 3600`):

| | |
|---|---|
| callbacks sent by the library | 2,679,102,606 |
| callbacks received by the consumer | 2,679,102,606, each thread's sequence complete and in order |
| rate | 743,130 a second |
| orders | 335,324 sent, 335,324 brought to one final state |
| short-lived library threads | about 34,700 (one per heartbeat) |
| callbacks begun after the finalise call was entered | 531 |
| working set (Windows) | 23.8 MB at second 360, 18.4 MB at the end; lowest 17.9 MB, highest 24.7 MB |
| resident size (Linux) | 23,256 kB at second 360, 17,960 kB at the end |
| handles | 28 at the start and at the end |
| time the library's threads spent inside a callback | 5.2 µs on average, 102 ms at most; 1 of 2.68 billion took 100 ms or more |
| delay from callback entry to the consumer | p50 4.6 ms, p99 32.9 ms, at most 214 ms |

Unthrottled, the library's threads always wait on the full channel, so the
delay above is the back-pressure a consumer at its limit puts on them.
Five minutes paced at 75,000 quotes a second and thread, 300,166 callbacks
a second in all (`--soak 300 --soak-rate 75000`), where the consumer keeps
up:

| | |
|---|---|
| callbacks sent and received | 90,155,714 |
| time inside a callback | 1.0 µs on average, 15 ms at most |
| delay to the consumer | p50 2 µs, p99 84 µs, at most 24.8 ms |
| working set | 23.6 MB early, 23.8 MB late; handles 28 |

A consumer that stops for one second holds a library thread inside its
callback for 0.96 s (the remaining callbacks queue in the channel's 4096
places first); nothing is lost.

### On Windows itself, and a library built by MSVC under Wine

On 2026-12-20 and 21, commit acd29dff, release build with
`--borrow-check=strict`. Windows: Windows 11 (10.0.26300), a virtual
machine with 8 processors of an i7-13700K, MSVC 19.44, clang-cl 19.1.5,
MinGW-w64 gcc 14.2.0, the development release's runtime bundle of the same
commit. Wine: Wine 9.0 on Linux x86_64, a machine shared with other work
(24 processors), which is why its rates are below those of 2026-12-14.
The two machines are not the same, so the rates do not compare the
systems; the counts, the memory and the handles do.

Every case passes in each combination:

| Library built by | Program on Windows, against the bundle | Program on Windows, without the bundle | Program under Wine |
|---|---|---|---|
| MinGW-w64 gcc | passes | passes | passes |
| MSVC `cl /MD` | passes | passes | passes (the DLLs built on Windows, `--dll-dir`) |
| clang-cl `/MD` | passes | passes | passes (the DLLs built on Windows, `--dll-dir`) |

One hour, 4 quote threads unthrottled (`--soak 3600`):

| | Windows, library by MSVC, program against the bundle | Windows, library by clang-cl, program without the bundle | Wine 9.0, the library built by MSVC |
|---|---|---|---|
| callbacks sent and received | 4,293,648,332, every sequence complete and in order | 6,755,132,945, every sequence complete and in order | 1,459,098,263, every sequence complete and in order |
| length of the run | 4,439 s | 4,469 s | 3,617 s |
| rate | 967,326 a second | 1,511,671 a second | 403,422 a second |
| orders | 577,732 sent, 577,732 brought to one final state | 863,801 sent, 863,801 brought to one final state | 185,409 sent, 185,409 brought to one final state |
| callbacks begun after the finalise call was entered | 340 | 655 | 485 |
| working set | 10.5 MB at second 360, 9.9 MB at the end; lowest 9.4 MB, highest 10.6 MB | 10.3 MB at second 360, 10.0 MB at the end; lowest 8.4 MB, highest 10.3 MB | 24.9 MB at second 360, 24.7 MB at the end; lowest 24.3 MB, highest 25.8 MB |
| private bytes | 5.5 MB at second 360, 5.6 MB at the end | 5.5 MB at second 360, 5.6 MB at the end | not reported by Wine |
| handles | 89 at the start and at the end | 89 at the start and at the end | 29 at the start and at the end |
| time the library's threads spent inside a callback | 4.1 µs on average, 142 ms at most | 2.6 µs on average, 116 ms at most | 9.7 µs on average, 130 ms at most |
| delay from callback entry to the consumer | p50 1.3 ms, p99 59 ms, at most 427 ms | p50 2.0 ms, p99 16 ms, at most 324 ms | p50 2.2 ms, p99 57 ms, at most 351 ms |

The two runs on Windows ran one after the other on a virtual machine whose
host does other work, so the difference between their rates says nothing
about the two builds. A run on Windows is longer than the hour asked for because the program
waits in steps of `Time.sleep(50)`, and a sleep on Windows ends on a tick
of the system timer (15.6 ms): each step took about 62 ms. That is #2618,
fixed after these runs; a run of 2000 ms on Windows then lasts 2034 ms
where it lasted about 2450 ms.

What differs between Windows and Wine:

- **Timer ticks.** `Sleep(1)` takes one tick (15.6 ms) on Windows and one
  millisecond under Wine. The stand-in paces its quote threads with
  `Sleep(1)`, so at 25,000 quotes a second and thread it fires a burst of
  about 390 callbacks per thread and tick on Windows, and the delay to the
  consumer in the paced case is p50 170 to 650 µs there against 15 to
  25 µs under Wine. With the stand-in built to ask for a 1 ms timer
  (`timeBeginPeriod(1)`, a build made by hand for this measurement) the
  paced p50 on Windows was 69 to 108 µs in three runs.
- **Memory and handles.** The working set is about 10 MB on Windows and
  25 MB under Wine; the process holds 89 handles on Windows (81 in the
  session cases) where Wine's table shows 29 (21). Neither grows on either
  system. Private bytes and `GetProcessHandleCount` are 0 under Wine.
- **A killed program** exits 1 on Windows (`TerminateProcess`) and by
  signal 9 under Wine.
- **Nothing else.** The error codes for a missing DLL (126) and a missing
  export (127), the refusals inside and outside a callback, the text
  conversions, the 40 open and close cycles and the close race give the
  same output on both.

Not measured here: Wine versions other than 9.0, and Windows versions
other than this one.
