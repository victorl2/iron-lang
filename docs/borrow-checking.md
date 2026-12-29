# Borrow checking

Iron checks memory mistakes while the program runs: a pointer used after
its storage is gone panics, and so does a list changed while it is
iterated. The borrow checker finds many of the same mistakes when the
program is compiled. <!-- unreleased -->It is on by default,<!-- /unreleased --><!-- released: It is optional, --> it adds no syntax, and it changes
nothing about how a program runs.

This guide shows how to <!-- unreleased -->work with it<!-- /unreleased --><!-- released: adopt it -->. The rules themselves are in
[section 6.9 of the reference manual](language_definition.md#69-borrow-checking).
Every example below is compiled by `scripts/test_doc_examples.sh`.

<!-- unreleased -->
## When it refuses your program

The checker is on by default. A program that built before may now stop with
one of the errors `E0374` to `E0380`. Read the error first: it names two
places and usually the fix ([below](#read-the-diagnostic)), and often
the program has a mistake that would have stopped it at run time.

To build the program as it is, turn the checker off in one line:

```text
$ iron build --borrow-check=off
```

or for the whole package, under `[package]` in `iron.toml`:

```toml
borrow_check = "off"
```

For one function the checker is wrong about, or one that calls C, write
`//iron:noborrow: <reason>` above it. A correct program that is refused is
a bug of the checker: please report it.

A build without the checker keeps every run-time check, so a mistake with
memory stops the program with a message instead of a compile error. Two
threads that change the same data without a lock are not seen at run time.
<!-- /unreleased -->

## Turn it on for one function

<!-- unreleased -->In a package that has the checker off, write<!-- /unreleased --><!-- released: Write --> `//iron:borrow` above a function. A borrow-check failure in that
function is now a compile error; the rest of the program is unaffected.

<!-- doctest-expect-error: E0375 -->
```iron
object Buffer {
    val id: Int
}

//iron:borrow
func main() {
    val buf = heap Buffer(99)
    free buf
    println("{buf.id}")
}
```

## Read the diagnostic

```text
error[E0375]: `buf` is used after it was freed
  --> main.iron:9:15
      |
    8 |     free buf
      |     - freed here
    9 |     println("{buf.id}")
      |               ^
      |
      = help: assign it a new value before this use, or free it after the last use
```

A borrow-check error has two places: where the mistake shows (the use) and
where its cause is (the `free`). In an editor the second place is a link
on the diagnostic. When the cause is in another function, the message
names that function and the line that matters:
`` `Slot.set` keeps `x` in `self`, slot.iron:11 ``.

A message that says *may* (`may have been freed`) means the mistake
happens on some paths through the function and not on others.

## Fix the three most common reports

**A value used after `free` (`E0375`).** Move the `free` after the last
use, or let `defer` do it:

```iron
object Buffer {
    val id: Int
}

//iron:borrow
func main() {
    val buf = heap Buffer(99)
    defer free buf
    println("{buf.id}")
}
```

```output
99
```

**A pointer that outlives what it points to (`E0376`).** A pointer to a
local of an inner block is dead when the block ends:

<!-- doctest-expect-error: E0376 -->
```iron
object Item {
    val value: Int
}

//iron:borrow
func main() {
    var pointer: ?*Item = null
    {
        val inner = Item(5)
        pointer = inner
    }
    if pointer != null {
        println("{pointer.value}")
    }
}
```

Declare what is pointed to in the scope the pointer lives in, or keep the
value itself instead of a pointer to it:

```iron
object Item {
    val value: Int
}

//iron:borrow
func main() {
    val item = Item(5)
    var pointer: ?*Item = null
    pointer = item
    if pointer != null {
        println("{pointer.value}")
    }
}
```

```output
5
```

**A pointer into the value of an interface variable (`E0376`).** A method
called on a variable of interface type runs on the value the variable
holds, and a pointer it returns from `self` points into that value. The
pointer is good while the variable keeps the value: after the variable,
the field or the element is assigned (directly, by a function it is given
to, or with the object or the array it is a part of), the pointer is dead:

<!-- doctest-expect-error: E0376 -->
```iron
interface Shape {
    func side() -> *Side
}
object Side {
    val length: Int
}
object Square impl Shape {
    val own: Side
    func side() -> *Side { return self.own }
}
object Plate impl Shape {
    val weight: Int
    val edge: Side
    func side() -> *Side { return self.edge }
}

//iron:borrow
func main() {
    var shape: Shape = Square(Side(4))
    val side = shape.side()
    shape = Plate(9, Side(7))
    println("{side.length}")
}
```

Make the pointer again after the change, or keep a copy of what it points
to:

```iron
interface Shape {
    func side() -> *Side
}
object Side {
    val length: Int
}
object Square impl Shape {
    val own: Side
    func side() -> *Side { return self.own }
}
object Plate impl Shape {
    val weight: Int
    val edge: Side
    func side() -> *Side { return self.edge }
}

//iron:borrow
func main() {
    var shape: Shape = Square(Side(4))
    val before = shape.side().length
    shape = Plate(9, Side(7))
    val side = shape.side()
    println("{before} {side.length}")
}
```

```output
4 7
```

**A list changed while it is iterated (`E0377`).** Iterate a copy, or use
an index loop:

```iron
object Bag {
    var xs: [Int]
    init() {
        self.xs = [1, 2, 3]
    }
    //iron:borrow
    func dup() {
        for x in self.xs.copy() {
            self.xs.push(x)
        }
    }
    //iron:borrow
    func grow() {
        var i = 0
        while i < 3 {
            self.xs.push(self.xs[i])
            i += 1
        }
    }
}

func main() {
    var b = Bag()
    b.dup()
    b.grow()
    println("{b.xs.len()}")
}
```

```output
9
```

**An element replaced in the loop that reads it (`E0377`).** The variable
of a `for` loop is the element as it sits in the list, so the loop does not
replace an element that owns memory (a string, a list, an object that
holds one), a part of one, or change a list stored in one. Written in the
body of the loop this is an error on every build; made by a function the
body calls, it is one with the checker. A change the checker cannot read
from a body (a method called through an interface, a function kept in a
field) is an error with the checker when the loop variable is read after
the call or lent to it. Loop over indices and read the
element where it is:

```iron
object Order {
    var note: String
    init(note: String) {
        self.note = note
    }
}

//iron:borrow
func main() {
    var orders = [Order("new"), Order("new")]
    for i in range(orders.len()) {
        orders[i].note = "filled {i}"
        println(orders[i].note)
    }
}
```

```output
filled 0
filled 1
```

**An argument changed by a later argument of the same call (`E0377`).** An
argument that names a variable, a field or an element is read where it is,
and the call uses it after every argument has been evaluated. Evaluate the
argument that makes the change first:

```iron
func width(k: String, n: Int) -> Int {
    return k.len() + n
}

func drain(var xs: [String]) -> Int {
    xs = []
    return 0
}

//iron:borrow
func main() {
    var xs = ["first", "second"]
    val n = drain(xs)
    xs.push("third")
    println("{width(xs[0], n)}")
}
```

```output
5
```

`width(xs[0], drain(xs))` is rejected: `drain` would free the string
`width` was given. The same holds for the two sides of an operator, the
parts of a string interpolation and a receiver against its arguments
(manual section 6.9.7).

<!-- unreleased -->
One case of this rule is an error in every build, with or without the
checker: a String, an array of fixed size or a bounded vector given to a
function that returns a view (or assigns one to a `var` view parameter).
The view is of the caller's argument (manual section 2.3.1), so the
argument cannot be changed while the call runs, by a later argument, by
the function or by a function it runs. Copy the argument into a `val`
first when the call has to change the place it was read from. A function
value may run any function, so a global given to one that returns a view
of it is this error too, whatever the function does.
<!-- /unreleased -->

**A match arm that replaces its subject (`E0377`).** An arm that binds a
payload holding a list, an interface value or a `nocopy` object reads it
inside the subject, without a copy. Replace the subject after the last use
of the payload, or copy what is needed first:

```iron
enum State {
    Idle,
    Running(String, [Int]),
}

object Runner {
    var state: State
    var total: Int

    init() {
        self.state = State.Running("job", [1, 2, 3])
        self.total = 0
    }

    func finish() {
        match self.state {
            State.Running(name, steps) -> {
                self.total = steps.sum()
                self.state = State.Idle
            }
            State.Idle -> println("idle")
        }
    }
}

func main() {
    var r = Runner()
    r.finish()
    println("{r.total}")
}
```

```output
6
```

With the two statements of the arm the other way round, `steps` would be
read after the assignment freed it. When the subject is a variable or a
field, this is an error on every build, with the checker on or off. When
it is an element of a list (`match jobs[i]`), the list cannot lose
elements, be replaced or grow past its capacity while such an arm runs:
with the checker that is `E0377`, without it the program stops with a
panic (manual section 6.9.7).

## Vouch for a function that needs raw memory

A checked function may not call C directly or touch `*unchecked T`,
`*unchecked Void` or `Box.unwrap()` (`E0374`): the checker cannot follow that
memory. Put such code in a small function marked `//iron:noborrow`. You
answer for what happens inside it; checked code calls it like any other
function.

```iron
extern func getpid() -> Int32

//iron:noborrow
func process_id() -> Int {
    return Int(getpid())
}

//iron:borrow
func main() {
    println("{process_id() > 0}")
}
```

```output
true
```

In an editor, the quick fix on `E0374` inserts the hint above the function
when the function has no borrow hint of its own.

The wrapper's summary is inferred from its body like any other, with the C
function taken to keep nothing of what it is given. A program cannot
declare a summary for its own `extern func`: summaries are inferred for
Iron code and declared only by the standard library, and
`//iron:summary` anywhere else is `E0382`. When the C code keeps or
returns a pointer it is given, keep that pointer inside the wrapper and
hand checked code ordinary values.

## Adopt it across a package

Every function is analyzed on every build, whether the checker is on or
not. `--report-borrow` shows the result without changing anything:

```text
$ iron check --report-borrow
foreign     getpid      /home/you/inventory/src/main.iron:1
verified    Slot.init   /home/you/inventory/src/main.iron:9
verified    Slot.set    /home/you/inventory/src/main.iron:12
            summary: writes(self), x>self, replaces(x>self)
unverified  read_pid    /home/you/inventory/src/main.iron:17
            E0374 at line 18: direct call to the extern function `getpid` in a function that is borrow-checked
vouched     process_id  /home/you/inventory/src/main.iron:22
            vouch: no reason given
verified    report      /home/you/inventory/src/main.iron:26
            not fully verified: reaches read_pid (E0374 at /home/you/inventory/src/main.iron:18)
verified    main        /home/you/inventory/src/main.iron:30
            not fully verified: reaches report -> read_pid (E0374 at /home/you/inventory/src/main.iron:18)
package: 4 verified, 1 vouched, 1 unverified, 1 foreign
standard library: 7 verified, 2 vouched, 0 unverified, 81 foreign
package: 2 of 4 verified functions are fully verified
standard library: 7 of 7 verified functions are fully verified
foreign boundary: the package reaches 1 runtime functions and 1 extern functions
elision: 0 of 7 rules eligible to drop run-time checks (elide_checks)
```

The `unverified` lines are the work list: each is a function that would
stop the build if the checker were on, with its first failure. A
`not fully verified` line under a verified function says that the function
itself is fine but something it calls is not, and gives the chain of calls
to it. The `elision:` line is followed by one line per rule (see the
end of this guide). There are
two ways to get from there to a checked package.

**Off by default, on for new code.** <!-- unreleased -->Set `borrow_check = "off"` in
`iron.toml`<!-- /unreleased --><!-- released: Leave the manifest alone --> and mark the
functions, or whole objects, you want checked:

```iron
//iron:borrow
object Counter {
    var n: Int
    init() {
        self.n = 0
    }
    func bump() -> Int {
        self.n += 1
        return self.n
    }
}

func main() {
    var c = Counter()
    println("{c.bump()}")
}
```

```output
1
```

A hint on an object is the default for the methods written in its body.

**On by default, off for the exceptions.** <!-- unreleased -->This is what a package gets
with nothing set; the manifest may say it:<!-- /unreleased --><!-- released: Set the default in `iron.toml`: -->

```toml
[package]
name = "inventory"
version = "0.1.0"
borrow_check = "on"
```

Then fix what `--report-borrow` listed, and mark `//iron:noborrow` what
has to stay: the functions that call C, and the ones the checker rejects
although they are correct. `--borrow-check` and `--no-borrow-check` on the
command line replace the manifest's value for one invocation, which is
useful to try the checker before committing to it:

```text
$ iron check --borrow-check
```

Vendored code and the standard library are not affected by either
setting.

## Go strict

`"on"` checks each function's own body. A checked function may still call
one that is not checked: vendored code with the checker off, or a library.
`borrow_check = "strict"` (or `--borrow-check=strict`) makes that call an
error too (`E0381`), with the function it reaches and that function's first
failure:

```text
error[E0381]: `bad_read` is not verified, and this function is checked as strict
```

Only the first call out of strict code is reported, once, so a strict
package does not repeat one mistake at every caller. Calls into the
standard library pass: none of its functions is unverified. A call to a
`//iron:noborrow` function passes as well, unless that function itself
reaches unverified code.

<!-- unreleased -->
Strict also reports a call it can show neither right nor wrong: one on a
part of an interface value (`if self.shape is Circle { self.shape.center.move(1, 0) }`)
that runs a function value, which may assign `self.shape` while the call uses
it. The program would stop there. Make the call on a copy of the implementor
and assign the field from it, or run the function afterwards (manual, section 6.9.10).
<!-- /unreleased -->

A strict package whose `--report-borrow` says every verified function is
fully verified has no path from its own code to Iron code the checker
rejected. What remains outside is C code and what you vouched for; the
`foreign boundary` line of the report counts the former, and
`--report-borrow=json` names each function of it. Those that handle a
pointer, a view or a function without a declared summary are marked
`"summary": "assumed"` there: for them the checker assumes the default,
that they keep nothing. Read the C code behind each one, and keep what it
keeps inside the `//iron:noborrow` function that calls it.
<!-- unreleased -->

Those counts are of the whole package. To see what the program itself
depends on, read the part of the report headed `entry point main`: each
vouched, foreign or unverified function `main` can reach, with the calls that
lead there (`main -> bridge (vouched) -> c_fill (assumed)`). In the JSON it is
`entry`, sorted and stable, so CI can compare it with a list you reviewed
(manual, section 6.9.2).
<!-- /unreleased -->

## Libraries

A library is used through its `.iron-stub`, which has no function bodies.
Its build records there what the checker found for every public function:

```text
//iron:stamp verified full
//iron:summary &self>result
pub func first() -> *Item {}
```

You do not write these lines. The consumer's build reads them: calls into
the library are checked against the summaries, exactly as calls into the
consumer's own code are, and `--report-borrow` counts the library's
functions on a `libraries:` line. Under `"strict"`, calling a library
function stamped `unverified`, or one without ` full`, is `E0381`. A stub
from an older compiler has no such lines; its functions are `foreign` and
calls into them are trusted.

<!-- unreleased -->
A public global that holds a function has the same line above it. Calling
the function is `E0381` when one it may hold is not fully verified, and when
the stub is from a compiler that did not record it (rebuild the library).
<!-- /unreleased -->

Because the stub carries them, a function's stamp and summary are part of a
library's interface. A release that changes what a public function does
with a pointer it is given can make a consumer's build fail.

## Contracts

Summaries are inferred, so an edit inside one function can make a caller
somewhere else fail. To pin what a package's public functions promise,
run

```text
iron check --update-contracts
```

and commit the `iron.borrow` it writes: one line per public function with
its stamp and summary. From then on a call into those functions from
another package is checked against that file, a body that does more than
its line says is an error at the function itself (`E0390`), and `iron
check` fails while the file is out of date (`E0391`). Rerun the command to
accept a change; the diff of `iron.borrow` shows reviewers exactly what
changed. `contracts = "files"` under `[borrow]` in `iron.toml` applies the
contracts to calls between the files of the package too. See section
6.9.17 of the manual.

## Keep verified code growing

For a package with legacy code, `borrow_check = "changed"` holds new and
edited functions to the rules and leaves the rest alone: what changed
since `HEAD`, or since `--borrow-base=origin/main` in CI. Three `[borrow]`
settings keep the verified share from shrinking:

```toml
[borrow]
vouch_reasons = true
min_verified = 212
min_fully_verified = 180
```

`vouch_reasons` makes every `//iron:noborrow` say why
(`//iron:noborrow: <reason>`, or `"issue"` to require `#123` or a link;
`E0393` otherwise),
and `--report-borrow` lists them. `iron check` fails when the counts drop
below the minimums (`E0392`), offers to raise them when they grow (`iron
check --update-ratchet`), and treats a vouch the checker finds nothing in
as an error (`E0394`). With a base revision, each new vouch is pointed out
in a note. See section 6.9.18 of the manual.

## What a green build means

A function that passes is `verified`: the rules found nothing in its body.
That is a statement about the function, not a proof about the program. C
code and `//iron:noborrow` functions are trusted, and some flows are not
followed yet (they are listed in
[section 6.9.12](language_definition.md#6912-what-the-checker-does-not-follow)).
The run-time checks stay in every build and catch what the checker does
not, so a program is never less safe with the checker on.

As a measure of what to expect: the Iron repository has 174 test programs
written to show a memory error at run time. With the checker on, 154 of
them no longer compile; the other 20 still stop at their run-time check.

| Mistake | Rejected at compile time |
|---|---|
| a pointer to a local that has ended | 46 of 46 |
| a pointer to freed, reset or replaced storage | 49 of 50 |
| a list changed while it is borrowed | 49 of 66 |
| a data race on a captured variable | 2 of 2 |
| a value replaced or reset while one of its methods runs | 8 of 10 |

That is a count of these fixtures, not of every program: the flows the
checker does not follow are listed in section 6.9.12 of the manual. In the
other direction, of the 405 correct programs and packages of everyday code
in the release's conventional corpus (`tests/conventional`), 13 are
rejected with the checker on (3.21%), 6 of them with the checker off as
well (1.48%); `tests/conventional/known.txt` lists each with its issue.

If a run-time check ever stops code that is verified all the way down, the
checker missed something. `iron test` says so in the failed test's output
(`borrow audit: rule B1 broken in verified code ...`), and so does a
program built with `iron build --borrow-audit` or `iron run
--borrow-audit`, together with the function and its stamp
([section 6.9.13](language_definition.md#6913-run-time-checks-in-verified-code)).
Such a program is worth a bug report.

The run-time checks stay. A release build can be asked to drop the ones
the checker has proven cannot fail, with `elide_checks = "on"` in
`iron.toml` or `--elide-checks`, but only for rules that have no known gap
and have been checked against a reference model and a run-time oracle. No
rule meets that yet, so the setting drops nothing today; `iron check
--report-borrow` shows the table and what each rule still needs
([section 6.9.16](language_definition.md#6916-dropping-run-time-checks-elidechecks)).
