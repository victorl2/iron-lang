# Projects

<!-- doctest-flags: --borrow-check=on -->

How a program of more than one file is laid out, built and run, and how code of others gets in. There is no package manager.

## Commands

| Command | Does |
|---|---|
| `iron init name` | makes a package in the directory `name`; `--lib` for a library |
| `iron check` | reports errors, builds nothing: the fastest loop |
| `iron run` | builds and runs; arguments after `--`: `iron run -- --port 80` |
| `iron build` | builds `target/<name>`; `--release` optimizes |
| `iron test` | runs the tests; `iron test word` those with `word` in the name |
| `iron fmt file.iron` | indents a file |

Inside a package `check`, `build` and `run` take no file. With a file (`iron run hello.iron`) they work on that file alone.

## Layout

```text
my_app/
    iron.toml
    src/
        main.iron        // func main(); src/lib.iron in a library
        orders.iron
    tests/
        orders_test.iron
    vendor/              // code of others, committed
    target/              // output, not committed
```

```toml
[package]
name = "my_app"
version = "0.1.0"
type = "bin"                  # or "lib"
warnings_as_errors = "on"     # optional; "off" by default
```

There is no `[dependencies]` table.

## Files share one namespace

- Every file under `src/` and `vendor/` is one program. There are no modules and no paths: `pub func parse()` in `src/orders.iron` is called as `parse()` everywhere.
- Without `pub` a name is private to its file (`E0320` from another). `pub` goes on functions, objects, enums, interfaces, and on each field, method and `init` that others use.
- Two files cannot declare the same name (`E0201`), private names included. Give helpers names of their own.
- `import` is for the standard library: `import io`, then `IO.read_file(path)`. An alias (`import x as y`) does not exist.

A type that other files use:

```iron
pub object Order {
    pub val symbol: String
    pub var quantity: Int

    pub init(symbol: String, quantity: Int) {
        self.symbol = symbol
        self.quantity = quantity
    }

    pub readonly func describe() -> String {
        return "{self.quantity} x {self.symbol}"
    }
}

func main() {
    println(Order("IRN", 3).describe())
}
```

```output
3 x IRN
```

## Values of the whole program

A `val` or `var` outside a function is a global. Prefer `val`. A `var` global is not narrowed by a null check, and a task may not use one freely.

```iron
val RETRIES = 3
val TABLE_BYTES = comptime (64 * 1024)

func main() {
    println("{RETRIES} {TABLE_BYTES}")
}
```

```output
3 65536
```

## The world outside

```iron
import io
import os

func main(args: [String]) {
    val who = OS.env_or("IRON_CARD_NAME", "nobody")
    IO.write_stderr("{args.len()} arguments, for {who}\n").expect("stderr is open")
    if args.len() > 5 { OS.exit(2) }
    println("done")
}
```

```output
done
```

- `args` holds what follows the program's name. `OS.env(name)` is a `String?`.
- `OS.exit(code)` ends at once; `defer` blocks do not run.
- `IO.read_line()` is a `String?` without the line break: `null` at the end of the input.

## Code of others

Copy its source into `vendor/<library>/` and commit it. A library with an `iron.toml` gives its `src/`; any other directory gives all its `.iron` files. The network is not used.

## The three most common mistakes

A package file imported by path: remove the line, the names are already there.

<!-- doctest-expect-error: E0209 -->
```iron
import orders

func main() { println("x") }
```

A module called by its lowercase name: import `math`, call `Math`.

<!-- doctest-expect-error: E0200 -->
```iron
import math

func main() { println("{math.sqrt(2.0)}") }
```

The same name twice: rename one.

<!-- doctest-expect-error: E0201 -->
```iron
func parse(s: String) -> Int { return s.len() }
func parse(n: Int) -> Int { return n }

func main() { println("{parse("a")}") }
```

## More

[Testing](testing.md), [ffi](ffi.md) for C libraries. The [project guide](../guide.md) has every command, the debugger and cross compilation; section 10 of the [manual](../language_definition.md) every flag and key of `iron.toml`.
