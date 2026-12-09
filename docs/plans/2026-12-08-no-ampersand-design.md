# Pointers without `&`

Date: 2026-12-08. Status: proposed, not built. Builds on the
[`nocopy` lending change](#step-1-arguments) and uses the names of the
[`shared` / `weak` proposal](2026-12-08-shared-weak-design.md).

## Why

Iron is a copy-and-lend language. A value is copied when it is assigned,
returned or stored; it is lent when it is passed to a function; a `var`
parameter writes back to the caller. In that model the reader's question
at a call is "can this function change my value?", and the answer is
already in the signature (`var` or not), not at the call.

`&x` is the one place where Iron asks the programmer to spell out a
reference, and the code shows it is rarely needed:

- the standard library and the examples use it **zero** times outside
  comments;
- the tests use it about 560 times (361 as an argument, 204 in a binding),
  nearly all of them tests of the pointer feature itself;
- the manual (section 6.4) already says "passing a binding to a parameter
  of type `*T` takes its address automatically", and the same holds for a
  list element passed to a `*T` parameter. `f(&x)` and `f(x)` are the same
  program today when `x` is a binding.

The proposal: the address of a value is taken wherever a pointer is
expected, decided by the type the code declares. `&` goes away.

## The rule

**Where a `*T`, `*var T` or `?*T` is expected and the expression has type
`T`, the compiler takes its address.** "Expected" means a type the program
wrote or the compiler already knows:

| Where | Today | Proposed |
|---|---|---|
| an argument to a `*T` parameter | `f(&x)` or `f(x)` (binding, list element) | `f(x)`, for any place: a binding, a field, an element, through a pointer |
| a binding with a pointer type | `val p = &node` | `val p: *Node = node` |
| a field of pointer type | `parent = &root` | `parent = root` |
| an element of a list of pointers | `ptrs.push(&n)` | `ptrs.push(n)` (the element type is `*Node`) |
| a result of pointer type | `return &self.child` | `return self.child` |
| the receiver as a pointer | `&self` | `self`, where a `*Self` is expected |
| the address of a field through a pointer | `&p.field` | `p.field`, where a `*T` is expected |

When the expression is already a pointer of the expected type, it is used
as it is: a `*Node` passed to a `*Node` parameter is not turned into a
pointer to a pointer. The address is taken only to go from `T` to `*T`.

`*T` or `*var T` follows the binding, as `&` does today: the address of a
`val` is a `*T`, the address of a `var` may be a `*var T`. A `*var T`
expected from a `val` is the error it is today.

**Nothing else changes.** `val p = node` without a type is a copy, exactly
as today. The checks of section 6.4 (the lifetime table, `E0270` for a
temporary, `E0271` for returning a local's address, `E0330` for list
elements, `E0296` for a `shared` handle) apply to every address the compiler
takes, as they apply to `&` today, and their messages say "the address of
`x` is taken here because `p` is a `*Node`".

```iron
object Node {
    val name: String
    var parent: ?*Node
}

func rename(n: *var Node, to: String) { ... }   // signature says it can change n

func main() {
    var root = Node("root", null)
    var leaf = Node("leaf", null)
    leaf.parent = root                 // address of root: the field is ?*Node
    rename(leaf, "child")              // address of leaf: the parameter is *var Node
    val p: *Node = leaf                // a pointer, because the type says so
    val q = leaf                       // a copy, as today
}
```

## What is given up

- **A reference is no longer visible at the use.** `f(x)` may lend `x`,
  point to it or change it, and the signature of `f` says which. This is
  already the case today for a binding passed to a `*T` parameter, for a
  list passed to any function, and for a `var` parameter; the proposal
  makes it the only rule. In every case `x` stays the caller's: nothing is
  copied and nothing moves.
- **Pointer identity.** `&` is how a program would write "the address of
  `x`" in an expression with no expected type, for example to compare two
  pointers. Iron has no pointer equality today (no test compares a pointer
  with `&x`), so nothing is lost; if it is added later it gets a method
  (`p.points_to(x)`), not an operator.
- **Binary `&`** (bitwise and) is unaffected.

## Steps

### Step 1: arguments

Part of the `nocopy` lending change (branch `lang/nocopy-lend`): a
`nocopy` value passed to a parameter of its type is lent, and a value of
any type passed to a `*T` parameter has its address taken, from any place
(today: bindings and list elements only). After this step no call needs
`&`.

### Step 2: bindings, fields, elements, results

The rule above for every other place a pointer type is expected. `&`
still compiles everywhere and means what it means today. `iron fmt
--migrate-address` removes every `&` whose address the compiler would now
take by itself, and adds the type to a binding where the `&` was the only
sign of a pointer (`val p = &node` becomes `val p: *Node = node`).

### Step 3: `&` warns, then goes

One release after step 2, a unary `&` warns and names the migration; a
release later it is an error that says to write the pointer type instead.
The diagnostics that name `&` today (`E0270`, `E0296`, `E0330` and the
pointer rows of section 6.4) are reworded to "the address of ...".

## What changes

- **Type checker:** the conversion from `T` to `*T` where a pointer type is
  expected, sharing one function with today's automatic address for
  arguments; the borrow checker sees the same address nodes it sees for
  `&` today, so its rules do not change.
- **Formatter:** `--migrate-address`.
- **Manual:** section 6.4 opens with the rule instead of `&x`; the
  precedence table loses the unary `&`.
- **Tests:** the ~560 uses move with the migration command; the tests of
  `&` itself are kept for steps 2 and 3.
- **Editors:** nothing to change in the grammars; snippets that write `&`
  are updated.

## Open points

- **The release numbers** for step 3, together with the `shared` rename's.
