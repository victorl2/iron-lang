# Tasks as virtual threads

A task started with `val t = spawn(...)`, alone or in a `TaskGroup`, has an
operating system thread of its own. Built with `IRON_TASKS=virtual` it has
only a stack of its own, and a few OS threads run all of them (#3655):

```sh
IRON_TASKS=virtual ironc build server.iron -o server
IRON_TASKS_STATS=1 ./server     # prints the mode and some counts at the end
```

It is a first step, for Linux on x86-64. The switch belongs to the build:
the compiler adds `-DIRON_TASKS_VIRTUAL=1` to the C flags, which are in the
keys of its caches. Without it the runtime is compiled as if this did not
exist. The language and the manual are the same in both modes: what is
promised about tasks, locks, channels, guards and stops holds in both.

| In a virtual build | |
|---|---|
| `val t = spawn(...)`, tasks of a `TaskGroup` | virtual threads |
| `spawn` without a name for the task, `spawn(..., pool)`, `parallel for` | jobs on the workers of a pool, as always |
| `main`, threads of C libraries | OS threads |

| Waits that let another task run | Waits that keep the OS thread |
|---|---|
| channels, `Mutex`, `RWLock`, `await`, groups, `Time.sleep`; connect, accept, read and write of a socket, `NetPoller.wait`, and TLS, WebSocket, MySQL, the HTTP server and the HTTP client above them | files, name lookup, C functions: another OS thread takes the ready tasks over |

An import of `ml` is refused: libtorch keeps state for each OS thread.

## The parts

`src/runtime/iron_tasks_impl.h` is included by `iron_os.c`. From the bottom:

- **Locks.** `iron_mutex_t`, `iron_cond_t` and `iron_rwlock_t` are the only
  things the runtime waits on. Here they are a word each, and who waits stands
  in a table of queues, found by the address of the lock, either as a task or
  as an OS thread. Channels, groups and handles are the same code as always.
  Whoever gives a lock back does not touch it after the step that frees it:
  the next owner may release its memory.
- **Parking.** One wait has one wake-up. The wake-up leaves a token in the
  task; a task that finds it before it has left its stack goes on at once. A
  wait with a time limit is also in a heap of deadlines, and the lock of its
  queue decides which of the two came first.
- **Carriers**, the OS threads that run tasks: as many as processors
  (`IRON_CARRIERS` sets another number), started when there is work. New tasks
  start in the order of their `spawn`. A woken task goes to the carrier that
  woke it, and another carrier takes it when it has waited for some
  microseconds. One idle carrier sleeps to the next deadline.
  While there are fewer than processors, several start side by side: one after
  the other took ten milliseconds and more on a busy machine, in which new
  tasks did not run.
- **Descriptors** (`iron_tasks_fds.h`). A task that would wait in `poll` arms
  its socket in one epoll set, for one report, and waits in the table of queues
  on a count of the reports. Up to two idle carriers sleep in the set instead
  of on their own; carriers between two tasks look into it every 10 us or so,
  and the monitor does when all are busy. A close, and a group that is asked to
  stop, wake the task themselves, so its wait is not cut into slices. While
  another carrier is idle, a task first sleeps up to a millisecond in `poll`
  itself, which saves a round through the set when the answer comes soon. Under a
  schedule, on other OS threads and for what epoll does not take, the wait is
  the `poll` of a build without the switch.
- **The monitor.** A task in a C function that blocks, or that computes for
  long, keeps its carrier. When tasks are ready and nobody is idle, the monitor
  looks each millisecond while calls block, else each ten, and starts one more
  carrier for each that is asleep in a call into a C library or in a system
  call, and some more when none has taken a task for 10 ms. A carrier that has
  used no processor time may also just not have been given any, or wait for a
  lock of malloc or of the kernel whose owner was not: more carriers would only
  wait with it. So who can run does not count, and who sleeps in the runtime on
  a futex or inside the kernel does after 10 ms, for at most as many as
  processors, and for any number after 100 ms. At most 1,024
  (`IRON_CARRIERS_MAX`); they end after five idle seconds.
- **Calls that block.** Generated code tells of each call into a C library
  where in the program it is (`IronBlockSite`), and so does the library at a
  file operation and a name lookup (`IRON_MAY_BLOCK`). When the monitor finds a
  carrier asleep in such a call while tasks wait, it writes that down for the
  place; from then on the place gives the ready tasks of its carrier to
  another one at once instead of after the monitor's next look, and a carrier
  is started when all are taken. A place whose calls turn out short loses the
  mark again. `IRON_TASKS_STATS=1` counts the calls handed over.
- **Stacks.** 8 MB of address space, of which the touched pages are memory,
  and a guard below. A stock Linux allows about 32,000 at a time
  (`vm.max_map_count`). A task that uses its stack up stops the program with
  `SIGSEGV`, as a thread does, after a line that names the task.

## State of a task

A task goes on on another OS thread after a wait, so nothing of it may be in a
C `_Thread_local`. What the runtime keeps for a task is in `IronTaskLocals`
(`iron_task_locals.h`), at the top of the task's stack. New state in the
runtime or the standard library:

- it belongs to the task (an error to be asked for, a pin, a guard): a field
  there, or `iron_task_slot` when few tasks use it, and the thread-local under
  `#else`;
- it is a cache that any task on this OS thread may use, and no wait lies
  between its uses: a thread-local is right.

The address of a thread-local must not be kept over anything that may wait.
The C compiler may do that on its own inside one function, so a function that
reads one must not be inlined into one that waits.

A C function that calls back into the program may hold a lock of its OS
thread. Generated code marks each call of an `extern func`, and a wait below
one keeps the OS thread.

## Tests and tools

`tests/integration/virtual_tasks.py` runs its programs in both modes, under
schedules, the sanitizers and valgrind. Any other test that calls `ironc` runs
in this mode with `IRON_TASKS=virtual` in its environment.

- `IRON_SCHEDULE` (schedules.md) works: the carriers are the threads that the
  seed switches, and it also chooses which ready task goes on and lets a task
  give way at a lock.
- The thread sanitizer knows each task as a thread. It does not see the
  scheduler, whose own locks would put every two tasks in an order and hide
  their races. Races inside OpenSSL are not reported: it keeps state for each
  OS thread, which tasks share in turn.
- valgrind and the address sanitizer know the stacks.
- A debugger lists the tasks that run as threads. For all of them, in a
  stopped program: `call (void)iron_tasks_dump()` in gdb. It prints each task
  with what it does, and for one that is not running the registers it goes on
  with. `set $sp=`, `set $rbp=` and `set $pc=` with these three, then `bt`,
  shows where it waits; put the old values back before the program goes on.
