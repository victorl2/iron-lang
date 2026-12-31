# Working on this project

This project is written in Iron. Iron is younger than most of what has been
written about programming, so look things up here instead of guessing: the
documentation of the installed version is on this machine.

- `iron guide` prints the topics. Read `iron guide language` and
  `iron guide traps` before writing Iron, then the topic of the task.
- `iron guide std` lists the standard library, `iron guide std io` prints the
  declarations of one module, `iron guide manual` the contents of the reference
  manual and `iron guide manual 6.7` a section of it.
- `iron explain E0202` prints what an error means and how to fix it. Every error
  names its code.
- `iron guide --path` prints the directory of these files, for searching.

## What Iron is

- Statically typed, compiled to a native program through C. No garbage
  collector, no exceptions, no inheritance, no operator overloading, no macros.
- `val` does not change, `var` does. Types are inferred or written `name: Type`.
- A value belongs to one place. A list, a map or a value of an interface type is
  copied only by `.copy()`, moved by `.take()`, and lent to the functions it is
  passed to.
- `T?` is a value or `null`. `Result[T, E]` is what a call that can fail returns.
- Objects have fields, `init` and methods; interfaces are declared with `impl`.
- `spawn` starts a task and `await` waits for it. Share with `Mutex`,
  `AtomicInt` and `Channel`.
- A project is `iron.toml`, `src/main.iron` (or `src/lib.iron`), tests in
  `tests/`. All files share one namespace.
- There is no package manager: third-party code is copied into `vendor/`.

## Commands

```sh
iron check        # errors, without building: run it after every change
iron run          # build and run
iron test         # run the test blocks
iron build        # the program is in target/
iron fmt          # format the sources
```

## Write this, not that

Each line of this program has, after `not:`, what someone who knows Rust, Go or C
writes first. None of those compile.

```iron
object Account {
    var cash: Int
    init(cash: Int) { self.cash = cash }
    func pay(n: Int) { self.cash -= n }        // not: void pay(int n) { cash -= n; }
}

func half(text: String) -> Result[Int, ParseError] {
    val n = try text.to_int()                  // not: val n = text.to_int()?
    return Result.Ok(n / 2)
}

func main() {
    var total = 1                              // not: let mut total = 1;
    total += 1                                 // not: total++
    if total > 0 and total < 9 {               // not: if total > 0 && total < 9 {
        println("total {total}")               // not: println("total", total)
    }
    val share = Float(total) * 0.5             // not: val share = total * 0.5
    val first = [3, 1, 2]
    var list = first.copy()                    // not: var list = first
    list.push(4)
    for i in range(list.len()) {               // not: for (int i = 0; i < 4; i++) {
        total += list[i]
    }
    match half("20") {
        Result.Ok(n) -> println("half {n}")    // not: Result.Ok(n) => println("half {n}"),
        Result.Err(e) -> println("not a number: {e}")
    }
    var account = Account(100)
    account.pay(total)
    println("{share} {account.cash}")
}
```

```output
total 2
half 10
1 88
```

- A method is written inside its `object` and says `self.` for a field.
- `println` takes one `String`; put values in it with `{}`. A `{` that is meant
  as text is `\{`.
- Numbers are never converted for you: `Float(n)`, `Int(x)`.
- `try` hands an `Err` to the caller, so the function around it returns a
  `Result` with the same error type. `main` uses `match`.
- An object with a `var` field needs an `init`.
