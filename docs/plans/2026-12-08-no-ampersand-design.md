# Pointers without `&`

Date: 2026-12-08. Status: built.

## Why

Iron signatures already tell the reader whether a function can change a caller’s
value. A checked pointer type also gives the compiler enough information to
take the address of a place. Requiring a separate expression at the call site
added a second way to write the same call.

## The rule

Where a checked pointer `*T` or `?*T` is expected, a place of type `T`
supplies its address. The compiler leaves existing pointers alone.

| Context | Example |
|---|---|
| Argument | `read(node)` |
| Typed binding | `val p: *Node = node` |
| Field store | `leaf.parent = root` |
| List of pointers | `ptrs.push(node)` |
| Result | `return self.child` |
| Receiver as a pointer | `return self` in a method returning `*Self` |
| Field reached through a pointer | `val p: *Node = branch.child` |
| Array element | `read(nodes[i])` |

The destination supplies the pointer type. An unannotated `val q = node`
copies the value. The ordinary place and lifetime checks in manual §6.4
apply to every implicit address, including the call-only borrow of a
growable list element. The borrow checker and lowering see the same
typed address expression.

## Removal of mutable checked pointers

The language removed `*var T` along with unary address-taking. Checked
pointers provide read-only access. A function that changes a caller's
place declares `var p: T` and operates on that place directly. A field,
result or list that shares mutable ownership uses `shared T`. For C
interop, `*unchecked T` remains writable within the raw-memory boundary.

## Expressions without an expected type

A typed binding supplies the context for a generic value argument or an
operand of a pointer comparison. Binary bitwise AND and compound bitwise
assignment retain their existing syntax.

## Steps

The two removals were made as one breaking change.
