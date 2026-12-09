# `shared` and `weak`: new names for `rc` and `weak rc`

Date: 2026-12-08. Status: step 1 implemented. Both spellings compile without warnings. Steps 2 and 3 are pending.

## Why

`rc T` and `weak rc T` are named after how they work (a reference count),
not after what they mean to the program:

- `rc T` is an object with **several owners**. It lives while any of them
  holds it.
- `weak rc T` is a reference that **does not own** the object. It keeps
  nothing alive and may find the object gone, so it has to ask before use.

The second name is the more confusing one: `weak rc` reads as a kind of
`rc`, an owner, when it is the one thing that is not.

The new names say the meaning: `shared T` for several owners, `weak T` for
a reference that does not own. `weak` was chosen over `unowned`, `guest`,
`link` and `ticket`: it is short, and readers who know C++ (`shared_ptr`,
`weak_ptr`), Rust (`Weak`) or Swift (`weak`) read it right away; the others
learn it once. A separate `unique rc` (an `rc` guaranteed to have one
handle) was considered and dropped: a counted handle exists to be shared,
so "unique" and "rc" contradict each other.

This is a **rename only**. What the program does, the run-time checks, the
generated C and the borrow checker's rules do not change.

## The new spelling

| Compatibility spelling | Preferred spelling |
|---|---|
| `rc Player("Alice")` | `shared Player("Alice")` |
| type `rc Player` | type `shared Player` |
| `rc [1, 2, 3]`, type `rc [Int]` | `shared [1, 2, 3]`, type `shared [Int]` |
| type `rc T?` (from `upgrade()`) | type `shared T?` |
| type `weak rc Pet` | type `weak Pet` |
| `weak rc null` | `weak null` |
| `h.downgrade()` | `h.weak()` |
| `w.upgrade()` returning `rc T?` | `w.shared()` returning `shared T?` |

The two conversions now mirror each other: `.weak()` gives a weak
reference, `.shared()` gives a shared one back, or `null` once the object is
gone.

```iron
object Node {
    val name: String
    var parent: weak Node
}

func main() {
    val root = shared Node("root", weak null)
    val leaf = shared Node("leaf", root.weak())
    val p = leaf.parent.shared()
    if p != null {
        println("parent is {p.name}")
    }
}
```

Everything else about the two forms is kept as it is in section 6.3 of the
manual: handles are not nullable (`?shared T` is still `E0297`), a shared
handle cannot be `leak`ed (`E0214`), a weak reference cannot be used
without `.shared()` (`E0299`), and the borrow checker's rules for handles
(sections 6.9.5 and 6.9.8) read the same with the new words.

## `shared` becomes a keyword

Before step 1, `weak` was a keyword and `shared` was available as a
name: 43 bindings and functions in this repository alone (`val shared`,
`var shared`, `func shared`, fields named `shared`), one of them in the
manual's own example for `rc` (`val shared: rc [Int] = rc [1, 2]`).

Making `shared` a keyword only where it is followed by a type or a
constructor (a contextual keyword) is not enough. `shared [1, 2]` would
mean a shared list, and `shared[1]` an index into a variable named
`shared`: the two would differ only by a space. So `shared` becomes a
**reserved keyword**, like `rc` is today, and the migration renames
bindings called `shared` to `shared_` (see below).

`.weak()` and `.shared()` are method names that are also keywords. The
parser must accept a keyword after `.` in a method call for these two; if
it does not today, that is part of the work.

## Moving existing code over

Three steps, following what was done for the comment syntax
(`iron fmt --migrate-comments`) and for removed forms before
(`diagnostics.h`, the v3.0 form removed in v3.2):

1. **Both spellings compile.** `shared` and `weak` are added; `rc`,
   `weak rc`, `downgrade()` and `upgrade()` keep working. `iron fmt
   --migrate-shared` rewrites a file or directory to the new spelling, and
   renames a binding, parameter, field or function called `shared` to
   `shared_`, with its uses. The manual, the examples and the standard
   library move to the new spelling in the same release.
2. **The old spelling warns.** A new warning names the new spelling and
   the migration command. This comes one release after step 1, so a
   project can migrate before it sees warnings.
3. **The old spelling is removed.** `rc` stays a reserved word with an
   error that names `shared`, so old code gets a clear message rather than a
   parse error.

Diagnostics keep their codes. Their constant names (`IRON_ERR_LEAK_RC`,
`IRON_ERR_WEAK_RC_DEREF`, ...) and the C the compiler generates
(`Iron_rc_...`, `weakrc`) keep the old words, since no user sees them.

## What changes

Measured on `main` at 0b7d6081.

| Area | Today |
|---|---|
| Lexer and parser | the `rc` and `weak` tokens, `weak rc` in types, `rc` in allocations (`src/lexer/lexer.c`, `src/parser/parser.c`) |
| Type checker and diagnostics | messages for `E0214`, `E0297`, `E0299` and every message that prints a type as `rc T` |
| Language server | hover (`hover.c` prints `rc` and `weak rc`), keyword completion (`keyword_filter.c`) |
| Formatter | prints the new spelling; the `--migrate-shared` rewrite |
| Standard library | 32 uses in 8 files |
| Tests | 714 uses in 228 files; `downgrade()`/`upgrade()` 107 uses in 53 files (with docs) |
| Docs | 112 uses in 21 files, mainly the manual's section 6.3 and the borrow checker's 6.9 |
| Editors | Neovim (syntax, highlights, snippets), VS Code (snippets, README, changelog), Zed (highlights, snippets) |

Tests that pin the old spelling are kept as tests of step 1 and step 2;
the rest move to the new spelling with the migration command, which is
itself the first test of the command.

## Open points

- **An empty weak reference.** `weak null` keeps today's model, where a
  `weak T` is never `null` and an empty one is a constant that is always
  gone. The alternative is to allow `weak T?` and write plain `null`. It
  reads better, but it is a change of meaning and not a rename, so it is
  left out of this proposal.
- **The name `shared` and threads.** A `shared` object may be reached from
  a task, but writing through it from two threads is limited by the rules
  of section 6.9.8. Section 6.3 now explains that shared ownership does not make
  concurrent writes safe.
- **The release numbers** for steps 2 and 3.
