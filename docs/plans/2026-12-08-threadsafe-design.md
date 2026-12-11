# Thread safety inferred, `threadsafe` as an optional assertion

Date: 2026-12-08. Status: built. Uses the names of the
[`shared` / `weak` proposal](2026-12-08-shared-weak-design.md).

## The gap

With borrow checking on, a task (the body of a `spawn` or of a parallel
`for`) may only take values that are safe to use from another thread
(`E0379`, manual section 6.9.8). The checker decides that from the value's
type, and for three kinds of value the type says nothing
(`src/analyzer/borrow_threads.c`, and the gaps table of
[BORROW-CHECK.md](../dev/BORROW-CHECK.md)):

- a **function value**: what it captures is not part of `func() -> Int`;
- an **interface value**: which object is inside is decided at run time;
- a **generic value** `T`: the type is a parameter.

Today all three are counted as safe. This is a data race the checker
accepts:

```iron
func start(work: func() -> Int) -> Int {
    val t = spawn("w") { return work() }
    return await t
}

func main() {
    var n = 0
    val r = start(func() -> Int { n += 1; return n })
    n += 1                     // the task may be writing `n` now
    println("{r} {n}")
}
```

## The decision

1. **The compiler infers thread safety everywhere.** No program has to
   write anything for the check to happen.
2. **`threadsafe` may be written** where the programmer wants the promise
   stated and enforced. It is an assertion, never a requirement: the
   compiler checks it and reports an error when it does not hold.
3. **A written `threadsafe` is always checked**, with or without borrow
   checking. Every form of it is decided from types and from the capture
   list of a closure, both of which the type checker has, so it needs no
   flow analysis. A program that never writes `threadsafe` sees no change.
4. **Inference is part of borrow checking.** The facts of the next sections
   and the checks they lead to run only with `--borrow-check`, like the
   rest of section 6.9.

`unique shared` and a user-written `Sendable` interface were considered and
dropped; see "Not done".

## What is thread-safe

A type is thread-safe when a task that takes a value of it cannot make two
threads touch the same memory without order. The rules are the ones
section 6.9.8 applies today, gathered under one name:

| Type | Thread-safe when |
|---|---|
| numbers, `Bool`, `String`, enums without payloads | always |
| `Mutex`, `RWLock`, `Channel`, `Arena`, `Pool`, the atomic types | always: they order access themselves |
| an object, a list, map or set, an optional, a tuple, an enum with payloads | every field or element is thread-safe (the task gets its own copy) |
| `shared T`, `weak T` | `T` cannot be written (every field a `val`, all the way down, no list, map or set), or the handle sits directly inside a `Mutex` or `RWLock` |
| a checked pointer `*T`, a view | never: it points into storage another thread owns |
| a `heap` value | never |
| a closure | every value it captures is thread-safe, and it captures no `var` |

The timing rules of section 6.9.8 stay as they are where the checker can
see the task: a read-only pointer to a task that is surely awaited, a
`shared` handle the starting code does not use while the task runs. They
apply to a value taken directly by a `spawn` in the same function. A value
that only *may* reach a task somewhere else (the facts below) is judged by
the table alone, since the timing of that task is not known where the value
is made.

## Inference: "reaches a task"

The checker already writes a summary for every function, saying what it
does with its arguments (`escapes(cb)` and the others in
[BORROW-STDLIB-STUBS.md](../dev/BORROW-STDLIB-STUBS.md)). Three new facts
carry the question from the `spawn` back to the place where the value is
made, where its type or its captures are known:

| Fact | Recorded when | Checked at |
|---|---|---|
| **argument `a` reaches a task** (summary item `task(a)`) | the function's body gives `a` to a `spawn`, a parallel `for` or a channel, or passes it to a callee whose summary says `task` for that argument | every call: the argument, its closure's captures or its concrete type must be thread-safe |
| **type parameter `T` reaches a task** (summary item `task(T)`) | a value of type `T` reaches a task in the body, as above | every call, with the type `T` stands for there |
| **field `O.f` reaches a task** (a fact about the field) | a function gives the value of `o.f` to a task | every store into `O.f`, when the field is declared `threadsafe` (see below) |
| **interface `I` reaches a task** (a fact about the interface) | a function gives a value of type `I` to a task | every place where an object becomes an `I`, when the interface is declared `threadsafe` |

Facts follow calls through any number of functions, as summaries already
do, and are written into a package's stub, so they hold across packages.
A C function that starts threads has no body to infer from: its stub says
`task(a)` by hand, as `escapes(cb)` is written today.

The example above is then reported at the call in `main`: `start`'s summary
says `task(work)`, and the closure passed there captures the `var n`.

### Fields and interfaces are silent unless declared

A field or an interface is one fact for every object of the type. If one
function gives `worker.job` to a task, the strict reading would require
every store into `Worker.job` to be thread-safe, including stores into a
`Worker` that is never near a task. That would reject correct programs,
which the borrow checker never does. So for fields and interfaces the
inferred fact is reported only by `--report-borrow` as a note, and the
check is made only where the programmer has declared `threadsafe`. Where it
is not declared, the gap stays and is listed as such.

