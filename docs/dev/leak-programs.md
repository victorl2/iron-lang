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
`x.copy()` where it does not). A kind with a single owner (`single`) has no
such way: a scenario makes another value where it would copy one, and a
function returns a value it makes (`$GIVE`). Kinds are compositions:
sixteen base kinds (a
string, objects with and without `drop`, an object owning a list and a
map, an interface value, an enum with payloads, a closure, a `shared` and
a `weak` handle, a shared list, a `nocopy` object, a `Mutex`, an `RWLock`,
a `Channel` with items left in it, an open file and a reader of lines)
under twelve wrappers (list, optional, map
value, map key, set, object field, generic object, enum payload, tuple,
`shared`, closure capture, interface implementor). `l_o_res` is a list of
optional `Res`; `leak_gen.py --seed N` composes a random one.

A scenario is a function `sN(i: Int) -> Int` that creates values of the
kind, uses, passes, stores, replaces and drops them, and returns with
nothing alive: bindings and temporaries, calls and results, early returns,
`break` and `continue`, the `Err` path of a `Result`, `defer`, lists, maps,
sets, optionals, tuples, fields, `pub var` fields set in place and through their setter,
a field or an element stored through a handle a call returned (a guard's
`get()`), a field behind such a handle changed by a method, a `var`
parameter or a `push`, `reduce` with an accumulator that owns storage, `heap` and
`free`, enum payloads, generic
objects, interface holders, closures, `shared` and `weak` handles and the
cycles `weak` breaks, globals, `Mutex`, `RWLock`, `Channel`, tasks (awaited,
never awaited, sending through a channel), pools and parallel `for`. Which
scenarios apply to a kind follows from the manual (no optional of a
function type, no list of tuples, a stored closure captures no list); a
program that does not compile fails the test, so a scenario cannot drop
out silently.

