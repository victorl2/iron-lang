/* borrow_places.h — one identity for each element, field and entry of a
 * local aggregate that does not escape (#1110).
 *
 * A rule that follows a value into a list, an object or a map normally
 * keeps one fact for the whole aggregate: a row stands for every element.
 * For a local whose every use is in view and of a few known shapes, this
 * module names the parts instead, and says which expression stores into
 * which part, which reads it, and which ends it:
 *
 *   - a list `val xs = [a, b]` or `var xs: [T] = []`, grown only by `push`
 *     statements of its declaration block: element i is the i-th value
 *     stored, read at an index that is a decimal literal or a `val` chain
 *     to one;
 *   - an object built in place by a positional construction of a type
 *     without `init`, `copy` or `drop` blocks:
 *     field f holds the argument given for it, and is never assigned; a
 *     field of function type may be called as `o.f(x)`;
 *   - a map `Map[Int, V]()`, starting empty, changed by `put`, `remove`
 *     and `clear` statements of its declaration block or of plain nested
 *     blocks, each keyed by a literal (or a `val` chain to one), or every
 *     one of them by the same immutable binding.
 *
 * Any other use of the local (passing it on, copying it, assigning it or
 * a part of it, taking an address of a part, a method call on it or on a
 * part held by value, iterating it, a use inside a closure, a task or a
 * `defer`) gives up the local: it has no places at all. A client keeps
 * its whole-aggregate fact for those.
 *
 * The module says nothing about what a part holds or when that ends: the
 * client follows that on its own state, one row or holder per place. */
#ifndef IRON_BORROW_PLACES_H
#define IRON_BORROW_PLACES_H

#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/types.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    IRON_PLACE_ELEMENT,
    IRON_PLACE_FIELD,
    IRON_PLACE_ENTRY,
} Iron_PlaceKind;

typedef struct {
    const Iron_Node *owner;   /* the `val` or `var` declaration of the aggregate */
    const char      *owner_name;
    Iron_PlaceKind   kind;
    const Iron_Type *type;    /* of the element, the field or the entry's value */
    int64_t          index;   /* element position, or the literal key; -1 for `key` */
    const Iron_Node *key;     /* an entry under every keyed use of this binding */
    const char      *field;   /* a field place */
    const char      *name;    /* `xs[0]`, `o.f`, `m[4]`, `m[k]`: for messages */
    /* An element or a field: the one expression whose value it holds.
     * NULL for an entry, which each `put` replaces. */
    const Iron_Node *store;
} Iron_Place;

/* How an expression uses a place. */
typedef enum {
    IRON_PLACE_NO_USE = 0,
    /* An access `xs[0]` or `o.f` that is only gone through: the part holds
     * a pointer or a `shared` handle, and the access is the object of a
     * field selection or, for a pointer, of a method call. */
    IRON_PLACE_THROUGH,
    /* An access called as a function: `fs[0](x)`, or a field of function
     * type called through the object, `o.f(x)` (the access is the call). */
    IRON_PLACE_CALL,
    /* An access whose value (or a part of it held in place) is read and
     * copied: an initializer, an operand, an argument by value, a result. */
    IRON_PLACE_COPY,
    /* `m.put(k, v)`: the entry's old value, if any, is destroyed now and v
     * takes its place. */
    IRON_PLACE_PUT,
    /* `m.remove(k)`: the entry's value, if any, is destroyed now. */
    IRON_PLACE_REMOVE,
    /* `m.clear()`: every entry of the map is destroyed now. No slot. */
    IRON_PLACE_CLEAR,
    /* `total(xs)`, a callee whose summary says it reads through each
     * element of the list it is given: every element is gone through.
     * No slot. */
    IRON_PLACE_EVERY,
    IRON_PLACE_USE_COUNT
} Iron_PlaceUse;

typedef struct {
    Iron_PlaceUse    use;
    int              slot;    /* -1 for IRON_PLACE_CLEAR and IRON_PLACE_EVERY */
    const Iron_Node *owner;
    /* An access: the outermost expression still inside the part, which is
     * what is gone through, called or copied (`xs[0].p` in `xs[0].p.v`).
     * A map operation: the call. */
    const Iron_Node *top;
} Iron_PlaceEvent;

typedef struct Iron_LocalPlaces Iron_LocalPlaces;

/* Which aggregates the client follows, by the kind and type of their parts
 * (the element type, a field type, the map's value type). An object local
 * is kept when any of its fields is wanted, and then has a place per field.
 * NULL wants every type. */
typedef bool (*Iron_PlaceWant)(Iron_PlaceKind kind, const Iron_Type *part, void *ctx);

/* The places of the locals declared under `root`, which is the root a
 * flow runs on. Locals declared inside a closure nested in `root` are not
 * followed. NULL when there are none. Owned by `arena`. */
Iron_LocalPlaces *iron_local_places(Iron_Node *root, const Iron_FlowBindings *bindings,
                                    const Iron_Program *program,
                                    const Iron_BorrowSummaries *summaries, Iron_PlaceWant want,
                                    void *want_ctx, Iron_Arena *arena);

/* Is the function generic (it, or the type it is a method of)? Its places
 * are not followed: its tree carries one instance's types. */
bool iron_places_generic(const Iron_Node *decl);

/* At most this many places per function. A local that would go past it
 * is not followed. */
enum { IRON_PLACE_LIMIT = 128 };

int iron_place_count(const Iron_LocalPlaces *p);
const Iron_Place *iron_place_at(const Iron_LocalPlaces *p, int slot);

/* Is the declaration a followed local? */
bool iron_place_owner(const Iron_LocalPlaces *p, const Iron_Node *decl);
/* The uses its accesses make, one bit (1u << use) each. */
unsigned iron_place_owner_uses(const Iron_LocalPlaces *p, const Iron_Node *decl);

/* The place whose value `expr` is: an element of the literal, the argument
 * of `push`, of the construction or the value of `put`. -1 otherwise. */
int iron_place_store(const Iron_LocalPlaces *p, const Iron_Node *expr);

/* What `expr` does to a place: an access (the IRON_NODE_INDEX or
 * IRON_NODE_FIELD_ACCESS on the local) or a map's method call. */
Iron_PlaceEvent iron_place_event(const Iron_LocalPlaces *p, const Iron_Node *expr);

#endif