Function arguments and type parameters have no such problem: the fact is
per call, and the call shows exactly the value that is passed.

## Writing `threadsafe`

`threadsafe` is a modifier, placed like `nocopy`. Everywhere it means "the
compiler must prove this is thread-safe, and report an error where it
cannot". Like `nocopy`, it is checked on every build, by the type checker;
borrow checking is not needed.

| Written on | Means | Checked at |
|---|---|---|
| an object: `threadsafe object Cache { ... }` | every `Cache` is thread-safe | the declaration: every field |
| an interface: `threadsafe interface Job { ... }` | every object that implements `Job` is thread-safe | each `object X impl Job` |
| a function type: `threadsafe func() -> Int` | a function value of this type only captures thread-safe values | where a closure or a named function becomes a value of the type |
| a field: `var job: threadsafe func() -> Void` | every store into the field must be thread-safe | every store |
| a type parameter: `[T: ThreadSafe]` | every type given for `T` is thread-safe | every call or construction |

`ThreadSafe` is written as an interface name only in a type parameter's
constraint, where Iron writes constraints (`[T: Hashable]`); it is built
in, and no object writes `impl ThreadSafe`. Everywhere else the word is
the modifier.

A written `threadsafe` does three things inference cannot:

- it **turns on the strict check** for a field or an interface (see above);
- it **pins a promise in a public API**: a library that says
  `func start(work: threadsafe func() -> Int)` keeps that contract even if
  a later version of its body stops spawning `work`, and its callers are
  checked against the declaration, not against the body;
- it **reports at the declaration** instead of at a distance: a
  `threadsafe object` with a `*Node` field is reported on that field, not
  in some caller that happens to send it.

When a `threadsafe` is written and inference also records a fact, both are
checked. A declaration is never trusted in place of the check: a
`threadsafe interface` whose implementor holds a writable `shared` object
is an error at the `impl`, whatever any task does.

```iron
threadsafe interface Job {
    func run() -> Int
}

object Count impl Job {          // fine: an Int field
    val n: Int
    func run() -> Int { return self.n }
}

object Stats {
    var hits: Int
}

object Tally impl Job {          // E0840 at the impl: `stats` can be written
    val stats: shared Stats      //   by two threads; `Mutex(shared Stats)` is fine
    func run() -> Int { return self.stats.hits }
}
```

## Diagnostics

- **A new error code** in the type checker's range, next to `E0286`, for a
  written `threadsafe` that does not hold. It is reported on every build.
  `E0379` stays the borrow checker's code (section 6.9) and is not used
  outside it.
- **`E0379`** gains the form for an inferred fact, reported only with
  borrow checking: "`work` is given to a task by `start` (line N); this
  closure captures the `var` `n`".

Message forms of the new code:

- at a declaration: "`Tally` implements `threadsafe interface Job`, but its
  field `stats` is a `shared Stats`, which has the `var` field `hits`";
- at a store: "the field `Worker.job` is `threadsafe`, but this closure
  captures the pointer `p`".

Each names the first part of the type that is not thread-safe, as
`not_sendable` in `borrow_threads.c` does today.

## What changes

- **Parser and type checker:** the `threadsafe` modifier on objects,
  interfaces, function types and fields; `ThreadSafe` as a built-in
  constraint name; the check of every written form, with the new error
  code. The type checker gains the definition of thread-safe (the table
  above), moved out of `not_sendable` in `borrow_threads.c` so both use
  one function.
- **Borrow checker:**
  - the summary items `task(a)` and `task(T)`, inferred like `escapes(a)`
    and written into stubs (the stub format gains the item);
  - the field and interface facts;
  - the checks at calls and stores that inference leads to;
  - `not_sendable` replaced by the type checker's definition.
- **Standard library:** no Iron function in the standard library starts a
  task today, so no Iron signature has to change. Foreign stubs that start
  threads with a callback (raylib's audio callbacks, for example) get
  `task(cb)` where they now say `escapes(cb)` and the callback runs on
  another thread.
- **Manual:** section 6.9.8 gains "thread-safe" as the defined term and the
  inference; a new subsection describes the `threadsafe` modifier.
- **The gaps table:** the row "Closures, interface values and generic
  values counted as safe to share" becomes closed for arguments and type
  parameters, and narrowed to undeclared fields and interfaces.

## Not done

- **A required annotation.** Making every callback parameter say
  `threadsafe` would check nothing inference does not, and would break
  every program that passes a callback to a task.
- **A user-written `Sendable` or `ThreadSafe` interface that objects
  `impl`.** Whether a type is thread-safe follows from its fields, so
  letting a program claim it would only be one more thing to check.
- **`unique shared`.** A counted handle exists to be shared; a handle that is
  guaranteed to be the only one is a different thing, and Iron does not
  need it for this.

## Open points

- **Undeclared fields and interfaces** stay unchecked. If the notes from
  `--report-borrow` show programs that need it, a later change could check
  them where the object holding the field is itself given to a task.
- Written assertions use `E0840` in the type checker’s memory-model range.