The *feature* programs (`strings`, `lists`, `locks`, `arenas`, `pointers`, `takes`) hold the
operations that belong to one type: string methods and `StringBuilder`,
`map` / `filter` / `reduce`, slices, bounded vectors, locks as fields,
guards, atomics, arenas, `Box`, a String read through a pointer (#2395:
the reader releases nothing), and `take()` of an optional field,
element, `var` parameter and global (#1473: nothing copied, each value
dropped once by the owner it moved to). The *module* programs (`leak_modules.py --list`) do the same for
the standard library: `files`, `json`, `time`, `os_log`, `url`, `crypto`,
`tcp`, `udp`, `http`, `http_keepalive`, `http_poller`, `websocket`, `tls`
and `ml_cpu`, some 520 scenarios, each one operation of a module (`read_missing_file`,
`client_retries_stale_connection`, `ws_echo_text`,
`parse_error_trailing_comma`, `train_three_steps_adam`). A server side is
a task on a loopback listener the program opens once; every accept, read
and receive has a timeout, and one that expires where a peer was expected
fails the run instead of hanging it. The runner makes the certificate the
`tls` program needs with `openssl`, gives every program a scratch directory
in `LEAK_TMP`, runs the programs that use the network one at a time, and
names a program it had to skip (no `openssl`, no ml backend, no free port).
A module program runs a tenth of the rounds of the others: a round is a
file written and read back or a connection made and closed. The `websocket`
program runs a quarter of that (`rounds_divisor` in `leak_modules.py`): a
round of it is 0.32 s on loopback while every echo waits 82 ms (#1948), so
the 20000 rounds of the nightly size would be 107 minutes. The divisor goes
with the fix of #1948.

```sh
python3 tests/leaks/leak_gen.py --list          # the fixed programs
python3 tests/leaks/leak_gen.py l_o_res         # one program
python3 tests/leaks/leak_gen.py --seed 7        # a random kind
python3 tests/leaks/leak_modules.py --list      # the module programs
python3 tests/leaks/leak_modules.py websocket   # one of them
```

`prog ITERS [SCENARIO]` runs all scenarios, or one, ITERS times and prints

```
LEAKRUN iters=200000 early=1146 late=1146 made=53918000 dropped=53918000 acc=...
```

`early` and `late` are the resident pages after a quarter of the
iterations and after the last. On Linux the program reads them in
`/proc/self/statm`. Where there is no such file (macOS) it asks the runner:
started with `LEAK_RSS=ask` it writes the line `LEAKRSS?`, the runner
answers on its input with what `ps -o rss=` says of the process at that
moment, and the run is judged as on Linux. Run by hand without the
variable such a program prints -1 twice and only the counts mean something.
`made` counts the constructions and copies
of the objects that have a `drop` block and `dropped` the runs of it.

## What the runner checks

```sh
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --quick     # seconds
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --suite     # minutes: the network programs take most of it
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --modules   # the module programs alone
python3 tests/leaks/leak_run.py build/ironc /tmp/leaks --nightly   # hours: the network programs alone take 70 minutes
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

When a run of all scenarios fails, the failure is printed at once, then
each scenario is run alone and the ones that fail are named. When the
failure was a run that did not end, the scenarios are run alone at a
fiftieth of the size, which is enough to name one that hangs. `--self-test` builds a program that leaks on purpose
in three ways and fails unless every one is reported.

No check depends on how fast the machine is: the limit in the runner
(`RUN_LIMIT`, two hours for one run) ends a hang and nothing else. It has
to stay several times the longest run, and the longest runs are the module
programs at the nightly size. Measured on 2026-12-17, from compiling to the
end of valgrind, one at a time: `tls` 30 minutes, `websocket` 26 (at its
quarter), `http_keepalive` 9, `http` 2.5, the other network programs a
minute or less each. A change that makes a round of one of them slower
shows here before it shows as a nightly run that does not finish.

## The tests

| Test | When | What |
|---|---|---|
| `test_leak_programs_quick` | every pull request (the quick subset) | the self-test and six programs, 3000 iterations, no valgrind |
| `test_leak_rss_asked` | the full suite | the self-test and two programs with `IRON_LEAK_RSS=ask-only`, which makes the programs ask the runner for their resident memory on Linux too: the way macOS takes, tested where a pull request can fail on it |
| `test_leak_programs_1` through `test_leak_programs_20` | the full suite | every fixed program at 2000 iterations and every module program at 200, each also under valgrind |
| `test_leak_programs_nightly` | `ctest -C Nightly` | every fixed program and forty random kinds at 200000 iterations, every module program at 20000, valgrind on a short run of each |

The full suite distributes the programs round robin over twenty parts.
Only the first runs the self-test. The parts share a lock so their
network programs never compete for the same ports. The quick check
`test_timeout_policy` checks the registered parts against the complete
list and allows at most six programs per part. To run the whole set by
hand, use `leak_run.py IRONC OUTDIR --self-test --suite -j 4`.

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
`when=` condition in the generator that names it, and a module program
that fails gets an entry in `KNOWN_FAILING` of `leak_modules.py` with its
issue. The table is empty today; `closed_handles` (handles closed twice
and used after the close, which must give errors and not memory errors)
was in it until #1947 was fixed.

## What they do not cover

- A panic ends the process, so there is nothing to measure after one.
- Windows and macOS: resident memory is read from `/proc/self/statm`; the
  programs run elsewhere and print `-1`, and the counts and the leak
  detector of the platform are what is left.
- CUDA tensors, and of ml on the CPU: convolution, batch norm, recurrent
  layers, hooks, data loader workers, LBFGS and saving optimizers.
- `mysql`, `raylib`, reading standard input, a full disk and a refused
  permission, many clients at once against one poller.
- The forms with an open issue of their own: another object's field assigned inside
  `init` (#1758), a `pub` field whose type holds an
  interface value or a function, which cannot be declared (#1834, #1835).
