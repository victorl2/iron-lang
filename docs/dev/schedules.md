# Running a program under a schedule chosen by a seed

A race needs an unlucky switch between two threads. On a normal run the
operating system decides when that happens, so a test meets it once in
hundreds of runs and nobody can run the same thing again. With
`IRON_SCHEDULE` the runtime decides, from a seed (#3259):

```sh
ironc build race.iron -o race
IRON_SCHEDULE=7 ./race          # always the same interleaving
for s in $(seq 100); do IRON_SCHEDULE=$s ./race || { echo "seed $s"; break; }; done
```

The seed is a whole number from 0 to 2^64 - 1. `IRON_SCHEDULE_TRACE=1` prints
at the end how many times the running thread changed and a hash of the
sequence: two runs with the same line had the same interleaving.

The code is `src/runtime/iron_sched.h` (the hooks) and
`src/runtime/iron_sched_impl.h` (the scheduler, included by the POSIX part of
`iron_os.c`).

`iron test --schedules=N` runs every test under the seeds 1 to N and names the
first that fails; `--schedule=SEED` runs one seed again (manual 10.2.2). The
loop over the seeds is in `src/cli/test_runner.c`.

## How it works

Tasks stay OS threads. One of them runs, and the others are parked. The
running thread may give way only at a **switch point**:

- a thread is started, ends, or is awaited;
- a runtime lock is taken or given back. `Mutex`, `RWLock`, `Channel`, `Pool`,
  `parallel for` and `await` are all built on those;
- an operation of `AtomicInt` or `AtomicBool`;
- `Time.sleep`;
- `Tasks.cancelled()`, and the start, the end and the waits of a `TaskGroup`. The
  request that ends a sleep, a `recv_or_stop` or a `send_or_stop` is a signal like
  any other: the generator says when the task it wakes runs;
- a load or a store of the program, in a build of `iron test --schedules` or
  one compiled with
  `-O0 -fsanitize-coverage=func,trace-loads,trace-stores
  -fsanitize-coverage-ignorelist=<lib>/runtime/schedule_ignore.txt` in
  `IRON_CFLAGS`. Clang puts a call before each of them, and the scheduler
  switches at some: mostly at words that two threads have used. `-O0`, because
  a value kept in a register would hide the switch between two statements. The
  runtime and the library are left out by the list: some of their loads are
  made with a system lock held, where giving way would block the next thread.

A loop that waits for another task and has none of these in it (it reads a file
until the other task closes it) never gives way. Run it with
`iron test --schedules`.

At a point the generator started from the seed says whether to switch and to
whom. It also picks how often switches happen, once per seed: some races need
one at every point, others a long run between two. When a condition is
signalled and several threads wait for it, the generator picks the one that
wakes.

**Time is virtual.** The clocks of `Time`, `Time.sleep` and every wait with a
limit use the time of the schedule. When all threads wait it jumps to the
first deadline, so a sleep takes no real time and two sleeps end in the order
of their lengths. Each switch point adds 100 ns, so a loop that polls the clock
ends. The wall clock starts at 2026-01-01T00:00:00Z.

**A deadlock ends the program.** When every thread waits and there is no
deadline, the program panics and says what each one waits for, with the seed.

**The default pool has 4 workers,** not one per processor, so that a seed means
the same on two machines. `IRON_WORKERS` still sets it.

## With the thread sanitizer

```sh
IRON_CFLAGS="-fsanitize=thread -g" ironc build race.iron -o race
IRON_SCHEDULE=7 ./race
```

The hand-over from one thread to the next must not look like synchronization,
or it would order every two accesses and hide every race. So the scheduler is
compiled without instrumentation and parks threads with futex calls the
sanitizer does not see. The program's own locks are taken for real, and the
sanitizer sees those as always. It then reports two accesses that nothing in
the program orders, though they never ran at the same moment.

## What it does not do

- **Waits outside the runtime.** A socket becomes ready when another process or
  the kernel says so. A program that waits for one under a schedule panics and
  says it cannot be scheduled. A child process, a file or standard input is
  waited for while every other thread stands still.
- **Threads of a foreign library** are not scheduled. When one has been seen,
  a program in which every task waits is not called a deadlock: the runtime
  looks again every millisecond, and such a run may not repeat.
- **Addresses.** The system still loads the program at a random place. A program
  whose behaviour depends on the value of an address is not made repeatable.
  Which freed block an allocation gets does repeat on Linux: a thread that
  starts or ends is waited for before the next one goes on.
- **Weak memory.** Threads run one at a time, so an effect that needs a
  processor to reorder two accesses does not appear. The thread sanitizer
  reports the race behind it.
- **Reference counts** of `shared` handles are not switch points of their own.
- **Other systems.** On macOS threads park on a condition variable, which the
  thread sanitizer sees: use Linux to look for races with it. On Windows
  `IRON_SCHEDULE` stops the program with a message.

- **Speed.** Each switch parks one thread and wakes another. On a busy machine
  the system may take a millisecond to run the one that was woken, and a
  program that switches 20,000 times takes many seconds. Give a program run
  under many seeds small loops.

A program that passes under a thousand seeds has not been proved right.
