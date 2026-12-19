# Calling a C library that calls back on its own threads

The application in `client/src/main.iron` registers a `threadsafe func`, sends copied events through
a bounded shared channel, and keeps the consumer alive until the DLL's final
callback returns. Reading the channel verifies each stream independently.
Each event carries a heap-backed string. The test counts final releases of
the shared events, including the stop message, and exercises an arena local
to each market-data callback.

`pulse.c` builds a standalone x64 DLL with MinGW-w64. It creates its own
Windows threads and calls two `WINAPI` callbacks. Three streams default to
84, 467 and 100 events per second. Extra traffic includes a 256-event burst,
two sequential short-lived threads, a synchronous nested call, and a final
notice per stream before the threads exit. `adapter.c` translates the DLL's
ABI to the matching Iron runtime ABI; it loads, binds, guards and unloads
the DLL with the runtime's `iron_library_*` helper. `layout.iron` separately reads an
aligned struct pointer and passes and returns a 16-byte struct by value.
`adapter.c` and `layout.c` include the header `check --extern-header`
writes from the Iron side, so a function or a record that differs from
its Iron declaration does not compile.

From an x64 Visual Studio Developer prompt with Python, x64 MinGW-w64 GCC
and the matching Iron runtime bundle available, run

```powershell
python tests/windows/callbacks/run.py build/ironc.exe
```

The SDK supplies headers only: the Win32 functions the adapter calls link
from the runtime bundle's `kernel32` import library.

On Linux, install Wine (on Ubuntu the package `wine`, which puts `wine`
and `wineserver` on `PATH`; `wine64` alone does not),
x86_64-w64-mingw32-gcc, Python and the pinned Iron toolchain, and the pinned Windows SDK with
`scripts/toolchain/install_winsdk.sh --accept-license DIR` (Microsoft's
files, under Microsoft's licence terms, which the flag accepts). With
`IRON_WINSDK=DIR` the adapter is compiled against its headers, and with
`--runtime-cache CACHE` the matching runtime bundle is built from the
checkout ([../winrt.py](../winrt.py)); `IRON_RT_DIR` names one built
elsewhere. The adapter checks the success result of `iron_thread_adopt`
and needs the corresponding headers and runtime. For a three-minute run in
each mode use

```sh
IRON_WINSDK=/opt/iron-winsdk python3 tests/windows/callbacks/run.py build/ironc \
    --runtime-cache build/windows-runtime --seconds 180
```

`--rate` scales all three base rates as a percentage. `--mingw` selects the
DLL compiler. The script exits 77 on Linux when Wine, the compiler, the SDK
or a runtime is unavailable, and fails instead with
`IRON_WINDOWS_TESTS_REQUIRED=1`. On Linux ctest runs it as
`test_windows_callbacks`.
The executable, DLL and import-time artifacts live in a temporary directory.
The program loads only the synthetic DLL from that directory.

The test checks the DLL's independent total after joining, every sequence,
packed values, a UTF-16 round trip, and short and exact-size output buffers.
A timestamp at callback entry and a second on receipt measure delivery on the
same performance counter. Percentiles are nearest rank in microseconds,
with the last bin covering 100,000 µs and above. The maximum is uncapped.
Memory readings are the process working set and private usage reported by
Windows. Wine can return zero for private usage. A working-set change alone
does not count live objects.

For the non-adoption control the first two threads acquire different scope
numbers. With adoption, the second reuses the first thread's number. A
separate process tests each panic case against the same failure on the
main thread and compares the diagnostic and abort status under a timeout.
