# Cancellation

<!-- doctest-flags: --borrow-check=on -->

<!-- unreleased -->
Asking a task to stop, giving it a time limit, and taking the first answer of several. A request is never a stop in the middle: the task sees it, finishes what it must and returns, and whoever asks waits for it.

## A group of tasks

- `val g = TaskGroup()`, then `val t = spawn("name", g) { ... }` starts a task in the group. The end of the block of `g` waits for every task of the group, also those without a handle.
- `g.cancel()` asks all of them to stop. It does not wait and cannot be taken back: a task started later in `g` starts asked.
- Asking a task also asks the groups it opened. A plain `spawn` inside it is not asked.
- `Tasks.cancelled()` says whether the task that runs was asked. A loop that computes looks at it.

```iron
func search(limit: Int) -> Int {
    var tried = 0
    while tried < limit and not Tasks.cancelled() { tried += 1 }
    return tried
}

func main() {
    val limit = 4000000000000000000
    val g = TaskGroup()
    val t = spawn("search", g) { return search(limit) }
    g.cancel()
    val tried = await t
    println("{tried < limit}")
}
```

```output
true
```

## A time limit, all, race

- `g.await_within(ms, t)` asks `t` to stop after `ms`, waits for it and gives its own answer. A task that was done after all gives its result, however late.
- `g.all(tasks)` gives every answer in the order given. The first `Result.Err` asks the others to stop.
- `g.race(tasks)` gives every answer too, the first task to finish at index 0. The others are asked to stop. Look at their answers: a second order may have been filled.
- The three take the handles, so give them `t`, or a list of `t.take()`, and do not `await` those again.

```iron
import time

func quote(ms: Int, price: Int) -> Int {
    Time.sleep(ms)
    if Tasks.cancelled() { return 0 }
    return price
}

func main() {
    val g = TaskGroup()
    val late = spawn("late", g) { return quote(60000, 5) }
    println("{g.await_within(20, late)}")

    val near = spawn("near", g) { return quote(1, 101) }
    val far = spawn("far", g) { return quote(60000, 102) }
    val prices = g.race([far.take(), near.take()])
    println("{prices[0]} {prices[1]}")
}
```

```output
0
101 0
```

## What a wait does when the task is asked

- `Time.sleep` returns early.
- `ch.recv_or_stop()` gives a `T?`: `null` once the task was asked, and at the end of a closed channel. Items stay in the channel.
- `ch.send_or_stop(v)` gives `false` where it would have to wait for room; `v` is dropped.
- Calls of `net`, `http`, `websocket` and `mysql` give the case `Cancelled` of their error. It says what is known: bytes written, phase of the request, whether the statement can have arrived. Look at it before you repeat an order.
- `recv`, `next`, `send`, `lock` and `await` go on waiting.

```iron
func serve(orders: Channel[Int]) -> Int {
    var placed = 0
    while true {
        val order = orders.recv_or_stop()
        if order == null { break }
        placed += order
    }
    return placed
}

func main() {
    val orders = Channel[Int](1)
    val g = TaskGroup()
    val server = spawn("server", g) { return serve(orders) }
    orders.send(3)
    orders.send(4)
    orders.send(5)          -- there was room, so 3 was taken
    g.cancel()
    val placed = await server
    println("{placed >= 3}")
}
```

```output
true
```

## The three most common mistakes

`recv()` in a task that has to stop: it waits for an item that never comes, and the end of the group waits with it. Use `recv_or_stop()`.

A `match` on a network error without its case `Cancelled`: add the arm, or an `else`.

<!-- doctest-expect-error: E0224 -->
```iron
import mysql

func main() {
    val e = MysqlError.Cancelled(true)
    match e {
        MysqlError.Network(what, unsent) -> println(what)
    }
}
```

Awaiting a task that was given to `await_within`: its answer is what the call gave.

<!-- doctest-expect-error: E0325 -->
```iron
func main() {
    val g = TaskGroup()
    val t = spawn("one", g) { return 1 }
    println("{g.await_within(100, t)}")
    println("{await t}")
}
```

## More

In the [manual](../language_definition.md): 7.6 for groups and every wait. The errors of the network are in the [networking guide](../networking.md), those of a database in the [MySQL guide](../mysql.md). Tasks, channels and locks: [concurrency](concurrency.md).
<!-- /unreleased -->
