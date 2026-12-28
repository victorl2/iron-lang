# Concurrency

<!-- doctest-flags: --borrow-check=on -->

Running work at the same time: tasks, channels, locks, atomics and parallel loops, and what the compiler refuses to share. There is no `async`; a task is a thread.

## Tasks

- `val t = spawn("name") { ... return x }` starts a task; `await t` waits and gives the value. The type is `Task[Int]`, or `Task[Void]` when nothing is returned.
- `spawn` stands only as the start of a binding or as a statement of its own. The name is required.
- A handle is awaited once. To keep handles in a list, move them: `tasks.push(t.take())`.
- A task does not use `try` in its own body: it returns the `Result`, and the function that waits writes `try await t`.
- A program that ends stops the tasks still running: await what must finish.

```iron
func load(id: Int) -> Result[Int, String] {
    if id > 5 { return Result.Err("no page {id}") }
    return Result.Ok(id * 10)
}

func both(a: Int, b: Int) -> Result[Int, String] {
    val first = spawn("first") { return load(a) }
    val second = spawn("second") { return load(b) }
    val x = try await first
    val y = try await second
    return Result.Ok(x + y)
}

func main() {
    println("{both(1, 2).value_or(0)}")
    match both(1, 9) {
        Result.Ok(n) -> println("{n}")
        Result.Err(e) -> println(e)
    }
}
```

```output
30
no page 9
```

## What a task may use

- Numbers, strings and plain objects: a `val` of the function around it is copied in.
- A list, a map or a `nocopy` value: only when the task is awaited later in the same block, on every path. It is lent, not copied.
- A `Mutex`, `Channel`, `RWLock` or atomic: always. Make it a `val` and name it in the task.
- A `var`: only when the code that started the task does not touch it before the `await`. Return a value instead.
- A `shared` object that somebody writes: not directly (`E0379`). Put the value in a `Mutex`.

## Channels

- `Channel[Int](8)` holds up to 8 values. `send` waits while it is full, `recv` while it is empty.
- <!-- unreleased -->`ch.close()` says that no more values come. `ch.next()` gives a `T?`: `null` once the channel is closed and empty. Close when nobody sends any more: `send` on a closed channel stops the program, and so does `recv` when nothing is left. There is no `select` and no receive that does not wait.<!-- /unreleased --><!-- released: There is no `close`, no `select` and no receive that does not wait. Tell each reader to stop with a value that means "end". -->
<!-- unreleased -->
- To stop a reader from outside, start it in a `TaskGroup` and let it use `recv_or_stop()`: [cancellation](cancellation.md).
<!-- /unreleased -->
- `recv` moves the value out. Send a list with `ch.send(xs.copy())` or `ch.send(xs.take())`.

A worker pool:

```iron
enum Job {
    Square(Int),
    Stop,
}

func work(jobs: Channel[Job], results: Channel[Int]) {
    while true {
        match jobs.recv() {
            Job.Square(n) -> results.send(n * n)
            Job.Stop -> return
        }
    }
}

func main() {
    val jobs = Channel[Job](4)
    val results = Channel[Int](10)
    var workers: [Task[Void]] = []
    for i in range(3) {
        val w = spawn("worker") { work(jobs, results) }
        workers.push(w.take())
    }
    for n in range(10) { jobs.send(Job.Square(n)) }
    for i in range(3) { jobs.send(Job.Stop) }
    while workers.len() > 0 { await workers.pop() }
    var total = 0
    for i in range(10) { total += results.recv() }
    println("{total}")
}
```

```output
285
```

`results` holds all ten values here. With fewer places the workers would wait for a reader that is itself waiting for them: read the results before you await the workers, or make room for all.

<!-- unreleased -->
The same without a value that means "end": the jobs are closed when all are sent, and the results when the workers are done.

```iron
func work(jobs: Channel[Int], results: Channel[Int]) {
    while true {
        val n = jobs.next()
        if n == null { return }
        results.send(n * n)
    }
}

func main() {
    val jobs = Channel[Int](4)
    val results = Channel[Int](10)
    var workers: [Task[Void]] = []
    for i in range(3) {
        val w = spawn("worker") { work(jobs, results) }
        workers.push(w.take())
    }
    for n in range(10) { jobs.send(n) }
    jobs.close()
    while workers.len() > 0 { await workers.pop() }
    results.close()
    var total = 0
    while true {
        val r = results.next()
        if r == null { break }
        total += r
    }
    println("{total}")
}
```

```output
285
```
<!-- /unreleased -->

## Locks and atomics

- `Mutex(value)` holds the value. `val g = m.lock()` takes the lock until the block ends; `g.get()` gives a copy, `g.set(v)` stores it back (a list or a map with `g.set(v.take())`). There is no `unlock`: end the block.
- Taking the same lock twice in one block is `E0387`; through a function it stops the program.
- `RWLock(value)` has `read()` and `write()`.
- `import atomic`: `AtomicInt.new(0)` with `add`, `get`, `set`, `compare_and_set`; `AtomicBool`.

```iron
object Stats {
    var count: Int
    var total: Int
    init() {
        self.count = 0
        self.total = 0
    }
}

func record(stats: Mutex[Stats], n: Int) {
    val g = stats.lock()
    var s = g.get()
    s.count += 1
    s.total += n
    g.set(s)
}

func main() {
    val stats = Mutex(Stats())
    val t = spawn("even") {
        for i in range(50) { record(stats, i * 2) }
    }
    for i in range(50) { record(stats, 1) }
    await t
    val end = stats.lock().get()
    println("{end.count} {end.total}")
}
```

```output
100 2500
```

## A parallel loop

- `for i in range(n) parallel { ... }` runs the iterations on several threads and waits for all.
- An iteration may write its own element, `out[i] = ...`. It may not write another binding (`E0208`): use a `Mutex` or an atomic.

```iron
import atomic

func main() {
    var squares = fill(100, 0)
    val even = AtomicInt.new(0)
    for i in range(100) parallel {
        squares[i] = i * i
        if i % 2 == 0 { even.add(1) }
    }
    println("{squares.sum()} {even.get()}")
}
```

```output
328350 50
```

## Functions that run in a task

A function value kept in a field or sent to a task has the type `threadsafe func() -> Int`: it captures only values that are safe to share, which is checked where it is made (`E0840`). `threadsafe interface` and `[T: ThreadSafe]` say the same of other types.

## The three most common mistakes

Writing a variable that the starter uses too: return the value from the task, or use a `Mutex`.

<!-- doctest-expect-error: E0379 -->
```iron
func main() {
    var n = 0
    val t = spawn("add") { n += 1 }
    n += 1
    await t
    println("{n}")
}
```

A list in a task that is not awaited: await it in the same block, or start from `val copy = shared xs.copy()`.

<!-- doctest-expect-error: E0328 -->
```iron
func main() {
    val xs = [1, 2, 3]
    val t = spawn("sum") { println("{xs.sum()}") }
}
```

`spawn` inside an expression: bind it, then push the handle.

<!-- doctest-expect-error: E0102 -->
```iron
func main() {
    var tasks: [Task[Int]] = []
    tasks.push(spawn("one") { return 1 })
    println("{tasks.len()}")
}
```

## More

In the [manual](../language_definition.md): 7.1 to 7.4, 7.5 for the order of writes between threads, 6.9.8 for every rule of sharing. `import net` and `import http` are in the [networking guide](../networking.md).
