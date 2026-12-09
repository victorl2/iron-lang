# Shared and weak handles

Date: 2026-12-08.

## Why

A `shared T` handle owns its object. The object lives while at least one owner holds it. A `weak T` handle observes the object without extending its lifetime.

`weak` was chosen over `unowned`, `guest`,
`link` and `ticket`: it is short, and readers who know C++ (`shared_ptr`,
`weak_ptr`), Rust (`Weak`) or Swift (`weak`) read it right away; the others
learn it once.

This is a **rename only**. What the program does, the run-time checks, the
generated C and the borrow checker's rules do not change.

## The new spelling

| Operation | Spelling |
|---|---|
| Allocate a shared object | `shared Player("Alice")` |
| Allocate a shared list | `shared [1, 2, 3]` |
| Declare a handle type | `shared Player`, `shared [Int]`, `weak Pet` |
| Create an empty weak reference | `weak null` |
| Observe a shared object | `h.weak()` |
| Recover a live owner | `w.shared()` returning `shared T?` |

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

A contextual keyword would make `shared [1, 2]` a shared list and
`shared[1]` an index into a binding named `shared`. Iron reserves
`shared` so whitespace cannot change the meaning. The parser accepts
`weak` and `shared` after a dot for the two handle conversions.

## Moving existing code over

The rename is a breaking change made in one step across #1097 and this PR.

Diagnostics keep their codes. Their constant names (`IRON_ERR_LEAK_RC`,
`IRON_ERR_WEAK_RC_DEREF`, ...) and the C the compiler generates
(`Iron_rc_...`, `weakrc`) keep the old words, since no user sees them.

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
