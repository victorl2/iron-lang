# How `iron test --allocations` counts

The option is described in the manual, section 10.2.1. This page is for
changing it. The code is in `src/runtime/iron_alloc_count.{h,c}`; the test is
`tests/integration/test_blocks/allocations_test.py`.

**Two builds.** The runner builds the tests twice: with
`IRON_COUNT_ALLOCATIONS`, and as usual for the times. Only the first has the
counters: in any other build the header defines empty macros. The runtime is
compiled from source with the define, never taken from a runtime bundle.

**Where a request is seen.** In that build `malloc`, `calloc`, `realloc` and
`iron_mem_*` are macros, in the runtime, in the C part of the library and in
generated code, that pass the file and function they are written in. Requests
nest (`push` calls `iron_mem_realloc`, which calls `realloc`), and only the
outermost one counts, with the size it was asked for. A helper that knows
more than the calls inside it opens the request itself with
`iron_alloc_enter` and closes it with `iron_alloc_leave`: heap values
(`iron_payload_alloc.h`), list storage (`iron_intrinsics.h`) and aligned
blocks (`iron_os.c`).

**Which kind it is.** `kind_of` decides by file and function: a new runtime
file whose allocations are bookkeeping must be added there, or they are
counted as the program's heap.

**Small cells.** The cells of a recursive enum come from an allocator of the
runtime's own (`src/runtime/iron_cells_impl.h`), which asks the system for
memory by the megabyte. A tool that watches `malloc` does not see them one by
one. So the counting build, a build with a sanitizer and a program under
valgrind take each cell from `malloc`; for any other tool, such as a heap
profiler, run the program with `IRON_CELLS=off` in its environment.
`IRON_CELLS=on` keeps the allocator under valgrind, to count the instructions
of a program as it usually runs.

**Foreign code.** On glibc the counting program defines `malloc` and its
family itself and forwards to `__libc_malloc`. A call that arrives there
outside any request comes from code the macros do not reach. A library
archive compiled by `iron build` calls the runtime's `iron_mem_alloc`, so it
is counted as heap.

**Which line.** The emitter stores the Iron line before each instruction
(`emit_site` in `src/lir/emit_c.c`) in a thread-local, except for lines of
the standard library. A function saves its caller's line and gives it back
when it returns. So the line is that of the innermost code of the program,
also for generated helpers, which store none.

**What it is not.** Clang can remove a `malloc` whose block is not used. It
cannot here, so the counts are what the generated code asks for, which can be
more than the optimized program does. The optimizations of the Iron compiler
itself are the same in both builds.
