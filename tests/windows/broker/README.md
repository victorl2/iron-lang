# A stand-in market-data and order-routing library, driven from Iron

This directory proves that an Iron program for 64-bit Windows can drive a
foreign DLL of the kind a broker ships, under Wine on Linux and natively on
Windows. The DLL here is a stand-in written for the test. No vendor
library, header or service is involved.

The guide for binding such a library is
[docs/foreign-libraries.md](../../../docs/foreign-libraries.md).

| File | What |
|---|---|
| `standin.h`, `standin.c` | the library: its interface and the DLL, built with MinGW-w64 |
| `adapter.c` | the C adapter between the library and Iron; needs no Windows SDK |
| `winapi.def`, `ntapi.def` | the Win32 functions the adapter imports |
| `client/` | the Iron package: `binding.iron` (the raw calls) and `main.iron` (the program) |
| `run.py` | builds everything, runs the cases and, on request, the soak |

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

After `close` the program compares, per thread number, what it received
with what the library says it sent, and requires every order to have
reached a final state exactly once.

## Running it

```sh
python3 tests/windows/broker/run.py build/ironc                 # the cases, about 40 s
python3 tests/windows/broker/run.py build/ironc --soak 3600     # then one hour unthrottled
```

It needs Wine (on Linux), `x86_64-w64-mingw32-gcc`, and a Windows runtime
bundle: either `IRON_RT_DIR` naming the parent of a `windows-x86_64`
bundle, or `--fetch-runtime CACHE`, which uses the development release's
bundle when the checkout's runtime sources are the ones it was built from.
It exits 77 when one of these is missing. ctest runs it as
`test_windows_broker_standin`.

The cases:

| Case | What must hold |
|---|---|
| paced | 4 threads at 25,000 quotes a second each; sent equals received; orders complete |
| unthrottled | 8 threads as fast as the consumer lets them; sent equals received |
| blocked consumer | the consumer sleeps one second; nothing is lost and the library's threads are held inside their callbacks for that time |
| teardown | 40 open, run and close cycles in one process; callbacks race every close; the handle count does not grow |
| missing DLL | the program reports `cannot load absent.dll (Windows error 126)` and exits 3 |
| missing export | the program reports `the library has no export SbCancelOrder (Windows error 127)` and exits 3 |
| killed | the process is killed mid-run; the next run passes |

A panic inside a callback is covered by
[../callbacks](../callbacks/README.md).

## Measured

MEASURED_PLACEHOLDER
