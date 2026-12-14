# Leak programs: long runs that must not grow

A trading process runs for hours, so "no leak" is a property of long runs:
resident memory after the millionth step is what it was after the
hundred-thousandth, every `drop` block ran once for every object made, and
nothing is left allocated at exit. The leak programs check that for the
main features of the language, the runtime and the standard library
(#1785). They are generated, not written one by one.

| File | What |
|---|---|
| `tests/leaks/leak_gen.py` | the generator: kinds of value, scenarios, the feature programs |
| `tests/leaks/leak_modules.py` | the same for the standard library modules a network and file program uses |
| `tests/leaks/leak_run.py` | builds the programs, runs them, reads the result, names the scenario that fails |

## What a program is

A program runs *scenarios* over one *kind* of value. A kind is a type with
a way to make a fresh value (`mk_K(i)`), to read one (`use_K(x)`) and to
give it a second owner (`x` where the language copies implicitly,
`x.copy()` where it does not). Kinds are compositions: ten base kinds (a
string, objects with and without `drop`, an object owning a list and a
map, an interface value, an enum with payloads, a closure, a `shared` and
a `weak` handle, a shared list) under twelve wrappers (list, optional, map
value, map key, set, object field, generic object, enum payload, tuple,
`shared`, closure capture, interface implementor). `l_o_res` is a list of
optional `Res`; `leak_gen.py --seed N` composes a random one.

A scenario is a function `sN(i: Int) -> Int` that creates values of the
kind, uses, passes, stores, replaces and drops them, and returns with
nothing alive: bindings and temporaries, calls and results, early returns,
`break` and `continue`, the `Err` path of a `Result`, `defer`, lists, maps,
sets, optionals, tuples, fields, `heap` and `free`, enum payloads, generic
objects, interface holders, closures, `shared` and `weak` handles and the
cycles `weak` breaks, globals, `Mutex`, `RWLock`, `Channel`, tasks (awaited,
never awaited, sending through a channel), pools and parallel `for`. Which
scenarios apply to a kind follows from the manual (no optional of a
function type, no list of tuples, a stored closure captures no list); a
program that does not compile fails the test, so a scenario cannot drop
out silently.

The *feature* programs (`strings`, `lists`, `locks`, `arenas`) hold the
operations that belong to one type: string methods and `StringBuilder`,
`map` / `filter` / `reduce`, slices, bounded vectors, locks as fields,
guards, atomics, arenas, `Box`. The *module* programs do the same for
files, sockets, HTTP, WebSocket, TLS, JSON, time and the rest.

```sh
python3 tests/leaks/leak_gen.py --list          # the fixed programs
python3 tests/leaks/leak_gen.py l_o_res         # one program
python3 tests/leaks/leak_gen.py --seed 7        # a random kind
```

`prog ITERS [SCENARIO]` runs all scenarios, or one, ITERS times and prints

```
LEAKRUN iters=200000 early=1146 late=1146 made=53918000 dropped=53918000 acc=...
```

`early` and `late` are the resident pages after a quarter of the
iterations and after the last; `made` counts the constructions and copies
of the objects that have a `drop` block and `dropped` the runs of it.

## What the runner checks

```sh
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --quick     # seconds
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --suite     # about two minutes
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --nightly   # about twenty minutes
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --kinds l_o_res,strings --iters 1000000 --each
```

1. The program compiles.
2. `made == dropped`. Exact, at any length of run.
3. Resident memory at the end is within 1 MiB of what it was after a
   quarter of the run. When it is not, the run is repeated twice as long
   and fails only if the growth grew with it: a leak is proportional to the
   iterations, while memory the allocator keeps after frees from other
   threads steps up and stops (38 bytes an iteration over 30,000 tasks that
   nothing awaits, 2.7 over 400,000, nothing lost under valgrind).
4. Under valgrind (when installed): no block definitely or indirectly lost
   at exit, no invalid read, write or free.

When a run of all scenarios fails, each scenario is run alone and the ones
that fail are named. `--self-test` builds a program that leaks on purpose
in three ways and fails unless every one is reported.

No check depends on how fast the machine is: the limits in the runner end
a hang and nothing else.

## The tests

| Test | When | What |
|---|---|---|
| `test_leak_programs_quick` | every pull request (the quick subset) | the self-test and six programs, 3000 iterations, no valgrind |
| `test_leak_programs` | the full suite | every fixed program, 2000 iterations and valgrind |
| `test_leak_programs_nightly` | `ctest -C Nightly` | every fixed program and forty random kinds, 200000 iterations, valgrind on a short run |

A short run cannot show a small leak in resident memory (16 bytes an
iteration over 2250 iterations is 36 kB); the drop counts and valgrind
show it. The long run is where resident memory is the witness, and where
what valgrind calls "still reachable" (a cache that grows, a table that is
never trimmed) is seen at all.

## Reading a failure

```
FAIL lists scenario bounded_and_fixed (5): 60000 objects made, 20000 dropped; resident memory grew 1920 KB ...
FAIL lists scenario bounded_and_fixed (5): valgrind: 363 bytes in 8 blocks are definitely lost; allocated through malloc < iron_string_from_cstr < ...
```

The program and its binary are kept in the output directory when it
fails. Run the scenario alone (`./lists 100000 5`), read its text in
`lists.iron` (each scenario is a short function with its name in a comment
above it), cut it down, and fix the cause. Do not remove the scenario: a
form that is known to leak and is not fixed yet gets an issue and a
`when=` condition in the generator that names it.

## What they do not cover

- A panic ends the process, so there is nothing to measure after one.
- Windows and macOS: resident memory is read from `/proc/self/statm`; the
  programs run elsewhere and print `-1`, and the counts and the leak
  detector of the platform are what is left.
- CUDA tensors.
- The forms with an open issue of their own: a lock held directly by an
  optional, a fixed array, an enum payload or a map value (#1871), an
  assignment through a guard's `get()` (#1861), `reduce` with an
  accumulator that owns storage (#1841), a `pub var` list field set
  through its accessor (#1827), another object's field assigned inside
  `init` (#1758).
