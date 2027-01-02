/* borrow_structural.c — B3: no structural change while borrowed (#962;
 * docs/plans/2026-12-05-borrow-checker-design.md, "Rules" and "Iterator
 * invalidation").
 *
 * The elements of a growable list are borrowed in two ways, and both last
 * for one construct of the source:
 *
 *   - a `for` loop over the list reads them in place until it is done;
 *   - a call that is given a pointer to an element (`f(&xs[i])`, an element
 *     passed to a `*T` or `var` parameter, a method called on an element)
 *     holds it until it returns. `&xs[i]` is allowed nowhere else (E0330).
 *
 * While either runs the list may not be added to, removed from or
 * replaced: at run time that is the abort `list changed while a pointer to
 * one of its elements is in use`. This file reports the changes that can be
 * seen in the function itself (E0377):
 *
 *   - in the body of the loop, when the list is named by a field path
 *     (`for x in self.items { self.items.push(x) }`). A list named by a
 *     plain binding is E0346 already, on every build, and is left to it;
 *   - in a lambda written as an argument of a call in the loop body, or of
 *     the call that holds the element, when the callee may call that
 *     parameter before it returns (its summary's `calls`);
 *   - in a function or method called while the list is held, when its body
 *     (or one it calls in turn) changes a list it reaches from a parameter
 *     passed by reference, from its receiver or from a global, and that
 *     list is the held one: see call_restructures().
 *
 * A function may also hold a list under one name it is given (its receiver,
 * a parameter given by address or as a handle, a global) and change it
 * under another: only a call that gives it one place for both is wrong, and
 * that call is reported: see clashes_of().
 *
 * A map or a set iterated by a `for` may not lose entries in the same way
 * (`remove`, `clear`, `take`, replacing it).
 *
 * The variable of a `for` loop is the element as it sits in the list: its
 * bytes, copied without a retain. So an element may not be changed under
 * the loop either (#1538): the element or a part of it that owns memory
 * given another value, a list or a map stored in place in it grown, shrunk
 * or replaced, a StringBuilder stored in place in it added to, emptied or
 * finished (#2344). See element_change(). In the body of the loop itself that
 * is an error on every build; through a call it is reported with the
 * rest. A loop over a fixed array whose elements own memory holds it the
 * same way (Hold.fixed).
 *
 * The same list is recognized by its name: a binding followed by fields of
 * objects stored in place and by elements of lists and arrays stored in
 * place (`gs[i].list`, `rows.get(i)`, a list of the variable of a loop
 * over `gs`); a `val` that copies a handle names what the handle names
 * (a copy of a global `var` up to the assignment of the global: see
 * global_copy_followed and copies_read). An
 * element is named without its index, so two elements of one list are one
 * place (but see element_apart()). A list inside an element ends when the list around it is replaced
 * or loses the element, and when the element is assigned: a hold on it is
 * a hold on those too (#1764). The list around it may grow. Nothing is
 * assumed about a list reached another way (an `rc` handle stored in a
 * field). A pointer into the payload of a nullable is followed by the loan
 * model (borrow_loans.c).
 *
 * A view (`xs.view()`, `s.bytes()`, a view parameter) is a pointer and a
 * length, and is held from where it is made to where it is last read
 * (#2228, HOLD_VIEW): a call in between that changes what it is a view of,
 * so that the view would read storage that was given back, is reported as
 * a change under a loop is. Where views are read is the flow of
 * view_check.c (iron_view_live); see view_round(). The bytes and the spare
 * room of a StringBuilder are held the same way against what changes the
 * builder (#2344). */

#include "analyzer/borrow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_stretch.h"
#include "analyzer/borrow_sure.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/intrinsics.h"
#include "analyzer/list_ownership.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "analyzer/view_check.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The steps of a path: PLACE_WRITTEN of them are kept. One that grows on its
 * way through calls (the path of an argument, then what the callee does
 * under it) is kept for PLACE_GROWN when the type it starts at can hold a
 * value of its own type (holds_itself): a function that calls itself on a
 * part of what it was given makes the path longer each time, and with k
 * such parts there are k * k * ... of them. One that is longer keeps
 * PLACE_KEPT, a part (a field and an element) less: the paths that were cut
 * are then no more than those that were not. What is left out is said by a
 * last step CUT_STEP: see there. */
#define PLACE_MAX 16
#define PLACE_WRITTEN (PLACE_MAX - 1)
#define PLACE_GROWN 8
#define PLACE_KEPT 6

/* `stored` of a place whose last element of a growable list lies past the
 * cut, or somewhere the function that says so does not know. */
#define STORED_FAR 64

/* A path that goes through a view which came out of a call. Such a view is
 * one of what the call was given or of something stored anywhere under it
 * (`p[0].kids.view_mut()` for `p`, #2547), and its element is named as an
 * element of what the call was given (place_of). So the real path is
 * path[0..from - 1), then steps nobody here knows (or none), then
 * path[past..depth). `from` is 0 for a path that is known. With two such
 * views on the way, `from` is of the one nearest the root and `past` of the
 * one nearest the place. Read for a change (part_place, #2906): what a hold
 * is on says so by VIEW_OF_PART. `elem` is the type of the elements of the
 * view nearest the place, NULL when it is not known. */
typedef struct {
    int              from, past;
    const Iron_Type *elem;
} PartPath;

/* A binding and the fields that lead from it to a list. */
typedef struct {
    const Iron_Symbol *root;
    const char        *root_name;
    const char        *path[PLACE_MAX];
    int                depth;
    bool               root_is_handle;   /* the binding is a pointer or an `rc` handle */
    bool               root_is_list_handle; /* an `rc [T]`: its list is the field `items` */
    bool               root_is_rc;       /* the binding is an `rc` handle */
    const Iron_Symbol *written;          /* the binding as written: `root` may be the handle it copies */
    /* path[0..stored) ends at the last element of a growable list on the
     * way: what follows is stored in that element, in the buffer of the
     * list. 0: no growable list on the way. STORED_FAR: past the cut. */
    int                stored;
    /* path[0..within - 1) is the optional value or the interface value
     * nearest the place that the place lies in: a binding, a field or an
     * element that is declared `T?` or with an interface, and is read here
     * as what a null check or an `is` test found in it. What lies there ends
     * when that value becomes null, or the value of another implementor
     * (#2609, #3021). 0: none on the way. Read for a view of an array stored
     * where it sits (view_hit). STORED_FAR: past the cut. */
    int                within;
    /* The path goes through a `shared` handle kept in a field or an
     * element (shared_place): what a hold on the elements of a `shared`
     * list in a field is compared with, and nothing else (#2135). */
    bool               through_shared;
    /* `root` is NULL and the place is rooted at an object of this type that
     * lies behind a `shared` handle which has no name in the function: one
     * read out of a field, an element or the result of a call (behind_of,
     * #2646). Which object that is nobody knows, so it is taken to be the
     * object of any handle of the type (one_object). Read for a view that
     * is held and for nothing else. */
    const Iron_Type   *behind;
    /* `behind` is set, and the object was made in the function that says
     * so (`val b = shared T()`, `shared T()` given where it is made): no
     * object that a global was bound to where it was made (HANDLE_FRESH). */
    bool               behind_fresh;
    /* The binding is a `shared` handle: the type of the object it is to. */
    const Iron_Type   *object;
    /* The type of the name the path starts at, where an expression says it
     * (the receiver has no symbol): for place_grown(). */
    const Iron_Type   *root_type;
    /* The place is reached through a parameter that is given by value: it
     * lies in the argument, path[0..lent - 1), as the callee has it. The
     * call keeps what that value owns itself (a String) and pins its lists,
     * and keeps no element of one of them (#2966): see view_hit(). 0: no
     * such parameter on the way. LENT_IN_PLACE: through one the call keeps
     * nothing of (a `nocopy` object), so any change counts. */
    int                lent;
    /* The place is in the payload of the subject of a `match`, named through
     * the binding of an arm (payload_place): the arm holds its subject while
     * it runs, so only a view that is read after the arm is held to it
     * (view_is_live, #3089). The binding, and how many steps lead from the
     * root to what it names; NULL for every other place. */
    const Iron_Symbol *arm;
    int                arm_depth;
    PartPath           part;
    /* `root` is a global `var` that holds a handle: the stretch of the
     * function (borrow_stretch.c) the place is named in, for a function
     * that has a copy of it which is not followed (#1826). 0 otherwise, and
     * where the stretch is not known: see same_root(). */
    int                at;
} Place;

/* `out` gets the steps of a path whose PartPath is `inner` appended from
 * `depth` on. */
static void part_append(PartPath *out, int depth, PartPath inner) {
    if (!inner.from) return;
    if (!out->from) out->from = depth + inner.from;
    out->past = depth + inner.past;
    out->elem = inner.elem;
}

/* The PartPath of the steps from `depth` on. */
static PartPath part_below(PartPath p, int depth) {
    if (!p.from) return p;
    p.from = p.from > depth ? p.from - depth : 1;
    p.past = p.past > depth ? p.past - depth : 0;
    return p;
}

/* The place is what a view is a view of, or anything under it: a path that
 * goes on from an element of the view does not go on from the place. */
static void place_part_cut(Place *p);
static void part_open(Place *out, const Iron_Type *elem) {
    part_append(&out->part, out->depth, (PartPath){ 1, 0, elem });
    place_part_cut(out);
}

/* `out` gets a path of a callee appended from `depth` on, whose `lent` is
 * this. (A value lent in place that lies in one the call keeps is kept
 * with it.) */
static void place_lent(Place *out, int depth, int lent) {
    if (lent > 0) out->lent = depth + lent;
    else if (lent < 0 && out->lent == 0) out->lent = lent;
}

typedef enum { HOLD_FOR, HOLD_ELEMENT, HOLD_VIEW } HoldKind;

typedef enum { TURNED_NOT, TURNED_ARGUMENT, TURNED_ELEMENT } Turned;   /* Hold.turned */

/* What a view that is held (HOLD_VIEW) is a view of: see view_hit(). */
typedef enum {
    VIEW_OF_LIST,      /* a growable list: the view points into its buffer */
    VIEW_OF_TEXT,      /* a String: into its buffer, or into the String where it sits */
    VIEW_OF_BOUNDED,   /* a bounded vector: stored where it sits, and it has a length */
    VIEW_OF_FIXED,     /* an array of fixed size: stored where it sits */
    VIEW_OF_PARAM,     /* a view parameter: whatever the caller gave a view of */
    VIEW_OF_BUILDER,   /* a StringBuilder: into its buffer, which no list holds */
    /* The result of a call that was given a list or an array whose
     * elements own memory: a view of it, or of a list, an array or a
     * String stored anywhere under it (`return r[0].view()`, #2695). */
    VIEW_OF_PART,
    VIEW_OF_PARAM_PART /* the same of what a view parameter is a view of */
} ViewOf;

typedef struct {
    HoldKind  kind;
    /* A `for` over an array of fixed size or a bounded vector whose
     * elements own memory: held for element_change() alone, and against a
     * replacement of the array. */
    bool      fixed;
    const Iron_Node *iterator; /* the callee whose `for` loop iterates the list it was given */
    Place     place;
    Iron_Span span;          /* the iterable, or the element */
    bool      is_table;      /* a map or a set */
    bool      plain;         /* a `for` over a plain binding: E0346 sees its body */
    const Iron_Type *elem;   /* the element type of a list */
    int       lambda_depth;  /* lambdas entered when the hold started */
    bool      far;           /* the loop is in `iterator`, over a global: `span` is there */
    /* A `for` over a `shared` list kept in a field: held for
     * element_change() alone, in the body of the loop itself (#2135). */
    bool      elements_only;
    /* HOLD_VIEW: a view that is read after the event the hold is given to.
     * `place` is what it is a view of. */
    ViewOf    view_of;
    /* VIEW_OF_PART made of an array of fixed size or a bounded vector
     * (hold_part): what it was. Such a source is stored where it sits, so
     * what moves or replaces the list it sits in ends a view of it, which
     * a view of a list or of something under it would outlive. */
    ViewOf    whole;
    /* What the view reads owns memory (a String, or elements that do), or a
     * view of a part of it may end by itself (parts_end). */
    bool      owns;
    const Iron_Node *origin; /* where the view was taken */
    /* HOLD_VIEW: the event is a call that borrows an element through the
     * view until it returns (#2747); nothing reads the view after it. */
    bool      lent;
    /* HOLD_VIEW: the event runs while a call holds a pointer to an element
     * reached through the view (that call itself, an operand written after
     * the element, a callee that is an expression). A view carries no list
     * to pin, so nothing stops the program there: an error of every build
     * (#2821). HOLD_ELEMENT: the call is given the address of the element
     * for certain and the list is one the element is reached in through a
     * view (element_lists); for the clash placed at a caller. */
    bool      under;
    /* HOLD_VIEW: nothing reads the view after the event but the return of a
     * call that borrows an element through it and may have read that out of
     * a copy before the event (`v[1].peek(b.more())`). */
    bool      copied;
    /* HOLD_VIEW, of a clash placed at a caller: the call gives the callee
     * one place for the two names, as it is written (given_twice, #3001).
     * Nothing is pinned for a view, and the place is no mere "may be": an
     * error of every build. */
    bool      twice;
    /* HOLD_FOR: the loop, when it is over a view parameter or over a list
     * or an array in an element of one (#2726): see round_held(). */
    const Iron_Node *view_loop;
    /* HOLD_FOR: the loop of a callee over a view it is given, around its
     * call of a function it is given beside it. What that loop reads after
     * the function ran is not asked: a change the function makes through
     * an interface counts as one it makes by name does (#2726). */
    bool             view_run;
    /* HOLD_FOR: the loop of a callee over what lies behind a handle it was
     * given. It is held against what a lambda changes by a name; what the
     * lambda changes under a parameter is compared with the loops that are
     * running when the callee fills it (PendingRun.loops, #2130). */
    bool             behind;
    /* HOLD_FOR: held for element_change() alone, against what a method
     * called through an interface changes. The list itself is left to the
     * pin of the loop. In a clash, and in the copy of a hold such a change
     * is compared with (round_element, #2856). */
    bool             round;
    /* HOLD_FOR: the loop, when it is over a list or an array written as a
     * place: see element_apart() (#3283). */
    const Iron_ForStmt *loop;
    /* HOLD_FOR: the loop reads what a map lends (loop_place()), and the
     * table is pinned until it ends: a change stops the program, whatever
     * the elements are, so it is no error of every build (#1627). */
    bool             pinned;
    /* HOLD_FOR: the loop, also when it is over a view: round_element(). */
    const Iron_ForStmt *over;
    /* HOLD_FOR of a callee (`iterator`): its loop is done with its variable
     * when it runs the function it is given (UnderLoop.unread). */
    bool             unread;
    /* HOLD_VIEW: what the view reads is kept where it was taken: it is a
     * part of the variable of a `for` loop, read in the round it was taken
     * in (view_in_round), or of the copy of a parameter that a lambda
     * captured (captured_copy). */
    bool             kept;
    /* HOLD_VIEW: not a view, but an argument the call hands out a view of
     * (Iron_ViewLive.lends): held until the call returns, against elements
     * that change places (TURNED_ARGUMENT), or an element that a call was
     * given the address of through the view (TURNED_ELEMENT, element_held).
     * Every other change under a lent argument is the rule of the operands'
     * to report, and one under an element is reported for the view (#3081). */
    Turned           turned;
} Hold;

static bool view_is_part(const Hold *h);
static bool view_of_param(ViewOf v) { return v == VIEW_OF_PARAM || v == VIEW_OF_PARAM_PART; }
static void hold_part(Hold *h);

typedef struct ViewsLive { const Iron_Node *key; Hold *value; } ViewsLive;   /* stb_ds array of holds */
typedef struct { const Iron_ViewEnd *end; Hold *holds; } EndHolds;
typedef struct ViewsEnded { const Iron_Node *key; EndHolds *value; } ViewsEnded;
/* A view the parameter of a lambda is given: the list, and whether it is an
 * array of fixed size or a bounded vector (read_site). */
typedef struct ViewGiven { Place place; bool fixed; } ViewGiven;
typedef struct { const Iron_Node *key; Hold value; } ViewHold;
typedef struct { const Iron_Node *key; const Iron_Node **value; } ViewElements;   /* stb_ds array */
/* A set of places: `seen` finds the first of a number (place_hash). */
typedef struct {
    Place *items;                                 /* stb_ds array */
    struct { uint64_t key; int value; } *seen;    /* stb_ds map */
} PlaceSet;
typedef struct { const Iron_Node *key; PlaceSet value; } ElementPlaces;
/* (`part`: asked or told of the view as one of a part of what was taken at
 * `origin`, Fact.part. One origin is asked about both ways when a function
 * that returns a view of a part is given the view: the two have different
 * holds, #2898. A word, so that the key has no padding.) */
typedef struct {
    struct { const Iron_Node *event, *origin; uintptr_t part; } key;
    unsigned char value;   /* the answer, or TOLD_* (told_live) */
} MayChange;
/* Hold.under, not Hold.copied, held as an element as well (element_held) */
enum { TOLD = 1, TOLD_UNDER = 2, TOLD_READ = 4, TOLD_ELEMENT = 8 };

static void callee_text(const Iron_Node *d, char *buf, size_t size);

typedef struct { const Iron_Node *key; Hold value; } ForBody;
typedef struct { const Iron_Node *key; Hold *value; } ForMore;
typedef struct { const Iron_ForStmt *key; int value; } LoopReach;
typedef struct { const Iron_Symbol *key; char value; } LentRoot;
typedef struct { const Iron_Node *key; Hold *value; } LambdaHolds;   /* stb_ds array of holds */
typedef struct { const Iron_Node *key; const Iron_Node *value; } LambdaSites;
typedef struct { int depth; const Iron_Node *call; const Iron_Node *lambda; } RunSite;
typedef struct { const Iron_Node *key; char value; } NodeSet;
typedef struct { const Iron_Symbol *key; char value; } SharedLocal;

/* The lambdas bound to a `val` that one walk reads where they run: see
 * bound_enter(). */
typedef struct {
    const Iron_Node *lambda;
    void            *ctx;
    size_t           size;
    int              asks;
    uint64_t         place;   /* run_place() */
} BoundSeen;
typedef struct {
    const Iron_Node **active;   /* stb_ds */
    BoundSeen        *seen;     /* stb_ds, each `ctx` malloc'd */
    /* What the reading that is entered does beside comparing: 0, or what
     * run_bound() says. A reading that does more is not the one made. */
    int               asks;
    const Iron_Node  *decl;     /* the function that is walked */
} BoundWalk;

typedef struct {
    Iron_BorrowFunc *fn;
    Iron_Program    *program;
    const Iron_BorrowSummaries *summaries;
    Iron_Arena      *arena;
    Iron_DiagList   *diags;
    Hold            *holds;         /* stb_ds: those in force, innermost last */
    int              barrier;       /* holds below this index are out of sight */
    int             *saved;         /* stb_ds: barriers and counts to restore */
    int              lambda_depth;
    ForBody         *for_bodies;    /* loop body -> the hold it starts */
    /* The calls that run the lambdas being read, outermost first (stb_ds):
     * round_held() asks about the call that is written in the loop. */
    RunSite         *sites;
    const Iron_Node *site;           /* the node the walk is at */
    LambdaSites     *inline_sites;  /* argument lambda -> its call */
    LambdaHolds     *inline_lambdas;/* argument lambda -> the holds of its call */
    NodeSet         *reported;
    Iron_BlockReads *read_in_place; /* see iron_borrow_blocks_note() */
    NodeSet         *block_reported;/* blocks already reported in this function */
    bool             blocks;        /* the program has `drop` or `copy` blocks */
    const Iron_Node *decl;          /* the function walked */
    struct ClashSet *collect;       /* set: nothing is reported, the clashes of `decl` are listed */
    bool             known;         /* with `collect`: it starts from the clashes of the last pass (compute_clashes) */
    int              later;         /* lambdas and tasks entered that run at another time */
    bool             clash_later;   /* clash_add: the callee's clash placed here has Clash.later */
    int              asked_later;   /* of those: lambdas only called by name, while every
                                     * one entered is (lambda_called_only): the calls
                                     * read the body, where the callers are asked */
    BoundWalk        bound;         /* lambdas bound to a `val`, read where they run */
    /* Views (#2228): see view_round(). */
    bool             saw_view;      /* the body mentions a view */
    bool             view_pass;     /* the second walk, under the holds of views alone */
    const Iron_Node *callee_next;   /* the callee of the call the walk has just entered */
    bool             names_kept;    /* the body names a function other than to call it, or a
                                     * global: only then is there work for kept_functions */
    bool             unknown_event; /* report_unknown, or report_given_held for a change that may be
                                     * of another object, is asking for its door (#2963) */
    ViewsLive       *views_live;    /* event -> the views read after it that it may change */
    /* A declaration, a pattern, a loop or an expression -> what ends
     * there without an expression of its own, and the views read after it
     * that its `drop` blocks may change (#3130). `ending`: the one whose
     * blocks are being compared, for the report. */
    ViewsEnded      *views_ended;
    const Iron_ViewEnd *ending;
    Iron_KeptOperand *kept_operands;   /* stb_ds, once `kept_read` is set */
    bool             kept_read;
    ViewsLive       *views_given;   /* argument -> the views it may be (view_is_given) */
    ViewsLive       *lambda_views;  /* view parameter of a lambda -> the views a callee gives it */
    /* The lambda bound to a `val` that the second walk reads where it runs
     * with nothing held, or NULL: see views_live_at(). */
    const Iron_Node *own_views;
    ViewHold        *view_holds;    /* where a view was taken -> its hold (origin NULL: none) */
    /* `m[i]` with `m` a view, or a `for` loop over a view -> where the
     * values the view may hold there were made (view_element, #2721). */
    ViewElements    *view_elements;
    /* The same pairs, for the values that are the result of a call that
     * was given the view (Fact.part): a view of something under it. */
    ViewElements    *part_elements;
    ViewsLive       *views_named;   /* where a view was taken -> its holds under them */
    ViewsLive       *views_read;    /* where a view was taken -> its holds, one for each
                                     * view a name in it may be (read_site) */
    ElementPlaces   *element_places; /* such a node -> the places of the element */
    /* Such a node -> the holds of the views it may be an element of that
     * are views of a part (the result of a call): where the element lies
     * has no name (element_parts_add). */
    ViewsLive       *element_parts;
    MayChange       *may_change;    /* an event, where a view was taken, of a part -> view_may_change() */
    bool             in_element;    /* some call holds bytes in an element of a view (element_held) */
    NodeSet         *lent_args;     /* the arguments held as Hold.turned */
    MayChange       *told_live;     /* the pairs view_is_live() has held */
    MayChange       *told_given;    /* an operand and where a view was taken: view_is_given() */
    bool             elements_placed;  /* element_places holds every pair told so far */
    bool             placing_elements; /* it is being filled */
    Iron_Symbol    **made_symbols;  /* stb_ds, each malloc'd: the roots of view parameters */
    /* view_may_change() asks direct_change() about one statement: nothing
     * is reported or listed, `probe_hit` is the answer. */
    bool             probing;
    bool             probe_hit;
    /* note_clashes() is given a change that only a view minds: the other
     * holds are passed over. With `routed_at`, the change is one that call
     * (or block) makes through an interface, and a pointer to an element
     * and a loop over a view parameter whose variable is read after it mind
     * that as well (routed_held, #2376, #2726, #2788). */
    bool             views_only;
    const Iron_Node *routed_at;
    bool             change_routed; /* value_change_met() is given a change made through an interface */
    /* A function value of an origin the code does not show (#2376): the
     * nodes asked (1: runs one, 2: does not), and the locals of the
     * function that something else may refer to (unknown_reaches). */
    NodeSet         *unknown_runs;
    /* The site being read is read again with a name standing for one of
     * the views it may be (read_site, #2427): a loop adds its hold to those
     * of its body (`for_more`), a lambda the call runs adds the holds of
     * this reading to those it has. */
    bool             again;
    ForMore         *for_more;      /* loop body -> the holds of the other readings (stb_ds) */
    LoopReach       *loop_reach;    /* a loop -> loop_reach_of() (#3283) */
    LoopReach       *loop_quiet;    /* a loop -> quiet_body() */
    LentRoot        *lent_roots;    /* locals that something beside their name may reach */
    bool             lent_scanned;  /* lent_roots is filled */
    /* A clash of a function that is not called here but given, to the
     * function `given_to`, which calls it (value_fn_placed, #2666): said
     * so in a report. */
    const Iron_Node *given_to;
    /* The views the flow says are read after the call that is being placed
     * (the `own` of call_restructures), for what the call changes through a
     * function it gives (value_change_met, #2666). */
    const Hold      *call_own;
    int              call_own_count;
    /* Not NULL: value_change_met() lists the changes here (stb_ds) and does
     * nothing else: what the body of a lambda changes through functions it
     * gives by name (lambda_givens). */
    struct SunkChange **change_sink;
    /* Lambdas a callee of the call that is read runs with places it says
     * (Clash.calls): read with those arguments under the holds the call
     * gives them (run_pending, #2677). stb_ds. */
    struct PendingRun *pending;
    /* How many readings of a lambda with arguments this function has had
     * (run_bound), and whether the report that they are too many was made. */
    int               readings;
    bool              readings_told;
    /* With it, not NULL: the calls of a function the function walked was
     * given that the body of the lambda makes through a callee, each with
     * its arguments (stb_ds): `func() { ap1(q, o) }` calls `q` with `o`
     * (lambda_givens, #2697). */
    struct ParamCall  **param_sink;
    /* While what a closure gives is listed (lambda_givens): the lambdas its
     * body names and which of those names the listing read with the places
     * the lambda is run with (#2909, #2911). */
    struct GivenRead  *given_read;
    /* A record was not followed because it is more than VALUE_DEPTH_MAX
     * functions deep (call_record_meets, run_changes). */
    bool               value_cut;
    /* The object the handle given beside is to, where a call of a function
     * value gives one that has no name (value_call_gives). */
    const Iron_Type   *beside_object;
} Structural;

static bool already_e0370(const Structural *c, const Iron_Node *at);

/* ── Types ───────────────────────────────────────────────────────────────── */

static const Iron_Type *expr_type(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX:
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL:
            return ((const Iron_ExprNode *)e)->resolved_type;
        default:
            return NULL;
    }
}

/* The type behind a nullable, a pointer or an `rc` handle. */
static const Iron_Type *reached(const Iron_Type *t) {
    for (int i = 0; t && i < 8; i++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else break;
    }
    return t;
}

static bool is_growable_list(const Iron_Type *t) {
    t = reached(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

/* The list a `shared [T]` handle holds in its `items` field; NULL for any
 * other type. */
static const Iron_Type *rc_list_items(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const Iron_Type *in = t && t->kind == IRON_TYPE_RC ? t->rc.inner : NULL;
    if (!in || in->kind != IRON_TYPE_OBJECT || !in->object.decl || !in->object.decl->name ||
        strncmp(in->object.decl->name, "__RcList__", 10) != 0)
        return NULL;
    const Iron_ObjectDecl *od = in->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, "items") == 0) return f->resolved_type;
    }
    return NULL;
}

static bool is_table(const Iron_Type *t) {
    t = reached(t);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    return strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0;
}

/* A map whose `get` and whose loop lend the value where the table keeps it
 * (iron_hir_map_get_lends, hir.c). Any other map hands out a copy. */
static bool table_lends(const Iron_Type *t) {
    t = reached(t);
    return is_table(t) && t->object.elem2 && strcmp(t->object.decl->name, "Map") == 0 &&
           iron_type_map_value_lends(t->object.elem2);
}

static bool is_handle(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC);
}

/* A `StringBuilder` where it lies, or an optional one (string.iron): three words, of which the
 * first is the address of a buffer that every method which adds to the
 * builder may move, and that `finish()` gives to the String it returns. */
static bool is_builder(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "StringBuilder") == 0;
}

/* The methods of a builder that change it under a copy of its bytes or a
 * view of its buffer: what E0370 takes to change a builder that is named
 * (view_check.c). `commit(n)` moves nothing and `len()` and `bytes()` read. */
static bool is_builder_change(const Iron_MethodCallExpr *mc) {
    switch ((int)mc->intrinsic) {
        case IRON_INTR_SB_PUSH_BYTE: case IRON_INTR_SB_PUSH_BYTES: case IRON_INTR_SB_PUSH_STR:
        case IRON_INTR_SB_PUSH_INT: case IRON_INTR_SB_PUSH_UINT: case IRON_INTR_SB_SPARE:
        case IRON_INTR_SB_RESERVE: case IRON_INTR_SB_FINISH: case IRON_INTR_SB_CLEAR:
            return true;
        default:
            return false;
    }
}

/* Does a value of this type hold a builder that a function given the value
 * reaches where its caller has it: the value is a builder, or an object, an
 * optional, a tuple, an array or a list that holds one? Such a value is
 * never copied (a builder is `nocopy`): a parameter of this type is lent
 * where it lies, and the elements of a list are the caller's. */
static bool lends_builder(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return lends_builder(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return lends_builder(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (lends_builder(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return false;
            if (is_builder(t)) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (f && f->kind == IRON_NODE_FIELD && lends_builder(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* Does a value of this type hold a list whose elements own memory or are
 * read in the buffer of that list? A function that is given the value by
 * value has the lists of its caller: the call pins them and keeps none of
 * their elements (#2966). A type that is not known is taken to. */
static bool lends_elements_in(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return lends_elements_in(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 ? !t->array.elem || !iron_type_is_numeric(t->array.elem)
                                     : lends_elements_in(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (lends_elements_in(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_INTERFACE:
            return true;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (!f || f->kind != IRON_NODE_FIELD || lends_elements_in(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* The same for the parameter of a function: not a handle or a view, which
 * are the caller's place, nor a value that holds a builder, which is lent
 * where it lies. Only a value the call lends: one whose lists are all in
 * arrays stored where they sit is copied with them (type_is_lent_kind in
 * hir_to_lir.c asks the same). */
static bool lends_elements(const Iron_Type *t) {
    if (!t || is_handle(t) || t->kind == IRON_TYPE_VIEW || lends_builder(t, 0)) return false;
    return (iron_type_owns_list(t) || iron_type_holds_interface(t) || iron_type_nocopy_part(t)) &&
           lends_elements_in(t, 0);
}

/* How a call lends a value of this type that is given by value, for a view
 * of something in it: LENT_ELEMENTS, as lends_elements() says;
 * LENT_IN_PLACE, an object declared `nocopy` (or an optional one), which the
 * callee reads where the caller has it, with nothing of it kept and none of
 * its lists pinned; 0, a value the call keeps whole, or one that is the
 * caller's place anyway (a handle, a view, a value that holds a builder).
 * An object with a `nocopy` part is no `nocopy` object: the call guards it. */
enum { LENT_IN_PLACE = -1, LENT_ELEMENTS = 1 };

static int lent_mode(const Iron_Type *t) {
    if (!t || is_handle(t) || t->kind == IRON_TYPE_VIEW || lends_builder(t, 0)) return 0;
    const Iron_Type *o = t;
    while (o && o->kind == IRON_TYPE_NULLABLE) o = o->nullable.inner;
    if (o && o->kind == IRON_TYPE_OBJECT && o->object.decl && o->object.decl->is_nocopy)
        return LENT_IN_PLACE;
    return lends_elements(t) ? LENT_ELEMENTS : 0;
}

/* Does a value of this type own memory that replacing it gives back: a
 * string, a list, a map or a set, a builder, a function value, an interface
 * value, a `shared` or `weak` handle, and an object, an optional, an array
 * of fixed size or an enum that holds one? A copy of the bytes of such a value, which
 * is what the variable of a `for` loop is, refers to that memory. A number,
 * a Bool, a checked pointer and a view own none; a type that is not known is
 * taken to. */
static bool gives_back(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_PTR:
        case IRON_TYPE_SIMD: case IRON_TYPE_VIEW: case IRON_TYPE_ERROR:
            return false;
        case IRON_TYPE_NULLABLE:
            return gives_back(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 || gives_back(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (gives_back(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return true;
            if (!ed->has_payloads) return false;
            if (!t->enu.variant_payload_types || iron_type_enum_has_boxed_payload(t)) return true;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                if (ev && ev->payload_count > 0 && !pts) return true;
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (gives_back(pts[k], depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return true;
            /* Its fields are numbers, and one of them is its buffer (#2344). */
            if (is_builder(t)) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (!f || f->kind != IRON_NODE_FIELD || gives_back(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return !iron_type_is_numeric(t);
    }
}

/* ── Places ──────────────────────────────────────────────────────────────── */

/* A step of a path from a list, or from an array of fixed size, to one of
 * its elements: `xs[i]`, and the variable of a `for` loop over `xs`. The
 * index is not part of the place. One element is not told from another:
 * `xs[0]` and `xs[1]` are the same place, since a loop variable is some
 * element and an index names another element once the list has grown. No
 * field has this name. */
static const char ELEMENT[] = "[..]";

/* Can a value of this type hold, at any depth, a value of a type that holds
 * itself: does a path from it have no end? (A list or an optional value of
 * the type in it, a `shared` handle to one.) A type that is not known, or
 * whose fields are not, is taken to. Kept for the program. */
enum { HOLDS_OPEN = 1, HOLDS_NOT, HOLDS_ITSELF };
static _Thread_local struct { const Iron_ObjectDecl *key; char value; } *g_holds_itself;

static bool holds_itself(const Iron_Type *t) {
    if (!t) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return holds_itself(t->nullable.inner);
        case IRON_TYPE_ARRAY:    return holds_itself(t->array.elem);
        case IRON_TYPE_VIEW:     return holds_itself(t->view.elem);
        case IRON_TYPE_RC:       return holds_itself(t->rc.inner);
        case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_PTR:
        case IRON_TYPE_WEAK_RC:
            return true;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_itself(t->tuple.elem_types[i])) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return true;
            if (!ed->has_payloads) return false;
            if (!t->enu.variant_payload_types || iron_type_enum_has_boxed_payload(t)) return true;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (!pts || holds_itself(pts[k])) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            if (t->object.elem || t->object.elem2)
                return (t->object.elem && holds_itself(t->object.elem)) ||
                       (t->object.elem2 && holds_itself(t->object.elem2));
            if (od->generic_param_count > 0) return true;
            ptrdiff_t at = hmgeti(g_holds_itself, od);
            if (at >= 0) return g_holds_itself[at].value != HOLDS_NOT;
            hmput(g_holds_itself, od, HOLDS_OPEN);
            bool itself = false;
            for (int i = 0; !itself && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                itself = !f || f->kind != IRON_NODE_FIELD ||
                         holds_itself(f->resolved_type ? f->resolved_type : f->field_type_cached);
            }
            hmput(g_holds_itself, od, itself ? HOLDS_ITSELF : HOLDS_NOT);
            return itself;
        }
        default:
            return false;
    }
}

bool iron_borrow_type_holds_itself(const Iron_Type *t) { return holds_itself(t); }

static bool is_element_step(const char *step) { return step == ELEMENT; }

/* The last step of a path that was cut (#1738): one step or more that are
 * not known. The place is somewhere under the steps before it, never the
 * place they name. A place without a name for such a path had no hold and
 * no effect, and what it was a place of was changed under a loop or a view
 * without a word. So a comparison of two places asks whether they may be
 * what is asked (may_be_prefix, may_be_same, may_hold_element_to), and
 * where the answer would let a program through, whether they are
 * (is_prefix_known, same_place_known). As a name in a message it makes
 * `a.b...`. */
static const char CUT_STEP[] = "..";

static bool is_cut_step(const char *step) { return step == CUT_STEP; }

static bool path_is_cut(const char *const *path, int depth) {
    return depth > 0 && is_cut_step(path[depth - 1]);
}

/* One step more, when the path has fewer than `max` (at most
 * PLACE_WRITTEN); the path is cut there otherwise. */
static void path_push(const char **path, int *depth, const char *step, int max) {
    if (path_is_cut(path, *depth)) return;
    path[*depth] = *depth < max ? step : CUT_STEP;
    (*depth)++;
}

/* `stored` and `lent` of a path that may be cut. An element that is the
 * first step left out is known: the list is the place the kept steps name.
 * What was counted further down is somewhere there. (`lent` lets a change
 * through that is stored before it: the first step it may be.) */
static void path_counts(const char *const *path, int depth, int *stored, int *lent) {
    if (*stored > STORED_FAR) *stored = STORED_FAR;
    if (!path_is_cut(path, depth)) return;
    if (*stored > depth) *stored = STORED_FAR;
    if (*lent > depth) *lent = depth;
}

/* The path keeps its first `max` steps. */
static void path_cut(const char **path, int *depth, int max, int *stored, int *lent) {
    if (*depth <= max || (*depth == max + 1 && path_is_cut(path, *depth))) return;
    path[max] = CUT_STEP;
    *depth = max + 1;
    path_counts(path, *depth, stored, lent);
}

static bool place_is_cut(const Place *p) { return path_is_cut(p->path, p->depth); }

/* `part` of a place that was cut. The steps nobody knows come where the path
 * is cut already: `..` says as much, and the place has no part. Or they come
 * before that, and what follows the view goes on past the cut; when it
 * starts there, none of it is known (`past` is then `depth`). */
static void place_part_cut(Place *p) {
    if (!place_is_cut(p)) return;
    /* (Place.within counts as Place.stored does, but for the value itself.) */
    if (p->within > p->depth) p->within = STORED_FAR;
    if (!p->part.from) return;
    int kept = p->depth - 1;
    if (p->part.from - 1 > kept) p->part = (PartPath){ 0, 0, NULL };
    else if (p->part.past > kept) p->part.past = p->depth;
}

/* One step more: `grows` for an element of a growable list. */
static void place_push(Place *p, const char *step, bool grows, int max) {
    if (grows) p->stored = place_is_cut(p) ? STORED_FAR : p->depth + 1;
    path_push(p->path, &p->depth, step, max);
    path_counts(p->path, p->depth, &p->stored, &p->lent);
    place_part_cut(p);
}

static void place_cut(Place *p, int max) {
    path_cut(p->path, &p->depth, max, &p->stored, &p->lent);
    place_part_cut(p);
}

/* `out` goes on with a path of its own `stored`, `lent` and `part`: what a
 * callee names under a parameter, under the argument given for it. */
#define PART_NONE ((PartPath){ 0, 0, NULL })

static void place_extend(Place *out, const char *const *path, int depth, int stored, int within,
                         int lent, PartPath part) {
    int from = out->depth;
    if (stored > 0) out->stored = place_is_cut(out) ? STORED_FAR : from + stored;
    if (within > 0) out->within = from + within;
    place_lent(out, from, lent);
    part_append(&out->part, from, part);
    for (int i = 0; i < depth; i++) path_push(out->path, &out->depth, path[i], PLACE_WRITTEN);
    path_counts(out->path, out->depth, &out->stored, &out->lent);
    place_part_cut(out);
}

static const Iron_Type *global_type(const Iron_Symbol *g);

/* The place as a function keeps it for its callers, or as a reading that
 * goes on names it: with no more steps than such a path may have. */
static void place_grown(Place *p) {
    if (p->depth <= (place_is_cut(p) ? PLACE_KEPT + 1 : PLACE_GROWN)) return;
    const Iron_Type *t = p->behind ? p->behind : p->root_type;
    if (!t && p->root) t = global_type(p->root);
    if (holds_itself(t)) place_cut(p, PLACE_KEPT);
}

/* The paths a callee names, seen under one argument: of a path that is cut
 * there (place_grown) only the first steps are left. With k parts of its own
 * type in a type, k * k of them or more then say one thing, and looking each
 * up among all that was found was most of the time of a check. */
typedef struct {
    /* By root (from ROOT_BESIDE on): how many steps its argument has, once
     * a path was seen to be cut under it; 0 before. */
    signed char under[64];
    struct { uint64_t key; char value; } *seen;   /* stb_ds */
    const char *last;        /* the entry asked before (cut_again_seen), */
    uint64_t    last_hash;   /* and the hash of it without its path */
} CutAgain;

static signed char *cut_under(CutAgain *a, int root) {
    return root >= -8 && root < 56 ? &a->under[root + 8] : NULL;
}

/* How many of the steps of a path are left under the argument of `root`;
 * -1 when they all may be, or that is not known. */
static int cut_again_left(CutAgain *a, int root, const char *const *path, int depth) {
    const signed char *under = cut_under(a, root);
    if (!under || *under == 0 || *under >= PLACE_KEPT) return -1;
    return *under + depth > (path_is_cut(path, depth) ? PLACE_KEPT + 1 : PLACE_GROWN)
               ? PLACE_KEPT - *under : -1;
}

/* The path of an entry with the steps that are left of it. */
static void cut_again_reduce(int left, const char **path, int *depth, int *stored) {
    for (int i = left; i < PLACE_MAX; i++) path[i] = NULL;
    *depth = 0;
    if (*stored > left + 1) *stored = STORED_FAR;
}

/* `h` with the bytes from `at` to `end`. (A padding byte that differs costs
 * a look-up.) */
static uint64_t cut_again_hash(uint64_t h, const char *at, const char *end) {
    for (uint64_t i = 1; at < end; i++) {
        uint64_t word = 0;
        size_t size = (size_t)(end - at) < sizeof(word) ? (size_t)(end - at) : sizeof(word);
        memcpy(&word, at, size);
        at += size;
        if (word == 0) continue;
        h = (h ^ word ^ (i << 56)) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

static bool cut_again_known(CutAgain *a, uint64_t h) {
    if (hmgeti(a->seen, h) >= 0) return true;
    hmput(a->seen, h, 1);
    return false;
}

#define CUT_AGAIN_HASH 0xcbf29ce484222325ull

/* Was an entry seen that says the same under that argument, where `left`
 * steps are left of its `path`? The entry is the `size` bytes at `what`,
 * with `path`, `depth` and `stored` in it, in that order. What it says
 * beside them is most often what the one before it says, and an entry is
 * long: it is hashed again only where it differs. */
static bool cut_again_seen(CutAgain *a, int left, const void *what, size_t size,
                           const char *const *path, const int *depth, const int *stored) {
    const char *entry = what;
    const size_t part[4][2] = {
        { 0, (size_t)((const char *)path - entry) },
        { (size_t)((const char *)(path + PLACE_MAX) - entry), (size_t)((const char *)depth - entry) },
        { (size_t)((const char *)(depth + 1) - entry), (size_t)((const char *)stored - entry) },
        { (size_t)((const char *)(stored + 1) - entry), size },
    };
    bool same = a->last != NULL;
    for (int i = 0; same && i < 4; i++)
        same = memcmp(a->last + part[i][0], entry + part[i][0], part[i][1] - part[i][0]) == 0;
    if (!same) {
        a->last_hash = CUT_AGAIN_HASH;
        for (int i = 0; i < 4; i++)
            a->last_hash = cut_again_hash(a->last_hash, entry + part[i][0], entry + part[i][1]);
    }
    a->last = entry;
    int counted = *stored > left + 1 ? STORED_FAR : *stored;
    uint64_t h = cut_again_hash(a->last_hash, (const char *)&counted, (const char *)(&counted + 1));
    return cut_again_known(a, cut_again_hash(h, (const char *)path, (const char *)(path + left)));
}

/* The place `p` of an entry with a path of `depth` steps, as the callers
 * get it: cut when it grew. */
static void cut_again_place(CutAgain *a, int root, const char *const *path, int depth, Place *p) {
    int extended = p->depth;
    if (extended == depth) return;
    bool whole = !place_is_cut(p) && !path_is_cut(path, depth);
    place_grown(p);
    signed char *under = cut_under(a, root);
    if (under && whole && p->depth != extended) *under = (signed char)(extended - depth);
}

/* The steps of `p` after its first `from`, appended to `path`. */
static void path_rest(const Place *p, int from, const char **path, int *depth) {
    if (place_is_cut(p) && p->depth <= from) {
        path_push(path, depth, CUT_STEP, PLACE_WRITTEN);
        return;
    }
    for (int i = from; i < p->depth; i++) path_push(path, depth, p->path[i], PLACE_WRITTEN);
}

static bool place_of(const Iron_Node *e, Place *out);
static const Iron_FuncDecl *direct_callee(const Iron_CallExpr *ce);
static bool global_copy_followed(const Iron_Node *copy_decl, const Iron_Symbol *copy,
                                 const Iron_Symbol *global);
static bool is_global_copy(const Iron_Node *n);

static bool is_view(const Iron_Type *t) { return t && t->kind == IRON_TYPE_VIEW; }

/* An array of fixed size or a bounded vector whose elements own memory: a
 * `for` loop over it holds it for element_change() and against its
 * replacement (Hold.fixed, start_for). */
static bool is_owning_fixed(const Iron_Type *t) {
    /* An optional one is the same array where it is named before the check
     * that narrows it: the argument given for a parameter the callee
     * checks and then iterates (#2756). */
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size >= 0 && gives_back(t->array.elem, 0);
}
static bool view_var_is_bound_once(const Iron_Node *decl);
static bool view_param_assigned(const Iron_Node *param);
static _Thread_local const Iron_BorrowSummaries *g_effect_summaries;
/* What the view check keeps between the functions of one program
 * (Iron_ViewLive.memo). */
static _Thread_local void *g_view_memo;

/* ── A view that has no one name (#2427) ──────────────────────────────────
 *
 * Every rule here names a view by the one list it is a view of
 * (view_origin_of). A `var` view that is assigned has none: it is a view of
 * one list on one path and of another on another (`if c { m = gs.view_mut() }`,
 * and the `var` a `match` that gives a view is written into). The rules
 * gave up there, so a write through such a view, a loop over it, an element
 * of it lent to a call and the view given to a callee that writes through
 * its parameter were compared with nothing.
 *
 * The flow of view_check.c knows, where the view is named, each view it may
 * be there (Iron_ViewLive.named). So a piece of a walk that names such a
 * view (a statement, a call, the head of a loop: a "site") is read once
 * more for each of them, with the name standing for that view as a `val`
 * bound to it would: view_origin_of() goes on from where the view was made
 * (`g_picks`). Each rule then does for the `var` what it does for a `val`
 * view of each list, with the same comparisons and the same messages, and
 * a site that names two such views is read for each pair. What a reading
 * finds is added to what the others found; nothing is taken away. */
typedef struct {
    const Iron_Node *at;
    const Iron_Node *as;       /* where the view was made, or */
    const struct ViewGiven *given; /* the view a callee gives the parameter of a lambda */
    /* The name holds the result of a call that was given the view made at
     * `as`: a view of that, or of something stored under it (Fact.part). */
    bool part;
} ViewPick;
/* The name `at`, read as the view made at `as` (stb_ds, a stack; the
 * entries from g_pick_base on are in force). */
static _Thread_local ViewPick *g_picks;
static _Thread_local int       g_pick_base;
/* How many times a name was read as a pick. */
static _Thread_local unsigned  g_pick_uses;
/* The walk of a function body that is going on: the views its callees give
 * the view parameters of its lambdas (Structural.lambda_views). Such a
 * parameter is read as each of them, as a `var` view is read as each view
 * it may be. */
static _Thread_local struct ViewsLive **g_lambda_given;
/* Set while a site is read: the names view_origin_of() could not follow
 * are listed here (stb_ds). */
static _Thread_local const Iron_Node ***g_probe;

static const ViewPick *view_pick_of(const Iron_Node *at) {
    for (int i = (int)arrlen(g_picks) - 1; i >= g_pick_base; i--)
        if (g_picks[i].at == at) return &g_picks[i];
    return NULL;
}

static const Iron_Node *view_pick_part(const Iron_Node *at, bool *part) {
    const ViewPick *pick = view_pick_of(at);
    if (pick && pick->as) g_pick_uses++;
    if (pick && pick->as && pick->part && part) *part = true;
    return pick ? pick->as : NULL;
}

static void view_unnamed(const Iron_Node *at) {
    if (!g_probe) return;
    for (int i = 0; i < (int)arrlen(*g_probe); i++)
        if ((*g_probe)[i] == at) return;
    arrput(*g_probe, at);
}

/* Around what is read for another function, or kept for every reading of
 * this one: no name stands for a view, and none is listed. */
typedef struct { int base; const Iron_Node ***probe; struct ViewsLive **given; } PickScope;

static PickScope picks_off(void) {
    PickScope s = { g_pick_base, g_probe, g_lambda_given };
    g_pick_base = (int)arrlen(g_picks);
    g_probe = NULL;
    g_lambda_given = NULL;
    return s;
}

static void picks_on(PickScope s) {
    g_pick_base = s.base;
    g_probe = s.probe;
    g_lambda_given = s.given;
}

/* What a view is a view of (#2204). A view is two words, a pointer into the
 * buffer of its source and a length: a loop over it reads the elements
 * where the source has them, and a write through a `ViewMut` is a write of
 * the source's element. So a view-typed expression is named by its source:
 *
 *   - `xs.view()`, `xs.view_mut()`: `xs`; `v.slice(a, b)`, `m.as_view()`:
 *     what `v` or `m` is a view of;
 *   - a local `val v = <view>`: what its initializer is a view of (a `val`
 *     is never given another view), and a local `var` that nothing in the
 *     program assigns or gives to a `var` parameter
 *     (view_var_is_bound_once);
 *   - a call of a function or a method the program names that returns a
 *     view: its one view or list argument, which is where the result comes
 *     from (E0369, view_check.c);
 *   - a view parameter: the parameter itself, which the caller's argument
 *     is placed for (effect_place).
 *
 * The result is an expression that is not a view (the list or the array),
 * or a parameter of a view type. NULL when the source is not one of these:
 * a `var` view that is assigned, which is a view of one list or another; the bytes of a String or
 * of a builder and `spare()`, which no list holds (view_hold follows them
 * to the String and the builder, `text`); the result of a
 * function value; a view chosen by an `if` or a `match`. No loop is held
 * for those (see "Not followed" in BORROW-CHECK.md); a view is, by the
 * flow, and so is a view of a part of one of its elements
 * (view_holds_named, #2721). */
/* The element type of what a `for` loop is over: a list, or a view. */
static const Iron_Type *loop_elem(const Iron_Type *t) {
    return is_view(t) ? t->view.elem : reached(t)->array.elem;
}

/* `text`: the bytes of a String, the spare room of a list and the bytes
 * and the spare room of a builder are followed to the String, the list and
 * the builder as well, for the hold of a view (view_hold): no loop is held
 * by them. */
static const Iron_Node *view_origin_of(const Iron_Node *e, bool text, bool *called) {
    for (int steps = 0; e && steps < (1 << 20); steps++) {
        if (!is_view(expr_type(e))) return e;
        Iron_Node **args = NULL;
        const Iron_Node *method = NULL;
        if (e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (mc->intrinsic == IRON_INTR_LIST_VIEW || mc->intrinsic == IRON_INTR_LIST_VIEW_MUT ||
                mc->intrinsic == IRON_INTR_VIEW_SLICE || mc->intrinsic == IRON_INTR_VIEW_AS_READ ||
                (text && (mc->intrinsic == IRON_INTR_STRING_BYTES ||
                          mc->intrinsic == IRON_INTR_LIST_SPARE ||
                          mc->intrinsic == IRON_INTR_SB_BYTES ||
                          mc->intrinsic == IRON_INTR_SB_SPARE))) {
                e = mc->object;
                continue;
            }
            if (mc->intrinsic != IRON_INTR_NONE) return NULL;
            args = mc->args;
            method = iron_borrow_callee_of(g_effect_summaries, e);
            if (!method && mc->object)
                method = iron_borrow_interface_signature(reached(expr_type(mc->object)), mc->method);
            /* A reader's own bytes, as those of a builder. */
            if (iron_method_lends_receiver(method)) {
                if (!text) return NULL;
                e = mc->object;
                continue;
            }
        } else if (e->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
            /* A function the code names, and a function value: every
             * function that can be behind one is held to the rule of a
             * signature (E0369, also a lambda: #2640), so its result
             * comes from its one view, String or list parameter (#2682). */
            if (ce->desugared || ce->is_primitive_cast || !ce->callee) return NULL;
            args = ce->args;
        } else if (e->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (d && d->kind == IRON_NODE_PARAM && view_param_assigned(d)) {
                /* A `var` view parameter that the function assigns, or
                 * gives to a callee that does: the view it is read as
                 * here, which is the caller's where the reading is the
                 * parameter by its name. */
                const Iron_Node *as = view_pick_part(e, called);
                if (!as) {
                    view_unnamed(e);
                    return NULL;
                }
                const Iron_Symbol *named = as->kind == IRON_NODE_IDENT
                                               ? ((const Iron_Ident *)as)->resolved_sym : NULL;
                if (named && named->decl_node == d) return e;
                e = as;
                continue;
            }
            if (d && d->kind == IRON_NODE_PARAM) {
                /* The view parameter of a lambda that a callee gives views
                 * to: read as each of them (read_site). */
                if (g_probe && g_lambda_given && hmlen(*g_lambda_given) && !view_pick_of(e) &&
                    hmgeti(*g_lambda_given, d) >= 0)
                    view_unnamed(e);
                return e;
            }
            if (d && d->kind == IRON_NODE_VAR_DECL) {
                /* A `var` that nothing assigns is bound once, as a `val`. */
                const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
                if (vd->is_global) return NULL;
                if (!vd->init || !view_var_is_bound_once(d)) {
                    /* One that is assigned: the view it is read as here
                     * (g_picks), or no name. */
                    const Iron_Node *as = view_pick_part(e, called);
                    if (!as) {
                        view_unnamed(e);
                        return NULL;
                    }
                    e = as;
                    continue;
                }
                e = vd->init;
                continue;
            }
            if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            if (vd->binding_count > 0 || vd->is_global || !vd->init) return NULL;
            e = vd->init;
            continue;
        } else {
            return NULL;
        }
        /* The one view, list or String argument the result borrows, counted
         * as the declaration of the callee was (#2681). */
        int at;
        if (iron_borrow_view_result_sources(e, method, &at, 1) != 1) return NULL;
        /* (A view of something stored under the argument, when its type
         * can hold such a thing.) */
        if (called && iron_borrow_part_yields(expr_type(args[at]), expr_type(e))) *called = true;
        e = args[at];
    }
    return NULL;
}

static const Iron_Node *view_origin(const Iron_Node *e) { return view_origin_of(e, false, NULL); }

/* For the rule of the variable of a loop (note_loop in borrow_operands.c):
 * the two rules name a view by one source. */
const Iron_Node *iron_borrow_view_origin(const Iron_Node *e) {
    PickScope scope = picks_off();
    const Iron_Node *origin = view_origin(e);
    picks_on(scope);
    return origin;
}

/* The same with the bytes of a String or a builder and the spare room of
 * a list followed to what they are taken of (#2674). */
const Iron_Node *iron_borrow_view_source(const Iron_Node *e) {
    PickScope scope = picks_off();
    const Iron_Node *origin = view_origin_of(e, true, NULL);
    picks_on(scope);
    return origin;
}

static const Iron_Node *view_list_of(const Iron_Node *e, bool *fixed, bool *called);

/* The list or the array a view-typed expression is a view of, when B3 can
 * name it: view_origin(), which must be a list or an array (not a String),
 * or a view parameter, which is a view of a list of the caller's that this
 * function cannot see and is taken as a growable one, the kind that moves.
 * `*fixed`: an array of fixed size or a bounded vector. */
static const Iron_Node *view_list(const Iron_Node *e, bool *fixed) {
    return view_list_of(e, fixed, NULL);
}

/* `*called` (or NULL) is set when the view came out of a call that may have
 * returned a view of something under the list or the array. */
static const Iron_Node *view_list_of(const Iron_Node *e, bool *fixed, bool *called) {
    const Iron_Node *o = view_origin_of(e, false, called);
    const Iron_Type *t = o ? expr_type(o) : NULL;
    *fixed = false;
    if (!t) return NULL;
    if (is_view(t)) {
        /* (The parameter of a lambda, read as a view it is given.) */
        const ViewPick *pick = (int)arrlen(g_picks) > g_pick_base ? view_pick_of(o) : NULL;
        if (pick && pick->given) *fixed = pick->given->fixed;
        return o;
    }
    if (t->kind != IRON_TYPE_ARRAY) return NULL;
    *fixed = t->array.size >= 0;
    return o;
}

/* The variable of `for g in xs`, with `xs` a list or an array whose
 * elements are stored in place and that has a place of its own: `g` is
 * the element the loop is at, so `g.list` is a list inside `xs`. Not for
 * elements that are handles: the object behind one is not inside `xs`. */
static bool loop_variable_place(const Iron_Ident *id, Place *out) {
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_FOR) return false;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
    if (fs->is_comptime || !fs->iterable || !fs->var_name || fs->var_name2 ||
        strcmp(fs->var_name, id->name) != 0)
        return false;
    const Iron_Type *t = expr_type(fs->iterable);
    const Iron_Type *elem;
    bool fixed;
    if (is_view(t)) {
        /* A loop over a view reads the elements of what it is a view of. */
        if (!view_list(fs->iterable, &fixed)) return false;
        elem = t->view.elem;
    } else if (t && t->kind == IRON_TYPE_ARRAY) {
        elem = t->array.elem;
        fixed = t->array.size >= 0;
    } else {
        return false;
    }
    if (is_handle(elem) || (elem && elem->kind == IRON_TYPE_NULLABLE)) return false;
    if (!place_of(fs->iterable, out)) return false;
    place_push(out, ELEMENT, !fixed, PLACE_WRITTEN);
    return true;
}

/* ── A lambda read with its arguments (#2677) ────────────────────────────── */

/* `val l = func(x: shared Book, y: shared Book) { x.both(y) }`, `l(b, b)`:
 * in the body `x` and `y` are two roots, and nothing is wrong with it until
 * both are `b`. A function with a name says that to its callers as a clash
 * (#1765); a lambda has no callers but the calls of the function it is
 * written in, so where one of those runs it with arguments that are places
 * (a call by the name of its `val`; a callee that calls what it is given
 * with places it says, Clash.calls) the body is read once more with each
 * parameter standing for the place of its argument, and the rule compares
 * what it compares anywhere. The parameters that stand for a place are
 * those that are a root of a function with a name (effect_root_named): a
 * handle, a view (the place is what the argument is a view of), a value
 * that holds a builder. In force for place_of() and view_source_hold(),
 * innermost last; none while another function is read. */
typedef struct {
    const Iron_Node *param;    /* of the lambda */
    Place            place;    /* of the argument, in the function walked */
    bool             view;     /* the argument is a view of `place` */
    ViewOf           view_of;
    bool             owns;
    const Iron_Type *elem;
    /* The parameter is a function and stands for the function it is given:
     * a function by name (its declaration), a lambda of the function
     * walked, or a function parameter of the function walked (that
     * parameter). `place` says nothing then. */
    const Iron_Node *fn;
    Iron_Span        span;     /* of the argument */
    /* The lambda the parameter is of: the entries a reading of a lambda
     * depends on are its own and those of the lambdas it is written in. */
    const Iron_Node *owner;
    /* The parameter stands for nothing in this reading (its argument is no
     * place the function names), under a reading of the same lambda in
     * which it stood for something: `h(func(x) { h(g, made()) }, b)`. */
    bool             none;
    /* With `fn` a lambda: how many entries the table had where the lambda
     * was given, which is what its body may name (subst_restore). */
    int              env;
} Subst;

static _Thread_local Subst *g_subst;   /* stb_ds */

/* The table `was` is in force again: the one a reading in between filled
 * goes with its buffer. */
static void subst_back(Subst *was) {
    arrfree(g_subst);
    g_subst = was;
}

/* The call that runs the lambda whose body is read with its arguments, for
 * a report made in that body (subst_note). */
static _Thread_local Iron_Span   g_subst_span;
static _Thread_local const char *g_subst_label;

static const Subst *subst_of(const Iron_Symbol *sym) {
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_PARAM) return NULL;
    for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--)
        if (g_subst[i].param == sym->decl_node) return g_subst[i].none ? NULL : &g_subst[i];
    return NULL;
}

/* What a function-typed expression is, where a function parameter of a
 * lambda that is read with its arguments stands for what it was given:
 * iron_borrow_function_value() otherwise. */
static const Iron_Node *function_value(const Iron_Node *e) {
    const Iron_Node *d = iron_borrow_function_value(e);
    if (!g_subst || !d || d->kind != IRON_NODE_PARAM) return d;
    for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--)
        if (g_subst[i].param == d) return g_subst[i].fn && !g_subst[i].none ? g_subst[i].fn : d;
    return d;
}

/* The lambda a name is bound to (iron_borrow_bound_lambda), or the lambda
 * such a parameter stands for. */
static const Iron_Node *bound_lambda(const Iron_Node *e) {
    const Iron_Node *l = iron_borrow_bound_lambda(e);
    if (l || !g_subst || !e || e->kind != IRON_NODE_IDENT) return l;
    const Iron_Node *d = function_value(e);
    return d && d->kind == IRON_NODE_LAMBDA && d != iron_borrow_function_value(e) ? d : NULL;
}

/* The lambda a call runs by its callee: one written there
 * (iron_borrow_called_lambda), or bound_lambda(). */
static const Iron_Node *called_lambda(const Iron_Node *callee) {
    if (callee && callee->kind == IRON_NODE_LAMBDA) return callee;
    return bound_lambda(callee);
}

/* The entries a reading of `lambda` depends on: those of its own
 * parameters and of the parameters of the lambdas it is written in, which
 * are all its body can name. stb_ds, for the caller to free. */
static bool lambda_within(const Iron_Node *lambda, const Iron_Node *o) {
    if (!o || !lambda) return false;
    if (o == lambda) return true;
    Iron_Span in = lambda->span, out = o->span;
    return (out.filename == in.filename ||
            (out.filename && in.filename && strcmp(out.filename, in.filename) == 0)) &&
           (out.line < in.line || (out.line == in.line && out.col <= in.col)) &&
           (out.end_line > in.end_line ||
            (out.end_line == in.end_line && out.end_col >= in.end_col));
}

static Subst *subst_seen_by(const Iron_Node *lambda) {
    Subst *mine = NULL;
    int n = (int)arrlen(g_subst);
    bool few[32], *in = n > 32 ? (bool *)calloc((size_t)n, sizeof(bool)) : few;
    if (!in) return NULL;
    for (int i = 0; i < n; i++) in[i] = lambda_within(lambda, g_subst[i].owner);
    /* And what a lambda that one of them stands for can name: it is run
     * in this reading. */
    for (bool more = true; more;) {
        more = false;
        for (int i = 0; i < n; i++) {
            const Iron_Node *f = in[i] && !g_subst[i].none ? g_subst[i].fn : NULL;
            if (!f || f->kind != IRON_NODE_LAMBDA) continue;
            for (int j = 0; j < n; j++) {
                if (in[j] || !lambda_within(f, g_subst[j].owner)) continue;
                in[j] = true;
                more = true;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (!in[i]) continue;
        /* (An entry under a later one of the same parameter is of a reading
         * of the lambda around this one, and stands for nothing here.) */
        bool under = false;
        for (int j = i + 1; !under && j < n; j++) under = g_subst[j].param == g_subst[i].param;
        if (under) continue;
        /* (Where the argument is written is no part of the state.) */
        Subst one = g_subst[i];
        memset(&one.span, 0, sizeof(one.span));
        arrput(mine, one);
    }
    if (in != few) free(in);
    return mine;
}

/* How many entries the table had where the lambda that `e` is was made
 * or given: now, but for a parameter that stands for a lambda. */
static int lambda_env_of(const Iron_Node *e) {
    int now = (int)arrlen(g_subst);
    const Iron_Node *d = e && e->kind == IRON_NODE_IDENT ? iron_borrow_function_value(e) : NULL;
    if (!d || d->kind != IRON_NODE_PARAM) return now;
    for (int i = now - 1; i >= 0; i--)
        if (g_subst[i].param == d)
            return !g_subst[i].none && g_subst[i].fn && g_subst[i].fn->kind == IRON_NODE_LAMBDA
                       ? g_subst[i].env : now;
    return now;
}

/* `lambda` is run now and was given when the table had `env` entries: a
 * closure names the parameters of the lambdas it is written in as they
 * were there, also when one of those lambdas has been entered again since
 * (`o(w, show, b, a)` with `o` giving a closure over its `p` to `w`, which
 * calls `o` with other handles and that closure). The entries of those
 * parameters above `env` are put under the ones they had. */
static void subst_restore(const Iron_Node *lambda, int env) {
    int n = (int)arrlen(g_subst);
    if (!lambda || env < 0 || env >= n) return;
    for (int j = env; j < n; j++) {
        const Iron_Node *o = g_subst[j].owner;
        if (!o || o == lambda || !lambda_within(lambda, o)) continue;
        bool done = false;
        for (int k = n; !done && k < (int)arrlen(g_subst); k++)
            done = g_subst[k].param == g_subst[j].param;
        if (done) continue;
        Subst was;
        memset(&was, 0, sizeof(was));
        was.param = g_subst[j].param;
        was.owner = o;
        was.none = true;
        for (int k = env - 1; k >= 0; k--) {
            if (g_subst[k].param != g_subst[j].param) continue;
            was = g_subst[k];
            break;
        }
        arrput(g_subst, was);
    }
}

/* A place rooted at a parameter that stands for a place: under that place. */
static void subst_place(Place *p) {
    if (!g_subst) return;
    const Subst *s = subst_of(p->root);
    if (!s || s->fn) return;
    Place n = s->place;
    place_extend(&n, p->path, p->depth, p->stored, p->within, p->lent, p->part);
    n.through_shared = n.through_shared || p->through_shared;
    if (s->place.depth == 0 && !s->view) n.root_is_list_handle = p->root_is_list_handle;
    *p = n;
}

/* The parameters of `lambda` stand for the places of the arguments of
 * `call`, written in `decl`, from here on; how many (subst_push). */
static int subst_args_push(const Iron_Node *decl, const Iron_Node *lambda, const Iron_Node *call,
                           int env);

static void subst_note(Iron_BorrowFunc *fn) {
    if (g_subst_label && g_subst_span.line != 0)
        iron_borrow_note_step(fn, "related", g_subst_span, g_subst_label);
}

/* Every report of this file says where the lambda it is in was run. */
#define iron_borrow_violation_labeled(fn, ...) \
    (subst_note(fn), (iron_borrow_violation_labeled)(fn, __VA_ARGS__))
#define iron_borrow_violation_always(fn, ...) \
    (subst_note(fn), (iron_borrow_violation_always)(fn, __VA_ARGS__))
#define iron_borrow_violation(fn, ...) \
    (subst_note(fn), (iron_borrow_violation)(fn, __VA_ARGS__))

/* The type a place expression was declared with, where a null check or an
 * `is` test may have narrowed the type it is read with: the type of the
 * binding, of the field in the declaration of its object, or of the element
 * of the list. NULL when it is not known that way. */
static const Iron_Type *declared_type_of(const Iron_Node *e) {
    if (!e) return NULL;
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym || sym->type) return sym ? sym->type : NULL;
        /* (The symbol of a parameter has no type. The variable of a loop has
         * none here: the round keeps the value it found, #2505.) */
        const Iron_Node *d = sym->decl_node;
        return d && d->kind == IRON_NODE_PARAM ? ((const Iron_Param *)d)->resolved_type : NULL;
    }
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        const Iron_Type *ot = fa->object ? reached(expr_type(fa->object)) : NULL;
        if (!ot || ot->kind != IRON_TYPE_OBJECT || !ot->object.decl || !fa->field) return NULL;
        const Iron_ObjectDecl *od = ot->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[i];
            if (fd && fd->kind == IRON_NODE_FIELD && fd->name && strcmp(fd->name, fa->field) == 0)
                return fd->resolved_type;
        }
        return NULL;
    }
    const Iron_Node *list = NULL;
    if (e->kind == IRON_NODE_INDEX) {
        list = ((const Iron_IndexExpr *)e)->object;
    } else if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->method && strcmp(mc->method, "get") == 0 && mc->arg_count == 1) list = mc->object;
    }
    const Iron_Type *lt = list ? expr_type(list) : NULL;
    if (lt && is_view(lt)) return lt->view.elem;
    return lt && lt->kind == IRON_TYPE_ARRAY ? lt->array.elem : NULL;
}

/* Is `e`, read as a `t`, an optional value or an interface value, stored
 * where the place is (Place.within)? Not a handle, which has what it refers
 * to elsewhere. */
static bool holds_one_of(const Iron_Node *e, const Iron_Type *t) {
    /* What it is read as: an object or an array stored where it sits, or
     * the interface value a method is called on. What lies in the buffer
     * of a list ends with that already (Place.stored).
     * (Asked at every step of every place, and first for that.) */
    if (!e || !t || (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE &&
               t->kind != IRON_TYPE_INTERFACE &&
               !(t->kind == IRON_TYPE_ARRAY && t->array.size >= 0)))
        return false;
    /* (`self`: where the object of a method lies the caller sees.) */
    if (e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->name &&
        strcmp(((const Iron_Ident *)e)->name, "self") == 0)
        return false;
    const Iron_Type *dt = declared_type_of(e);
    if (!dt || (dt->kind != IRON_TYPE_NULLABLE && dt->kind != IRON_TYPE_INTERFACE)) return false;
    return !is_handle(dt);
}

/* Does an assignment of `value` to `target`, a place declared `declared`
 * when that is known, leave a value of its type there (Effect.filled)? */
static bool fills(const Iron_Node *target, const Iron_Type *declared, const Iron_Node *value) {
    if (!value) return false;
    if (!declared) declared = declared_type_of(target);
    while (declared && declared->kind == IRON_TYPE_NULLABLE) declared = declared->nullable.inner;
    if (!declared) return false;
    /* (expr_type() has no type for an array literal.) */
    const Iron_Type *vt = expr_type(value);
    if (value->kind == IRON_NODE_ARRAY_LIT || (vt && vt->kind == IRON_TYPE_ARRAY))
        return declared->kind == IRON_TYPE_ARRAY && declared->array.size >= 0;
    return vt && (vt->kind == IRON_TYPE_OBJECT || vt->kind == IRON_TYPE_TUPLE) &&
           (declared->kind == IRON_TYPE_OBJECT || declared->kind == IRON_TYPE_TUPLE);
}

/* `x`, `x.a.b`, `x.a[i].b`: a binding, fields of objects stored in place
 * and elements of lists stored in place. False for anything else, and for
 * a path that goes through a pointer or an `rc` handle after the first
 * step, which may name another object later. */
/* Set by shared_place(): a step out of a `shared` handle that is not a
 * binding is taken as well. */
static _Thread_local bool g_through_shared;

/* Set by loop_place(): `m.get(k)` is an element of `m` where the map lends
 * the value (table_lends). Only what a loop reads is named that way: the
 * place a statement changes is never reached through a `get` of a map
 * (E0235), and a value lent to a call or a `match` is the rule of the
 * operands' (map_get_lends, borrow_operands.c). */
static _Thread_local bool g_map_values;
/* Counts the steps taken that way: more of them after a place was named
 * says that the place lies in what a map lends (Hold.pinned). */
static _Thread_local unsigned g_map_steps;

static const Iron_Node *matched_param(const Iron_Ident *id);
static bool payload_place(const Iron_Ident *id, Place *out);

/* A view that came out of a call is met with `after` steps gone, on a walk
 * from a place to its root; and what was met, for a path of `depth` steps
 * counted from the root. */
static void part_met(PartPath *tail, int after, const Iron_Type *view) {
    if (tail->past < 0) {
        tail->past = after;
        tail->elem = view->view.elem;
    }
    tail->from = after;
}

static PartPath part_counted(PartPath tail, int depth) {
    PartPath p = { 0, 0, tail.elem };
    if (tail.past >= 0) {
        p.from = depth - tail.from + 1;
        p.past = depth - tail.past;
    }
    return p;
}

/* The steps of an expression, read from the outside in: the last ones are
 * the first of the path. A ring that keeps as many as a path has. */
typedef struct {
    const char *step[PLACE_MAX];
    bool        grows[PLACE_MAX];   /* the step is an element of a growable list */
    int         count;
    int         last_grows;         /* the first such step read, or -1 */
} StepsRead;

static void step_read(StepsRead *r, const char *step, bool grows) {
    r->step[r->count % PLACE_MAX] = step;
    r->grows[r->count % PLACE_MAX] = grows;
    if (grows && r->last_grows < 0) r->last_grows = r->count;
    r->count++;
}

/* The steps after what `out` has; `tail`: the views among them that came
 * out of a call (part_met); `within`: the steps below the value of
 * Place.within, or -1. */
static void place_push_read(Place *out, const StepsRead *r, int within, PartPath tail) {
    int from = out->depth;
    part_append(&out->part, from, part_counted(tail, r->count));
    bool was_cut = place_is_cut(out);
    for (int i = r->count - 1; i >= 0 && !place_is_cut(out); i--)
        place_push(out, r->step[i % PLACE_MAX], r->grows[i % PLACE_MAX], PLACE_WRITTEN);
    /* (Past the cut the steps are not looked at.) */
    if (r->last_grows >= 0 && place_is_cut(out) &&
        (was_cut || from + r->count - r->last_grows > out->depth))
        out->stored = STORED_FAR;
    if (within >= 0) out->within = from + r->count - within + 1;
    place_part_cut(out);
}

/* While the changes of functions are being computed, whether a copy of a
 * global handle is followed is not known: what a callee changes is not
 * final. Copies are then left alone, and the effects are computed again once
 * the changes stand (effects_of). */
static _Thread_local bool         g_copy_pending;
static _Thread_local bool         g_copy_met;

/* ── The stretches of the function that is read (#1826) ──────────────────── */

/* A copy of a global handle that is not followed for its whole block
 * (global_copy_followed) names the object the global names until the global
 * is assigned. borrow_stretch.c numbers the nodes of the function by that,
 * and a reading of the function under STRETCH_COMPARE names the copy as the
 * global, at the copy's own number: two places under one such global are
 * one place when their numbers say so (same_root). */
typedef enum {
    /* What the function does for its callers: a copy made before any
     * assignment is the global they know. */
    STRETCH_LIST,
    STRETCH_COMPARE,
    /* Every copy is named as the global, whatever its number. */
    STRETCH_NAME
} StretchMode;

typedef struct {
    const Iron_Node  *decl;
    StretchMode       mode;
    bool              but_params;   /* iron_borrow_stretches_make() */
    const Iron_Node **globals;      /* stb_ds: those whose mentions are numbered */
    const Iron_Node  *site;         /* the node the walk is at */
} Stretching;

typedef struct {
    struct { const Iron_Node *decl, *global; uintptr_t but_params; } key;
    Iron_Stretches *value;
} StretchesSlot;

static _Thread_local Stretching      *g_stretching;       /* NULL: nothing is numbered */
static _Thread_local StretchesSlot   *g_stretches;        /* stb_ds map */
static _Thread_local Iron_StretchRun *g_stretch_runs;     /* stb_ds */
/* Where the globals are listed that the function has to be read once more
 * for (copies_read): a copy is not followed, or the global is assigned while
 * a list behind it is held. NULL: not listed. */
static _Thread_local const Iron_Node ***g_copies_left;

static void copy_left(const Iron_Node *global) {
    if (!g_copies_left) return;
    for (int i = 0; i < (int)arrlen(*g_copies_left); i++)
        if ((*g_copies_left)[i] == global) return;
    arrput(*g_copies_left, global);
}

static const Iron_Node *target_of(const Iron_BorrowSummaries *table, const Iron_Node *n);

/* Has the program a global `var` that holds a `shared` handle? Without one
 * nobody asks whether every call of a function makes a change. */
static _Thread_local int g_handle_globals;   /* 0: not looked for, 1: no, 2: yes */
static bool is_handle_global(const Iron_Symbol *sym);
static bool handle_globals(void);

/* Is `sym` a global `var` that holds a `shared` handle? */
static bool is_handle_global(const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAR_DECL || !((const Iron_VarDecl *)d)->is_global) return false;
    const Iron_Type *t = sym->type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_RC;
}

static const Iron_Stretches *stretches_of(const Iron_Node *decl, const Iron_Node *global,
                                          bool but_params) {
    StretchesSlot slot;
    memset(&slot, 0, sizeof(slot));
    slot.key.decl = decl;
    slot.key.global = global;
    slot.key.but_params = but_params ? 1 : 0;
    ptrdiff_t at = hmgeti(g_stretches, slot.key);
    if (at >= 0) return g_stretches[at].value;
    /* (Nothing of the reading that asks is in force while it is made.) */
    Stretching *was = g_stretching;
    g_stretching = NULL;
    slot.value = iron_borrow_stretches_make(g_effect_summaries, decl, global, but_params);
    g_stretching = was;
    hmputs(g_stretches, slot);
    return slot.value;
}

static void stretches_forget(void) {
    iron_borrow_sure_forget();
    g_handle_globals = 0;
    for (int i = 0; i < (int)hmlen(g_stretches); i++)
        iron_borrow_stretches_free(g_stretches[i].value);
    hmfree(g_stretches);
    g_stretches = NULL;
    arrfree(g_stretch_runs);
    g_stretch_runs = NULL;
}

/* The lambda, bound to a `val`, is read where `call` runs it. */
static void stretch_run_enter(const Iron_Node *lambda, const Iron_Node *call) {
    Iron_StretchRun run = { lambda, call };
    arrput(g_stretch_runs, run);
}
static void stretch_run_leave(void) { (void)arrpop(g_stretch_runs); }

/* Does `n`, a node of `decl` that is read now, run on every call of `decl`?
 * (borrow_sure.c; in a lambda bound to a `val`, through the runs of it that
 * are being read.) */
static bool runs_surely(const Iron_Node *decl, const Iron_Node *n) {
    if (!iron_borrow_runs_surely(g_effect_summaries, decl, n)) return false;
    for (int i = (int)arrlen(g_stretch_runs) - 1; i >= 0; i--) {
        const Iron_Node *by = g_stretch_runs[i].call;
        if (!by || !iron_borrow_runs_surely(g_effect_summaries, decl, by)) return false;
        if (by->kind != IRON_NODE_CALL && by->kind != IRON_NODE_METHOD_CALL) return false;
        if (by->kind == IRON_NODE_CALL &&
            iron_borrow_called_lambda(((const Iron_CallExpr *)by)->callee) == g_stretch_runs[i].lambda)
            continue;
        Iron_Node **args = by->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)by)->args
                                                      : ((const Iron_MethodCallExpr *)by)->args;
        int count = by->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)by)->arg_count
                                               : ((const Iron_MethodCallExpr *)by)->arg_count;
        bool given = false;
        for (int k = 0; !given && k < count; k++)
            given = iron_borrow_bound_lambda(args[k]) == g_stretch_runs[i].lambda &&
                    iron_borrow_argument_runs_surely(g_effect_summaries, by, k);
        if (!given) return false;
    }
    return true;
}

static const Iron_Stretches *stretches_now(const Iron_Node *global) {
    return stretches_of(g_stretching->decl, global, g_stretching->but_params);
}

/* Are the mentions of the global `root` numbered in this reading? */
static bool stretch_numbered(const Iron_Symbol *root) {
    if (!g_stretching || !root) return false;
    for (int i = 0; i < (int)arrlen(g_stretching->globals); i++)
        if (g_stretching->globals[i] == root->decl_node) return true;
    return false;
}

static int stretch_at(const Iron_Node *global, const Iron_Node *n) {
    return iron_borrow_stretch_at(stretches_now(global), n, g_stretch_runs,
                                  (int)arrlen(g_stretch_runs));
}

static bool stretch_is_entry(const Iron_Node *global, int at) {
    return iron_borrow_stretch_same(stretches_now(global), at, IRON_STRETCH_ENTRY);
}

/* The number of the copy whose initializer `src` names `global`, when this
 * reading names the copy as the global; 0 when it does not. `use`: where the
 * copy is named. */
static int stretch_of_copy(const Iron_Node *src, const Iron_Node *global, const Iron_Node *use) {
    if (!g_stretching) return IRON_STRETCH_NONE;
    int at = stretch_at(global, src);
    /* A copy that every turn makes, used where the first turn may not get:
     * the one of a later turn. */
    if (iron_borrow_stretch_later(stretches_now(global), use, g_stretch_runs,
                                  (int)arrlen(g_stretch_runs)))
        at = iron_borrow_stretch_maybe(stretches_now(global), at);
    if (g_stretching->mode == STRETCH_LIST && !stretch_is_entry(global, at))
        return IRON_STRETCH_NONE;
    return at;
}

/* Is the one function that `call` gives its callee all that may assign
 * `global` in the call? Then that function runs, the first time, before any
 * assignment, and its own effects say which of them come after one. */
static bool given_alone_assigns(const Iron_Node *call, const Iron_Node *global) {
    const Iron_Node *callee = target_of(g_effect_summaries, call);
    if (!callee || (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL))
        return false;
    Iron_Node **args = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->args
                                                    : ((const Iron_MethodCallExpr *)call)->args;
    int count = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count
                                             : ((const Iron_MethodCallExpr *)call)->arg_count;
    int functions = 0;
    for (int i = 0; i < count; i++) {
        const Iron_Type *t = args[i] ? expr_type(args[i]) : NULL;
        if (args[i] && (args[i]->kind == IRON_NODE_LAMBDA || !t || t->kind == IRON_TYPE_FUNC))
            functions++;
    }
    return functions == 1 && !iron_borrow_operand_writes_assign_global(
                                 iron_borrow_structural_writes_of(callee), global, true);
}

/* The number of what `callee`, run by `call`, does with a global: `late` and
 * `maybe` are its Effect.late and Effect.maybe. A function that the callee runs, and a block that runs
 * at `call`, run after what the node itself assigns. */
static int stretch_of_call(const Iron_Symbol *root, bool late, bool maybe, const Iron_Node *call,
                           const Iron_Node *callee) {
    if (!stretch_numbered(root) || late) return IRON_STRETCH_NONE;
    if (!call) call = g_stretching->site;
    if (!call) return IRON_STRETCH_NONE;
    if ((!callee || callee != target_of(g_effect_summaries, call)) &&
        iron_borrow_stretch_assigns(stretches_now(root->decl_node), call) &&
        (maybe || !(callee && given_alone_assigns(call, root->decl_node))))
        return IRON_STRETCH_NONE;
    int at = stretch_at(root->decl_node, call);
    /* A change that a call may not make is, in a turn that is not the first,
     * one of another object. */
    return maybe ? iron_borrow_stretch_maybe(stretches_now(root->decl_node), at) : at;
}

/* The same for a `drop` or a `copy` block that runs for the value at `n`. A
 * `drop` runs where the value ends, which may be the end of the block: the
 * number of `n` is that of both, or it is not known. */
static int stretch_of_block(const Iron_Symbol *root, bool late, bool maybe, const Iron_Node *n,
                            const Iron_Node *block) {
    if (!stretch_numbered(root) || late) return IRON_STRETCH_NONE;
    bool copies = block->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)block)->is_copy;
    if (!copies && !iron_borrow_stretch_ends_here(stretches_now(root->decl_node), n))
        return IRON_STRETCH_NONE;
    return stretch_of_call(root, false, maybe, n, NULL);
}

/* What a reading of a lambda depends on beside what is in force: where
 * `by`, the call that runs it, is between the assignments of the globals
 * that are numbered, and whether every call of `decl` gets there. */
static uint64_t run_place(const Iron_Node *decl, const Iron_Node *by) {
    if (!by || !handle_globals()) return 0;
    uint64_t h = decl && runs_surely(decl, by) ? 2 : 1;
    for (int i = 0; g_stretching && i < (int)arrlen(g_stretching->globals); i++) {
        const Iron_Node *g = g_stretching->globals[i];
        h = (h ^ (uint64_t)(unsigned)stretch_at(g, by)) * 0x100000001b3ull;
        h = (h ^ (iron_borrow_stretch_assigns(stretches_now(g), by) ? 1u : 0u)) * 0x100000001b3ull;
    }
    return h;
}

static bool place_of(const Iron_Node *e, Place *out) {
    StepsRead rev = { .count = 0, .last_grows = -1 };
    int crossed = -1;        /* in `rev`: the step taken out of such a handle nearest the place */
    PartPath tail = { -1, -1, NULL };   /* in `rev`: how many steps follow such a view (PartPath) */
    int within = -1;         /* the steps below the value of Place.within */
    for (;;) {
        /* A view is named by what it is a view of (view_origin). */
        const Iron_Type *et = e ? expr_type(e) : NULL;
        if (is_view(et)) {
            bool fixed, called = false;
            const Iron_Type *vt = et;
            e = view_list_of(e, &fixed, &called);
            if (called) part_met(&tail, rev.count, vt);
            et = e ? expr_type(e) : NULL;
        }
        if (within < 0 && crossed < 0 && holds_one_of(e, et)) within = rev.count;
        if (!e || (e->kind != IRON_NODE_FIELD_ACCESS && e->kind != IRON_NODE_INDEX &&
                   e->kind != IRON_NODE_METHOD_CALL))
            break;
        if (e->kind != IRON_NODE_FIELD_ACCESS) {
            /* `xs[i]`, and `xs.get(i)`, which reads the same element. */
            const Iron_Node *list = NULL;
            if (e->kind == IRON_NODE_INDEX) {
                list = ((const Iron_IndexExpr *)e)->object;
            } else {
                const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
                if (mc->method && strcmp(mc->method, "get") == 0 && mc->arg_count == 1)
                    list = mc->object;
            }
            const Iron_Type *ot = list ? expr_type(list) : NULL;
            if (!ot) return false;
            bool grows;
            if (is_view(ot)) {
                /* `m[i]` with `m` a view: the element of its source. */
                bool fixed, called = false;
                if (e->kind != IRON_NODE_INDEX || !(list = view_list_of(list, &fixed, &called)))
                    return false;
                if (called) part_met(&tail, rev.count + 1, ot);
                grows = !fixed;
            } else if (ot->kind == IRON_TYPE_ARRAY) {
                grows = ot->array.size < 0;
            } else if (g_map_values && e->kind == IRON_NODE_METHOD_CALL && table_lends(ot)) {
                g_map_steps++;
                grows = true;   /* in the buffer of the table's values */
            } else {
                return false;
            }
            step_read(&rev, ELEMENT, grows);
            e = list;
            continue;
        }
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (!fa->object || !fa->field) return false;
        const Iron_Type *ot = expr_type(fa->object);
        if (!ot) return false;
        if (fa->object->kind != IRON_NODE_IDENT) {
            while (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
            if (ot && ot->kind == IRON_TYPE_RC && g_through_shared) {
                if (crossed < 0) crossed = rev.count;
            } else if (!ot || ot->kind != IRON_TYPE_OBJECT) {
                return false;
            }
        }
        step_read(&rev, fa->field, false);
        e = fa->object;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)e;
    if (!id->name) return false;
    if (!id->resolved_sym && strcmp(id->name, "self") != 0) return false;
    const Iron_Node *subject = matched_param(id);
    if (subject) id = (const Iron_Ident *)subject;
    const ViewPick *pick = (int)arrlen(g_picks) > g_pick_base ? view_pick_of(e) : NULL;
    if (pick && pick->given) {
        /* The view parameter of a lambda, read as a view a callee gives
         * it: the list that is a view of. */
        if (crossed >= 0) return false;
        g_pick_uses++;
        *out = pick->given->place;
        place_push_read(out, &rev, within, tail);
        return true;
    }
    if ((!subject && payload_place(id, out)) || loop_variable_place(id, out)) {
        if (crossed >= 0) return false;
        place_push_read(out, &rev, within, tail);
        return true;
    }
    memset(out, 0, sizeof(*out));
    out->root = id->resolved_sym;
    out->root_name = id->name;
    out->root_type = id->resolved_type;
    out->root_is_handle = is_handle(id->resolved_type);
    out->written = id->resolved_sym;
    {
        const Iron_Type *rt = id->resolved_type;
        while (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
        const Iron_Type *in = rt && rt->kind == IRON_TYPE_RC ? rt->rc.inner : NULL;
        out->root_is_rc = rt && rt->kind == IRON_TYPE_RC;
        out->object = in;
        out->root_is_list_handle = in && in->kind == IRON_TYPE_OBJECT && in->object.decl &&
                                   in->object.decl->name &&
                                   strncmp(in->object.decl->name, "__RcList__", 10) == 0 &&
                                   rev.count > 0 &&
                                   strcmp(rev.step[(rev.count - 1) % PLACE_MAX], "items") == 0;
    }
    /* `val r2 = r` with `r` a handle that is never pointed elsewhere: both
     * name the same object. So do a global `val` and the global `val` it
     * copies. A local `val` that copies a global `var` names the global's
     * object for as long as the global is not assigned: it is followed when
     * nothing that runs while the copy is in use may assign the global
     * (global_copy_followed, #1769). */
    for (int i = 0; out->root && out->root_is_handle && i < 8; i++) {
        const Iron_Node *d = out->root->decl_node;
        if (!d || d->kind != IRON_NODE_VAL_DECL) break;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->binding_count > 0 || !vd->init || vd->init->kind != IRON_NODE_IDENT) break;
        const Iron_Ident *src = (const Iron_Ident *)vd->init;
        if (!src->resolved_sym || !src->name || !is_handle(src->resolved_type) ||
            (src->resolved_sym->sym_kind != IRON_SYM_VARIABLE &&
             src->resolved_sym->sym_kind != IRON_SYM_PARAM))
            break;
        if (src->resolved_sym->is_mutable) {
            if (vd->is_global) break;
            bool followed = global_copy_followed(d, out->root, src->resolved_sym);
            int at = is_global_copy(d) ? stretch_of_copy(vd->init, src->resolved_sym->decl_node,
                                                         (const Iron_Node *)id)
                                       : IRON_STRETCH_NONE;
            if (!followed && at == IRON_STRETCH_NONE) {
                if (!g_copy_pending && is_global_copy(d)) copy_left(src->resolved_sym->decl_node);
                break;
            }
            /* (One that is followed is the global wherever it is used.) */
            if (!followed || (g_stretching && g_stretching->mode != STRETCH_NAME)) out->at = at;
        }
        out->root = src->resolved_sym;
        out->root_name = src->name;
    }
    if (out->root == out->written && stretch_numbered(out->root))
        out->at = stretch_at(out->root->decl_node, (const Iron_Node *)id);
    place_push_read(out, &rev, within, tail);
    if (crossed >= 0) {
        /* What a handle refers to is not stored where the handle is: no
         * copy of the bytes around the handle has it. */
        out->through_shared = true;
        int behind = rev.count - 1 - crossed;
        if (out->stored < behind) out->stored = behind;
        path_counts(out->path, out->depth, &out->stored, &out->lent);
    }
    subst_place(out);
    return true;
}

/* A place behind a `shared` handle that is kept in a field or in an
 * element: `l.lines.items[..]` for `l.lines[0]` with `lines` a
 * `shared [String]`. The same path names the same place for as long as no
 * handle on the way is pointed elsewhere, which is why no list is held
 * under such a name (see the head of this file). An element is: the loop
 * that reads it and the statement that replaces it name it the same way,
 * and start_for() starts the hold only when the body of the loop assigns
 * no handle on the way. False for a place that crosses no such handle,
 * which place_of() names. */
static bool shared_place(const Iron_Node *e, Place *out) {
    bool was = g_through_shared;
    g_through_shared = true;
    bool ok = place_of(e, out);
    g_through_shared = was;
    return ok && out->through_shared;
}

/* The place a `for` loop reads: place_of(), and through what a map lends
 * (#1627). The table is pinned until the loop ends. */
static bool loop_place(const Iron_Node *e, Place *out) {
    bool was = g_map_values;
    g_map_values = true;
    bool ok = place_of(e, out);
    g_map_values = was;
    return ok;
}

static bool same_root(const Place *a, const Place *b) {
    /* Some object behind a handle without a name: one root for one type. */
    if (a->behind || b->behind)
        return a->behind && b->behind && iron_type_equals(a->behind, b->behind);
    if ((a->at || b->at) && a->root && b->root && a->root->decl_node == b->root->decl_node &&
        g_stretching && g_stretching->mode == STRETCH_COMPARE)
        return iron_borrow_stretch_same(stretches_now(a->root->decl_node), a->at, b->at);
    /* One symbol, or two symbols of one declaration that have the same
     * name: `val (left, right) = ...` declares two different variables. */
    if (a->root && b->root)
        return a->root == b->root ||
               (a->root->decl_node && a->root->decl_node == b->root->decl_node &&
                a->root->name && b->root->name && strcmp(a->root->name, b->root->name) == 0);
    if (a->root || b->root) return false;
    return strcmp(a->root_name, b->root_name) == 0;
}

/* `a` may be `b` or a place that contains it. Without a cut: it is. */
static bool may_be_prefix(const Place *a, const Place *b) {
    if (!same_root(a, b)) return false;
    for (int i = 0; i < a->depth; i++) {
        if (i >= b->depth) return false;
        if (is_cut_step(a->path[i]) || is_cut_step(b->path[i])) return true;
        if (strcmp(a->path[i], b->path[i]) != 0) return false;
    }
    return true;
}

/* `a` may contain `b`, and is not `b`. */
static bool may_be_under(const Place *b, const Place *a) {
    if (!may_be_prefix(a, b)) return false;
    return a->depth < b->depth || place_is_cut(b);
}

static bool may_be_same(const Place *a, const Place *b) {
    return may_be_prefix(a, b) && may_be_prefix(b, a);
}

/* `a` is `b` or contains it, whatever was cut. */
static bool is_prefix_known(const Place *a, const Place *b) {
    return !place_is_cut(a) && a->depth <= b->depth - (place_is_cut(b) ? 1 : 0) &&
           may_be_prefix(a, b);
}

/* One place, whatever was cut. */
static bool same_place_known(const Place *a, const Place *b) {
    return !place_is_cut(a) && !place_is_cut(b) && a->depth == b->depth && may_be_prefix(a, b);
}

/* Written the same: one of the two says all that the other does. (The steps
 * say which of them are elements, but for those that were cut.) */
static bool equal_place(const Place *a, const Place *b) {
    if (a->depth != b->depth || !same_root(a, b)) return false;
    for (int i = 0; i < a->depth; i++)
        if (strcmp(a->path[i], b->path[i]) != 0) return false;
    return !place_is_cut(a) || a->stored == b->stored;
}

/* `a` may be a list that `b` is reached through an element of: `gs` for
 * `gs[i].list`. The element, and with it `b`, ends when `a` loses it. */
static bool may_hold_element_to(const Place *a, const Place *b) {
    if (!may_be_under(b, a)) return false;
    for (int i = 0; i < a->depth; i++) {
        if (is_cut_step(b->path[i])) return true;
        if (!is_cut_step(a->path[i])) continue;
        /* `a` is under its kept steps: an element further down. */
        for (int k = i + 1; k < b->depth; k++)
            if (is_element_step(b->path[k]) || is_cut_step(b->path[k])) return true;
        return false;
    }
    return is_element_step(b->path[a->depth]) || is_cut_step(b->path[a->depth]);
}

/* ── An object behind a `shared` handle that has no name (#2646) ─────────── */

/* A place is a binding and a path, and two places are compared by their
 * roots. A `shared` handle read out of a field, an element or the result of
 * a call (`lib.b`, `books[0]`, `pick(lib)`) is no binding: what is changed
 * behind it had no place, so it was no Effect of the function that does it,
 * and a view a method holds of a list of its receiver was held nowhere when
 * the receiver was such a handle. A loop is guarded by the pin of its list
 * at run time. A view pins nothing, so for a view the place is named by
 * the type of the object and the path inside it (Place.behind), and it is
 * taken to be in the object of every other handle of that type unless both
 * handles are bindings that are known to hold two objects. */

/* The function whose body the rule is reading (one_object). */
static _Thread_local const Iron_Node *g_reading;
/* Names made for such places (stb_ds, each malloc'd; freed with the table
 * of the effects). */
static _Thread_local char **g_behind_names;
/* The globals whose initializer names a function that is not to be kept
 * (global_keeps, #2666): the function, or NULL. */
static _Thread_local struct { const Iron_Node *key; const Iron_Node *value; } *g_global_keeps;
/* For each function, the parameters of its lambdas whose every run is
 * read with places (lambda_param_seen, #2677). */
typedef struct { const Iron_Node *key; NodeSet *value; } SeenSlot;
static _Thread_local SeenSlot *g_seen_params;

static const Iron_Type *rc_object(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_RC ? t->rc.inner : NULL;
}

/* `lib.b`, `books[..]`, `pick(..)`: the handle as it is written, for a
 * message. False when it is longer than `size`. */
static bool handle_text(const Iron_Node *e, char *buf, size_t size, size_t *at) {
    if (!e) return false;
    if (e->kind == IRON_NODE_IDENT) {
        const char *name = ((const Iron_Ident *)e)->name;
        *at += (size_t)snprintf(buf + *at, size - *at, "%s", name ? name : "?");
    } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (!handle_text(fa->object, buf, size, at)) return false;
        *at += (size_t)snprintf(buf + *at, size - *at, ".%s", fa->field ? fa->field : "?");
    } else if (e->kind == IRON_NODE_INDEX) {
        if (!handle_text(((const Iron_IndexExpr *)e)->object, buf, size, at)) return false;
        *at += (size_t)snprintf(buf + *at, size - *at, "[..]");
    } else if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (!handle_text(mc->object, buf, size, at)) return false;
        *at += (size_t)snprintf(buf + *at, size - *at, ".%s(..)", mc->method ? mc->method : "?");
    } else if (e->kind == IRON_NODE_CALL) {
        if (!handle_text(((const Iron_CallExpr *)e)->callee, buf, size, at)) return false;
        *at += (size_t)snprintf(buf + *at, size - *at, "(..)");
    } else {
        return false;
    }
    return *at < size;
}

/* The name of a place behind a handle without a name: the handle as it is
 * written, or the type when there is no expression (an Effect of a callee)
 * or it is not one of names, fields, elements and calls. */
static const char *behind_name(const Iron_Node *handle, const Iron_Type *object) {
    char buf[120];
    size_t at = 0;
    if (!handle || !handle_text(handle, buf, sizeof(buf), &at)) {
        const char *type = object && object->kind == IRON_TYPE_OBJECT && object->object.decl &&
                                   object->object.decl->name
                               ? object->object.decl->name : NULL;
        if (type && strncmp(type, "__RcList__", 10) == 0) snprintf(buf, sizeof(buf), "(shared list)");
        else snprintf(buf, sizeof(buf), "(shared %s)", type ? type : "object");
    }
    for (int i = 0; i < (int)arrlen(g_behind_names); i++)
        if (strcmp(g_behind_names[i], buf) == 0) return g_behind_names[i];
    char *kept = strdup(buf);
    if (!kept) iron_oom_abort("behind name");
    arrput(g_behind_names, kept);
    return kept;
}

static void behind_place(const Iron_Type *object, const Iron_Node *handle, Place *out) {
    memset(out, 0, sizeof(*out));
    out->behind = object;
    out->root_name = behind_name(handle, object);
    out->root_is_handle = true;
    out->root_is_rc = true;
    out->through_shared = true;
}

/* The place of `e` when it is, or is reached through, a `shared` handle
 * that is no binding: the object behind the handle nearest to it, and the
 * path from there. False for a place place_of() names (a binding, and what
 * is reached from one without such a handle on the way) and for what is
 * behind no handle at all. */
static bool behind_of(const Iron_Node *e, Place *out) {
    StepsRead rev = { .count = 0, .last_grows = -1 };
    int within = -1;    /* as in place_of() */
    const Iron_Type *object = NULL;
    PartPath tail = { -1, -1, NULL };
    for (;;) {
        const Iron_Type *et = e ? expr_type(e) : NULL;
        if (is_view(et)) {
            bool fixed, called = false;
            const Iron_Type *vt = et;
            e = view_list_of(e, &fixed, &called);
            if (called) part_met(&tail, rev.count, vt);
            et = e ? expr_type(e) : NULL;
        }
        if (!e) return false;
        if (within < 0 && holds_one_of(e, et)) within = rev.count;
        if (e->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
            continue;
        }
        object = rc_object(et);
        if (object) break;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
            const Iron_Type *ot = fa->object ? expr_type(fa->object) : NULL;
            while (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
            if (!fa->field || !ot || (ot->kind != IRON_TYPE_OBJECT && ot->kind != IRON_TYPE_RC))
                return false;
            step_read(&rev, fa->field, false);
            e = fa->object;
            continue;
        }
        const Iron_Node *list = NULL;
        if (e->kind == IRON_NODE_INDEX) {
            list = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (mc->method && strcmp(mc->method, "get") == 0 && mc->arg_count == 1)
                list = mc->object;
        }
        const Iron_Type *lt = list ? expr_type(list) : NULL;
        if (!lt) return false;
        bool grows;
        if (is_view(lt)) {
            bool fixed, called = false;
            if (e->kind != IRON_NODE_INDEX || !(list = view_list_of(list, &fixed, &called)))
                return false;
            if (called) part_met(&tail, rev.count + 1, lt);
            grows = !fixed;
        } else if (lt->kind == IRON_TYPE_ARRAY) {
            grows = lt->array.size < 0;
        } else {
            return false;
        }
        step_read(&rev, ELEMENT, grows);
        e = list;
    }
    /* A binding is a name: place_of() has it, and one_object() says
     * whether it is known to be the only one. The variable of a loop and
     * the binding of a pattern are names for an element or a part: the
     * handle is read out of that. */
    if (e->kind == IRON_NODE_IDENT) {
        Place named;
        if (place_of(e, &named) && named.depth == 0) return false;
    }
    behind_place(object, e, out);
    place_push_read(out, &rev, within, tail);
    out->root_is_list_handle = out->depth > 0 && strcmp(out->path[0], "items") == 0 &&
                               object->kind == IRON_TYPE_OBJECT && object->object.decl &&
                               object->object.decl->name &&
                               strncmp(object->object.decl->name, "__RcList__", 10) == 0;
    return true;
}

static void decl_params(const Iron_Node *decl, Iron_Node ***params, int *count, int *recv,
                        Iron_Node **body);

/* The bindings of a function that are used some other way than as the
 * object of a field or of a method call (`x.items`, `x.flush(f)`): given to
 * a call, stored, bound again, returned. Kept for the program. */
/* (ONLY_OBJECT: named in the function, and only as such an object. A
 * binding the function never names is one of another function, which a
 * record of a call brought here (Clash.calls, #2666): it was given to that
 * call.) */
enum { ESCAPES = 1, ONLY_OBJECT = 2 };
typedef struct { const Iron_Symbol *key; char value; } EscapedSym;
typedef struct { const Iron_Node *key; char value; } ObjectUse;
typedef struct { const Iron_Node *key; EscapedSym *value; } EscapedSlot;
typedef struct { EscapedSym *escaped; ObjectUse *objects; } EscapeScan;
static _Thread_local EscapedSlot *g_escaped;

static bool escape_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    EscapeScan *x = (EscapeScan *)v->ctx;
    const Iron_Node *object = NULL;
    if (n->kind == IRON_NODE_FIELD_ACCESS) object = ((const Iron_FieldAccess *)n)->object;
    else if (n->kind == IRON_NODE_METHOD_CALL) {
        /* `b.copy()` and `b.weak()` are methods of the handle: their result
         * is, or gives, a second handle to the object. A method of the
         * object cannot name the handle it was called through; one that
         * returns a handle is taken for one of those two all the same. */
        const Iron_Type *rt = expr_type(n);
        while (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
        if (!rt || (rt->kind != IRON_TYPE_RC && rt->kind != IRON_TYPE_WEAK_RC))
            object = ((const Iron_MethodCallExpr *)n)->object;
    }
    if (object && object->kind == IRON_NODE_IDENT) hmput(x->objects, object, 1);
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (hmgeti(x->objects, (const Iron_Node *)n) < 0) hmput(x->escaped, sym, ESCAPES);
        else if (hmgeti(x->escaped, sym) < 0) hmput(x->escaped, sym, ONLY_OBJECT);
    }
    return true;
}

static bool binding_escapes(const Iron_Node *decl, const Iron_Symbol *sym) {
    if (!decl || !sym) return true;
    ptrdiff_t at = hmgeti(g_escaped, decl);
    if (at < 0) {
        EscapeScan scan = { NULL, NULL };
        Iron_Visitor v = { &scan, escape_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)decl, &v);
        hmfree(scan.objects);
        EscapedSlot slot = { decl, scan.escaped };
        hmputs(g_escaped, slot);
        at = hmgeti(g_escaped, decl);
    }
    ptrdiff_t found = hmgeti(g_escaped[at].value, sym);
    return found < 0 || g_escaped[at].value[found].value == ESCAPES;
}

static void escaped_forget(void) {
    for (int i = 0; i < (int)hmlen(g_escaped); i++) hmfree(g_escaped[i].value);
    hmfree(g_escaped);
    g_escaped = NULL;
}

/* What is known of the object behind the `shared` handle `sym`, a binding
 * read in `decl`:
 *   HANDLE_PARAM    a parameter of `decl`: the callers say what they give
 *                   for it (a clash);
 *   HANDLE_FRESH    a `val` bound to a `shared T(...)` written there: the
 *                   object is made for it, so it is not the object of a
 *                   parameter or of another such `val`;
 *   HANDLE_PRIVATE  such a `val` of the function that is only ever used as
 *                   the object of a field or a method call: no other handle
 *                   to the object exists anywhere;
 *   HANDLE_UNKNOWN  anything else: a `var`, a `val` bound to a field, an
 *                   element, the result of a call or a handle place_of()
 *                   does not follow, the parameter of a lambda. */
typedef enum { HANDLE_UNKNOWN, HANDLE_PARAM, HANDLE_FRESH, HANDLE_PRIVATE } HandleKnown;

static bool stub_handle_fresh(const Iron_Node *d);

static HandleKnown handle_known(const Iron_Symbol *sym, const Iron_Node *decl) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return HANDLE_UNKNOWN;
    if (stub_handle_fresh(d)) return HANDLE_FRESH;
    if (d->kind == IRON_NODE_PARAM) {
        Iron_Node **params, *body;
        int count, recv;
        if (!decl) return HANDLE_UNKNOWN;
        decl_params(decl, &params, &count, &recv, &body);
        for (int i = recv; i < count; i++)
            if (params[i] == d) return HANDLE_PARAM;
        return HANDLE_UNKNOWN;
    }
    /* A handle that is given where it is made (temp_place): a new object. */
    if (d->kind == IRON_NODE_RC) return HANDLE_FRESH;
    if (d->kind != IRON_NODE_VAL_DECL) return HANDLE_UNKNOWN;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->binding_count != 0 || !vd->init || vd->init->kind != IRON_NODE_RC)
        return HANDLE_UNKNOWN;
    return vd->is_global || binding_escapes(decl, sym) ? HANDLE_FRESH : HANDLE_PRIVATE;
}

/* The type of the object the root of `p` is a handle to; NULL when the
 * root is no `shared` handle. */
static const Iron_Type *root_object(const Place *p) {
    if (p->behind) return p->behind;
    return p->root ? p->object : NULL;
}

/* What is known of the handle a place is rooted at, where it is compared.
 * A `var` parameter is the caller's variable: the function, a function it
 * gives it to, or one that writes the variable by name may point it at any
 * object, so nothing is known of it. */
static bool lambda_param_seen(const Iron_Node *decl, const Iron_Node *param);
static bool lambda_param_given(const Iron_Node *decl, const Iron_Node *param);
/* Above zero while the effects of a function are listed for its callers
 * (function_effects). */
static _Thread_local int g_listing_effects;

static HandleKnown handle_now(const Place *p) {
    if (p->behind) return p->behind_fresh ? HANDLE_FRESH : HANDLE_UNKNOWN;
    HandleKnown k = handle_known(p->root, g_reading);
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    /* The parameter of a lambda whose every run is read with the places it
     * is run with (#2677): those readings say what it is, as the callers do
     * for a parameter of the function. Not in a reading where it stands
     * for an argument that is no place the function names. */
    if (k == HANDLE_UNKNOWN && d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var &&
        lambda_param_seen(g_reading, d)) {
        for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--)
            if (g_subst[i].param == d) return g_subst[i].none ? HANDLE_UNKNOWN : HANDLE_PARAM;
        return HANDLE_PARAM;
    }
    if (k == HANDLE_PARAM && d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var)
        return HANDLE_UNKNOWN;
    return k;
}

/* Two places with two roots: may they lie in one object? Both roots are
 * `shared` handles to one type, and one of them has no name or is a
 * binding of which nothing is known, and neither is a `val` that holds the
 * only handle to its object (handle_known). Paths are counted from the
 * object in both. */
static bool one_object(const Place *a, const Place *b) {
    if (same_root(a, b)) return false;
    const Iron_Type *ta = root_object(a), *tb = root_object(b);
    if (!ta || !tb || !iron_type_equals(ta, tb)) return false;
    HandleKnown ka = handle_now(a), kb = handle_now(b);
    if (ka == HANDLE_PRIVATE || kb == HANDLE_PRIVATE) return false;
    return ka == HANDLE_UNKNOWN || kb == HANDLE_UNKNOWN;
}

/* `a` as a place under the root of `onto`, when the two may lie in one
 * object. */
static bool place_onto(const Place *a, const Place *onto, Place *out) {
    if (!one_object(a, onto)) return false;
    *out = *a;
    out->root = onto->root;
    out->root_name = onto->root_name;
    out->written = onto->written;
    out->behind = onto->behind;
    out->object = onto->object;
    out->root_is_handle = onto->root_is_handle;
    out->root_is_rc = onto->root_is_rc;
    return true;
}

static void place_text(const Place *p, char *buf, size_t size) {
    size_t at = (size_t)snprintf(buf, size, "%s", p->root_name);
    /* `r.items` is how the list behind an `rc` list handle is reached. */
    for (int i = p->root_is_list_handle ? 1 : 0; i < p->depth && at < size; i++)
        at += (size_t)snprintf(buf + at, size - at, is_element_step(p->path[i]) ? "%s" : ".%s",
                               p->path[i]);
}

/* The pointee of a pointer field of a local `val` holder. A direct
 * initializer identifies the actual argument stored in the field. A
 * parameter-to-self may-flow alone would confuse sibling fields. */
static const Iron_Node *field_pointee(Structural *c, const Iron_FieldAccess *fa) {
    if (!fa->object || fa->object->kind != IRON_NODE_IDENT || !fa->field) return NULL;
    const Iron_Ident *id = (const Iron_Ident *)fa->object;
    const Iron_Node *decl = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    const Iron_Type *owner = id->resolved_type;
    if (!decl || decl->kind != IRON_NODE_VAL_DECL || !owner || owner->kind != IRON_TYPE_OBJECT)
        return NULL;
    const Iron_ValDecl *holder = (const Iron_ValDecl *)decl;
    if (holder->binding_count || holder->is_global || !holder->init) return NULL;
    const Iron_Node *ctor = iron_borrow_call_target(c->summaries, holder->init);
    if (!ctor || ctor->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)ctor)->is_init)
        return NULL;
    const char *stored = iron_borrow_direct_store_field(ctor);
    if (!stored || strcmp(stored, fa->field) != 0) return NULL;
    const Iron_ObjectDecl *od = owner->object.decl;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *field = (const Iron_Field *)od->fields[i];
        if (!field->name || strcmp(field->name, stored) != 0) continue;
        /* A `var` field too: the holder is a `val`, so nothing assigns its
         * field, calls a method that changes it or hands it to a `var`
         * parameter (E0234, E0235, E0267), a pointer to it is read-only
         * and a copy is another value. It holds what the `init` stored. */
        if (!field->resolved_type || field->resolved_type->kind != IRON_TYPE_PTR) return NULL;
        const Iron_Node *init = holder->init, *arg = NULL;
        if (init->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)init)->arg_count == 1)
            arg = ((const Iron_CallExpr *)init)->args[0];
        else if (init->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)init)->arg_count == 1)
            arg = ((const Iron_ConstructExpr *)init)->args[0];
        if (!arg || arg->kind != IRON_NODE_UNARY || ((const Iron_UnaryExpr *)arg)->op != IRON_OP_IMPLICIT_ADDRESS)
            return NULL;
        arg = ((const Iron_UnaryExpr *)arg)->operand;
        if (!arg || arg->kind != IRON_NODE_IDENT) return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)arg)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        /* A heap binding can be repointed while the field still holds
         * the old address. Follow only an object constructed in place. */
        const Iron_Node *value = !d ? NULL : d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                                    : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
        if (!value) return NULL;
        if (value->kind == IRON_NODE_CONSTRUCT) return arg;
        if (value->kind == IRON_NODE_CALL) {
            const Iron_Node *name = ((const Iron_CallExpr *)value)->callee;
            const Iron_Symbol *type = name && name->kind == IRON_NODE_IDENT ?
                                      ((const Iron_Ident *)name)->resolved_sym : NULL;
            if (type && type->sym_kind == IRON_SYM_TYPE) return arg;
        }
    }
    return NULL;
}

/* Canonicalize a single immutable pointer step for local B3 checks.
 * Stop at another indirection, where a field path no longer proves identity. */
static bool local_place(Structural *c, const Iron_Node *e, Place *out) {
    StepsRead suffix = { .count = 0, .last_grows = -1 };
    for (const Iron_Node *n = e; n && n->kind == IRON_NODE_FIELD_ACCESS;) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        if (is_handle(expr_type(n))) {
            const Iron_Node *pointee = field_pointee(c, fa);
            if (!pointee || !place_of(pointee, out)) break;
            place_push_read(out, &suffix, -1, (PartPath){ -1, -1, NULL });
            return true;
        }
        if (!fa->field) return false;
        step_read(&suffix, fa->field, false);
        n = fa->object;
    }
    return place_of(e, out);
}

/* The growable lists an element expression is read out of: `xs` for
 * `xs[i]`, `xs[i].field`, `xs[i].fixed[0]`; `xs[i].ys` and `xs` for
 * `xs[i].ys[k]`. The pointer is into the innermost one, which is inside an
 * element of the next. Each is appended to `holds` as a copy of `proto`. */
static void element_lists(Structural *c, const Iron_Node *e, const Hold *proto, Hold **holds) {
    int first = (int)arrlen(*holds);
    /* `proto->under`: the callee is given the address of the element for
     * certain. It stays on the lists the element is reached in through a
     * view, which no call pins (#2821); a list on the way after the view
     * is pinned. */
    bool through_view = false;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        if (e->kind == IRON_NODE_INDEX) {
            const Iron_Node *obj = ((const Iron_IndexExpr *)e)->object;
            Hold h = *proto;
            if (obj && is_view(expr_type(obj))) through_view = true;
            h.under = proto->under && through_view;
            if (obj && is_view(expr_type(obj))) {
                /* `v[i]` with `v` a view: an element of what it is a view
                 * of, which is where the pointer is into (#2747). A view
                 * parameter is a view of a list of the caller's, taken for
                 * a growable one (view_list). */
                bool fixed;
                obj = view_list(obj, &fixed);
                if (obj && is_view(expr_type(obj))) {
                    if (place_of(obj, &h.place)) {
                        h.elem = expr_type(obj)->view.elem;
                        arrput(*holds, h);
                    }
                    break;
                }
            }
            if (obj && is_growable_list(expr_type(obj)) && local_place(c, obj, &h.place) &&
                (h.place.depth == 0 || !is_handle(expr_type(obj)))) {
                h.elem = reached(expr_type(obj))->array.elem;
                arrput(*holds, h);
            }
            e = obj;
        } else {
            e = ((const Iron_FieldAccess *)e)->object;
        }
    }
    /* Outermost first: a change of that one is reported by its own name. */
    for (int i = first, k = (int)arrlen(*holds) - 1; i < k; i++, k--) {
        Hold t = (*holds)[i];
        (*holds)[i] = (*holds)[k];
        (*holds)[k] = t;
    }
}

/* ── Callees ─────────────────────────────────────────────────────────────── */

/* The declaration a call runs, when it can be told from the call alone:
 * a named function, or a method of an object type. `params` receives its
 * parameters. NULL for a function value, an interface method, a built-in. */
/* The methods of the program being checked, by name: built on first use
 * and dropped by iron_borrow_structural_begin and iron_borrow_structural_end. */
static _Thread_local Iron_MethodIndex   *g_methods;
static _Thread_local const Iron_Program *g_methods_program;

static const Iron_MethodIndex *program_methods(const Iron_Program *program) {
    if (!g_methods || g_methods_program != program) {
        iron_method_index_free(g_methods);
        g_methods = iron_method_index_new(program->decls,
                                          program->decl_count + program->prelude_decl_count);
        g_methods_program = program;
    }
    return g_methods;
}

static const Iron_FuncDecl *direct_callee(const Iron_CallExpr *ce);

static const Iron_Node *callee_decl(Structural *c, const Iron_Node *call, Iron_Node ***params,
                                    int *param_count) {
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        const Iron_FuncDecl *fd = direct_callee(ce);
        if (!fd) return NULL;
        *params = fd->params;
        *param_count = fd->param_count;
        return (const Iron_Node *)fd;
    }
    if (call->kind != IRON_NODE_METHOD_CALL || !c->program) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (!mc->object || !mc->method) return NULL;
    const Iron_Type *rt = reached(expr_type(mc->object));
    if (!rt || rt->kind != IRON_TYPE_OBJECT || !rt->object.decl || !rt->object.decl->name)
        return NULL;
    const char *type_name = rt->object.decl->name;
    int matches = 0;
    const Iron_MethodDecl *md =
        iron_method_index_find(program_methods(c->program), type_name, mc->method, &matches);
    /* More than one: not told apart here. */
    if (!md || matches != 1) return NULL;
    if (!md->body) return NULL;
    /* The receiver is the first parameter of a method that has one. */
    int skip = 0;
    if (md->param_count == mc->arg_count + 1 && md->params[0] &&
        md->params[0]->kind == IRON_NODE_PARAM && ((const Iron_Param *)md->params[0])->name &&
        strcmp(((const Iron_Param *)md->params[0])->name, "self") == 0)
        skip = 1;
    if (md->param_count != mc->arg_count + skip) return NULL;
    *params = md->params ? md->params + skip : NULL;
    *param_count = md->param_count - skip;
    return (const Iron_Node *)md;
}

/* The function a call names directly, or through a `val` that is bound
 * to it (`val f = wipe`, then `f()`; #1763): where a parameter handed on
 * as an argument can be followed. */
static const Iron_FuncDecl *direct_callee(const Iron_CallExpr *ce) {
    if (ce->desugared || !ce->callee || ce->callee->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *d = function_value(ce->callee);
    if (!d || d->kind != IRON_NODE_FUNC_DECL) return NULL;
    const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
    return fd->body && fd->param_count == ce->arg_count ? fd : NULL;
}

/* The declaration a call runs: what the summaries resolve, or the function
 * a `val` the call names is bound to. */
static const Iron_Node *target_of(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *d = iron_borrow_call_target(table, n);
    if (!d) d = iron_borrow_bound_callee(n);
    if (d || !g_subst || n->kind != IRON_NODE_CALL) return d;
    /* `q(x)` with `q` a parameter of a lambda that stands for a function
     * by name: a call of that function (#2677). */
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    if (ce->desugared || !ce->callee || ce->callee->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *f = function_value(ce->callee);
    return f && f->kind == IRON_NODE_FUNC_DECL && f != iron_borrow_function_value(ce->callee)
               ? f : NULL;
}

/* Is `e` the function parameter `fparam`, by its name or by a `val` bound
 * to it (`val g = f`)? */
static bool is_fparam(const Iron_Node *e, const Iron_Node *fparam) {
    return e && e->kind == IRON_NODE_IDENT && fparam && function_value(e) == fparam;
}

/* A lambda bound to a `val` runs where the name is called, and where the
 * name is given to a callee that calls it: its body is read there, as the
 * body of a lambda written in that place is. Each walk has one of these:
 * the lambdas it is inside, so that one is not entered from itself, and
 * the readings it has made, each with what the walk had in force then
 * (the loops around the call, the holds). A lambda is read again only
 * under something else: one that calls another twice, and that one a
 * third twice, is read once each and not once for every path. */
#define BOUND_DEPTH_MAX 64
/* (No program of the repository needs more than 60.) */
#define READINGS_MAX 2000

/* `again`: the reading is one with arguments (#2677), and the lambda may be
 * entered while it is read, with other arguments: `h(func(x) { h(g, x) },
 * b)`. A lambda cannot name itself and a name is in scope only after its
 * `val`, so such readings end; one under the same arguments is in `seen`. */
static bool bound_enter_at(BoundWalk *b, const Iron_Node *lambda, const Iron_Node *by,
                           const void *ctx, size_t size, bool again) {
    if (!lambda || !((const Iron_LambdaExpr *)lambda)->body) return false;
    if (arrlen(b->active) >= BOUND_DEPTH_MAX) return false;
    for (int i = 0; !again && i < (int)arrlen(b->active); i++)
        if (b->active[i] == lambda) return false;
    uint64_t place = run_place(b->decl, by);
    for (int i = 0; i < (int)arrlen(b->seen); i++)
        if (b->seen[i].lambda == lambda && b->seen[i].size == size &&
            b->seen[i].asks == b->asks && b->seen[i].place == place &&
            (size == 0 || memcmp(b->seen[i].ctx, ctx, size) == 0))
            return false;
    BoundSeen seen = { lambda, NULL, size, b->asks, place };
    if (size > 0) {
        seen.ctx = malloc(size);
        if (!seen.ctx) return false;
        memcpy(seen.ctx, ctx, size);
    }
    arrput(b->seen, seen);
    arrput(b->active, lambda);
    return true;
}

static bool bound_enter(BoundWalk *b, const Iron_Node *lambda, const Iron_Node *by,
                        const void *ctx, size_t size) {
    return bound_enter_at(b, lambda, by, ctx, size, false);
}

static void bound_leave(BoundWalk *b) {
    (void)arrpop(b->active);
}

static void bound_free(BoundWalk *b) {
    for (int i = 0; i < (int)arrlen(b->seen); i++) free(b->seen[i].ctx);
    arrfree(b->seen);
    arrfree(b->active);
    b->seen = NULL;
    b->active = NULL;
}

/* May `decl` call the function it is given for params[index] (the receiver
 * counted) before it returns, itself or through a callee it hands it to?
 * Then a function passed for it runs during the call, whatever else the
 * callee does with it. The fact is the summary's `calls`
 * (borrow_callorder.c), and not a reading of the callee's body: a function
 * of a library stub has no body and states the fact above its declaration
 * (#1723), and a callee that keeps the function it calls calls it all the
 * same. A parameter the callee never calls does not run during the call. */
static bool param_called(const Iron_BorrowSummaries *table, const Iron_Node *decl, int index) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, decl);
    if (!s) return false;
    return iron_borrow_summary_param(s, iron_borrow_summary_slot(s, decl, index))->calls;
}

static void call_args(const Iron_Node *call, const Iron_Node **receiver, Iron_Node ***args,
                      int *arg_count);

bool iron_borrow_call_runs_argument(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                    int index) {
    const Iron_Node *callee = target_of(table, call);
    if (!callee) return false;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    return count - recv == arg_count && param_called(table, callee, recv + index);
}

/* ── What a callee changes ───────────────────────────────────────────────── */

/* A list a function may change structurally, or a place it may replace,
 * named from the function's own point of view: a path of fields from one
 * of its parameters passed by reference, from its receiver, or from a
 * global. The summary's `restructures(p)` says only that some list reached
 * from `p` changes; a loop over `self.xs` whose body calls a method that
 * pushes to `self.ys` is fine, so the path is needed. It is read from the
 * callee's body, and from the bodies of what it calls. */
#define ROOT_SELF   (-1)
#define ROOT_GLOBAL (-2)
#define ROOT_SHARED (-3)   /* some list behind an `rc` handle the function found in a field */
/* Some object of type `behind` behind a `shared` handle that has no name in
 * the function (Place.behind), and `path` inside it. Kept in the routed
 * list alone, and read for a view that is held (#2646). */
#define ROOT_BEHIND (-4)
/* Behind the handle a call of a function value is given beside a function
 * (#2645): the path starts at the handle. Only in what a lambda given there
 * changes (lambda_givens) and in a clash that carries it (Clash.beside);
 * never an effect of a function. */
#define ROOT_BESIDE (-5)

typedef struct {
    int                root;       /* index into the declaration's params[], or ROOT_* */
    const Iron_Symbol *global;
    const char        *path[PLACE_MAX];
    int                depth;
    bool               replaced;   /* the place is assigned: everything under it changes */
    /* The list may lose an element, which ends every list inside that
     * element: `pop`, `remove`, `clear`, `take`, or a change a summary
     * does not name. `push` and `insert` move the elements and end none. */
    bool               shrinks;
    bool               is_table;
    bool               whole;      /* from a summary alone: the argument itself, list or table */
    bool               handle;     /* the place is a field that holds an `rc` handle (B1) */
    /* handle: the function copied the handle into a `val` of its own before
     * every place where it assigns the field, so the object lives until the
     * function returns. Not for an effect that comes from a callee. */
    bool               kept;
    const Iron_Type   *elem;       /* ROOT_SHARED: the element type of the list */
    const Iron_Type   *behind;     /* ROOT_BEHIND: the type of the object (Place.behind) */
    /* replaced: the value that was there owned memory, which the
     * assignment gives back (gives_back). */
    bool               owned;
    /* A change that moves nothing the holds above are over, and frees what
     * a copy of the bytes around it refers to: a string, a function value,
     * an interface value, an enum or a `shared` handle is replaced, a map
     * or a set is added to. Read by element_change() alone (#1538). */
    bool               inside;
    /* inside: the place is a String, or an enum with a payload. A view of
     * its bytes, or of its payload, ends with it (view_hit), so the
     * assignment of a global one is kept where no loop over a list would
     * ask for it (#2228, #3089). */
    bool               text;
    /* inside: the place is a StringBuilder that is added to, emptied or
     * finished (is_builder_change). Its buffer moves or is given away: a
     * copy of its bytes (the variable of a loop over what it is in) and a
     * view of its bytes are left with the old one (#2344). Kept wherever
     * the builder is, as the text of a String is. */
    bool               builder;
    int                stored;     /* as Place.stored, counted in `path` */
    int                within;     /* of a hold: as Place.within, counted in `path` */
    int                lent;       /* as Place.lent, counted in `path` */
    PartPath           part;       /* as Place.part, counted in `path` */
    /* replaced: the place holds a value of its type after the change, not
     * null and not the value of an interface (fills). Not set when that is
     * not known. */
    bool               filled;
    /* The change is made through a writable view: an element assigned
     * through one (`m[i] = v`), or one given to a function value, which is
     * taken to assign its elements (given_view_elements). The write lists
     * of the operand rule hold no such change (a view is a parameter passed
     * by value, or a local), so where one is routed (EffectSlot.routed) it
     * is compared with every hold, as a change of a callee the code names
     * is, and not with the views alone (routed_changes, #2725). */
    bool               viewed;
    /* inside, replaced and not `owned`: the elements of a list or an array
     * change places where they are (`reverse()`, `sort()`, the `insert()`
     * of a bounded vector). Nothing is freed and each value goes on in
     * another element, so no loop and no pointer to an element minds. A
     * view that reads bytes of an element itself, the text of a short
     * String above all, is left with those of another value. Read by
     * view_hit() alone (#3081). */
    bool               reorders;
    /* `reorders`: of elements that no view reads bytes of by itself (a
     * number, an object of numbers). Only a call that was given the address
     * of one minds (element_held). */
    bool               plain;
    /* `shrinks`, on a bounded vector whose elements own nothing: nothing is
     * freed and no element moves to another block, so only a view minds,
     * which is longer than the vector from there on (#3167). Read by
     * view_hit() alone. */
    bool               counted;
    /* ROOT_GLOBAL, a global `var` that holds a handle: the function may have
     * given it another object before it gets here, so the change is not known
     * to be of the object the global named when the function was called
     * (#1826). Not in a stub: a function of a library that may assign the
     * global has it for each of its effects on it. */
    bool               late;
    /* ROOT_GLOBAL, the same globals: a call of the function may leave the
     * change out (borrow_sure.c). Asked in a loop whose body assigns the
     * global: what the first turn leaves out, a later one does to another
     * object. */
    bool               maybe;
    Iron_Span          cause;      /* where the function does it */
} Effect;

typedef struct {
    const Iron_Node *key;
    Effect          *effects;      /* stb_ds */
    /* What it changes that an operand of its caller may be reading
     * (borrow_operands.c): read in the same walk, kept apart. */
    Iron_OperandWrite *writes;     /* stb_ds */
    int              generation;   /* the pass that last computed it */
    bool             open;         /* being computed: a recursive call reads what is there */
    bool             final;
    /* What it changes through a method called through an interface: the
     * effects of every implementation, by itself or through its callees
     * (stb_ds). Kept apart from `effects`, which no rule read a signature
     * for, and read for a view that is held alone (routed_of, #2376). */
    Effect          *routed;
} EffectSlot;

/* One table per check of a program (iron_borrow_structural_begin). */
static _Thread_local EffectSlot                 *g_effects;
static _Thread_local const Iron_BorrowSummaries *g_effect_summaries;
static _Thread_local const Iron_Program         *g_effect_program;
/* The roots of the effects on a library's globals (library_global_symbol). */
static _Thread_local Iron_Symbol **g_library_globals; /* stb_ds, each malloc'd */
static _Thread_local int                         g_generation;
static _Thread_local bool                        g_grew;
static _Thread_local bool                        g_cycle;

static void global_loops_forget(void);
static void clashes_forget(void);
static void stub_symbols_forget(void);
static const Iron_Symbol *stub_global_symbol(const char *file, const char *name, size_t len,
                                             const Iron_Type *type);

/* ── A local copy of a global handle (#1769) ─────────────────────────────── */

/* `val k = h` with `h` a global `var` that holds a handle: `k` is a second
 * name of the object `h` names, until `h` is assigned. The copy is followed
 * (place_of gives `k.list` the root `h`) when no assignment of `h` may run
 * while `k` is in use, and that is read from the function itself:
 *
 *   - `k` is used in the statements that follow its declaration in its
 *     block, and nowhere else. None of them may assign `h`: not directly,
 *     not through a call (what the callee changes, itself or through what
 *     it calls; a function value, an interface method or a function without
 *     a body that does not say), not through a `drop` or `copy` block that
 *     may run there (iron_borrow_operand_may_assign_global). Every one of
 *     them is taken to run, lambdas included;
 *   - no lambda, task, parallel loop or `defer` among them mentions `k` or
 *     a `val` that copies it: such code may run after the block is left;
 *   - none of them awaits a task, which may have assigned `h` meanwhile.
 *
 * One answer for each declaration, so that every mention of `k` has the
 * same root: a copy that fails is a root of its own here, and is compared
 * with the global by the places the two are named at in a second reading of
 * the function (copies_read, #1826). A copy that is followed rejects nothing that is right
 * to run: the two names are one object wherever `k` is used. */
typedef struct {
    const Iron_Node  *key;     /* the declaration of the copy */
    const Iron_Block *block;   /* the block it is a statement of */
    int               at;      /* its index there */
} CopySite;
typedef struct { const Iron_Node *key; char value; } CopyVerdict;

static _Thread_local CopySite    *g_copy_sites;      /* stb_ds map, built on the first copy met */
static _Thread_local bool         g_copy_sites_built;
static _Thread_local CopyVerdict *g_copy_verdicts;   /* stb_ds map */

static void global_copies_forget(void) {
    stretches_forget();
    hmfree(g_copy_sites);
    hmfree(g_copy_verdicts);
    g_copy_sites = NULL;
    g_copy_verdicts = NULL;
    g_copy_sites_built = false;
    g_copy_pending = false;
    g_copy_met = false;
}

/* The binding of an arm of a type match on a parameter (`match s { C(c) ->
 * ... }` with `s` of an interface type given by value) is the object where
 * the parameter has it: the pattern, and what is matched (#2966). Built on
 * the first binding of a pattern met. */
typedef struct { const Iron_Node *key; const Iron_Node *value; } MatchedParam;
static _Thread_local MatchedParam *g_matched_params;   /* stb_ds map */
static _Thread_local bool          g_matched_params_built;

static void matched_params_forget(void) {
    hmfree(g_matched_params);
    g_matched_params = NULL;
    g_matched_params_built = false;
}

static bool matched_param_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    if (n->kind != IRON_NODE_MATCH) return true;
    const Iron_MatchStmt *ms = (const Iron_MatchStmt *)n;
    if (ms->is_comptime || !ms->subject || ms->subject->kind != IRON_NODE_IDENT) return true;
    const Iron_Type *t = expr_type(ms->subject);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const Iron_Symbol *sym = ((const Iron_Ident *)ms->subject)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!t || t->kind != IRON_TYPE_INTERFACE || !d || d->kind != IRON_NODE_PARAM ||
        ((const Iron_Param *)d)->is_var)
        return true;
    for (int i = 0; i < ms->case_count; i++) {
        const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
        if (mc && mc->kind == IRON_NODE_MATCH_CASE && mc->pattern &&
            mc->pattern->kind == IRON_NODE_PATTERN)
            hmput(g_matched_params, (const Iron_Node *)mc->pattern, (const Iron_Node *)ms->subject);
    }
    return true;
}

static const Iron_Node *matched_param(const Iron_Ident *id) {
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_PATTERN || !g_effect_program) return NULL;
    if (!g_matched_params_built) {
        g_matched_params_built = true;
        Iron_Visitor v = { NULL, matched_param_visit, NULL };
        int count = g_effect_program->decl_count + g_effect_program->prelude_decl_count;
        for (int i = 0; i < count; i++)
            if (g_effect_program->decls[i]) iron_ast_walk(g_effect_program->decls[i], &v);
    }
    ptrdiff_t at = hmgeti(g_matched_params, d);
    return at >= 0 ? g_matched_params[at].value : NULL;
}

/* The binding of an arm that reads the payload of the subject where the
 * subject has it (`match gm { Msg.Items(q) -> ... }`, #3089): the `match`
 * and, for a pattern written inside another one, that one. */
typedef struct { const Iron_MatchStmt *match; const Iron_Node *around; } PatternAt;
static _Thread_local struct { const Iron_Node *key; PatternAt value; } *g_patterns;   /* stb_ds map */
static _Thread_local bool g_patterns_built;
/* Set while the hold of a view is made (view_hold): the only
 * reader that knows whether the arm has ended. Everywhere else such a
 * binding is a name of its own, since the arm holds the subject. */
static _Thread_local bool g_name_payload;

static void patterns_forget(void) {
    hmfree(g_patterns);
    g_patterns = NULL;
    g_patterns_built = false;
}

static void pattern_note(const Iron_Node *pattern, const Iron_MatchStmt *ms, const Iron_Node *around) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    PatternAt at = { ms, around };
    hmput(g_patterns, pattern, at);
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    for (int i = 0; i < (int)arrlen(p->nested_patterns); i++)
        pattern_note(p->nested_patterns[i], ms, pattern);
}

static bool patterns_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    if (n->kind != IRON_NODE_MATCH || ((const Iron_MatchStmt *)n)->is_comptime) return true;
    const Iron_MatchStmt *ms = (const Iron_MatchStmt *)n;
    for (int i = 0; i < ms->case_count; i++) {
        const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
        if (mc && mc->kind == IRON_NODE_MATCH_CASE) pattern_note(mc->pattern, ms, NULL);
    }
    return true;
}

/* The value the pattern `d` matches, with the step to its payload. */
static bool pattern_place(const Iron_Node *d, Place *out, int guard) {
    ptrdiff_t at = guard > 0 ? hmgeti(g_patterns, d) : -1;
    if (at < 0) return false;
    PatternAt p = g_patterns[at].value;
    if (p.around) {
        if (!pattern_place(p.around, out, guard - 1)) return false;
    } else {
        const Iron_Node *subject = p.match->subject;
        if (!subject || (!place_of(subject, out) && !behind_of(subject, out))) return false;
        const Iron_Type *t = expr_type(subject);
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        /* The binding of a type match is the object the interface value
         * holds: it goes by the name of the value, as after `is`. */
        if (t && t->kind == IRON_TYPE_INTERFACE) return true;
        if (!t || t->kind != IRON_TYPE_ENUM) return false;
    }
    const char *variant = ((const Iron_Pattern *)d)->variant_name;
    if (!variant) return false;
    place_push(out, variant, false, PLACE_WRITTEN);
    return true;
}

static bool payload_place(const Iron_Ident *id, Place *out) {
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!g_name_payload || !d || d->kind != IRON_NODE_PATTERN || !g_effect_program) return false;
    const Iron_Type *t = id->resolved_type ? id->resolved_type : id->resolved_sym->type;
    /* A handle is counted by the arm: what is behind it is not in the
     * subject. */
    if (!t || is_handle(t)) return false;
    if (!g_patterns_built) {
        g_patterns_built = true;
        Iron_Visitor v = { NULL, patterns_visit, NULL };
        int count = g_effect_program->decl_count + g_effect_program->prelude_decl_count;
        for (int i = 0; i < count; i++)
            if (g_effect_program->decls[i]) iron_ast_walk(g_effect_program->decls[i], &v);
    }
    if (!pattern_place(d, out, 16)) return false;
    /* What is stored in the payload itself ends with the subject, as what
     * is stored in an element ends with its list. */
    out->stored = out->depth;
    path_counts(out->path, out->depth, &out->stored, &out->lent);
    /* (Of a payload past the cut no part is told from another: it is held
     * as any place is, in the arm too.) */
    if (place_is_cut(out)) return true;
    out->arm = id->resolved_sym;
    out->arm_depth = out->depth;
    return true;
}

/* The `var` bindings of a view type that the program gives another view:
 * the target of an assignment, or the operand of an address (an argument
 * for a `var` parameter). Built on the first `var` view met. */
static _Thread_local NodeSet *g_view_vars_assigned;   /* stb_ds map */
static _Thread_local bool     g_view_vars_built;

static void view_vars_forget(void) {
    matched_params_forget();
    patterns_forget();
    hmfree(g_view_vars_assigned);
    g_view_vars_assigned = NULL;
    g_view_vars_built = false;
}

static bool view_var_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    /* A view is given for a `var` parameter as it is, with no address
     * written around it: the callee assigns the variable (#2696). */
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_call_target(g_effect_summaries, n);
        Iron_Node **args = NULL, **params = NULL;
        int argc = 0, count = 0;
        if (n->kind == IRON_NODE_CALL) {
            args = ((const Iron_CallExpr *)n)->args;
            argc = ((const Iron_CallExpr *)n)->arg_count;
        } else if (n->kind == IRON_NODE_METHOD_CALL) {
            args = ((const Iron_MethodCallExpr *)n)->args;
            argc = ((const Iron_MethodCallExpr *)n)->arg_count;
        } else {
            args = ((const Iron_ConstructExpr *)n)->args;
            argc = ((const Iron_ConstructExpr *)n)->arg_count;
        }
        if (callee && callee->kind == IRON_NODE_FUNC_DECL) {
            params = ((const Iron_FuncDecl *)callee)->params;
            count = ((const Iron_FuncDecl *)callee)->param_count;
        } else if (callee && callee->kind == IRON_NODE_METHOD_DECL) {
            params = ((const Iron_MethodDecl *)callee)->params;
            count = ((const Iron_MethodDecl *)callee)->param_count;
        }
        for (int i = 0; i < argc && count >= argc; i++) {
            const Iron_Param *p = (const Iron_Param *)params[count - argc + i];
            const Iron_Node *a = args[i];
            if (!p || p->kind != IRON_NODE_PARAM || !p->is_var || !a || a->kind != IRON_NODE_IDENT)
                continue;
            const Iron_Ident *id = (const Iron_Ident *)a;
            const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
            /* (Not by a callee that only advances it: the variable is
             * then a view of what it was a view of, and a loop over it
             * or an element read out of it is held as before.) */
            if (!d || (d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_PARAM) ||
                !is_view(id->resolved_type))
                continue;
            bool keeps;
            if (iron_borrow_operand_is_signature(callee)) {
                /* A call through an interface: every method that implements
                 * the signature keeps it, with the parameter at the same
                 * position (#2725: what such a method changes through the
                 * view is placed at what the variable is a view of). */
                const Iron_Node **impls = NULL;
                int met = 0;
                iron_borrow_operand_implementations(g_effect_summaries, callee, &impls);
                keeps = true;
                for (int k = 0; keeps && k < (int)arrlen(impls); k++) {
                    if (impls[k] == callee) continue;
                    Iron_Node **ip = NULL, *ibody = NULL;
                    int ic = 0, irecv = 0;
                    decl_params(impls[k], &ip, &ic, &irecv, &ibody);
                    met++;
                    keeps = ibody && ip && ic >= argc && ip[ic - argc + i] &&
                            iron_view_var_param_keeps((Iron_Program *)g_effect_program,
                                                      &g_view_memo, impls[k], ip[ic - argc + i]);
                }
                arrfree(impls);
                if (met == 0) keeps = false;
            } else {
                keeps = iron_view_var_param_keeps((Iron_Program *)g_effect_program, &g_view_memo,
                                                  callee, (const Iron_Node *)p);
            }
            if (!keeps) hmput(g_view_vars_assigned, d, 1);
        }
        return true;
    }
    const Iron_Node *target = NULL;
    if (n->kind == IRON_NODE_ASSIGN) target = ((const Iron_AssignStmt *)n)->target;
    else if (n->kind == IRON_NODE_UNARY) target = ((const Iron_UnaryExpr *)n)->operand;
    if (!target || target->kind != IRON_NODE_IDENT) return true;
    const Iron_Ident *id = (const Iron_Ident *)target;
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    /* (A `var` view parameter that its function assigns is, from there on,
     * not the view the caller gave: #2427.) */
    if (d && (d->kind == IRON_NODE_VAR_DECL || d->kind == IRON_NODE_PARAM) &&
        is_view(id->resolved_type))
        hmput(g_view_vars_assigned, d, 1);
    return true;
}

/* Is the local `var` view `decl` given its view once, by its initializer?
 * Not known without the program: then it is not followed. */
static bool view_var_is_bound_once(const Iron_Node *decl) {
    if (!g_effect_program) return false;
    if (!g_view_vars_built) {
        g_view_vars_built = true;
        Iron_Visitor v = { NULL, view_var_visit, NULL };
        int count = g_effect_program->decl_count + g_effect_program->prelude_decl_count;
        for (int i = 0; i < count; i++)
            if (g_effect_program->decls[i]) iron_ast_walk(g_effect_program->decls[i], &v);
    }
    return hmgeti(g_view_vars_assigned, decl) < 0;
}

/* Is `param` a `var` view parameter that its function gives another view:
 * by an assignment, or by a callee that takes it as a `var` parameter and
 * does not keep it? */
static bool view_param_assigned(const Iron_Node *param) {
    return param->kind == IRON_NODE_PARAM && ((const Iron_Param *)param)->is_var &&
           g_effect_program && !view_var_is_bound_once(param);
}

/* The views each view-typed name of a function may be where it is read
 * (Iron_ViewLive.named), for read_site(). One run of the flow of
 * view_check.c for a function, on the first name of it that has no one
 * list; kept until the next program. */
typedef struct { const Iron_Node *key; const Iron_Node **value; } NameOrigins;   /* stb_ds array */
typedef struct { const Iron_Node *key; const Iron_Node *value; } ParamName;
typedef struct {
    const Iron_Node *key;      /* the function */
    NameOrigins     *names;    /* a name -> where the views it may be were made */
    /* a name -> those of them it holds as the result of a call that was
     * given the view (Fact.part) */
    NameOrigins     *parts;
    ParamName       *params;   /* a view parameter -> a name of it */
} NamesSlot;
static _Thread_local NamesSlot *g_view_names;

static void view_names_forget(void) {
    for (int i = 0; i < (int)hmlen(g_view_names); i++) {
        for (int k = 0; k < (int)hmlen(g_view_names[i].names); k++)
            arrfree(g_view_names[i].names[k].value);
        hmfree(g_view_names[i].names);
        for (int k = 0; k < (int)hmlen(g_view_names[i].parts); k++)
            arrfree(g_view_names[i].parts[k].value);
        hmfree(g_view_names[i].parts);
        hmfree(g_view_names[i].params);
    }
    hmfree(g_view_names);
    g_view_names = NULL;
}

static bool names_may_change(void *ctx, Iron_Node *event, Iron_Node *origin, bool part) {
    (void)ctx; (void)event; (void)origin; (void)part;
    return false;
}

static void names_live(void *ctx, Iron_Node *event, Iron_Node *origin, bool part, int held,
                       bool under, bool past, bool copied) {
    (void)under; (void)past; (void)copied;
    (void)ctx; (void)event; (void)origin; (void)part; (void)held;
}

static void names_given(void *ctx, Iron_Node *event, Iron_Node *operand, Iron_Node *origin,
                        bool part, bool past) {
    (void)ctx; (void)event; (void)operand; (void)origin; (void)part; (void)past;
}

static void names_put(NameOrigins **names, const Iron_Node *at, const Iron_Node *origin) {
    ptrdiff_t i = hmgeti(*names, at);
    const Iron_Node **origins = i >= 0 ? (*names)[i].value : NULL;
    for (int k = 0; k < (int)arrlen(origins); k++)
        if (origins[k] == origin) return;
    arrput(origins, origin);
    hmput(*names, at, origins);
}

static void names_named(void *ctx, Iron_Node *at, Iron_Node *origin, bool part) {
    NamesSlot *slot = (NamesSlot *)ctx;
    if (!at || !origin || at->kind != IRON_NODE_IDENT) return;
    if (origin->kind == IRON_NODE_PARAM) {
        /* The parameter by its own name: that name is the view. */
        const Iron_Symbol *sym = ((const Iron_Ident *)at)->resolved_sym;
        if (sym && sym->decl_node == origin) {
            if (hmgeti(slot->params, (const Iron_Node *)origin) < 0)
                hmput(slot->params, (const Iron_Node *)origin, (const Iron_Node *)at);
            /* (One the function assigns has the readings of a variable,
             * and this is one of them.) */
            if (!view_param_assigned(origin)) return;
        }
    } else if (origin->kind != IRON_NODE_CALL && origin->kind != IRON_NODE_METHOD_CALL &&
               origin->kind != IRON_NODE_IDENT && origin->kind != IRON_NODE_FIELD_ACCESS &&
               origin->kind != IRON_NODE_INDEX) {
        return;
    }
    names_put(part ? &slot->parts : &slot->names, at, origin);
}

static ptrdiff_t view_names_of(const Iron_Node *root) {
    ptrdiff_t at = hmgeti(g_view_names, root);
    if (at >= 0) return at;
    NamesSlot slot = { root, NULL, NULL, NULL };
    if (g_effect_program) {
        PickScope scope = picks_off();
        Iron_Arena scratch = iron_arena_create(4096);
        Iron_ViewLive client;
        memset(&client, 0, sizeof(client));
        client.ctx = &slot;
        client.may_change = names_may_change;
        client.live = names_live;
        client.given = names_given;
        client.named = names_named;
        iron_view_live((Iron_Program *)g_effect_program, (Iron_Node *)root, &scratch, &client);
        iron_arena_free(&scratch);
        picks_on(scope);
    }
    hmputs(g_view_names, slot);
    return hmgeti(g_view_names, root);
}

#define SITE_READINGS 256
#define SITE_NAMES 16

/* What the name `at`, in `decl`, may be read as (stb_ds, the caller's):
 * where each view it may be was made, for a view parameter of the function
 * a name of the parameter, and for the view parameter of a lambda each
 * view a callee gives it. */
typedef struct { const Iron_Node *as; ViewGiven given; bool is_given; bool part; } Reading;

static Reading *view_readings(const Iron_Node *decl, const Iron_Node *at) {
    Reading *out = NULL;
    const Iron_Symbol *sym = at->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)at)->resolved_sym
                                                         : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (d && d->kind == IRON_NODE_PARAM && !view_param_assigned(d)) {
        ptrdiff_t g = g_lambda_given && hmlen(*g_lambda_given) ? hmgeti(*g_lambda_given, d) : -1;
        const Hold *given = g >= 0 ? (*g_lambda_given)[g].value : NULL;
        for (int k = 0; k < (int)arrlen(given); k++) {
            const Hold *h = &given[k];
            bool part = view_is_part(h);
            bool fixed = h->view_of == VIEW_OF_BOUNDED || h->view_of == VIEW_OF_FIXED ||
                         (h->view_of == VIEW_OF_PART && h->whole);
            if (!fixed && !part && h->view_of != VIEW_OF_LIST && h->view_of != VIEW_OF_PARAM)
                continue;
            /* (A list behind a handle that has no name is no place a
             * loop or a pointer is held at.) */
            if (h->place.behind) continue;
            Reading r;
            memset(&r, 0, sizeof(r));
            r.given.place = h->place;
            if (part) part_open(&r.given.place, NULL);
            r.given.fixed = fixed;
            r.is_given = true;
            arrput(out, r);
        }
        return out;
    }
    ptrdiff_t slot = view_names_of(decl);
    /* (The second round: what the name holds as the result of a call that
     * was given the view, #2547.) */
    for (int part = 0; part < 2; part++) {
        /* (Through the field: a lookup in an empty table sets it.) */
        NameOrigins **names = part ? &g_view_names[slot].parts : &g_view_names[slot].names;
        ptrdiff_t i = hmgeti(*names, at);
        const Iron_Node **origins = i >= 0 ? (*names)[i].value : NULL;
        for (int k = 0; k < (int)arrlen(origins); k++) {
            Reading r;
            memset(&r, 0, sizeof(r));
            r.as = origins[k];
            r.part = part != 0;
            if (r.as->kind == IRON_NODE_PARAM) {
                ptrdiff_t p = hmgeti(g_view_names[slot].params, r.as);
                if (p < 0) continue;
                r.as = g_view_names[slot].params[p].value;
            }
            arrput(out, r);
        }
    }
    return out;
}

/* Reads a site of the function `decl`: run(ctx, n), and when that met
 * names of views that have no one list, once more for each view such a
 * name may be (see g_picks). A site that names several is read for every
 * choice of theirs, or, past SITE_READINGS, for every choice of each two:
 * a rule compares one hold with one change, each of which is placed by one
 * name. `*again` (may be NULL) is set while a reading is one of those: what
 * a reading keeps for later is then added to what is kept. */

typedef void (*SiteRun)(void *ctx, Iron_Node *n);

static void pick_put(const Iron_Node *at, const Reading *r) {
    ViewPick pick = { at, r->is_given ? NULL : r->as, r->is_given ? &r->given : NULL, r->part };
    arrput(g_picks, pick);
}

/* Do the readings from `base` on name a view by itself: a name that is
 * read as an expression in which it stands (`r = r[0].subs.view()` in a
 * loop), directly or through the other names? Such a choice names no list:
 * a name stands for one view in a reading, and the view a cursor is of
 * after two turns is not one. */
typedef struct { const Iron_Node *at; bool found; } PickNamed;

static bool pick_named_visit(Iron_Visitor *v, Iron_Node *n) {
    PickNamed *p = v->ctx;
    if (n == p->at) p->found = true;
    return !p->found;
}

/* Is the pick a name of a view parameter that is read as the parameter
 * itself, the view the caller gave? The name it is read as is any name of
 * the parameter, and can be the very name that is read (#3198). Such a
 * reading ends there (view_origin_of), so it leads to no other name. */
static bool pick_is_parameter(const ViewPick *p) {
    if (!p->as || p->as->kind != IRON_NODE_IDENT || p->at->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *at = ((const Iron_Ident *)p->at)->resolved_sym;
    const Iron_Symbol *as = ((const Iron_Ident *)p->as)->resolved_sym;
    return at && as && at->decl_node && at->decl_node == as->decl_node &&
           at->decl_node->kind == IRON_NODE_PARAM;
}

static bool picks_circular(int base) {
    int count = (int)arrlen(g_picks) - base;
    if (count <= 0 || count > SITE_NAMES) return count > SITE_NAMES;
    /* reach[i] has bit k when the name of pick k stands in what pick i is
     * read as; closed under following a name. */
    unsigned reach[SITE_NAMES];
    for (int i = 0; i < count; i++) {
        reach[i] = 0;
        const Iron_Node *as = g_picks[base + i].as;
        if (!as || pick_is_parameter(&g_picks[base + i])) continue;
        for (int k = 0; k < count; k++) {
            PickNamed named = { g_picks[base + k].at, false };
            Iron_Visitor v = { &named, pick_named_visit, NULL };
            iron_ast_walk((Iron_Node *)as, &v);
            if (named.found) reach[i] |= 1u << k;
        }
    }
    for (int round = 0; round < count; round++)
        for (int i = 0; i < count; i++)
            for (int k = 0; k < count; k++)
                if (reach[i] & (1u << k)) reach[i] |= reach[k];
    for (int i = 0; i < count; i++)
        if (reach[i] & (1u << i)) return true;
    return false;
}

static void read_site(const Iron_Node *decl, SiteRun run, void *ctx, Iron_Node *n, bool *again) {
    const Iron_Node **unnamed = NULL;
    const Iron_Node ***outer = g_probe;
    g_probe = &unnamed;
    run(ctx, n);
    if (!arrlen(unnamed) || !decl) {
        g_probe = outer;
        arrfree(unnamed);
        return;
    }
    bool was = again ? *again : false;
    if (again) *again = true;
    int base = (int)arrlen(g_picks);
    Reading *as[SITE_NAMES];
    int choice[SITE_NAMES];
    /* A reading can meet names the ones before did not reach (a name in
     * the expression another is read as): all are read again with it. */
    for (int known = 0; known < (int)arrlen(unnamed) && known < SITE_NAMES;) {
        known = (int)arrlen(unnamed) < SITE_NAMES ? (int)arrlen(unnamed) : SITE_NAMES;
        long total = 1;
        for (int i = 0; i < known; i++) {
            as[i] = view_readings(decl, unnamed[i]);
            if (arrlen(as[i]) > 0 && total <= SITE_READINGS) total *= (long)arrlen(as[i]);
        }
        if (total <= SITE_READINGS) {
            for (int i = 0; i < known; i++) choice[i] = 0;
            for (bool more = true; more;) {
                for (int i = 0; i < known; i++)
                    if (arrlen(as[i])) pick_put(unnamed[i], &as[i][choice[i]]);
                if ((int)arrlen(g_picks) > base && !picks_circular(base)) run(ctx, n);
                arrsetlen(g_picks, base);
                more = false;
                for (int i = 0; !more && i < known; i++) {
                    if (!arrlen(as[i])) continue;
                    if (++choice[i] < (int)arrlen(as[i])) more = true;
                    else choice[i] = 0;
                }
            }
        } else {
            for (int i = 0; i < known; i++) {
                for (int j = i; j < known; j++) {
                    for (int a = 0; a < (int)arrlen(as[i]); a++) {
                        for (int b = 0; b < (j == i ? 1 : (int)arrlen(as[j])); b++) {
                            pick_put(unnamed[i], &as[i][a]);
                            if (j != i) pick_put(unnamed[j], &as[j][b]);
                            if (!picks_circular(base)) run(ctx, n);
                            arrsetlen(g_picks, base);
                        }
                    }
                }
            }
        }
        for (int i = 0; i < known; i++) arrfree(as[i]);
    }
    if (again) *again = was;
    g_probe = outer;
    arrfree(unnamed);
}

/* For the rule of the operands (borrow_operands.c), which names an element
 * of a view by the list the view is of: a site of `decl` read as
 * read_site() reads it, and the view a name stands for in such a reading
 * (#2734). The view parameter of a lambda has no reading here: what a
 * callee gives it is known to the walk of this rule only. */
/* The views the callees of the function that was last checked give the
 * view parameters of its lambdas (Structural.lambda_views), kept when its
 * walk ends for the rule of the operands, which runs next and reads a
 * site in such a lambda once for each of them (#2734). */
static _Thread_local struct ViewsLive *g_kept_lambda_views;
static _Thread_local const Iron_Node  *g_kept_lambda_decl;

static void kept_lambda_views_forget(void) {
    for (int i = 0; i < (int)hmlen(g_kept_lambda_views); i++) arrfree(g_kept_lambda_views[i].value);
    hmfree(g_kept_lambda_views);
    g_kept_lambda_views = NULL;
    g_kept_lambda_decl = NULL;
}

void iron_borrow_read_site(const Iron_Node *decl, void (*run)(void *ctx, Iron_Node *n), void *ctx,
                           Iron_Node *n) {
    PickScope scope = picks_off();
    if (decl && decl == g_kept_lambda_decl && hmlen(g_kept_lambda_views))
        g_lambda_given = &g_kept_lambda_views;
    read_site(decl, run, ctx, n, NULL);
    picks_on(scope);
}

const Iron_Node *iron_borrow_view_origin_read(const Iron_Node *e) { return view_origin(e); }

bool iron_borrow_view_given_read(const Iron_Node *name, const Iron_Symbol **root,
                                 const char **steps, int max, int *depth, bool *cut) {
    const ViewPick *pick = (int)arrlen(g_picks) > g_pick_base ? view_pick_of(name) : NULL;
    if (!pick || !pick->given) return false;
    const Place *p = &pick->given->place;
    int kept = place_is_cut(p) ? p->depth - 1 : p->depth;
    if (!p->root || p->behind) return false;
    *cut = kept < p->depth || kept > max;
    if (kept > max) kept = max;
    *root = p->root;
    *depth = kept;
    for (int i = 0; i < kept; i++) steps[i] = is_element_step(p->path[i]) ? NULL : p->path[i];
    return true;
}

static bool is_global_var_decl(const Iron_Node *d) {
    return d && d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

/* `val k = h`, a statement of a block, with `h` a global `var` that holds a
 * `shared` handle. Not a pointer: replacing one gives back no memory, so
 * the list of changes of the operand rule, which the answer is read from,
 * does not record an assignment of it by a callee. */
static bool is_global_copy(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)n;
    if (vd->is_global || vd->binding_count > 0 || !vd->init || vd->init->kind != IRON_NODE_IDENT)
        return false;
    const Iron_Ident *src = (const Iron_Ident *)vd->init;
    const Iron_Type *t = src->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return src->resolved_sym && src->resolved_sym->sym_kind == IRON_SYM_VARIABLE &&
           is_global_var_decl(src->resolved_sym->decl_node) && t && t->kind == IRON_TYPE_RC;
}

static bool copy_site_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    if (n->kind != IRON_NODE_BLOCK) return true;
    const Iron_Block *blk = (const Iron_Block *)n;
    for (int i = 0; i < blk->stmt_count; i++) {
        if (!is_global_copy(blk->stmts[i])) continue;
        CopySite site = { blk->stmts[i], blk, i };
        hmputs(g_copy_sites, site);
    }
    return true;
}

typedef struct {
    const Iron_Symbol *copy;
    const Iron_Node   *global;    /* the declaration of the global */
    int                later;     /* lambdas, tasks, parallel loops and `defer`s entered */
    bool               fails;
    const Iron_Node  **lambdas;   /* stb_ds: bound to a `val`, read where they are named */
} CopyScan;

/* Is `sym` the copy, or a `val` that copies it? */
static bool names_copy(const Iron_Symbol *sym, const Iron_Symbol *copy) {
    for (int i = 0; sym && i < 8; i++) {
        if (sym == copy) return true;
        const Iron_Node *d = sym->decl_node;
        if (!d || d->kind != IRON_NODE_VAL_DECL) return false;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->binding_count > 0 || !vd->init || vd->init->kind != IRON_NODE_IDENT) return false;
        sym = ((const Iron_Ident *)vd->init)->resolved_sym;
    }
    return false;
}

static bool runs_later(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool copy_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    CopyScan *x = (CopyScan *)v->ctx;
    if (x->fails) return false;
    if (n->kind == IRON_NODE_AWAIT ||
        (n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->is_task_take)) {
        x->fails = true;
        return false;
    }
    if (runs_later(n)) x->later++;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)n;
        if (x->later > 0 && names_copy(id->resolved_sym, x->copy)) {
            x->fails = true;
            return false;
        }
        /* A lambda bound to a `val` runs where the name is called or given
         * to a callee: its body is read as code of this place. */
        const Iron_Node *lambda = bound_lambda(n);
        bool seen = false;
        for (int i = 0; lambda && i < (int)arrlen(x->lambdas); i++)
            if (x->lambdas[i] == lambda) seen = true;
        if (lambda && !seen && ((const Iron_LambdaExpr *)lambda)->body) {
            arrput(x->lambdas, lambda);
            x->later++;
            iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, v);
            x->later--;
            if (x->fails) return false;
        }
    }
    if (iron_borrow_operand_may_assign_global(g_effect_summaries, n, x->global, NULL)) {
        x->fails = true;
        return false;
    }
    return true;
}

static void copy_scan_leave(Iron_Visitor *v, Iron_Node *n) {
    CopyScan *x = (CopyScan *)v->ctx;
    /* A node whose visit failed is not left: the count is not read again. */
    if (!x->fails && runs_later(n)) x->later--;
}

static bool global_copy_followed(const Iron_Node *copy_decl, const Iron_Symbol *copy,
                                 const Iron_Symbol *global) {
    if (!g_effect_summaries || !g_effect_program || !is_global_copy(copy_decl) ||
        !global->decl_node)
        return false;
    if (g_copy_pending) {
        g_copy_met = true;
        return false;
    }
    ptrdiff_t at = hmgeti(g_copy_verdicts, copy_decl);
    if (at >= 0) return g_copy_verdicts[at].value != 0;
    if (!g_copy_sites_built) {
        g_copy_sites_built = true;
        Iron_Visitor v = { NULL, copy_site_visit, NULL };
        int count = g_effect_program->decl_count + g_effect_program->prelude_decl_count;
        for (int i = 0; i < count; i++)
            if (g_effect_program->decls[i]) iron_ast_walk(g_effect_program->decls[i], &v);
    }
    bool followed = false;
    at = hmgeti(g_copy_sites, copy_decl);
    if (at >= 0) {
        const Iron_Block *blk = g_copy_sites[at].block;
        int first = g_copy_sites[at].at + 1;
        CopyScan x = { copy, global->decl_node, 0, false, NULL };
        Iron_Visitor v = { &x, copy_scan_visit, copy_scan_leave };
        for (int i = first; i < blk->stmt_count && !x.fails; i++)
            if (blk->stmts[i]) iron_ast_walk(blk->stmts[i], &v);
        arrfree(x.lambdas);
        followed = !x.fails;
    }
    hmput(g_copy_verdicts, copy_decl, followed ? 1 : 0);
    return followed;
}

void iron_borrow_structural_begin(const Iron_BorrowSummaries *summaries) {
    for (int i = 0; i < (int)hmlen(g_effects); i++) {
        arrfree(g_effects[i].effects);
        arrfree(g_effects[i].writes);
        arrfree(g_effects[i].routed);
    }
    hmfree(g_effects);
    clashes_forget();
    stub_symbols_forget();
    kept_lambda_views_forget();
    for (int i = 0; i < (int)arrlen(g_library_globals); i++) free(g_library_globals[i]);
    arrfree(g_library_globals);
    g_library_globals = NULL;
    escaped_forget();
    for (int i = 0; i < (int)arrlen(g_behind_names); i++) free(g_behind_names[i]);
    arrfree(g_behind_names);
    g_behind_names = NULL;
    iron_borrow_operand_forget();
    hmfree(g_global_keeps);
    g_global_keeps = NULL;
    hmfree(g_holds_itself);
    g_holds_itself = NULL;
    for (int i = 0; i < (int)hmlen(g_seen_params); i++) hmfree(g_seen_params[i].value);
    hmfree(g_seen_params);
    g_seen_params = NULL;
    global_loops_forget();
    global_copies_forget();
    view_vars_forget();
    view_names_forget();
    iron_view_live_forget(&g_view_memo);
    g_effect_program = NULL;
    g_effects = NULL;
    iron_method_index_free(g_methods);
    g_methods = NULL;
    g_methods_program = NULL;
    g_effect_summaries = summaries;
    g_generation = 0;
}

void iron_borrow_structural_set_program(const Iron_Program *program) {
    g_effect_program = program;
}

const Iron_Program *iron_borrow_structural_program(void) {
    return g_effect_program;
}

void iron_borrow_structural_end(void) {
    /* (Empty here; their buffers would stay until the thread ends.) */
    arrfree(g_subst);
    arrfree(g_picks);
    iron_borrow_structural_begin(NULL);
}

static void decl_params(const Iron_Node *decl, Iron_Node ***params, int *count, int *recv,
                        Iron_Node **body) {
    *recv = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)decl;
        *params = fd->params;
        *count = fd->param_count;
        *body = fd->body;
    } else if (decl->kind != IRON_NODE_METHOD_DECL) {
        /* The initializer of a global (#2639): no parameter, and the
         * declaration is its own body. */
        *params = NULL;
        *count = 0;
        *body = (Iron_Node *)decl;
    } else {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        *params = md->params;
        *count = md->param_count;
        *recv = iron_method_recv_count(md);
        *body = md->body;
    }
}

/* The receiver and the arguments of a call. */
static void call_args(const Iron_Node *call, const Iron_Node **receiver, Iron_Node ***args,
                      int *arg_count) {
    *receiver = NULL;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        *args = ce->args;
        *arg_count = ce->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)call;
        *args = ce->args;
        *arg_count = ce->arg_count;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        *args = mc->args;
        *arg_count = mc->arg_count;
        *receiver = mc->object;
    }
}

static bool same_part(const PartPath *a, const PartPath *b) {
    return a->from == b->from && a->past == b->past &&
           (!a->from || a->elem == b->elem ||
            (a->elem && b->elem && iron_type_equals(a->elem, b->elem)));
}

static bool same_effect(const Effect *a, const Effect *b) {
    if (a->root != b->root || a->global != b->global || a->depth != b->depth ||
        a->replaced != b->replaced || a->is_table != b->is_table || a->whole != b->whole ||
        a->within != b->within || a->filled != b->filled ||
        a->handle != b->handle || a->shrinks != b->shrinks || a->inside != b->inside ||
        a->owned != b->owned || a->stored != b->stored || a->lent != b->lent ||
        a->builder != b->builder || !same_part(&a->part, &b->part) ||
        a->reorders != b->reorders || a->plain != b->plain || a->counted != b->counted ||
        a->viewed != b->viewed)
        return false;
    if (a->root == ROOT_SHARED && !iron_type_equals(a->elem, b->elem)) return false;
    if (a->root == ROOT_BEHIND && !iron_type_equals(a->behind, b->behind)) return false;
    for (int i = 0; i < a->depth; i++)
        if (strcmp(a->path[i], b->path[i]) != 0) return false;
    return true;
}

/* The effects of one function while they are collected. There is no limit
 * on their number: an effect that is left out is a change the callers do
 * not see, and a loop of theirs over that list is then accepted. `heads`
 * and `next` find the effects that share a hash, so that a function which
 * changes many lists is not compared with itself effect by effect. */
typedef struct { uint64_t key; int value; } EffectHead;

typedef struct {
    Effect     *list;    /* stb_ds, in the order found */
    EffectHead *heads;   /* stb_ds: hash -> the last effect added with it */
    int        *next;    /* stb_ds: per effect, the one before it with its hash, or -1 */
} EffectSet;

typedef struct ClashSet ClashSet;
typedef struct Loops Loops;

/* What the `//iron:clashes` line above a declaration of a library stub is
 * read into; any part may be NULL. */
typedef struct {
    ClashSet  *clashes;
    int        param;      /* `loops`: around the calls of params[param] */
    Loops     *loops;
    EffectSet *does, *may; /* what the function changes; valid with `exact` */
    bool       exact;      /* the line lists every change */
} StubLine;

static bool stub_clashes_read(const Iron_Node *decl, StubLine *into);

/* Equal for effects that same_effect() calls the same. The element type of
 * a shared list is compared by structure there, and is left out here. */
static bool handle_globals(void) {
    if (g_handle_globals == 0) {
        g_handle_globals = g_effect_program ? 1 : 2;
        for (int i = 0; g_effect_program && i < g_effect_program->decl_count; i++) {
            const Iron_Node *d = g_effect_program->decls[i];
            if (!d || d->kind != IRON_NODE_VAR_DECL) continue;
            const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
            const Iron_Type *t = vd->declared_type;
            while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
            if (!t || t->kind == IRON_TYPE_RC) g_handle_globals = 2;
        }
    }
    return g_handle_globals == 2;
}

static uint64_t effect_key(const Effect *e) {
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t x = (uint64_t)(uint32_t)e->root | ((uint64_t)e->depth << 32) |
                 (e->replaced ? 1ull << 40 : 0) | (e->is_table ? 1ull << 41 : 0) |
                 (e->whole ? 1ull << 42 : 0) | (e->handle ? 1ull << 43 : 0) |
                 (e->shrinks ? 1ull << 44 : 0) | (e->inside ? 1ull << 45 : 0) |
                 (e->builder ? 1ull << 46 : 0) | (e->reorders ? 1ull << 47 : 0) |
                 (e->counted ? 1ull << 48 : 0);
    h = (h ^ x) * 0x100000001b3ull;
    h = (h ^ (uint64_t)(uintptr_t)e->global) * 0x100000001b3ull;
    for (int i = 0; i < e->depth; i++) {
        for (const char *s = e->path[i]; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = (h ^ 0x2e) * 0x100000001b3ull;
    }
    return h;
}

/* The same change, made in two places: early when one is, and sure when one of
 * those that are as early is. */
static void when_merge(Effect *had, const Effect *e) {
    if (had->late == e->late) had->maybe = had->maybe && e->maybe;
    else if (had->late) had->maybe = e->maybe;
    had->late = had->late && e->late;
}

static void add_effect(EffectSet *set, const Effect *e) {
    uint64_t key = effect_key(e);
    ptrdiff_t at = hmgeti(set->heads, key);
    int head = at >= 0 ? set->heads[at].value : -1;
    for (int i = head; i >= 0; i = set->next[i]) {
        if (!same_effect(&set->list[i], e)) continue;
        set->list[i].kept = set->list[i].kept && e->kept;
        when_merge(&set->list[i], e);
        return;
    }
    arrput(set->list, *e);
    arrput(set->next, head);
    hmput(set->heads, key, (int)arrlen(set->list) - 1);
}

/* The effects collected (stb_ds, the caller's from here on). */
static Effect *effect_set_take(EffectSet *set) {
    Effect *list = set->list;
    hmfree(set->heads);
    arrfree(set->next);
    set->list = NULL;
    return list;
}

/* Names `place`, seen in the body of `decl`, something the caller can see?
 * Fills the root of `e`. */
/* lambda_givens(): the handle that is given beside the lambda whose body is
 * read, in the function `g_beside_decl`. What the body changes behind it
 * has the root ROOT_BESIDE, whether or not the callers of that function can
 * name the handle. Not in force while the effects of another function are
 * computed (compute_effects). */
static _Thread_local const Place     *g_beside_place;
static _Thread_local const Iron_Node *g_beside_decl;

static bool effect_root_named(const Place *place, const Iron_Node *decl, Effect *e);

static bool effect_root(const Place *place, const Iron_Node *decl, Effect *e) {
    if (g_beside_place && decl == g_beside_decl && may_be_under(place, g_beside_place)) {
        e->root = ROOT_BESIDE;
        return true;
    }
    return effect_root_named(place, decl, e);
}

static bool effect_root_named(const Place *place, const Iron_Node *decl, Effect *e) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    if (place->behind) {
        e->root = ROOT_BEHIND;
        e->behind = place->behind;
        return true;
    }
    if (strcmp(place->root_name, "self") == 0 && decl->kind == IRON_NODE_METHOD_DECL &&
        !((const Iron_MethodDecl *)decl)->is_static) {
        e->root = ROOT_SELF;
        return true;
    }
    const Iron_Symbol *sym = place->root;
    if (!sym || !sym->decl_node) return false;
    const Iron_Node *d = sym->decl_node;
    /* A `shared` handle of the function's own that is not known to hold an
     * object of its own (a `var`, a `val` bound to a field, an element or
     * the result of a call, the parameter of a lambda, the variable of a
     * loop, the binding of a pattern): what is behind it the callers may
     * have behind a handle of theirs. */
    bool local = !(d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) &&
                 !(d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global);
    /* The parameter of a lambda whose every run is read with the places it
     * is run with (#2677): where the lambda is written it stands for
     * nothing the callers have, and each of those readings names what it
     * stands for (handle_now). Not in a reading where it stands for an
     * argument that is no place; and not in the list of what the function
     * changes for its callers when the lambda is given to a function:
     * the reading with the places that function calls it with compares
     * the views held in this function, and leaves no effect in that list
     * (`func w(o) { ap1(func(k) { k.more() }, o) }` changes behind some
     * handle, as `ap1(grow, o)` does, #2646). */
    if (local && place->object && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var &&
        handle_known(sym, decl) == HANDLE_UNKNOWN && lambda_param_seen(decl, d) &&
        !(g_listing_effects > 0 && lambda_param_given(decl, d))) {
        bool none = false;
        for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--)
            if (g_subst[i].param == d) { none = g_subst[i].none; break; }
        if (!none) return false;
    }
    if (local && place->object && handle_known(sym, decl) == HANDLE_UNKNOWN) {
        e->root = ROOT_BEHIND;
        e->behind = place->object;
        return true;
    }
    if (d->kind == IRON_NODE_PARAM) {
        const Iron_Param *p = (const Iron_Param *)d;
        /* A parameter passed by value is the callee's own copy. A view is
         * a view of the caller's list, and a value that holds a builder is
         * lent where the caller has it: a view of that builder, and the
         * variable of a loop over a list of such values, are left with the
         * buffer the builder leaves when the function changes it under
         * another name (#2344). */
        if (!p->is_var && !is_handle(p->resolved_type) && !is_view(p->resolved_type) &&
            !lends_builder(p->resolved_type, 0))
            return false;
        for (int i = recv; i < count; i++)
            if (params[i] == d) { e->root = i; return true; }
        return false;
    }
    if ((d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) ||
        (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global)) {
        e->late = false;
        if (stretch_numbered(sym) || (place->at && g_stretching)) {
            bool entry = stretch_is_entry(d, place->at);
            /* (What is named by its own name was listed without numbers.) */
            if (!entry && g_stretching->mode == STRETCH_COMPARE) return false;
            e->late = !entry;
        }
        e->root = ROOT_GLOBAL;
        e->global = sym;
        return true;
    }
    return false;
}

static bool is_change(const char *m, bool table);
static bool changes(const Iron_Type *t, const char *m);
static bool is_shrink(const char *m);
static const Effect *effects_of(const Iron_Node *decl);
static const Effect *routed_of(const Iron_Node *decl);
static bool effect_decl(const Iron_Node *decl);

/* A list the function reaches through an `rc` handle that is not one of
 * its parameters: one read from a field (`self.log.push(x)` with `log` an
 * `rc [T]`, `node.next.items.clear()`), or a local that was. Which list
 * that is, the caller cannot tell: any shared list of the element type. */
static bool shared_list(const Iron_Node *object) {
    bool through = false;
    const Iron_Node *e = object;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = obj ? expr_type(obj) : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_RC) {
            if (obj->kind != IRON_NODE_IDENT) return true;
            through = true;
        }
        e = obj;
    }
    if (!through || !e || e->kind != IRON_NODE_IDENT) return false;
    /* A local handle: shared when it was read out of something. */
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global)
        init = ((const Iron_ValDecl *)d)->init;
    else if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
        init = ((const Iron_VarDecl *)d)->init;
    return init && (init->kind == IRON_NODE_FIELD_ACCESS || init->kind == IRON_NODE_INDEX);
}

/* Where an effect of the callee of `call` lands in the calling function:
 * the argument the effect's root was given, followed by the effect's path.
 * False when the argument is not a place the caller can name. */
/* The type of the object a global that is a `shared` handle is to; NULL
 * for any other global. */
static const Iron_Type *global_type(const Iron_Symbol *g) {
    const Iron_Type *gt = g->type;
    const Iron_Node *gd = g->decl_node;
    if (!gt && gd && gd->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)gd)->init)
        gt = expr_type(((const Iron_ValDecl *)gd)->init);
    if (!gt && gd && gd->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)gd)->init)
        gt = expr_type(((const Iron_VarDecl *)gd)->init);
    return gt;
}

static const Iron_Type *global_object(const Iron_Symbol *g) { return rc_object(global_type(g)); }

/* What an effect adds to `stored` of the place it lands on: its own count,
 * which goes on behind the place of the argument (place_extend). An effect
 * on a view parameter counts the element step of the view as an element of
 * a growable list, since the
 * function cannot see what it was given a view of (view_list). The call
 * can: when the argument is a view of an array of fixed size or of a
 * bounded vector (`fixed`), the elements lie where the array sits, and
 * that step is no buffer of a list. What the argument's own place counts
 * stays. (A function can assign an element of its view parameter or a
 * field of one, and nothing further down: `stored` is 1 for every effect
 * it has there.) #2749. */
static int effect_stored(int stored, bool fixed) {
    return stored <= 0 || (fixed && stored == 1) ? 0 : stored;
}

/* The place of an argument, for an effect on its parameter: place_of(), or
 * behind_of() with `behind`. A view is named by what it is a view of, and
 * `*fixed` says whether that is an array of fixed size or a bounded
 * vector (one walk of the view for both). */
static bool behind_of(const Iron_Node *e, Place *out);
static bool arg_place(const Iron_Node *arg, bool behind, Place *out, bool *fixed) {
    *fixed = false;
    bool called = false;
    const Iron_Type *t = arg ? expr_type(arg) : NULL;
    if (is_view(t)) arg = view_list_of(arg, fixed, &called);
    if (!arg || !(behind ? behind_of(arg, out) : place_of(arg, out))) return false;
    if (called) part_open(out, t->view.elem);
    return true;
}

/* The receiver `arg` of a `readonly` method, reached through a parameter
 * that is given by value, is lent to the method as an argument is: the call
 * keeps what it owns itself and pins its lists. A receiver that cannot be
 * copied is read where it lies. */
static void lent_receiver(Place *out, const Iron_Node *callee, const Iron_Node *arg) {
    if (callee->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)callee)->is_readonly)
        return;
    const Iron_Node *d = out->root ? out->root->decl_node : NULL;
    const Iron_Type *t = expr_type(arg);
    if (!d || d->kind != IRON_NODE_PARAM || ((const Iron_Param *)d)->is_var ||
        !lent_mode(((const Iron_Param *)d)->resolved_type) || !t || iron_type_nocopy_part(t))
        return;
    out->lent = out->depth + 1;
}

/* `h`, or a copy that every turn makes, given to a function that may leave the
 * change `e` out: a later turn gives it another object (Effect.maybe). */
static void may_be_later(const Effect *e, Place *out) {
    if (e->maybe && out->at && stretch_numbered(out->root))
        out->at = iron_borrow_stretch_maybe(stretches_now(out->root->decl_node), out->at);
}

static bool effect_place(const Effect *e, const Iron_Node *call, const Iron_Node *callee,
                         Place *out, bool *is_table_out) {
    memset(out, 0, sizeof(*out));
    *is_table_out = e->is_table;
    bool fixed = false;
    if (e->root == ROOT_SHARED) return false;
    if (e->root == ROOT_GLOBAL) {
        if (e->whole || !e->global) return false;
        out->root = e->global;
        out->written = e->global;
        out->root_name = e->global->name ? e->global->name : "?";
        /* A global that is a `shared` handle: the object it is to, for a
         * view held behind another handle of the type (one_object). */
        out->object = global_object(e->global);
        out->at = stretch_of_call(e->global, e->late, e->maybe, call, callee);
    } else {
        Iron_Node **params, *body, **args;
        int count, recv, arg_count;
        const Iron_Node *receiver, *arg = NULL;
        decl_params(callee, &params, &count, &recv, &body);
        call_args(call, &receiver, &args, &arg_count);
        if (e->root == ROOT_SELF) {
            arg = receiver;
        } else if (e->root - recv >= 0 && e->root - recv < arg_count &&
                   count - recv == arg_count) {
            arg = args[e->root - recv];
        }
        if (!arg) return false;
        if (arg->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            arg = ((const Iron_UnaryExpr *)arg)->operand;
        if (!arg || !arg_place(arg, false, out, &fixed)) return false;
        if (e->root == ROOT_SELF && e->lent == 0) lent_receiver(out, callee, arg);
        /* A handle stored in a field may be shared with anything: what is
         * changed through it is not known to be under the argument. The
         * handle itself, given to a `var` parameter that is assigned, is
         * the argument's place. */
        if (out->depth > 0 && is_handle(expr_type(arg)) && !(e->inside && e->depth == 0))
            return false;
        /* Known from a summary alone: the argument itself is the list. */
        if (e->whole) {
            const Iron_Type *at = expr_type(arg);
            *is_table_out = is_table(at);
            if (!*is_table_out && !is_growable_list(at)) return false;
        }
        may_be_later(e, out);
    }
    place_extend(out, e->path, e->depth, effect_stored(e->stored, fixed), e->within,
                 e->lent, e->part);
    return true;
}

/* The same when the receiver or the argument is, or is reached through, a
 * `shared` handle that has no name (behind_of): the object behind it,
 * followed by the effect's path. For a view alone (#2646). */
static bool effect_behind(const Effect *e, const Iron_Node *call, const Iron_Node *callee,
                          Place *out, bool *is_table_out) {
    *is_table_out = e->is_table;
    if (e->root == ROOT_SHARED || e->root == ROOT_GLOBAL || e->root == ROOT_BEHIND) return false;
    /* A handle that is pointed elsewhere, and what a summary alone knows. */
    if (e->handle || e->whole || (e->inside && e->depth == 0)) return false;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver, *arg = NULL;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (e->root == ROOT_SELF) arg = receiver;
    else if (e->root - recv >= 0 && e->root - recv < arg_count && count - recv == arg_count)
        arg = args[e->root - recv];
    bool fixed = false;
    if (!arg || !arg_place(arg, true, out, &fixed)) return false;
    place_extend(out, e->path, e->depth, effect_stored(e->stored, fixed), e->within,
                 e->lent, e->part);
    return true;
}

/* Where an effect lands for a view that is held: a place the function can
 * name (effect_place), or one behind a handle that has no name. */
static bool effect_lands(const Effect *e, const Iron_Node *call, const Iron_Node *callee,
                         Place *out, bool *is_table_out) {
    if (e->root == ROOT_BEHIND) {
        behind_place(e->behind, NULL, out);
        *is_table_out = e->is_table;
        out->depth = e->depth;
        out->stored = e->stored;
        out->within = e->within;
        out->lent = e->lent;
        out->part = e->part;
        for (int i = 0; i < e->depth; i++) out->path[i] = e->path[i];
        out->root_is_list_handle = e->depth > 0 && strcmp(e->path[0], "items") == 0 &&
                                   e->behind && e->behind->kind == IRON_TYPE_OBJECT &&
                                   e->behind->object.decl && e->behind->object.decl->name &&
                                   strncmp(e->behind->object.decl->name, "__RcList__", 10) == 0;
        return true;
    }
    return effect_place(e, call, callee, out, is_table_out) ||
           effect_behind(e, call, callee, out, is_table_out);
}

/* `val keep = h.r` as a statement of the function's body itself: it runs
 * once, before every statement after it, and `keep` holds the handle until
 * the function returns. */
typedef struct {
    Effect    place;   /* root, global, path, depth */
    Iron_Span span;
} KeptHandle;

typedef struct {
    const Iron_Node *decl;
    EffectSet        found;
    int              nested;   /* lambdas and spawns entered: they run at another time */
    KeptHandle      *keeps;    /* stb_ds */
    Iron_OperandWrite *writes; /* stb_ds */
    NodeSet         *run_now;  /* lambdas a callee runs before it returns */
    Iron_BlockReads *read_in_place; /* see iron_borrow_blocks_note() */
    bool             blocks;   /* the program has `drop` or `copy` blocks */
    int              replay;   /* inside a lambda bound to a `val`, read where it runs */
    BoundWalk        bound;    /* those lambdas: what one changes is the same wherever it runs */
    EffectSet        routed;   /* EffectSlot.routed */
    /* Lambdas given to a function value (one the function was given, one
     * read out of storage), and how many of them the walk is inside: what
     * their bodies change is kept in `routed`, since whether that function
     * runs them is not known and no rule before #2376 took it to. */
    NodeSet         *run_by_value;
    int              by_value;
    /* The change being listed is made through a writable view
     * (Effect.viewed). */
    bool             viewed;
    const Iron_Node *site;     /* the node whose changes are being listed */
} EffectWalk;

static bool through_view(const Iron_Node *e);

/* Does every call of the function make the change `e`, which it makes at the
 * node the walk is at (Effect.maybe)? */
static void effect_made(const EffectWalk *w, Effect *e) {
    if (!e->maybe && handle_globals() && w->site) e->maybe = !runs_surely(w->decl, w->site);
}

static EffectSet *found_of(EffectWalk *w) {
    return w->by_value > 0 ? &w->routed : &w->found;
}

static bool effect_is_far(const Effect *e);

/* An effect the walk found. One behind a handle without a name is read for
 * a view alone: the routed list. */
static void add_found(EffectWalk *w, const Effect *e) {
    Effect mine = *e;
    mine.viewed = mine.viewed || w->viewed;
    effect_made(w, &mine);
    add_effect(mine.root == ROOT_BEHIND ? &w->routed : found_of(w), &mine);
}

/* `e`, listed as it is of a function that runs at `n` (a `drop` or a `copy`
 * block: `block`): is it still of the object the global named when this
 * function was called (Effect.late), and does every call make it? */
static void effect_moved(const EffectWalk *w, Effect *e, const Iron_Node *n,
                         const Iron_Node *block) {
    if (e->root != ROOT_GLOBAL || !is_handle_global(e->global)) return;
    if (!e->late && stretch_numbered(e->global))
        e->late = !stretch_is_entry(
            e->global->decl_node, block ? stretch_of_block(e->global, false, e->maybe, n, block)
                                        : stretch_of_call(e->global, false, e->maybe, n, NULL));
    e->maybe = e->maybe || !runs_surely(w->decl, n);
}

/* What a function that is run with arguments nobody here sees (one given
 * by name to a callee or to a function value) changes for the function
 * that gives it: what it changes away from its parameters, and what it
 * changes behind a `shared` handle parameter, which is some object of that
 * type (#2646). False for anything else under a parameter. */
static bool value_effect(const Iron_Node *fn, const Effect *e, Effect *out) {
    *out = *e;
    out->kept = false;
    if (effect_is_far(e)) return true;
    if (e->root < 0 || e->handle || e->whole || (e->inside && e->depth == 0)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    const Iron_Node *p = e->root < count ? params[e->root] : NULL;
    const Iron_Type *object = p && p->kind == IRON_NODE_PARAM
                                  ? rc_object(((const Iron_Param *)p)->resolved_type) : NULL;
    if (!object) return false;
    out->root = ROOT_BEHIND;
    out->behind = object;
    out->global = NULL;
    return true;
}

/* Does an effect of a block reach something away from the value the block
 * runs for? A global, or a shared list of some element type: the receiver
 * of a `drop` or a `copy` is the value that ends or the new copy, which no
 * loop of the caller is over. */
static bool effect_is_far(const Effect *e) {
    if (e->root == ROOT_SHARED || e->root == ROOT_BEHIND) return true;
    return e->root == ROOT_GLOBAL && !e->whole && e->global;
}

/* The `drop` and `copy` blocks a value of type `t` may run are calls the
 * compiler inserts where the value ends, is replaced or is copied: what
 * they change is changed by the function that has the value (#1725). */
static void block_effects(EffectWalk *w, const Iron_Node *n) {
    Iron_Span at = n->span;
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_at(n, w->read_in_place, &blocks);
    for (int i = 0; i < (int)arrlen(blocks); i++) {
        if (blocks[i] == w->decl || !effect_decl(blocks[i])) continue;
        const Effect *theirs = effects_of(blocks[i]);
        for (int k = 0; k < (int)arrlen(theirs); k++) {
            if (!effect_is_far(&theirs[k])) continue;
            Effect mine = theirs[k];
            mine.cause = at;
            mine.kept = false;
            effect_moved(w, &mine, n, blocks[i]);
            add_effect(found_of(w), &mine);
        }
        theirs = routed_of(blocks[i]);
        for (int k = 0; k < (int)arrlen(theirs); k++) {
            if (!effect_is_far(&theirs[k])) continue;
            Effect mine = theirs[k];
            mine.cause = at;
            mine.kept = false;
            effect_moved(w, &mine, n, blocks[i]);
            add_effect(&w->routed, &mine);
        }
    }
    arrfree(blocks);
}

/* The lambdas written as arguments of `call` that its callee may call
 * before it returns (its summary's `calls`): their bodies run during the
 * call. Added to `set`. */
static void lambdas_run_by(const Iron_BorrowSummaries *table, const Iron_Node *call,
                           NodeSet **set) {
    const Iron_Node *callee = target_of(table, call);
    if (!callee) return;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return;
    for (int i = 0; i < arg_count; i++)
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA && param_called(table, callee, recv + i))
            hmput(*set, (const Iron_Node *)args[i], 1);
}

/* The lambdas bound to a `val` that `call` runs before it returns: the one
 * it calls by that name, and those given by name to a callee that may call
 * them (stb_ds, appended). */
static void bound_lambdas_run_by(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                 const Iron_Node ***out) {
    if (call->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)call)->desugared) {
        const Iron_Node *l = called_lambda(((const Iron_CallExpr *)call)->callee);
        if (l) arrput(*out, l);
    }
    if (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL) return;
    const Iron_Node *callee = target_of(table, call);
    if (!callee) return;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return;
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *l = bound_lambda(args[i]);
        if (l && param_called(table, callee, recv + i)) arrput(*out, l);
    }
}

/* Reads the bodies of those lambdas with the visitor that is at `call`. */
/* `ctx`: what the walk has in force at the call, which a reading of a
 * lambda depends on. */
static void bound_lambdas_walk(const Iron_BorrowSummaries *table, const Iron_Node *call,
                               Iron_Visitor *v, BoundWalk *walk, const void *ctx, size_t size) {
    const Iron_Node **run = NULL;
    bound_lambdas_run_by(table, call, &run);
    for (int i = 0; i < (int)arrlen(run); i++) {
        if (!bound_enter(walk, run[i], call, ctx, size)) continue;
        stretch_run_enter(run[i], call);
        iron_ast_walk(((const Iron_LambdaExpr *)run[i])->body, v);
        stretch_run_leave();
        bound_leave(walk);
    }
    arrfree(run);
}

/* `apply(wipe)`, or `apply(f)` with `val f = wipe`: a named function given
 * for a parameter the callee calls runs during the call, so what it
 * changes of a global, or of a shared list, the function that makes the
 * call changes (#1763). Its parameters are the callee's to fill and are
 * not followed. */
static void named_function_effects(EffectWalk *w, const Iron_Node *call) {
    if (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL) return;
    const Iron_Node *callee = target_of(g_effect_summaries, call);
    if (!callee) return;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return;
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *fn = args[i] && args[i]->kind == IRON_NODE_IDENT
                                  ? function_value(args[i]) : NULL;
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL || fn == w->decl ||
            !param_called(g_effect_summaries, callee, recv + i))
            continue;
        const Effect *theirs = effects_of(fn);
        for (int k = 0; k < (int)arrlen(theirs); k++) {
            Effect mine;
            if (!value_effect(fn, &theirs[k], &mine)) continue;
            mine.cause = call->span;
            effect_moved(w, &mine, call, NULL);
            add_found(w, &mine);
        }
        theirs = routed_of(fn);
        for (int k = 0; k < (int)arrlen(theirs); k++) {
            Effect mine;
            if (!value_effect(fn, &theirs[k], &mine)) continue;
            mine.cause = call->span;
            effect_moved(w, &mine, call, NULL);
            add_effect(&w->routed, &mine);
        }
    }
}

static void collect_keeps(EffectWalk *w, const Iron_Node *body) {
    if (!body || body->kind != IRON_NODE_BLOCK) return;
    const Iron_Block *blk = (const Iron_Block *)body;
    for (int i = 0; i < blk->stmt_count; i++) {
        const Iron_Node *s = blk->stmts[i];
        if (!s || s->kind != IRON_NODE_VAL_DECL) continue;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)s;
        if (!vd->init || vd->binding_count > 0) continue;
        const Iron_Type *t = expr_type(vd->init);
        if (!t || t->kind != IRON_TYPE_RC) continue;
        Place place;
        KeptHandle k;
        memset(&k, 0, sizeof(k));
        if (!place_of(vd->init, &place) || place.depth == 0 || !effect_root(&place, w->decl, &k.place))
            continue;
        if (place_is_cut(&place)) continue;   /* which handle is not known */
        k.place.depth = place.depth;
        for (int d = 0; d < place.depth; d++) k.place.path[d] = place.path[d];
        k.span = s->span;
        arrput(w->keeps, k);
    }
}

/* Is the handle at the place of `e` held by a `val` of the function that
 * was declared before `at`? */
static bool handle_kept(const EffectWalk *w, const Effect *e, Iron_Span at) {
    for (int i = 0; i < (int)arrlen(w->keeps); i++) {
        const KeptHandle *k = &w->keeps[i];
        if (k->place.root != e->root || k->place.global != e->global || k->place.depth != e->depth)
            continue;
        bool same = true;
        for (int d = 0; same && d < e->depth; d++) same = strcmp(k->place.path[d], e->path[d]) == 0;
        if (!same) continue;
        /* The declaration ends before the assignment starts. */
        if (k->span.end_line < at.line || (k->span.end_line == at.line && k->span.end_col <= at.col))
            return true;
    }
    return false;
}

/* A bounded vector and a method that takes elements out of it (`pop`,
 * `remove`, `clear`). One whose elements own memory releases them where they
 * sit, under a loop that reads them in place (Hold.fixed); the elements of
 * any other are only counted no longer, which a view minds
 * (Effect.counted). */
static bool is_bounded(const Iron_Type *t) {
    t = reached(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size >= 0 &&
           t->array.is_bounded && !t->array.was_fixed;
}

static bool loses_elements(const Iron_Type *t, const char *method) {
    return method && is_bounded(t) && is_shrink(method);
}

static bool only_counted(const Iron_Type *t) {
    return is_bounded(t) && !gives_back(reached(t)->array.elem, 0);
}

/* (Or may have one past the cut.) */
static bool has_element_step(const Place *place) {
    for (int i = 0; i < place->depth; i++)
        if (is_element_step(place->path[i]) || is_cut_step(place->path[i])) return true;
    return false;
}

/* May a value of this type hold a list, a map or a set where it is: an
 * object, an array, a tuple, or an optional one? What the holds of a list
 * are compared with. */
static bool may_hold_list(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_OBJECT ||
                 t->kind == IRON_TYPE_TUPLE || t->kind == IRON_TYPE_INTERFACE);
}

/* `xs.set(i, v)` and `xs.set_unchecked(i, v)` on a list or an array:
 * `xs[i] = v`. Fills the place of the element. */
static bool is_element_set(const Iron_MethodCallExpr *mc, const Iron_Type **elem) {
    const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
    if (!t || t->kind != IRON_TYPE_ARRAY || !mc->method || mc->arg_count != 2) return false;
    if (strcmp(mc->method, "set") != 0 && strcmp(mc->method, "set_unchecked") != 0) return false;
    *elem = t->array.elem;
    return true;
}

/* Does a value of this type hold bytes that a view may read where the value
 * sits: the text of a String, which lies in the String itself when it is
 * short, or a bounded vector, which may be a shorter one? What lies in a
 * buffer of its own (the elements of a growable list, the text of a
 * builder, a table, what a handle is to) goes along with the value. */
static bool holds_viewed_bytes(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 12) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_STRING: case IRON_TYPE_GENERIC_PARAM:
            return true;
        case IRON_TYPE_NULLABLE:
            return holds_viewed_bytes(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0) return false;
            return t->array.is_bounded || holds_viewed_bytes(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_viewed_bytes(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                for (int k = 0; ev && pts && k < ev->payload_count; k++)
                    if (holds_viewed_bytes(pts[k], depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2 || is_builder(t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD &&
                    holds_viewed_bytes(f->resolved_type ? f->resolved_type : f->field_type_cached,
                                       depth + 1))
                    return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* May a view of something that lies in an element of this type end without
 * the element: of what it owns, or of a bounded vector in it (#3167)? */
static bool parts_end(const Iron_Type *elem) {
    return gives_back(elem, 0) || holds_viewed_bytes(elem, 0);
}

static bool plain_elements(const Iron_Type *t) {
    t = reached(t);
    return t && t->kind == IRON_TYPE_ARRAY && !holds_viewed_bytes(t->array.elem, 0);
}

/* Does the method `m` of a value of type `t` make the elements change
 * places where they are, under a view of bytes in one of them
 * (Effect.reorders)? An `insert()` into a growable list is a change of the
 * list, which ends such a view already. */
static bool is_reorder(const Iron_Type *t, const char *m) {
    t = reached(t);
    if (!t || t->kind != IRON_TYPE_ARRAY || !m) return false;
    if (strcmp(m, "reverse") != 0 && strcmp(m, "sort") != 0 && strcmp(m, "sort_by") != 0 &&
        !(strcmp(m, "insert") == 0 && t->array.is_bounded && t->array.size >= 0))
        return false;
    /* (Of a list or an array, whatever its elements are: a call may hold the
     * address of one it was given through a view, element_held.) */
    return !t->array.is_bounded || holds_viewed_bytes(t->array.elem, 0);
}

static void element_place(const Place *list, const Iron_Type *list_type, Place *out) {
    *out = *list;
    place_push(out, ELEMENT, list_type->array.size < 0, PLACE_WRITTEN);
}

/* `put` and `add` of a map or a set may move its entries. No loop over the
 * table minds, unless the table lends its values to the loop (changes()); a copy of the bytes of the table does. */
static bool is_table_growth(const char *m) {
    return strcmp(m, "put") == 0 || strcmp(m, "add") == 0;
}

/* A change that frees what a copy of the bytes of `place` refers to and is
 * no change of a list or a place that may hold one (Effect.inside): kept
 * when a caller may find the place inside an element of a list it iterates.
 * A global is such a place only below one of its own elements, and a
 * binding assigned as a whole only when it is a `var` parameter. */
static void inside_effect(EffectWalk *w, const Place *place, bool table, bool text,
                          Iron_Span at) {
    Effect e;
    memset(&e, 0, sizeof(e));
    if (!effect_root(place, w->decl, &e)) return;
    /* A String is the source of a view of its bytes wherever it is. */
    if (e.root == ROOT_GLOBAL && !has_element_step(place) && !text) return;
    if (place->depth == 0 && !(text && e.root == ROOT_GLOBAL)) {
        const Iron_Node *d = place->root ? place->root->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_PARAM || !((const Iron_Param *)d)->is_var) return;
    }
    e.text = text;
    e.depth = place->depth;
    for (int i = 0; i < place->depth; i++) e.path[i] = place->path[i];
    e.stored = place->stored;
    e.part = place->part;
    e.replaced = !table;
    e.owned = !table;
    e.is_table = table;
    e.inside = true;
    e.cause = at;
    add_found(w, &e);
}

/* The builder at `place` is added to, emptied or finished (Effect.builder).
 * Kept for every place the callers can name: a view of its bytes is held
 * wherever the builder is, and a loop finds it inside an element. */
static void builder_effect(EffectWalk *w, const Place *place, Iron_Span at) {
    Effect e;
    memset(&e, 0, sizeof(e));
    if (!effect_root(place, w->decl, &e)) return;
    e.depth = place->depth;
    for (int i = 0; i < place->depth; i++) e.path[i] = place->path[i];
    e.stored = place->stored;
    e.part = place->part;
    e.inside = true;
    e.builder = true;
    e.viewed = w->viewed;
    e.cause = at;
    effect_made(w, &e);
    add_effect(e.root == ROOT_BEHIND ? &w->routed : &w->found, &e);
}

/* A value whose replacement ends a view and nothing else that is held: a
 * String, whose bytes the view reads, and an enum, whose payload it may
 * read (payload_place, #3089). Kept for a global wherever it is
 * (Effect.text). */
static bool view_alone_minds(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_ENUM);
}

/* The elements at `place` change places (Effect.reorders). */
static void reorder_effect(EffectWalk *w, const Place *place, bool plain, Iron_Span at) {
    Effect e;
    memset(&e, 0, sizeof(e));
    if (!effect_root(place, w->decl, &e)) return;
    e.depth = place->depth;
    for (int i = 0; i < place->depth; i++) e.path[i] = place->path[i];
    e.stored = place->stored;
    e.part = place->part;
    e.inside = true;
    e.replaced = true;
    e.reorders = true;
    e.plain = plain;
    e.viewed = w->viewed;
    e.cause = at;
    effect_made(w, &e);
    add_effect(e.root == ROOT_BEHIND ? &w->routed : &w->found, &e);
}

/* The place `place`, of type `t`, is given another value. */
static void assign_effect(EffectWalk *w, const Place *place, const Iron_Type *t, bool filled,
                          Iron_Span at) {
    if (!may_hold_list(t)) {
        /* Only what may hold a list is of interest to a hold; what owns
         * memory is to a copy of the element it is in. */
        if (gives_back(t, 0)) inside_effect(w, place, false, view_alone_minds(t), at);
        return;
    }
    Effect e;
    memset(&e, 0, sizeof(e));
    e.cause = at;
    if (!effect_root(place, w->decl, &e)) return;
    /* A `var` parameter or a field is replaced; a handle parameter
     * written as a whole is only pointed elsewhere (excluded above). */
    e.depth = place->depth;
    for (int i = 0; i < place->depth; i++) e.path[i] = place->path[i];
    e.stored = place->stored;
    e.part = place->part;
    e.replaced = true;
    e.filled = filled;
    e.owned = gives_back(t, 0);
    add_found(w, &e);
}

/* A call of a function value: one this function was given, or one read out
 * of storage (`h.after()`, `fs[i]()`, a `var`). No body is read for it
 * where it is called. Not a lambda bound to a `val` or a function a `val`
 * names, which are read. */
static bool value_call_in(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    if (call->kind == IRON_NODE_METHOD_CALL)
        return !target_of(table, call) && iron_borrow_field_call(table, call) != NULL;
    if (call->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    if (ce->desugared || !ce->callee || target_of(table, call)) return false;
    /* A lambda called where it is written: its body is read there. */
    if (ce->callee->kind == IRON_NODE_LAMBDA) return false;
    const Iron_Type *t = expr_type(ce->callee);
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    const Iron_Node *d = function_value(ce->callee);
    return !d || d->kind == IRON_NODE_PARAM;
}

/* Does `decl` run the function it is given for params[index] (the receiver
 * counted) by handing it to a function value, or to a callee that does?
 * Its list of changes says so (IRON_OPW_UNKNOWN for that parameter); the
 * summary's `calls` (param_called) says it of a parameter the function or
 * a callee calls. Read for a view that is held alone (#2376). */
static bool param_run_listed(const Iron_Node *decl, int index) {
    if (!effect_decl(decl)) return false;
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(decl);
    for (int i = 0; i < (int)arrlen(ws); i++)
        if (ws[i].kind == IRON_OPW_UNKNOWN && ws[i].index == index) return true;
    return false;
}

/* Is the place `e` names reached through a view: `m[i]`, `m[i].part`, with
 * `m` a view? */
static bool through_view(const Iron_Node *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
        } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            e = ((const Iron_IndexExpr *)e)->object;
            if (e && is_view(expr_type(e))) return true;
        } else if (e->kind == IRON_NODE_METHOD_CALL &&
                   ((const Iron_MethodCallExpr *)e)->method &&
                   strcmp(((const Iron_MethodCallExpr *)e)->method, "get") == 0 &&
                   ((const Iron_MethodCallExpr *)e)->arg_count == 1) {
            /* `xs.get(i)` names the element, as place_of() has it. */
            e = ((const Iron_MethodCallExpr *)e)->object;
        } else {
            return false;
        }
    }
    return false;
}

/* A call of a function kept in a field of an object, also of one behind a
 * `shared` handle or a pointer (`sh.f(...)`): a function value read out of
 * storage, as value_call_in() has it for an object that is named. */
static bool field_value_call(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    if (call->kind != IRON_NODE_METHOD_CALL || target_of(table, call)) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = mc->object ? reached(expr_type(mc->object)) : NULL;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !od->name || !mc->method || iron_borrow_method_decl(table, od->name, mc->method))
        return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && f->resolved_type &&
            f->resolved_type->kind == IRON_TYPE_FUNC && strcmp(f->name, mc->method) == 0)
            return true;
    }
    return false;
}

/* A writable view given to a function value (one the function was given,
 * one read out of storage: value_call_in, field_value_call): the function behind it has no
 * body to read here, and an element assigned through the view is an element
 * of what it is a view of assigned. It is taken to assign them (#2725).
 * `el`: the elements, when the function can name what the view is of;
 * `elem`: their type. */
static bool given_view_elements(const Iron_Node *arg, Place *el, const Iron_Type **elem) {
    const Iron_Type *t = arg ? expr_type(arg) : NULL;
    bool fixed = false;
    if (!is_view(t) || !t->view.is_mut || !view_list(arg, &fixed)) return false;
    if (!place_of(arg, el)) return false;
    place_push(el, ELEMENT, !fixed, PLACE_WRITTEN);
    *elem = t->view.elem;
    return true;
}

static void given_view_effects(EffectWalk *w, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    for (int i = 0; i < arg_count; i++) {
        Place el;
        const Iron_Type *elem = NULL;
        if (!given_view_elements(args[i], &el, &elem)) continue;
        w->viewed = true;
        assign_effect(w, &el, elem, false, call->span);
        w->viewed = false;
    }
}

/* A call of a function value that is given functions: one named there
 * changes what it changes away from its parameters when the function value
 * runs it, and the body of a lambda written there is the function's own.
 * Whether it runs them is not known; a view that is held is compared with
 * all of it (EffectSlot.routed, #2376). */
static void value_call_effects(EffectWalk *w, Iron_Visitor *v, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *a = args[i];
        if (!a) continue;
        if (a->kind == IRON_NODE_LAMBDA) {
            hmput(w->run_by_value, a, 1);
            continue;
        }
        const Iron_Node *bound = bound_lambda(a);
        if (bound) {
            if (!bound_enter(&w->bound, bound, call, NULL, 0)) continue;
            w->replay++;
            w->by_value++;
            iron_ast_walk(((const Iron_LambdaExpr *)bound)->body, v);
            w->by_value--;
            w->replay--;
            bound_leave(&w->bound);
            continue;
        }
        const Iron_Node *fn = a->kind == IRON_NODE_IDENT ? function_value(a) : NULL;
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL || fn == w->decl) continue;
        for (int list = 0; list < 2; list++) {
            const Effect *theirs = list == 0 ? effects_of(fn) : routed_of(fn);
            for (int k = 0; k < (int)arrlen(theirs); k++) {
                Effect mine;
                if (!value_effect(fn, &theirs[k], &mine)) continue;
                mine.cause = call->span;
                effect_moved(w, &mine, call, NULL);
                add_effect(&w->routed, &mine);
            }
        }
    }
}

/* The same for a call of a function the code names, and the functions it
 * is given for parameters it hands to a function value (param_run_listed)
 * and does not call itself. */
static void listed_run_effects(EffectWalk *w, Iron_Visitor *v, const Iron_Node *call,
                               const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return;
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *a = args[i];
        const Iron_Type *t = a ? expr_type(a) : NULL;
        if (!a || (a->kind != IRON_NODE_LAMBDA && (!t || t->kind != IRON_TYPE_FUNC))) continue;
        if (param_called(g_effect_summaries, callee, recv + i) ||
            !param_run_listed(callee, recv + i))
            continue;
        if (a->kind == IRON_NODE_LAMBDA) {
            hmput(w->run_by_value, a, 1);
            continue;
        }
        const Iron_Node *bound = bound_lambda(a);
        if (bound) {
            if (!bound_enter(&w->bound, bound, call, NULL, 0)) continue;
            w->replay++;
            w->by_value++;
            iron_ast_walk(((const Iron_LambdaExpr *)bound)->body, v);
            w->by_value--;
            w->replay--;
            bound_leave(&w->bound);
            continue;
        }
        const Iron_Node *fn = a->kind == IRON_NODE_IDENT ? function_value(a) : NULL;
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL || fn == w->decl) continue;
        for (int list = 0; list < 2; list++) {
            const Effect *theirs = list == 0 ? effects_of(fn) : routed_of(fn);
            for (int k = 0; k < (int)arrlen(theirs); k++) {
                Effect mine;
                if (!value_effect(fn, &theirs[k], &mine)) continue;
                mine.cause = call->span;
                effect_moved(w, &mine, call, NULL);
                add_effect(&w->routed, &mine);
            }
        }
    }
}

/* Is the receiver or the argument of `call` that the effect `e` of `callee`
 * is rooted at a view, or a place reached through one (`m[i].reset()`,
 * `replace(m[i])`)? */
static bool given_through_view(const Effect *e, const Iron_Node *call, const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver, *arg = NULL;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (e->root == ROOT_SELF) arg = receiver;
    else if (e->root - recv >= 0 && e->root - recv < arg_count && count - recv == arg_count)
        arg = args[e->root - recv];
    return arg && (is_view(expr_type(arg)) || through_view(arg));
}

/* The effects `theirs` of `callee`, as the call `n` makes them in the
 * function that is walked: each is placed through the arguments and added
 * to `set` when the callers of that function can name the place. */
static void bring_effects(EffectWalk *w, EffectSet *set, const Effect *theirs, const Iron_Node *n,
                          const Iron_Node *callee) {
    CutAgain again = { { 0 }, NULL, NULL, 0 };
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        int left = cut_again_left(&again, theirs[i].root, theirs[i].path, theirs[i].depth);
        if (left >= 0) {
            const Effect *e = &theirs[i];
            if (cut_again_seen(&again, left, e, offsetof(Effect, cause), e->path, &e->depth,
                               &e->stored))
                continue;
        }
        Place place;
        bool table;
        if (theirs[i].root == ROOT_SHARED) {
            Effect same = theirs[i];
            same.cause = n->span;
            add_effect(set, &same);
            continue;
        }
        if (theirs[i].root == ROOT_BEHIND) {
            Effect same = theirs[i];
            same.cause = n->span;
            add_effect(&w->routed, &same);
            continue;
        }
        if (!effect_place(&theirs[i], n, callee, &place, &table) &&
            !effect_behind(&theirs[i], n, callee, &place, &table))
            continue;
        Effect mine = theirs[i];
        mine.cause = n->span;
        mine.kept = false;
        mine.global = NULL;
        mine.is_table = table;
        mine.whole = false;
        /* What the callee changes of a receiver or an argument that is
         * reached through a view, or is one. */
        if (theirs[i].root != ROOT_GLOBAL && given_through_view(&theirs[i], n, callee))
            mine.viewed = true;
        /* (Not one the callee has as it is here: a path that is written.) */
        cut_again_place(&again, theirs[i].root, theirs[i].path, theirs[i].depth, &place);
        if (!effect_root(&place, w->decl, &mine)) continue;
        EffectSet *into = mine.root == ROOT_BEHIND ? &w->routed : set;
        /* As inside_effect(): a global is inside an element only below one
         * of its own. */
        if (mine.inside && mine.root == ROOT_GLOBAL && !has_element_step(&place) && !mine.text &&
            !mine.builder)
            continue;
        mine.depth = place.depth;
        mine.stored = place.stored;
        mine.part = place.part;
        for (int k = 0; k < place.depth; k++) mine.path[k] = place.path[k];
        effect_made(w, &mine);
        add_effect(into, &mine);
    }
    hmfree(again.seen);
}

typedef struct { EffectWalk *w; Iron_Visitor *v; } EffectSite;

/* The place of the list `e`, of type `t`, behind a handle that has no name
 * (#2646): the object the handle is to, and the path to the list. A list
 * that is itself behind the handle (`l.lines` of type `shared [T]`) is its
 * `items`. */
static bool behind_list(const Iron_Node *e, const Iron_Type *t, Place *out) {
    if (!behind_of(e, out)) return false;
    if (out->depth > 0) return true;
    if (!rc_list_items(t)) return false;
    out->path[out->depth++] = "items";
    out->root_is_list_handle = true;
    return true;
}

/* What a statement or a call of the body changes: a site (read_site). */
static void effect_site(void *ctx, Iron_Node *n) {
    EffectWalk *w = ((EffectSite *)ctx)->w;
    Iron_Visitor *v = ((EffectSite *)ctx)->v;
    w->site = n;
    Effect e;
    memset(&e, 0, sizeof(e));
    e.cause = n->span;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        Place place;
        if (!as->target) return;
        /* A view variable given another view: no list changes. */
        if (is_view(expr_type(as->target))) return;
        if (!place_of(as->target, &place)) {
            /* Behind a handle that has no name: for a view (#2646). A
             * handle that is pointed elsewhere there changes no list. */
            if (is_handle(expr_type(as->target)) || !behind_of(as->target, &place)) return;
        }
        w->viewed = through_view(as->target);
        if (as->op != IRON_TOK_ASSIGN) {
            /* `s += t` on a string frees the text that was there. */
            const Iron_Type *ct = expr_type(as->target);
            if (ct && ct->kind == IRON_TYPE_STRING) inside_effect(w, &place, false, true, n->span);
            w->viewed = false;
            return;
        }
        if (is_handle(expr_type(as->target))) {
            /* Points a handle elsewhere. A field that holds an `rc` handle
             * lets go of its object: the loan rule asks about those
             * (iron_borrow_call_releases); no list changes. */
            const Iron_Type *ht = expr_type(as->target);
            while (ht && ht->kind == IRON_TYPE_NULLABLE) ht = ht->nullable.inner;
            if (ht && ht->kind == IRON_TYPE_RC && place.depth > 0 &&
                effect_root(&place, w->decl, &e)) {
                e.depth = place.depth;
                for (int i = 0; i < place.depth; i++) e.path[i] = place.path[i];
                e.replaced = true;
                e.handle = true;
                e.kept = handle_kept(w, &e, n->span);
                add_found(w, &e);
            }
            /* The object a `shared` handle let go of may end with it. */
            if (ht && ht->kind == IRON_TYPE_RC) inside_effect(w, &place, false, false, n->span);
            w->viewed = false;
            return;
        }
        if (expr_type(as->target))
            assign_effect(w, &place, expr_type(as->target), fills(as->target, NULL, as->value),
                          n->span);
        w->viewed = false;
        return;
    }
    if (n->kind == IRON_NODE_METHOD_CALL &&
        (((const Iron_MethodCallExpr *)n)->moves_binding ||
         ((const Iron_MethodCallExpr *)n)->moves_place)) {
        /* `p.take()` moves the value out of the place (#1473): everything
         * under it changes, as when the place is assigned. */
        Place place;
        if (!place_of(((const Iron_MethodCallExpr *)n)->object, &place) &&
            !behind_of(((const Iron_MethodCallExpr *)n)->object, &place))
            return;
        if (!effect_root(&place, w->decl, &e)) return;
        e.depth = place.depth;
        for (int i = 0; i < place.depth; i++) e.path[i] = place.path[i];
        e.stored = place.stored;
        e.part = place.part;
        e.replaced = true;
        e.owned = true;
        e.viewed = through_view(((const Iron_MethodCallExpr *)n)->object);
        add_found(w, &e);
        return;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    lambdas_run_by(g_effect_summaries, n, &w->run_now);
    /* A lambda bound to a `val` that this call runs: its body is the
     * function's, here (#1763). */
    w->replay++;
    /* Called by its name with arguments that are places: what it changes
     * behind a parameter it changes behind the argument (#2677). Read once
     * for each set of places. */
    const Iron_Node *called = n->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)n)->desugared
                                  ? bound_lambda(((const Iron_CallExpr *)n)->callee)
                                  : NULL;
    if (called && ((const Iron_LambdaExpr *)called)->body) {
        int had = (int)arrlen(g_subst);
        int env = lambda_env_of(((const Iron_CallExpr *)n)->callee);
        int pushed = subst_args_push(w->decl, called, n, env);
        Subst *mine = pushed > 0 ? subst_seen_by(called) : NULL;
        if (pushed > 0 &&
            bound_enter_at(&w->bound, called, n, mine, (size_t)arrlen(mine) * sizeof(Subst),
                           true)) {
            stretch_run_enter(called, n);
            iron_ast_walk(((const Iron_LambdaExpr *)called)->body, v);
            stretch_run_leave();
            bound_leave(&w->bound);
        }
        arrfree(mine);
        arrsetlen(g_subst, had);
    }
    /* (Inside such a reading a lambda is read again: what it changes behind
     * a parameter of the lambda around it is behind another place.) */
    bound_lambdas_walk(g_effect_summaries, n, v, &w->bound, g_subst,
                       (size_t)arrlen(g_subst) * sizeof(Subst));
    w->replay--;
    w->site = n;
    named_function_effects(w, n);
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        /* A built-in change of a place that is reached through a view. */
        w->viewed = mc->object && through_view(mc->object);
        const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
        bool table = is_table(t);
        Place place;
        const Iron_Type *set_elem = NULL;
        if (is_element_set(mc, &set_elem)) {
            /* `xs.set(i, v)`: the element is given another value. */
            Place el;
            if (place_of(mc->object, &place) || behind_of(mc->object, &place)) {
                element_place(&place, t, &el);
                assign_effect(w, &el, set_elem, fills(NULL, set_elem, mc->args[1]), n->span);
            }
            { w->viewed = false; return; }
        }
        if (mc->method && table && is_table_growth(mc->method) && !table_lends(t)) {
            if (place_of(mc->object, &place) && !(place.depth > 0 && is_handle(t)))
                inside_effect(w, &place, true, false, n->span);
        }
        if (is_builder(t) && is_builder_change(mc)) {
            /* The builder lies in the place: `t` is no handle. (One behind
             * a `shared` handle read out of a field has no name here; no
             * view is taken through a handle, E0370, and the variable of a
             * loop that is a handle is no copy of the object.) */
            if (place_of(mc->object, &place) || behind_of(mc->object, &place))
                builder_effect(w, &place, n->span);
            { w->viewed = false; return; }
        }
        if (is_reorder(t, mc->method)) {
            Place el;
            if ((place_of(mc->object, &place) && !(place.depth > 0 && is_handle(t))) ||
                behind_list(mc->object, t, &place)) {
                element_place(&place, reached(t), &el);
                reorder_effect(w, &el, plain_elements(t), n->span);
            }
            { w->viewed = false; return; }
        }
        if (mc->method && (table || is_growable_list(t) || loses_elements(t, mc->method)) &&
            changes(t, mc->method) &&
            place_of(mc->object, &place) && !(place.depth > 0 && is_handle(t)) &&
            effect_root(&place, w->decl, &e)) {
            e.depth = place.depth;
            for (int i = 0; i < place.depth; i++) e.path[i] = place.path[i];
            e.stored = place.stored;
            e.part = place.part;
            e.is_table = table;
            e.shrinks = !table && is_shrink(mc->method);
            e.counted = only_counted(t);
            add_found(w, &e);
            { w->viewed = false; return; }
        }
        /* The same list behind a handle that has no name, for a view
         * (#2646): the object the handle is to, and the path to the list.
         * `l.lines.push(x)` with `lines` a `shared [T]` is its `items`. */
        Place behind;
        if (mc->method && (table || is_growable_list(t) || loses_elements(t, mc->method)) &&
            changes(t, mc->method) && behind_of(mc->object, &behind) &&
            (behind.depth > 0 || rc_list_items(t))) {
            Effect b;
            memset(&b, 0, sizeof(b));
            b.cause = n->span;
            if (behind.depth == 0) behind.path[behind.depth++] = "items";
            b.root = ROOT_BEHIND;
            b.behind = behind.behind;
            b.depth = behind.depth;
            for (int i = 0; i < behind.depth; i++) b.path[i] = behind.path[i];
            b.stored = behind.stored;
            b.part = behind.part;
            b.is_table = table;
            b.shrinks = !table && is_shrink(mc->method);
            b.counted = only_counted(t);
            add_effect(&w->routed, &b);
        }
        if (mc->method && !table && is_growable_list(t) && is_change(mc->method, false) &&
            shared_list(mc->object)) {
            e.root = ROOT_SHARED;
            e.elem = reached(t)->array.elem;
            add_found(w, &e);
            { w->viewed = false; return; }
        }
        w->viewed = false;
    }
    /* A call: what its callee changes, seen through the arguments. `T(...)`
     * calls the `init` of `T`. */
    const Iron_Node *callee = target_of(g_effect_summaries, n);
    if (!callee) {
        if (value_call_in(g_effect_summaries, n)) value_call_effects(w, v, n);
        w->site = n;
        if (value_call_in(g_effect_summaries, n) || field_value_call(g_effect_summaries, n))
            given_view_effects(w, n);
        return;
    }
    listed_run_effects(w, v, n, callee);
    w->site = n;
    bring_effects(w, found_of(w), effects_of(callee), n, callee);
    /* What the callee changes through an interface, and for a call through
     * one what its implementations change (the callee is the signature). */
    bring_effects(w, &w->routed, routed_of(callee), n, callee);
    return;
}


static bool effect_visit(Iron_Visitor *v, Iron_Node *n) {
    EffectWalk *w = (EffectWalk *)v->ctx;
    /* A lambda or a task of the body may run before the function returns.
     * A lambda read again where it runs was read where it is written. */
    if (w->replay == 0) iron_borrow_operand_write_visit(g_effect_summaries, w->decl, n, &w->writes);
    if (w->blocks && w->nested == 0) {
        iron_borrow_blocks_note(g_effect_summaries, n, &w->read_in_place);
        block_effects(w, n);
    }
    /* A lambda the function gives to a callee that calls it runs before the
     * function returns: its body is the function's. Any other lambda runs
     * at a time this walk does not follow. The block of a task the
     * function starts may run from the `spawn` on, so before the function
     * returns when it awaits the task and beside its caller when it does
     * not: what the block changes is a change the call makes (#2843). */
    if (n->kind == IRON_NODE_LAMBDA && hmgeti(w->run_now, (const Iron_Node *)n) >= 0) return true;
    if (n->kind == IRON_NODE_LAMBDA && w->nested == 0 && w->run_by_value &&
        hmgeti(w->run_by_value, (const Iron_Node *)n) >= 0) {
        w->by_value++;
        return true;
    }
    if (n->kind == IRON_NODE_LAMBDA) { w->nested++; return true; }
    if (w->nested > 0) return true;
    if (n->kind != IRON_NODE_ASSIGN && n->kind != IRON_NODE_CALL &&
        n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT)
        return true;
    EffectSite site = { w, v };
    read_site(w->decl, effect_site, &site, n, NULL);
    return true;
}

static void effect_leave(Iron_Visitor *v, Iron_Node *n) {
    EffectWalk *w = (EffectWalk *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA && hmgeti(w->run_now, (const Iron_Node *)n) >= 0) return;
    if (n->kind == IRON_NODE_LAMBDA && w->nested == 0 && w->run_by_value &&
        hmgeti(w->run_by_value, (const Iron_Node *)n) >= 0) {
        w->by_value--;
        return;
    }
    if (n->kind == IRON_NODE_LAMBDA) w->nested--;
}

/* A global a library stub declares, as the root of an effect: the stub
 * has no body that names it, so there is no symbol to take from one. Two
 * places are one when their roots have one declaration and one name
 * (same_root). The symbols live until the next program. */

static const Iron_Symbol *library_global_symbol(const Iron_Node *decl, const char *name) {
    for (int i = 0; i < (int)arrlen(g_library_globals); i++)
        if (g_library_globals[i]->decl_node == decl && strcmp(g_library_globals[i]->name, name) == 0)
            return g_library_globals[i];
    Iron_Symbol *sym = (Iron_Symbol *)calloc(1, sizeof(*sym));
    if (!sym) return NULL;
    sym->name = name;
    sym->decl_node = (Iron_Node *)decl;
    sym->span = decl->span;
    sym->is_mutable = decl->kind == IRON_NODE_VAR_DECL;
    /* (Read for a handle, global_object: a stub has no initializer.) */
    if (decl->kind == IRON_NODE_VAR_DECL) sym->type = ((const Iron_VarDecl *)decl)->declared_type;
    else if (decl->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)decl)->binding_count == 0)
        sym->type = ((const Iron_ValDecl *)decl)->declared_type;
    arrput(g_library_globals, sym);
    return sym;
}

static void library_global_effect(EffectSet *found, const Iron_Node *global, const char *name) {
    /* A number or a flag holds no list and no handle to one: no hold is
     * under it, and a function may write many of them. A text has a
     * buffer, which a view of its bytes reads (#2840). */
    const Iron_Type *t = ((const Iron_ValDecl *)global)->declared_type;
    if (t && (int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind < (int)IRON_TYPE_STRING) return;
    const Iron_Symbol *sym = name ? library_global_symbol(global, name) : NULL;
    if (!sym) return;
    Effect e;
    memset(&e, 0, sizeof(e));
    e.root = ROOT_GLOBAL;
    e.global = sym;
    e.replaced = true;
    add_effect(found, &e);
}

/* The globals of its library a function of a stub writes (#1612). A
 * program names the `pub` ones, so it may loop over one, or point into
 * one, while it calls the function. The stub says which globals the
 * function writes and not what it does to each: every one it names is
 * taken to be replaced, and `globals(w)`, which names none, stands for
 * every global its stub declares. */
static void library_global_effects(const Iron_Node *decl, const Iron_BorrowSummary *s,
                                   EffectSet *found) {
    if (!decl->span.filename || !iron_borrow_is_library_stub(decl->span.filename)) return;
    for (int i = 0; i < s->written_global_count; i++) {
        const Iron_Node *g = s->written_globals[i].decl;
        if (!g || (g->kind != IRON_NODE_VAL_DECL && g->kind != IRON_NODE_VAR_DECL)) continue;
        if (!g->span.filename || (!iron_origin_in_slice() &&
                                  !iron_borrow_is_library_stub(g->span.filename)))
            continue;
        library_global_effect(found, g, s->written_globals[i].name);
    }
    if (!s->writes_globals || !g_effect_program) return;
    for (int i = 0; i < g_effect_program->decl_count; i++) {
        const Iron_Node *g = g_effect_program->decls[i];
        if (!g || !g->span.filename || strcmp(g->span.filename, decl->span.filename) != 0) continue;
        if (g->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)g)->is_global) {
            library_global_effect(found, g, ((const Iron_VarDecl *)g)->name);
        } else if (g->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)g)->is_global) {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)g;
            for (int b = 0; b < vd->binding_count; b++)
                library_global_effect(found, g, vd->binding_names[b]);
            if (vd->binding_count == 0) library_global_effect(found, g, vd->name);
        }
    }
}

/* `e` is a change a stub states, held to views alone: a loop and a pointer
 * to an element are held to what the summary says, and stop at their pin.
 * (`inside` with `replaced` is an effect that only view_hit() counts;
 * `text` keeps one of a global that is in no element.) */
static void add_stated(EffectSet *found, Effect *e) {
    e->replaced = true;
    e->inside = true;
    e->text = true;
    add_effect(found, e);
}

/* What a function of a library stub changes, place by place: the list its
 * library's build wrote above it (`//iron:changes`). The summary says of a
 * global that it is written and of a parameter that a list it is may
 * change, and not which part: an element of a list in it that is replaced
 * was in no effect of a parameter, and was a change of the global itself,
 * which frees nothing that lies in a list of a value a call pins (#2966).
 * A list that says less than every place (`all`, a global with no name)
 * stands for a change of anything under what the function writes: `stored`
 * past every step, so that no pin is taken to stop it (view_hit). */
static void stated_effects(const Iron_Node *decl, const Iron_BorrowSummary *s,
                           const Iron_OperandWrite *writes, EffectSet *found) {
    if (!decl->span.filename || !iron_borrow_is_library_stub(decl->span.filename)) return;
    bool all = false;
    for (int i = 0; i < (int)arrlen(writes); i++) {
        const Iron_OperandWrite *w = &writes[i];
        if (w->kind == IRON_OPW_ALL || w->kind == IRON_OPW_GLOBALS) all = true;
        if (w->kind != IRON_OPW_GLOBAL && w->kind != IRON_OPW_SELF && w->kind != IRON_OPW_PARAM)
            continue;
        /* (Nothing is freed: the rule for a loop variable alone asks.) */
        if (w->drops) continue;
        Effect e;
        memset(&e, 0, sizeof(e));
        if (w->kind == IRON_OPW_GLOBAL) {
            const Iron_Node *g = w->global;
            const char *name = NULL;
            if (g && g->kind == IRON_NODE_VAR_DECL) name = ((const Iron_VarDecl *)g)->name;
            else if (g && g->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)g)->binding_count == 0)
                name = ((const Iron_ValDecl *)g)->name;
            if (name && g->span.filename && (iron_origin_in_slice() ||
                                             iron_borrow_is_library_stub(g->span.filename)))
                e.global = library_global_symbol(g, name);
            /* A private global of the library: a function of the library
             * that the program calls or gives may hold a view of it. */
            if (!e.global && w->hidden) {
                const Iron_Type *t = w->types[0];
                e.global = stub_global_symbol(decl->span.filename, w->hidden, strlen(w->hidden),
                                              rc_object(t) ? t : NULL);
                all = true;
            }
            if (!e.global) {
                all = true;
                continue;
            }
            e.root = ROOT_GLOBAL;
        } else {
            e.root = w->kind == IRON_OPW_SELF ? ROOT_SELF : w->index;
        }
        bool part = w->opaque;
        for (int k = 0; k < w->depth && !path_is_cut(e.path, e.depth); k++) {
            const Iron_Type *t = w->types[k];
            while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
            if (!w->steps[k] && (!t || t->kind != IRON_TYPE_ARRAY)) {
                /* A value of a map, or an element of something that is not
                 * known: anything under the place. */
                part = true;
                break;
            }
            path_push(e.path, &e.depth, w->steps[k] ? w->steps[k] : ELEMENT, PLACE_WRITTEN);
            if (!w->steps[k] && t->array.size < 0) e.stored = e.depth;
        }
        if (part) e.stored = STORED_FAR;
        if (w->adds && !part) {
            /* A list that is only added to: its elements move, and none
             * ends. (Of a parameter itself the summary has it. Of a global
             * it has a list that is replaced or loses elements, and not one
             * that only grows, which leaves a view of it all the same.) */
            if (e.depth > 0 || e.root == ROOT_GLOBAL) add_effect(found, &e);
            continue;
        }
        add_stated(found, &e);
    }
    if (!all) return;
    int coarse = (int)arrlen(found->list);
    for (int i = 0; i < coarse; i++) {
        Effect e = found->list[i];
        if (e.root != ROOT_GLOBAL || e.depth > 0 || e.inside) continue;
        e.stored = STORED_FAR;
        add_stated(found, &e);
    }
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    for (int i = -1; i < count; i++) {
        if (i >= 0 && i < recv) continue;
        int slot = i < 0 ? iron_borrow_summary_self_slot(s) : iron_borrow_summary_slot(s, decl, i);
        if (slot < 0 || !iron_borrow_summary_writes_slot(s, slot)) continue;
        Effect e;
        memset(&e, 0, sizeof(e));
        e.root = i < 0 ? ROOT_SELF : i;
        e.stored = STORED_FAR;
        add_stated(found, &e);
    }
}

/* A function without an Iron body: its summary says which parameters it
 * restructures, and the argument itself is taken to be the list. */
static Effect *summary_effects(const Iron_Node *decl, const Iron_OperandWrite *writes) {
    EffectSet found = { NULL, NULL, NULL };
    const Iron_BorrowSummary *s = iron_borrow_summary_of(g_effect_summaries, decl);
    if (!s) return NULL;
    library_global_effects(decl, s, &found);
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    for (int i = -1; i < count; i++) {
        if (i >= 0 && i < recv) continue;
        int slot = i < 0 ? iron_borrow_summary_self_slot(s)
                         : iron_borrow_summary_slot(s, decl, i);
        if (slot < 0) continue;
        const Iron_BorrowParamSummary *ps = iron_borrow_summary_param(s, slot);
        if (!ps->restructures) continue;
        Effect e;
        memset(&e, 0, sizeof(e));
        e.root = i < 0 ? ROOT_SELF : i;
        e.whole = true;
        e.shrinks = true;
        e.cause = ps->cause[IRON_BORROW_FACT_RESTRUCTURES];
        add_effect(&found, &e);
    }
    stated_effects(decl, s, writes, &found);
    return effect_set_take(&found);
}

/* What a call through the interface signature `sig` may change: what each
 * method that implements it changes, by itself and through an interface
 * in turn, with the parameters of the implementation named as those of the
 * signature (stb_ds, the caller's). */
static Effect *signature_routed(const Iron_Node *sig) {
    EffectSet set = { NULL, NULL, NULL };
    const Iron_Node **impls = NULL;
    Iron_Node **sparams, **iparams, *body;
    int scount, srecv, icount, irecv;
    decl_params(sig, &sparams, &scount, &srecv, &body);
    iron_borrow_operand_implementations(g_effect_summaries, sig, &impls);
    for (int i = 0; i < (int)arrlen(impls); i++) {
        if (impls[i] == sig || !effect_decl(impls[i])) continue;
        decl_params(impls[i], &iparams, &icount, &irecv, &body);
        for (int list = 0; list < 2; list++) {
            const Effect *theirs = list == 0 ? effects_of(impls[i]) : routed_of(impls[i]);
            for (int k = 0; k < (int)arrlen(theirs); k++) {
                Effect m = theirs[k];
                m.kept = false;
                if (m.root >= 0) {
                    int at = m.root - irecv + srecv;
                    if (m.root < irecv || at >= scount) continue;
                    m.root = at;
                }
                add_effect(&set, &m);
            }
        }
    }
    arrfree(impls);
    return effect_set_take(&set);
}

/* May the function that has the effect `e` and the changes `writes` assign
 * the global that `e` is rooted at? */
static bool effect_may_be_late(const Effect *e, const Iron_OperandWrite *writes) {
    return e->root == ROOT_GLOBAL && is_handle_global(e->global) &&
           iron_borrow_operand_writes_assign_global(writes, e->global->decl_node, false);
}

static void effects_late(Effect *list, const Iron_OperandWrite *writes) {
    for (int i = 0; i < (int)arrlen(list); i++) {
        if (effect_may_be_late(&list[i], writes)) list[i].late = true;
        list[i].maybe = list[i].root == ROOT_GLOBAL && is_handle_global(list[i].global);
    }
}

/* Those globals of `decl`, from what is known of it now (stb_ds). */
static void list_late_globals(const Iron_Node *decl, const Iron_Node ***out) {
    ptrdiff_t at = hmgeti(g_effects, decl);
    if (at < 0) return;
    for (int list = 0; list < 2; list++) {
        const Effect *known = list == 0 ? g_effects[at].effects : g_effects[at].routed;
        for (int i = 0; i < (int)arrlen(known); i++) {
            if (!effect_may_be_late(&known[i], g_effects[at].writes)) continue;
            const Iron_Node *g = known[i].global->decl_node;
            int k = 0;
            while (k < (int)arrlen(*out) && (*out)[k] != g) k++;
            if (k == (int)arrlen(*out)) arrput(*out, g);
        }
    }
}

static Effect *compute_effects(const Iron_Node *decl, Iron_OperandWrite **writes,
                               Effect **routed) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    *writes = NULL;
    *routed = NULL;
    bool signature = iron_borrow_operand_is_signature(decl);
    /* A runtime stub of the standard library has an empty body, which says
     * nothing: its declared summary does. */
    if (!body || iron_borrow_decl_is_foreign(decl)) {
        iron_borrow_operand_write_summary(g_effect_summaries, decl, writes);
        if (signature) *routed = signature_routed(decl);
        /* A function of a library: the changes its stub lists, place by
         * place, and what the methods and blocks of this program do that it
         * may run. */
        EffectSet does = { NULL, NULL, NULL }, may = { NULL, NULL, NULL };
        StubLine line = { NULL, -1, NULL, &does, &may, false };
        bool exact = stub_clashes_read(decl, &line) && line.exact;
        /* Where one change could not be written, `//iron:changes` answers
         * for it. Those that are listed still count: that line has no name
         * for a private global of another library (#3767). */
        Effect *rest = exact ? NULL : summary_effects(decl, *writes);
        for (int i = 0; i < (int)arrlen(rest); i++) add_effect(&does, &rest[i]);
        arrfree(rest);
        for (int i = 0; i < (int)arrlen(*routed); i++) add_effect(&may, &(*routed)[i]);
        arrfree(*routed);
        *routed = effect_set_take(&may);
        Effect *stated = effect_set_take(&does);
        /* (When, a stub does not say.) */
        effects_late(stated, *writes);
        effects_late(*routed, *writes);
        return stated;
    }
    /* The globals the function may assign and also changes something behind:
     * which of the two comes first is a fact for the callers (Effect.late).
     * What it may assign is known once the passes have ended (effects_of). */
    Stretching stretching = { decl, STRETCH_LIST, false, NULL, NULL };
    Stretching *was_stretching = g_stretching;
    Iron_StretchRun *was_runs = g_stretch_runs;
    g_stretch_runs = NULL;
    if (!g_copy_pending) list_late_globals(decl, &stretching.globals);
    g_stretching = g_copy_pending ? NULL : &stretching;
    EffectWalk w = { decl, { NULL, NULL, NULL }, 0, NULL, NULL, NULL, NULL,
                     iron_borrow_operand_any_blocks(), 0, { NULL, NULL, 0, NULL },
                     { NULL, NULL, NULL }, NULL, 0, false, NULL };
    w.bound.decl = w.decl;
    /* (Reached from the reading of a lambda that is given beside a handle:
     * that handle is no root of this function, lambda_givens.) */
    const Place *beside_place = g_beside_place;
    g_beside_place = NULL;
    /* (Nor do the parameters of a lambda stand for places, #2677.) */
    Subst *subst = g_subst;
    g_subst = NULL;
    collect_keeps(&w, body);
    Iron_Visitor v = { &w, effect_visit, effect_leave };
    /* (Another function than the one a site is being read in.) */
    PickScope scope = picks_off();
    g_listing_effects++;
    iron_ast_walk(body, &v);
    g_listing_effects--;
    picks_on(scope);
    subst_back(subst);
    g_beside_place = beside_place;
    bound_free(&w.bound);
    arrfree(w.keeps);
    hmfree(w.run_now);
    hmfree(w.run_by_value);
    hmfree(w.read_in_place);
    /* Nothing for the parameters: a value passed by value is lent, not
     * copied, and it is not ended where the function returns (the caller
     * ends a temporary after the call). A use of one that copies it is an
     * expression of the body. blocks_not_run_by_reads.iron holds the
     * compiler to that. */
    iron_borrow_operand_write_params(g_effect_summaries, decl, &w.writes);
    *writes = w.writes;
    *routed = effect_set_take(&w.routed);
    g_stretching = was_stretching;
    arrfree(g_stretch_runs);
    g_stretch_runs = was_runs;
    arrfree(stretching.globals);
    if (signature) {
        /* A default body under an interface signature: what runs is its
         * copy in each implementor, or the implementor's own method. */
        arrfree(*writes);
        *writes = NULL;
        iron_borrow_operand_write_summary(g_effect_summaries, decl, writes);
        arrfree(*routed);
        *routed = signature_routed(decl);
        effects_late(*routed, *writes);
    }
    Effect *found = effect_set_take(&w.found);
    /* Asked again when the changes of every callee stand. */
    if (g_copy_pending && !g_copy_met) {
        for (int i = 0; !g_copy_met && i < (int)arrlen(found); i++)
            g_copy_met = effect_may_be_late(&found[i], *writes);
        for (int i = 0; !g_copy_met && i < (int)arrlen(*routed); i++)
            g_copy_met = effect_may_be_late(&(*routed)[i], *writes);
    }
    return found;
}

/* The same entries as the pass before found, in any order: a function
 * that calls itself with two parameters exchanged (`walk(g, f)` in
 * `walk(f, g)`) lists `runs(1) runs(2)` in one pass and `runs(2) runs(1)`
 * in the next, for ever, and the passes never ended. No entry is in a list
 * twice (add_write). */
static bool writes_stable(const Iron_OperandWrite *before, const Iron_OperandWrite *now) {
    int n = (int)arrlen(now);
    if ((int)arrlen(before) != n) return false;
    for (int i = 0; i < n; i++) {
        if (iron_borrow_operand_writes_same(&before[i], &now[i])) continue;
        bool found = false;
        for (int k = 0; !found && k < n; k++) found = iron_borrow_operand_writes_same(&before[k], &now[i]);
        if (!found) return false;
    }
    return true;
}

/* The same effects as the pass before found, flags included, in any
 * order: the order is the one they were found in, and a function that
 * calls itself with two `var` parameters exchanged (`walk(b, a)` in
 * `walk(a, b)`) finds them in the other order at each pass. No effect is
 * in a list twice (add_effect). */
static bool effects_stable(const Effect *before, const Effect *now) {
    int n = (int)arrlen(now);
    if ((int)arrlen(before) != n) return false;
    for (int i = 0; i < n; i++) {
        if (same_effect(&before[i], &now[i]) && before[i].kept == now[i].kept &&
            before[i].late == now[i].late && before[i].maybe == now[i].maybe)
            continue;
        bool found = false;
        for (int k = 0; !found && k < n; k++)
            found = same_effect(&before[k], &now[i]) && before[k].kept == now[i].kept &&
                    before[k].late == now[i].late && before[k].maybe == now[i].maybe;
        if (!found) return false;
    }
    return true;
}

static bool effect_decl(const Iron_Node *decl) {
    return decl && (decl->kind == IRON_NODE_FUNC_DECL || decl->kind == IRON_NODE_METHOD_DECL);
}

static bool callees_visit(Iron_Visitor *v, Iron_Node *n) {
    const Iron_Node ***out = (const Iron_Node ***)v->ctx;
    const Iron_Node *callee = iron_borrow_callee_of(g_effect_summaries, n);
    if (effect_decl(callee)) arrput(*out, callee);
    /* A function named as a value: one a `val` is bound to, or one given
     * to a callee that calls it, is read for what it changes. */
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
            sym->decl_node->kind == IRON_NODE_FUNC_DECL)
            arrput(*out, sym->decl_node);
    }
    iron_borrow_operand_write_edges(g_effect_summaries, n, out);
    /* The blocks of what a lambda or a task captures (block_effects). */
    iron_borrow_blocks_at(n, NULL, out);
    return true;
}

/* What `decl` calls (stb_ds array, the caller's to free). */
static const Iron_Node **callees_of(const Iron_Node *decl) {
    const Iron_Node **out = NULL;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    if (!body || iron_borrow_decl_is_foreign(decl)) {
        /* The signature of an interface method stands for its implementations. */
        iron_borrow_operand_implementations(g_effect_summaries, decl, &out);
        iron_borrow_operand_stub_edges(g_effect_summaries, decl, &out);
        return out;
    }
    Iron_Visitor v = { &out, callees_visit, NULL };
    iron_ast_walk(body, &v);
    iron_borrow_operand_param_edges(decl, &out);
    if (iron_borrow_operand_is_signature(decl)) {
        iron_borrow_operand_implementations(g_effect_summaries, decl, &out);
        /* One of a library stub, with a default body: its line as well. */
        iron_borrow_operand_stub_edges(g_effect_summaries, decl, &out);
    }
    return out;
}

static void effect_slot_open(const Iron_Node *decl) {
    EffectSlot slot = { decl, NULL, NULL, 0, true, false, NULL };
    hmputs(g_effects, slot);
}

/* Every function `root` reaches whose effects are not known yet, callees
 * first (stb_ds array). The search keeps its own stack: a chain of calls
 * as long as the program must not be as deep in the compiler's. */
static const Iron_Node **effect_order(const Iron_Node *root) {
    typedef struct { const Iron_Node *decl; const Iron_Node **callees; int next; } Frame;
    Frame *stack = NULL;
    const Iron_Node **order = NULL;
    effect_slot_open(root);
    Frame first = { root, callees_of(root), 0 };
    arrput(stack, first);
    while (arrlen(stack) > 0) {
        Frame *top = &stack[arrlen(stack) - 1];
        if (top->next < (int)arrlen(top->callees)) {
            const Iron_Node *w = top->callees[top->next++];
            ptrdiff_t at = hmgeti(g_effects, w);
            if (at >= 0 && (g_effects[at].final || g_effects[at].open)) continue;
            effect_slot_open(w);
            Frame f = { w, callees_of(w), 0 };
            arrput(stack, f);
            continue;
        }
        arrput(order, top->decl);
        arrfree(top->callees);
        (void)arrpop(stack);
    }
    arrfree(stack);
    return order;
}

/* The effects of a function or method declaration (stb_ds array, owned by
 * the table). The functions it reaches are computed callees first, and
 * again until none changes, so functions that call each other get the
 * same answer whichever is asked first. */
static const Effect *effects_of(const Iron_Node *decl) {
    if (!effect_decl(decl)) return NULL;
    ptrdiff_t at = hmgeti(g_effects, decl);
    /* Final, or read from inside a pass: what is there now. A function a
     * pass has not reached yet makes that pass not the last one. */
    if (at >= 0 && (g_effects[at].final || g_effects[at].open)) {
        if (!g_effects[at].final && g_effects[at].generation != g_generation) g_cycle = true;
        return g_effects[at].effects;
    }
    const Iron_Node **order = effect_order(decl);
    /* Effects only grow from one pass to the next, and there are only so
     * many to find: a root is a parameter, the receiver, a global or a
     * shared list of some element type, and a path has at most PLACE_MAX
     * steps, names of the program. So this ends. */
    /* A local copy of a global handle is followed or not by what the
     * functions called after it change (global_copy_followed), which these
     * passes are computing: they leave every copy alone. What a function
     * changes does not depend on the answer, so once the passes end it
     * stands, and when a copy was met the effects are computed again, with
     * the answers, until none changes. A copy that is followed only adds
     * effects, so this ends as the passes do. */
    bool was_pending = g_copy_pending, was_met = g_copy_met;
    g_copy_pending = true;
    g_copy_met = false;
    bool answered = false;
    for (int pass = 0;; pass++) {
        g_generation++;
        g_grew = false;
        g_cycle = false;
        for (int i = 0; i < (int)arrlen(order); i++) {
            Iron_OperandWrite *writes = NULL;
            Effect *routed = NULL;
            Effect *found = compute_effects(order[i], &writes, &routed);
            ptrdiff_t slot = hmgeti(g_effects, order[i]);
            if (!effects_stable(g_effects[slot].effects, found) ||
                !effects_stable(g_effects[slot].routed, routed) ||
                !writes_stable(g_effects[slot].writes, writes))
                g_grew = true;
            arrfree(g_effects[slot].effects);
            arrfree(g_effects[slot].writes);
            arrfree(g_effects[slot].routed);
            g_effects[slot].effects = found;
            g_effects[slot].writes = writes;
            g_effects[slot].routed = routed;
            g_effects[slot].generation = g_generation;
        }
        /* Every function read was computed earlier in this pass: one pass
         * saw everything. */
        if (!answered && !((pass == 0 && !g_cycle) || (pass > 0 && !g_grew))) continue;
        if (answered && g_grew) continue;
        if (answered || !g_copy_met) break;
        answered = true;
        g_copy_pending = false;
    }
    g_copy_pending = was_pending;
    g_copy_met = was_met;
    for (int i = 0; i < (int)arrlen(order); i++) {
        ptrdiff_t slot = hmgeti(g_effects, order[i]);
        g_effects[slot].open = false;
        g_effects[slot].final = true;
    }
    arrfree(order);
    at = hmgeti(g_effects, decl);
    return at >= 0 ? g_effects[at].effects : NULL;
}

/* What a function changes through a method called through an interface
 * (EffectSlot.routed). */
static const Effect *routed_of(const Iron_Node *decl) {
    if (!effect_decl(decl)) return NULL;
    (void)effects_of(decl);
    ptrdiff_t at = hmgeti(g_effects, decl);
    return at >= 0 ? g_effects[at].routed : NULL;
}

const Iron_OperandWrite *iron_borrow_structural_writes_of(const Iron_Node *decl) {
    if (!effect_decl(decl)) return NULL;
    (void)effects_of(decl);
    ptrdiff_t at = hmgeti(g_effects, decl);
    return at >= 0 ? g_effects[at].writes : NULL;
}

const Iron_BorrowSummaries *iron_borrow_structural_summaries(void) { return g_effect_summaries; }

static uint64_t clashes_hash(const Iron_Node *decl);

/* Changing which archive owns a place changes the verdict even if the
 * global has the same name in both versions of a stub. */
static uint64_t global_place_hash(uint64_t h, const Iron_Symbol *g) {
    if (!g) return h;
    const char *file = g->decl_node ? g->decl_node->span.filename : NULL;
    for (const char *s = file ? file : ""; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    h = (h ^ 0xff) * 0x100000001b3ull;
    for (const char *s = g->name ? g->name : ""; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    return h;
}

static uint64_t effect_list_hash(uint64_t h, const Effect *list) {
    for (int i = 0; i < (int)arrlen(list); i++) {
        const Effect *e = &list[i];
        uint64_t x = (uint64_t)(uint32_t)e->root | ((uint64_t)e->depth << 32) |
                     (e->replaced ? 1ull << 40 : 0) | (e->is_table ? 1ull << 41 : 0) |
                     (e->whole ? 1ull << 42 : 0) | (e->handle ? 1ull << 43 : 0) |
                     (e->kept ? 1ull << 44 : 0) | (e->late ? 1ull << 45 : 0) |
                     (e->maybe ? 1ull << 46 : 0);
        h = (h ^ x) * 0x100000001b3ull;
        h = global_place_hash(h, e->global);
        if (e->elem) {
            h = (h ^ (uint64_t)e->elem->kind) * 0x100000001b3ull;
            if (e->elem->kind == IRON_TYPE_OBJECT && e->elem->object.decl &&
                e->elem->object.decl->name)
                for (const char *s = e->elem->object.decl->name; *s; s++)
                    h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        }
        for (int k = 0; k < e->depth; k++) {
            for (const char *s = e->path[k]; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
            h = (h ^ 0x2e) * 0x100000001b3ull;
        }
        /* The cause is quoted in the label of a report. */
        if (e->cause.filename)
            for (const char *s = e->cause.filename; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = (h ^ (((uint64_t)e->cause.line << 32) | e->cause.col)) * 0x100000001b3ull;
    }
    return h;
}

uint64_t iron_borrow_structural_effects_hash(const Iron_Node *decl) {
    const Effect *list = effects_of(decl);
    uint64_t h = 0x9e3779b97f4a7c15ull ^ (uint64_t)arrlen(list);
    h = (h ^ iron_borrow_operand_writes_hash(iron_borrow_structural_writes_of(decl))) * 0x100000001b3ull;
    h = (h ^ iron_borrow_operand_passed_hash(decl)) * 0x100000001b3ull;
    h = effect_list_hash(h, list);
    const Effect *routed = routed_of(decl);
    if (arrlen(routed) > 0) {
        h = (h ^ (uint64_t)arrlen(routed) ^ 0x726f75746564ull) * 0x100000001b3ull;
        h = effect_list_hash(h, routed);
    }
    h = (h ^ clashes_hash(decl)) * 0x100000001b3ull;
    return h;
}

/* May the callee of `call` assign the `rc` handle in field `field` of the
 * local `root`, which it is given by reference? `cause`: where it does.
 * `kept`: it holds the handle in a `val` of its own from before every such
 * assignment, so the object is alive until the call returns. */
bool iron_borrow_call_releases(const Iron_Node *call, const Iron_Symbol *root, const char *field,
                               Iron_Span *cause, bool *kept) {
    if (kept) *kept = false;
    if (!call || !root || !field) return false;
    const Iron_Node *callee = iron_borrow_callee_of(g_effect_summaries, call);
    if (!callee) return false;
    const Effect *effects = effects_of(callee);
    for (int i = 0; i < (int)arrlen(effects); i++) {
        Place place;
        bool table;
        if (!effects[i].handle || !effect_place(&effects[i], call, callee, &place, &table))
            continue;
        if (place.root != root || place.depth != 1 || strcmp(place.path[0], field) != 0) continue;
        if (cause) *cause = effects[i].cause;
        if (kept) *kept = effects[i].kept;
        return true;
    }
    return false;
}

static void callee_text(const Iron_Node *d, char *buf, size_t size) {
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        /* A method of a list (`func [T].forEach`): the type's name is the
         * library's own. */
        if (md->type_name && strncmp(md->type_name, "__", 2) == 0)
            snprintf(buf, size, "%s", md->method_name ? md->method_name : "?");
        else
            snprintf(buf, size, "%s.%s", md->type_name ? md->type_name : "?",
                     md->method_name ? md->method_name : "?");
    } else {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        /* A method called through an interface: `Step.run`. */
        const char *iface = iron_borrow_operand_signature_interface(d);
        if (iface) snprintf(buf, size, "%s.%s", iface, fd->name ? fd->name : "?");
        else snprintf(buf, size, "%s", fd->name ? fd->name : "?");
    }
}

/* ── The loops a callee runs while it calls a function it is given ───────── */

/* `func each(xs: [T], f) { for x in xs { f(x) } }`: a function given for `f`
 * runs while the loop over `xs` is running, and what it changes of the list
 * the caller gave for `xs` it changes under the loop. The loops of a callee
 * that are running when it calls a function parameter are one fact about
 * that parameter (Loops), named as the callee names them:
 *
 *   - a parameter it iterates: a list, a map or a set, an array of fixed
 *     size or a bounded vector whose elements own memory, a view, a
 *     `shared` list. The caller's argument says which list that is;
 *   - a list, map or set under its receiver (`self.rows`,
 *     `self.a.rows[i].cells`) or under a `var` parameter (`o.rows`): the
 *     caller's receiver or argument says where it is. A parameter that is
 *     not `var` is the caller's value lent for the call, which a change of
 *     it under the call is reported for already, or a copy;
 *   - a global, which the caller names as the callee does (#1725).
 *
 * The function is called by the callee itself (`f()`), by what the callee
 * hands it to when that calls it (its summary's `calls`): a function, a
 * method of an object or of an interface (every implementation), an
 * `init`; or by a lambda the callee gives to one of those, which runs it
 * (`each(func() { f() })`). The loops of the one it is handed to are
 * running too, and are loops of this callee where it can name them: over
 * an argument it gave (its own parameter, or a view or a slice of one; a
 * list under its receiver or under a `var` parameter; a global), under the
 * receiver it called the method on, or over a global. Every function the
 * value reaches is read once, however long the chain, and a chain that
 * comes back to a function ends when nothing new is found (#2372): a
 * function left out is a loop the caller does not see. */
typedef struct {
    Place            place;
    Iron_Span        span;      /* the iterable, in the callee */
    bool             is_table;
    bool             fixed;     /* Hold.fixed */
    /* The loop is over a view: nothing pins what it is a view of, so what
     * a function run in it changes through an interface counts
     * (Hold.view_run, #2726). */
    bool             view;
    /* The list lies behind the `shared` handle the global is, and the loop
     * is of a callee that was given the handle: it stays on the object the
     * handle was to when the call was made (handle_may_move, #2130). */
    bool             given;
    /* The loop is over what a copy of the global names (`val k = h`), which
     * is the global as long as no function given to the callee assigns it
     * (#1826): the call that gives them says (callee_loop_holds). `first`:
     * the callee runs none of them before it is in the loop, so a function
     * that assigns the global has not done so when it first runs there. */
    bool             copy, first;
    bool             maybe;     /* a call of the callee may not get to it (Effect.maybe) */
    /* Nothing reads the variable of the loop in the round after the call
     * of the function, and it is not lent to that call (#2856). False when
     * it cannot be told. */
    bool             unread;
    const Iron_Type *elem;
} GlobalLoop;

#define UNDER_SELF (-1)

/* What a loop is over, from a parameter or from the receiver: the
 * parameter itself (no path), or a list, a map or a set reached from it by
 * a path of fields and elements. */
typedef struct {
    int              root;      /* index in params[] (the receiver counted), or UNDER_SELF */
    const char      *path[PLACE_MAX];
    int              depth;
    int              stored;    /* as Place.stored, counted in `path` */
    /* With a path; the argument says what a parameter itself is. */
    bool             is_table;
    bool             fixed;     /* Hold.fixed */
    bool             view;      /* GlobalLoop.view */
    bool             unread;    /* GlobalLoop.unread */
    const Iron_Type *elem;
} UnderLoop;

typedef struct { uint64_t key; int value; } UnderSeen;

struct Loops {
    UnderLoop  *under;    /* stb_ds */
    GlobalLoop *globals;  /* stb_ds */
    /* A hash of each entry of `under` -> the first entry that has it: a
     * method that hands the value on down each of k list fields of its own
     * type has k + k*k + ... paths, and looking for each among all of them
     * was most of the time of a check. */
    UnderSeen  *seen;     /* stb_ds */
    int         told;     /* how often an entry of `under` was said to be over a view as well,
                           * or to read its variable after the call as well */
};


typedef struct { const Iron_Node *key; Loops *value; } LoopsSlot;
/* By the parameter node the function is given for (kept for one program). */
static _Thread_local LoopsSlot *g_loops;

static void global_loops_forget(void) {
    for (int i = 0; i < (int)hmlen(g_loops); i++) {
        arrfree(g_loops[i].value->under);
        arrfree(g_loops[i].value->globals);
        hmfree(g_loops[i].value->seen);
        free(g_loops[i].value);
    }
    hmfree(g_loops);
    g_loops = NULL;
}

static bool place_is_global(const Place *p) {
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    return d && ((d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global));
}

static bool has_own_self(const Iron_Node *decl) {
    return decl->kind == IRON_NODE_METHOD_DECL && !((const Iron_MethodDecl *)decl)->is_static;
}

/* `self`, in a method that has a receiver. */
static bool is_own_self(const Iron_Node *decl, const Iron_Node *e) {
    return has_own_self(decl) && e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->name &&
           strcmp(((const Iron_Ident *)e)->name, "self") == 0;
}

/* The index in the declaration's params[] (the receiver counted) of the
 * parameter declared by `node`, or -1. */
static int param_slot(const Iron_Node *decl, const Iron_Node *node) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    for (int i = 0; node && i < count; i++)
        if (params[i] == node) return i;
    return -1;
}

/* The index in the declaration's params[] (the receiver counted) of the
 * parameter `ident` names, or -1. */
static int param_index(const Iron_Node *decl, const Iron_Node *ident) {
    /* A `shared` list is iterated as `xs.items`, the list in its handle. */
    if (ident && ident->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)ident;
        const Iron_Type *ot = fa->object ? expr_type(fa->object) : NULL;
        const Iron_Type *in = ot && ot->kind == IRON_TYPE_RC ? ot->rc.inner : NULL;
        if (fa->field && strcmp(fa->field, "items") == 0 && in && in->kind == IRON_TYPE_OBJECT &&
            in->object.decl && in->object.decl->name &&
            strncmp(in->object.decl->name, "__RcList__", 10) == 0)
            ident = fa->object;
    }
    if (!ident || ident->kind != IRON_NODE_IDENT) return -1;
    const Iron_Symbol *sym = ((const Iron_Ident *)ident)->resolved_sym;
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_PARAM) return -1;
    return param_slot(decl, sym->decl_node);
}

/* Is the iterable of a loop an array of fixed size or a bounded vector, or
 * a view of one (Hold.fixed)? */
static bool self_loop_fixed(const Iron_Node *own) {
    const Iron_Type *t = expr_type(own);
    bool fixed = false;
    if (is_view(t)) return view_list(own, &fixed) && fixed;
    return is_owning_fixed(t);
}

/* An argument as the call writes it: the place given for a `var`
 * parameter is the operand of the address the call takes. */
static const Iron_Node *given_place(const Iron_Node *arg) {
    if (arg && arg->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        return ((const Iron_UnaryExpr *)arg)->operand;
    return arg;
}

/* The place a loop of a callee over `own`, a path from its receiver or from
 * a parameter, holds where the callee is given `base` for that: the place
 * of `base` and the path. `*behind`: `base` is a handle that is a binding,
 * and the place is under it. The callee stays on the object the handle was
 * to when the call was made, so the place names its list only while nothing
 * points the binding elsewhere (handle_may_move); the caller's own `self`
 * (`own_self`) is the same object for the whole call. Not under a handle
 * that is read out of a field or an element, which has no name of its own. */
static bool under_place(const Iron_Node *base, const UnderLoop *own, bool own_self, Place *out,
                        bool *behind) {
    bool fixed = false;
    *behind = false;
    if (!arg_place(base, false, out, &fixed)) return false;
    if (!own_self && is_handle(expr_type(base))) {
        if (out->depth > 0 || !out->root_is_handle) return false;
        *behind = true;
    }
    /* (Under an element of a view parameter: what the argument is a view
     * of says whether that element lies in the buffer of a list.) */
    place_extend(out, own->path, own->depth, effect_stored(own->stored, fixed), 0, 0,
                 PART_NONE);
    return true;
}

/* The global list, map or set `e` names, as a loop over it holds it. */
static bool global_loop_of(const Iron_Node *e, GlobalLoop *out) {
    memset(out, 0, sizeof(*out));
    const Iron_Type *t = e ? expr_type(e) : NULL;
    if (is_view(t)) {
        /* A loop over a view of a global list. */
        bool fixed;
        if (!view_list(e, &fixed) || (fixed && !gives_back(t->view.elem, 0)) ||
            !place_of(e, &out->place) || !place_is_global(&out->place))
            return false;
        out->span = e->span;
        out->elem = t->view.elem;
        out->fixed = fixed;
        return true;
    }
    /* A global `shared` list, by its name: the list in its handle, as a
     * call that is given it holds it (arg_loop_hold). */
    const Iron_Type *items = e && e->kind == IRON_NODE_IDENT ? rc_list_items(t) : NULL;
    if (items && is_growable_list(items)) {
        if (!place_of(e, &out->place) || !place_is_global(&out->place)) return false;
        place_push(&out->place, "items", false, PLACE_WRITTEN);
        out->place.root_is_list_handle = true;
        out->span = e->span;
        out->elem = reached(items)->array.elem;
        return true;
    }
    bool table = is_table(t);
    /* An array of fixed size or a bounded vector whose elements own memory
     * is read in place too (start_for). */
    bool fixed = is_owning_fixed(t);
    if (!e || (!table && !fixed && !is_growable_list(t)) || !loop_place(e, &out->place) ||
        !place_is_global(&out->place))
        return false;
    out->fixed = fixed;
    /* An `rc` list in a field: the field may be given another list. */
    if (out->place.depth > 0 && is_handle(t)) return false;
    out->span = e->span;
    out->is_table = table;
    out->elem = table ? NULL : reached(t)->array.elem;
    return true;
}

/* The place `p`, in `decl`, as a path from the receiver of `decl`, from one
 * of its `var` parameters or from one that is a handle: `out->root`, `path`, `depth`, `stored`. */
static bool under_of_place(const Iron_Node *decl, const Place *p, UnderLoop *out) {
    if (p->depth == 0) return false;
    if (has_own_self(decl) && strcmp(p->root_name, "self") == 0) {
        out->root = UNDER_SELF;
    } else {
        /* A parameter that is not `var` is lent for the call or a copy,
         * unless it is a view: its elements are the caller's, where they
         * lie (#2607). */
        const Iron_Node *d = p->root ? p->root->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_PARAM) return false;
        /* A parameter that is a handle leads to the caller's object, and
         * one that is not `var` is never pointed elsewhere (#2130). */
        if (p->root_is_handle) {
            if (((const Iron_Param *)d)->is_var) return false;
        } else if (!((const Iron_Param *)d)->is_var &&
                   !is_view(((const Iron_Param *)d)->resolved_type)) {
            return false;
        }
        out->root = param_slot(decl, d);
        if (out->root < 0) return false;
    }
    out->depth = p->depth;
    out->stored = p->stored;
    for (int i = 0; i < p->depth; i++) out->path[i] = p->path[i];
    return true;
}

/* What a loop over `e` in `decl` iterates, as `decl` names it: a parameter
 * or a place under the receiver or a `var` parameter, or a global. The
 * same for an argument `decl` gives for a parameter its callee iterates. */
typedef struct {
    bool       has_under;
    UnderLoop  under;
    GlobalLoop global;     /* no root: not a global */
    const Iron_Node *loop; /* the loop, in the walk of a function (LoopWalk.active) */
} LoopSite;

static void loop_site(const Iron_Node *decl, const Iron_Node *e, LoopSite *out) {
    memset(out, 0, sizeof(*out));
    const Iron_Type *t = e ? expr_type(e) : NULL;
    if (!t) return;
    /* An array of fixed size or a bounded vector whose elements own memory
     * is held as a list is, for its elements (#2261). */
    bool list = is_growable_list(t) || is_table(t) || is_owning_fixed(t);
    /* A `shared` list by its name: the list in its handle. */
    const Iron_Type *items = e->kind == IRON_NODE_IDENT ? rc_list_items(t) : NULL;
    if (items && is_growable_list(items)) list = true;
    /* A loop over a view: over what it is a view of. */
    const Iron_Node *over = e;
    if (is_view(t)) {
        bool fixed;
        over = view_list(e, &fixed);
        list = over && (!fixed || gives_back(t->view.elem, 0));
    }
    if (!list) return;
    int at = param_index(decl, over);
    Place p;
    if (at >= 0) {
        out->has_under = true;
        out->under.root = at;
    } else if (loop_place(e, &p) && under_of_place(decl, &p, &out->under)) {
        out->has_under = true;
        out->under.is_table = is_table(t);
        out->under.elem = out->under.is_table ? NULL : loop_elem(t);
        out->under.fixed = self_loop_fixed(e);
    }
    if (out->has_under) out->under.view = is_view(t);
    if (!global_loop_of(e, &out->global)) memset(&out->global, 0, sizeof(out->global));
    else out->global.view = is_view(t);
    const Place *over_copy = &out->global.place;
    if (over_copy->at) {
        /* A copy made after the global was assigned is of an object the
         * callers do not know. */
        if (stretch_is_entry(over_copy->root->decl_node, over_copy->at))
            out->global.copy = out->global.first = true;
        else memset(&out->global, 0, sizeof(out->global));
        out->global.place.at = IRON_STRETCH_NONE;
    }
}

static bool under_same(const UnderLoop *o, const UnderLoop *s) {
    bool same = o->root == s->root && o->depth == s->depth && o->stored == s->stored &&
                (s->depth == 0 || (o->is_table == s->is_table && o->fixed == s->fixed));
    for (int k = 0; same && k < s->depth; k++) same = strcmp(o->path[k], s->path[k]) == 0;
    return same;
}

static uint64_t under_hash(const UnderLoop *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    h = (h ^ (uint64_t)(s->root + 2)) * 0x100000001b3ull;
    h = (h ^ (uint64_t)s->depth) * 0x100000001b3ull;
    h = (h ^ (uint64_t)s->stored) * 0x100000001b3ull;
    if (s->depth > 0) h = (h ^ (s->is_table ? 2u : s->fixed ? 1u : 0u)) * 0x100000001b3ull;
    for (int k = 0; k < s->depth; k++) {
        for (const char *c = s->path[k]; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
        h = (h ^ 0x2e) * 0x100000001b3ull;
    }
    return h;
}

/* One entry for a place: is what `s` says of it news? */
static bool under_add_to(Loops *l, UnderLoop *first, const UnderLoop *s) {
    bool news = (s->view && !first->view) || (first->unread && !s->unread);
    if (news) l->told++;
    first->view = first->view || s->view;
    first->unread = first->unread && s->unread;
    return news;
}

static bool loops_add_under(Loops *l, const UnderLoop *s) {
    uint64_t h = under_hash(s);
    ptrdiff_t at = hmgeti(l->seen, h);
    if (at >= 0) {
        /* (One entry for a place: a loop over a view of it is news once.) */
        UnderLoop *first = &l->under[l->seen[at].value];
        if (under_same(first, s)) return under_add_to(l, first, s);
        /* Two entries with one hash: look at them all. */
        for (int i = 0; i < (int)arrlen(l->under); i++)
            if (under_same(&l->under[i], s)) return under_add_to(l, &l->under[i], s);
    } else {
        hmput(l->seen, h, (int)arrlen(l->under));
    }
    arrput(l->under, *s);
    return true;
}

static bool loops_add_global(Loops *l, const GlobalLoop *g) {
    for (int i = 0; i < (int)arrlen(l->globals); i++)
        if (equal_place(&l->globals[i].place, &g->place) && l->globals[i].is_table == g->is_table &&
            l->globals[i].fixed == g->fixed) {
            /* (One that names the global itself counts whatever the
             * handle is pointed to: the plainer of the two.) */
            bool news = (g->view && !l->globals[i].view) || (!g->given && l->globals[i].given) ||
                        (l->globals[i].copy && !g->copy) ||
                        (l->globals[i].copy && g->first && !l->globals[i].first) ||
                        (l->globals[i].maybe && !g->maybe) ||
                        (l->globals[i].unread && !g->unread);
            l->globals[i].view = l->globals[i].view || g->view;
            l->globals[i].given = l->globals[i].given && g->given;
            l->globals[i].copy = l->globals[i].copy && g->copy;
            l->globals[i].first = l->globals[i].first || g->first;
            l->globals[i].maybe = l->globals[i].maybe && g->maybe;
            l->globals[i].unread = l->globals[i].unread && g->unread;
            return news;
        }
    arrput(l->globals, *g);
    return true;
}

static bool loops_add_site(Loops *l, const LoopSite *s) {
    bool grew = false;
    if (s->has_under && loops_add_under(l, &s->under)) grew = true;
    if (s->global.place.root && loops_add_global(l, &s->global)) grew = true;
    return grew;
}

/* The functions a declaration stands for that have a body to read: itself,
 * or the implementations of an interface method (stb_ds, appended). */
static void bodies_of(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                      const Iron_Node ***out) {
    Iron_Node **params, *body;
    int count, recv;
    if (!effect_decl(decl)) return;
    decl_params(decl, &params, &count, &recv, &body);
    if (iron_borrow_operand_is_signature(decl)) {
        iron_borrow_operand_implementations(table, decl, out);
        if (iron_borrow_stub_clashes_line(decl)) arrput(*out, decl);
        return;
    }
    if (body) arrput(*out, decl);
}

typedef struct { const Iron_Node *decl; const Iron_Node *fparam; } LoopWork;

/* `call`, in `decl`, hands the function `decl` was given (the one `into`
 * is about) to `callee` for `fparam`, or gives `callee` for `fparam` a
 * lambda that runs it: the loops of `callee` around its calls of `fparam`
 * are loops of `decl`, where it can name them. */
typedef struct {
    const Iron_Node *call;
    const Iron_Node *decl;
    Loops           *into;
    const Iron_Node *callee;
    const Iron_Node *fparam;
    /* The places under a parameter that were handed on (each says the same
     * every time), while Loops.told is this. */
    int              done, told;
} LoopRelay;

/* A lambda the walk is inside that the callee of `call` runs before it
 * returns: the one given for its argument `arg`, written there or bound to
 * a `val` the argument names. */
typedef struct { const Iron_Node *call; int arg; } LoopFrame;
typedef struct { const Iron_Node *key; LoopFrame value; } LambdaFrame;

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node  *decl;
    const Iron_Node  *fparam;
    int               nested;    /* lambdas and tasks that run at another time */
    NodeSet          *run_now;   /* lambdas a callee runs before it returns */
    LambdaFrame      *run_by;    /* such a lambda -> the call that runs it */
    LoopFrame        *frames;    /* stb_ds: those the walk is inside */
    LoopSite         *active;    /* stb_ds: those of the enclosing `for` loops */
    int              *pushed;    /* stb_ds: how many of them each such loop has */
    bool              again;     /* read_site: another reading of the head of a loop */
    Loops            *found;
    LoopRelay       **relays;
    LoopWork        **todo;
    BoundWalk         bound;     /* lambdas bound to a `val`, read where they run */
} LoopWalk;

/* The callee of `call` calls what it is given for its argument `i`, and
 * that runs the function the walk is about. */
static void loop_relays_add(LoopWalk *x, const Iron_Node *call, const Iron_Node *callee, int i) {
    const Iron_Node **bodies = NULL;
    bodies_of(x->table, callee, &bodies);
    for (int b = 0; b < (int)arrlen(bodies); b++) {
        Iron_Node **bp, *bbody;
        int bcount, brecv;
        decl_params(bodies[b], &bp, &bcount, &brecv, &bbody);
        if (brecv + i >= bcount || !bp[brecv + i]) continue;
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(*x->relays); k++)
            known = (*x->relays)[k].call == call && (*x->relays)[k].into == x->found &&
                    (*x->relays)[k].fparam == bp[brecv + i];
        if (known) continue;
        LoopRelay r = { call, x->decl, x->found, bodies[b], bp[brecv + i], 0, 0 };
        arrput(*x->relays, r);
        LoopWork w = { bodies[b], bp[brecv + i] };
        arrput(*x->todo, w);
    }
    arrfree(bodies);
}

/* Is the global of the loop `g` what it was when `decl` was called, where
 * `decl` makes the call `at`, with the functions it was given taken not to
 * assign it? (Asked of a loop over a copy alone.) Sets `g->first`. */
static bool loop_copy_holds(GlobalLoop *g, const Iron_Node *decl, const Iron_Node *at) {
    const Iron_Node *global = g->place.root->decl_node;
    bool holds[2];
    for (int but_params = 0; but_params < 2; but_params++) {
        const Iron_Stretches *s = stretches_of(decl, global, but_params != 0);
        holds[but_params] = iron_borrow_stretch_same(
            s, iron_borrow_stretch_at(s, at, g_stretch_runs, (int)arrlen(g_stretch_runs)),
            IRON_STRETCH_ENTRY);
    }
    g->first = g->first && holds[0];
    return holds[1];
}

/* The function the walk is about is called by `call`, or given to it: the
 * loops around this place are running, and so are those of the callees that
 * run the lambdas this place is in. */
static void loops_called(LoopWalk *x, const Iron_Node *call) {
    for (int i = 0; i < (int)arrlen(x->active); i++) {
        LoopSite s = x->active[i];
        if (s.global.copy && !loop_copy_holds(&s.global, x->decl, call))
            memset(&s.global, 0, sizeof(s.global));
        s.global.maybe = handle_globals() && !runs_surely(x->decl, call);
        if (!s.has_under && !s.global.place.root) continue;
        /* (In a lambda that a callee runs, the variable may be lent to the
         * call that runs it.) */
        s.under.unread = s.global.unread =
            s.loop && arrlen(x->frames) == 0 &&
            !iron_borrow_operand_round_reads_after(x->table, x->decl, s.loop, call);
        loops_add_site(x->found, &s);
    }
    for (int f = 0; f < (int)arrlen(x->frames); f++) {
        const LoopFrame *fr = &x->frames[f];
        const Iron_Node *callee = fr->call ? target_of(x->table, fr->call) : NULL;
        if (!effect_decl(callee)) continue;
        Iron_Node **params, *body, **args;
        int count, recv, arg_count;
        const Iron_Node *receiver;
        decl_params(callee, &params, &count, &recv, &body);
        call_args(fr->call, &receiver, &args, &arg_count);
        if (count - recv != arg_count) continue;
        if (fr->arg >= arg_count || !param_called(x->table, callee, recv + fr->arg)) continue;
        loop_relays_add(x, fr->call, callee, fr->arg);
    }
}

/* Reads the body of a lambda bound to a `val` where it runs: inside the
 * loops around this place and the lambdas this place is in, which are what
 * a reading depends on, and inside `frame` when a callee runs it. */
static void loop_bound_lambda(LoopWalk *x, Iron_Visitor *v, const Iron_Node *lambda,
                              const LoopFrame *frame, const Iron_Node *by) {
    if (frame) arrput(x->frames, *frame);
    size_t sites = (size_t)arrlen(x->active) * sizeof(LoopSite);
    size_t frames = (size_t)arrlen(x->frames) * sizeof(LoopFrame);
    char *ctx = malloc(sites + frames + 1);
    if (ctx) {
        if (sites) memcpy(ctx, x->active, sites);
        if (frames) memcpy(ctx + sites, x->frames, frames);
        if (bound_enter(&x->bound, lambda, by, ctx, sites + frames)) {
            stretch_run_enter(lambda, by);
            iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, v);
            stretch_run_leave();
            bound_leave(&x->bound);
        }
        free(ctx);
    }
    if (frame) (void)arrpop(x->frames);
}

/* The lambdas bound to a `val` that `call` runs before it returns: the one
 * it calls by that name, and each one given by name to a callee that may
 * call it, which runs inside that callee's loops around its parameter. */
static void loop_bound_lambdas(LoopWalk *x, Iron_Visitor *v, const Iron_Node *call) {
    if (call->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)call)->desugared) {
        const Iron_Node *l = iron_borrow_called_lambda(((const Iron_CallExpr *)call)->callee);
        if (l) loop_bound_lambda(x, v, l, NULL, call);
    }
    const Iron_Node *callee = target_of(x->table, call);
    if (!effect_decl(callee)) return;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return;
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *l = iron_borrow_bound_lambda(args[i]);
        if (!l || !param_called(x->table, callee, recv + i)) continue;
        LoopFrame fr;
        memset(&fr, 0, sizeof(fr));
        fr.call = call;
        fr.arg = i;
        loop_bound_lambda(x, v, l, &fr, call);
    }
}

/* The head of a loop: what it is over. A loop over a view that has no
 * one list is over each list it may be a view of (read_site): one entry
 * for each. */
static void loop_for_site(void *ctx, Iron_Node *n) {
    LoopWalk *x = (LoopWalk *)ctx;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
    LoopSite s;
    loop_site(x->decl, fs->is_parallel || fs->is_comptime ? NULL : fs->iterable, &s);
    s.loop = n;
    if (!x->again) {
        arrput(x->active, s);
        arrput(x->pushed, 1);
        return;
    }
    if (!s.has_under && !s.global.place.root) return;
    arrput(x->active, s);
    x->pushed[arrlen(x->pushed) - 1]++;
}

static bool loop_walk_visit(Iron_Visitor *v, Iron_Node *n) {
    LoopWalk *x = (LoopWalk *)v->ctx;
    /* A lambda given to a callee that calls it runs here, inside the
     * loops around that call: `brun(func() { f(x) })` (#1725). */
    if (n->kind == IRON_NODE_LAMBDA && hmgeti(x->run_now, (const Iron_Node *)n) >= 0) {
        if (x->nested == 0) arrput(x->frames, hmget(x->run_by, (const Iron_Node *)n));
        return true;
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) { x->nested++; return true; }
    if (x->nested > 0) return true;
    if (n->kind == IRON_NODE_FOR) {
        read_site(x->decl, loop_for_site, x, n, &x->again);
        return true;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(n, &receiver, &args, &arg_count);
    lambdas_run_by(x->table, n, &x->run_now);
    for (int i = 0; i < arg_count; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA ||
            hmgeti(x->run_now, (const Iron_Node *)args[i]) < 0)
            continue;
        LoopFrame fr;
        memset(&fr, 0, sizeof(fr));
        fr.call = n;
        fr.arg = i;
        hmput(x->run_by, (const Iron_Node *)args[i], fr);
    }
    loop_bound_lambdas(x, v, n);
    if (n->kind == IRON_NODE_CALL && is_fparam(((const Iron_CallExpr *)n)->callee, x->fparam))
        loops_called(x, n);
    /* Handed on: `each(xs, f)` in `each2(xs, f)`, `r.run(f)`, `T(f)`. */
    const Iron_Node *callee = target_of(x->table, n);
    if (!effect_decl(callee)) return true;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    if (count - recv != arg_count) return true;
    for (int i = 0; i < arg_count; i++) {
        if (!is_fparam(args[i], x->fparam)) continue;
        if (!param_called(x->table, callee, recv + i)) continue;
        loops_called(x, n);
        loop_relays_add(x, n, callee, i);
    }
    return true;
}

static void loop_walk_leave(Iron_Visitor *v, Iron_Node *n) {
    LoopWalk *x = (LoopWalk *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA && hmgeti(x->run_now, (const Iron_Node *)n) >= 0) {
        if (x->nested == 0 && arrlen(x->frames) > 0) (void)arrpop(x->frames);
        return;
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested--;
    else if (n->kind == IRON_NODE_FOR && x->nested == 0 && arrlen(x->pushed) > 0) {
        int count = arrpop(x->pushed);
        while (count-- > 0 && arrlen(x->active) > 0) (void)arrpop(x->active);
    }
}

/* What the callee of `call` is given for the root of one of its loops: the
 * receiver, or the argument for that parameter. `recv` is the callee's. */
static const Iron_Node *loop_base(const Iron_Node *call, const UnderLoop *own, int recv) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    if (own->root == UNDER_SELF || own->root < recv) return receiver;
    return own->root - recv < arg_count ? given_place(args[own->root - recv]) : NULL;
}

/* Gives `r->into` what the callee's loops are in the function that makes
 * the call. True when that was news. */
static bool loop_relay(LoopRelay *r) {
    ptrdiff_t at = hmgeti(g_loops, r->fparam);
    if (at < 0) return false;
    const Loops *theirs = g_loops[at].value;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(r->callee, &params, &count, &recv, &body);
    bool grew = false;
    CutAgain again = { { 0 }, NULL, NULL, 0 };
    if (r->told != theirs->told) r->done = 0;
    r->told = theirs->told;
    int from = r->done;
    r->done = (int)arrlen(theirs->under);
    const UnderLoop *under = theirs->under;
    for (int k = from; k < r->done; k++) {
        /* (A function that calls itself adds to the list that is read here,
         * and the list may have moved.) */
        if (theirs->under != under) again.last = NULL;
        under = theirs->under;
        const UnderLoop *own = &under[k];
        int left = cut_again_left(&again, own->root, own->path, own->depth);
        if (left >= 0 && cut_again_seen(&again, left, own, sizeof(*own), own->path, &own->depth,
                                        &own->stored))
            continue;
        const Iron_Node *base = loop_base(r->call, own, recv);
        if (!base) continue;
        if (own->depth == 0) {
            /* A parameter it iterates: the argument given for it. */
            LoopSite s;
            loop_site(r->decl, base, &s);
            /* (The callee loops over a view of what it is given.) */
            if (own->view && s.has_under) s.under.view = true;
            if (own->view && s.global.place.root) s.global.view = true;
            s.under.unread = s.global.unread = own->unread;
            if (loops_add_site(r->into, &s)) grew = true;
            continue;
        }
        /* A list under its receiver or a `var` parameter: under what the
         * call gives for that. */
        Place p;
        bool behind;
        if (!under_place(base, own, is_own_self(r->decl, base), &p, &behind)) continue;
        cut_again_place(&again, own->root, own->path, own->depth, &p);
        UnderLoop mine = *own;
        if (under_of_place(r->decl, &p, &mine)) {
            if (loops_add_under(r->into, &mine)) grew = true;
        } else if (place_is_global(&p)) {
            GlobalLoop g;
            memset(&g, 0, sizeof(g));
            g.place = p;
            g.span = base->span;
            g.is_table = own->is_table;
            g.elem = own->elem;
            g.fixed = own->fixed;
            g.view = own->view;
            g.given = behind;
            g.maybe = handle_globals() && !runs_surely(r->decl, r->call);
            g.unread = own->unread;
            if (loops_add_global(r->into, &g)) grew = true;
        }
    }
    for (int k = 0; k < (int)arrlen(theirs->globals); k++) {
        /* (`theirs` may be `r->into`, and the list may move.) */
        GlobalLoop g = theirs->globals[k];
        if (g.copy && !loop_copy_holds(&g, r->decl, r->call)) continue;
        g.maybe = g.maybe || (handle_globals() && !runs_surely(r->decl, r->call));
        if (loops_add_global(r->into, &g)) grew = true;
    }
    hmfree(again.seen);
    return grew;
}

/* The loops `decl` (a function or a method with a body) is running while
 * it calls the function it is given for `fparam`, itself or through what
 * it hands it to. Kept for the program; NULL when there is nothing to
 * read. */
static const Loops *loops_during(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                 const Iron_Node *fparam) {
    if (!effect_decl(decl) || !fparam) return NULL;
    ptrdiff_t at = hmgeti(g_loops, fparam);
    if (at >= 0) return g_loops[at].value;
    LoopWork *todo = NULL;
    LoopRelay *relays = NULL;
    Stretching *was_stretching = g_stretching;
    Iron_StretchRun *was_runs = g_stretch_runs;
    g_stretching = NULL;
    g_stretch_runs = NULL;
    LoopWork first = { decl, fparam };
    arrput(todo, first);
    while (arrlen(todo) > 0) {
        LoopWork w = arrpop(todo);
        if (hmgeti(g_loops, w.fparam) >= 0) continue;
        Loops *l = calloc(1, sizeof(*l));
        if (!l) continue;
        hmput(g_loops, w.fparam, l);
        Iron_Node **wp, *wbody;
        int wcount, wrecv;
        decl_params(w.decl, &wp, &wcount, &wrecv, &wbody);
        if (iron_borrow_stub_clashes_line(w.decl)) {
            /* A function of a library: as its stub states them. */
            for (int i = 0; i < wcount; i++)
                {
                    if (wp[i] != w.fparam) continue;
                    StubLine line = { NULL, i, l, NULL, NULL, false };
                    (void)stub_clashes_read(w.decl, &line);
                }
            continue;
        }
        if (!wbody) continue;
        LoopWalk x;
        memset(&x, 0, sizeof(x));
        x.table = table;
        x.decl = w.decl;
        x.bound.decl = w.decl;
        x.fparam = w.fparam;
        x.found = l;
        x.relays = &relays;
        x.todo = &todo;
        Iron_Visitor v = { &x, loop_walk_visit, loop_walk_leave };
        PickScope scope = picks_off();
        Stretching stretching = { w.decl, STRETCH_NAME, true, NULL, NULL };
        g_stretching = &stretching;
        iron_ast_walk(wbody, &v);
        g_stretching = NULL;
        picks_on(scope);
        bound_free(&x.bound);
        arrfree(x.active);
        arrfree(x.pushed);
        arrfree(x.frames);
        hmfree(x.run_by);
        hmfree(x.run_now);
    }
    /* What a callee iterates reaches the function that handed it the value,
     * and from there the one that handed it to that one: until nothing is
     * new. The places are paths of at most PLACE_MAX names of the program,
     * so this ends. */
    for (bool grew = arrlen(relays) > 0; grew;) {
        grew = false;
        for (int i = 0; i < (int)arrlen(relays); i++)
            if (loop_relay(&relays[i])) grew = true;
    }
    g_stretching = was_stretching;
    arrfree(g_stretch_runs);
    g_stretch_runs = was_runs;
    arrfree(relays);
    arrfree(todo);
    at = hmgeti(g_loops, fparam);
    return at >= 0 ? g_loops[at].value : NULL;
}

/* A hash of the loops `decl` (a function, a method, or the signature of an
 * interface method, for its implementations) runs while it calls the
 * function given for params[index]: what B3 reads of such a callee. */
uint64_t iron_borrow_param_loops_hash(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                      int index) {
    Iron_Node **params, *body;
    int count, recv;
    if (!effect_decl(decl)) return 0;
    decl_params(decl, &params, &count, &recv, &body);
    int arg = index - recv;
    const Iron_Node **bodies = NULL;
    bodies_of(table, decl, &bodies);
    uint64_t h = (uint64_t)arrlen(bodies);
    for (int b = 0; b < (int)arrlen(bodies); b++) {
        decl_params(bodies[b], &params, &count, &recv, &body);
        if (arg < 0 || recv + arg >= count || !params[recv + arg]) continue;
        const Loops *l = loops_during(table, bodies[b], params[recv + arg]);
        if (!l) continue;
        h = (h ^ (uint64_t)arrlen(l->under)) * 0x100000001b3ull;
        for (int i = 0; i < (int)arrlen(l->under); i++) {
            const UnderLoop *s = &l->under[i];
            h = (h ^ (uint64_t)(s->root + 2)) * 0x100000001b3ull;
            h = (h ^ (s->is_table ? 0x7461u : s->fixed ? 0x6669u : 0x6c69u)) * 0x100000001b3ull;
            h = (h ^ (s->unread ? 0x756eu : 0x7265u)) * 0x100000001b3ull;
            h = (h ^ (uint64_t)s->stored) * 0x100000001b3ull;
            for (int k = 0; k < s->depth; k++) {
                for (const char *c = s->path[k]; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
                h = (h ^ 0x2e) * 0x100000001b3ull;
            }
        }
        h = (h ^ (uint64_t)arrlen(l->globals)) * 0x100000001b3ull;
        for (int i = 0; i < (int)arrlen(l->globals); i++) {
            const GlobalLoop *g = &l->globals[i];
            h = (h ^ (g->is_table ? 0x7461u : g->fixed ? 0x6669u : 0x6c69u)) * 0x100000001b3ull;
            if (g->given) h = (h ^ 0x6769u) * 0x100000001b3ull;
            if (g->copy) h = (h ^ (g->first ? 0x6371u : 0x6370u)) * 0x100000001b3ull;
            h = (h ^ (g->unread ? 0x756eu : 0x7265u)) * 0x100000001b3ull;
            for (const char *c = g->place.root_name; c && *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
            for (int k = 0; k < g->place.depth; k++) {
                for (const char *c = g->place.path[k]; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
                h = (h ^ 0x2e) * 0x100000001b3ull;
            }
            /* A report quotes where the callee iterates it. */
            if (g->span.filename)
                for (const char *c = g->span.filename; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
            h = (h ^ (((uint64_t)g->span.line << 32) | g->span.col)) * 0x100000001b3ull;
        }
    }
    arrfree(bodies);
    return h;
}

/* ── Two names of one list across a call (#1765) ─────────────────────────── */

/* `for x in self.list { wipe() }` in a method, with `wipe` replacing
 * `g.list` of a global `g`: nothing is wrong in the method, where the list
 * held and the list changed have different roots, unless its receiver is
 * `g`. Only the call knows. A clash is that fact about a function: a list
 * it holds (a `for` loop, a lent element) under one root its caller can
 * name, and a change it makes meanwhile under another. The roots are the
 * receiver, a parameter given by address or as a handle, and a global; two
 * globals are never one place, and a parameter given by value is lent,
 * which the operand rule answers at the call (borrow_operands.c).
 *
 * At a call each clash of the callee is placed through the arguments, as
 * an effect is: when both places have one root in the caller, the change
 * hits the held list or it does not, and that is E0377 at the call or
 * nothing; when they still have two roots the caller's own callers can
 * name, it is a clash of the caller. */
/* One argument of a call of a function value, as the function that makes
 * the call can say it to its callers (Clash.calls, #2666). */
typedef enum {
    CARG_NONE,    /* nothing a clash is placed under */
    CARG_PLACE,   /* a place: one the callers name (`at`), or one of the function's own */
    CARG_FN,      /* a function by name */
    CARG_PARAM,   /* what the function was given for params[param] */
    /* A lambda written in the function walked (at the call, or bound to a
     * `val`): `fn`. Only in an argument as the function walked has it (Av),
     * never in a record: no other function reads its body (#2677). */
    CARG_LAMBDA
} CallArgKind;

typedef struct {
    CallArgKind      kind;
    /* CARG_PLACE. `named`: `at` says the place as an effect of the function
     * (a parameter, the receiver, a global, and a path). Otherwise `own` is
     * the place itself: a local of the function, which is one place with
     * nothing but itself, rooted at its symbol. */
    bool             named;
    Effect           at;
    Place            own;
    /* The argument is a handle read out of a field or an element: what is
     * changed through it is not known to be under the place (effect_place). */
    bool             far;
    const Iron_Type *type;     /* of the argument */
    /* The argument is a view, and the place is what it is a view of (as
     * view_source_hold says it). */
    bool             view;
    ViewOf           view_of;
    bool             owns;
    const Iron_Type *elem;
    const Iron_Node *fn;       /* CARG_FN */
    int              param;    /* CARG_PARAM */
} CallArg;

/* The arguments of one call of a function value. Kept for the program and
 * shared: two clashes with the same arguments point to one record. */
typedef struct CallRec {
    uint64_t hash;
    int      count;
    CallArg  args[];
} CallRec;

typedef struct {
    Effect           hold;     /* root, global, path, depth, is_table */
    HoldKind         kind;
    Iron_Span        span;     /* the iterable or the element, where it is held */
    const Iron_Node *holder;   /* the function whose loop or call holds it */
    Effect           change;   /* as an effect of the function */
    bool             fixed;    /* Hold.fixed */
    ViewOf           view_of;  /* HOLD_VIEW: Hold.view_of, Hold.owns */
    bool             owns;
    /* Hold.under. The function makes the change while a call of its own
     * holds a pointer to an element reached through a view (#2821): the
     * caller that gives one place for both is in error on every build. */
    bool             under;
    /* Hold.copied: a default build reads what it needs before the change,
     * so the report at the caller stays with the checker (#3001). */
    bool             copied;
    bool             round;    /* HOLD_FOR: Hold.round */
    Turned           turned;   /* HOLD_VIEW: Hold.turned */
    /* HOLD_VIEW, not 0: the view is read after the function ran the
     * function it was given for params[runs - 1] (the receiver counted).
     * What is changed is what that function changes: `change` says
     * nothing. */
    int              runs;
    /* `runs` is RUNS_UNKNOWN: the view is read after the function ran a
     * function value of an origin the code does not show (one read out of
     * storage), by itself or through what it calls. What that changes is
     * not known anywhere: the call that gives the function a view of a
     * place such a value can reach is in error (unknown_reaches, #2376). */
    /* With `runs`, not 0: the function does not read the view after it ran
     * that function, it gives it the view, as argument `gives - 1`. What
     * happens to it there the clashes of that function say. */
    int              gives;
    /* The hold and the change are of a closure the function returns or
     * keeps, or of one a callee handed on (#2667): the report says so. */
    bool             later;
    /* Not 0 (a GivenKind): no view is held here. The function gives
     * something to the function value it was given for params[runs - 1]
     * (`runs` RUNS_UNKNOWN: to one read out of storage), as its argument
     * `given_at` (from 1): the function `given_fn`, what it was given for
     * params[given_param - 1], a function value of an origin the code does
     * not show, or a lambda that makes `change`. The function behind the
     * value may hold a view while it runs that: the caller that names it
     * knows (given_placed, #2570). */
    int              given;
    int              given_at;
    int              given_param;
    const Iron_Node *given_fn;
    bool             given_lambda;
    /* With `given`, not 0: the function value is given a handle as well, as
     * its argument `beside` (from 1), and the function behind it may hold
     * a view of what lies behind that handle while it runs what it is given
     * (#2645). `beside_named`: `hold` is the handle, as a place the callers
     * of the function can name (a parameter, the receiver, a global);
     * otherwise it is a local of the function, `beside_name` for a message.
     * A `change` of root ROOT_BESIDE is made behind that handle. A function
     * has such a clash beside the one without a handle, which says what the
     * function behind the value may hold by itself. */
    int              beside;
    bool             beside_named;
    bool             beside_fresh;   /* the handle has no name, and its object is new (Place.behind_fresh) */
    const char      *beside_name;
    /* With `given` GIVEN_PARAM, not NULL: what is given is a closure that
     * calls what the function was given for params[given_param - 1] with
     * these arguments (#2697). What the function behind that parameter
     * changes under its own parameters lands on them, and is a change the
     * closure makes: only a caller that names that function knows
     * (givens_with). The clash without a record says that the closure runs
     * the parameter at all. */
    const CallRec   *given_with;
    /* (`runs` with `kind` HOLD_FOR: a `for` loop is running while the
     * function calls what it was given, with the arguments of `run_with`,
     * one of which is a place (#2130). What the function behind the
     * parameter changes of a global under the loop is no part of it: the
     * loops of a callee say that, loops_during.) */
    /* Not NULL: no view is held here. The function calls what it was given
     * for params[runs - 1] with these arguments (#2666): the function
     * behind the value may hold a list or a view under one of them while it
     * changes what is under another, or a global, and only a caller that
     * names that function knows (calls_placed). Every reader of a list of
     * clashes passes such a clash over but the ones that place it. */
    const CallRec   *calls;
    /* With `runs` and a hold (a view that is read after the function ran
     * what it was given for params[runs - 1]): the arguments it ran it
     * with, when one of them is a place. What that function changes under
     * its own parameters lands on them (run_with_changes, #2666). */
    const CallRec   *run_with;
    /* With `calls`, which then has no argument: nothing is held and no
     * function is waited for. The function makes `change` through a function
     * it gives to another by name (`func gi(o) { ap1(grow, o) }`): what it
     * changes itself (effects_of) does not say it, because only the clashes
     * know what `ap1` calls its parameter with. Placed as an effect of the
     * callee is, against the views that are held (value_change_met). */
    bool             changed;
    /* With `calls`: the function reads a view of a place of its own after
     * it called what it was given for params[runs - 1] with the arguments of
     * `calls`, one of which is that place. `held` has one argument, the view
     * (`func z(q) { val n = shared Shop(); n.hc(q, n) }`). */
    const CallRec   *held;
    /* (A new field of this, or of CallRec, Effect, UnderLoop or GlobalLoop,
     * is written in the stub of a library too: st_clash and sr_clash.) */
} Clash;

#define RUNS_UNKNOWN 0x7fff   /* past every parameter: `runs - 1` names none */
/* Clash.given only: what is given goes to a method of the runtime that runs
 * it for the elements of a list (`forEach`, `map`), which are functions:
 * it is run with functions nobody names, and nothing holds a view. */
#define RUNS_STAGE   0x7ffe

struct ClashSet {
    Clash      *list;    /* stb_ds, in the order found */
    EffectHead *heads;   /* stb_ds: hash -> the last clash added with it */
    int        *next;    /* stb_ds: per clash, the one before it with its hash, or -1 */
};

typedef struct {
    const Iron_Node *key;
    Clash           *clashes;     /* stb_ds */
    int              generation;
    bool             open;
    bool             final;
    /* While its cycle is computed: how many it had at the end of the last
     * pass, and how many every caller in the cycle has placed (clashes_of). */
    int              had;
    int              settled;
} ClashSlot;

/* What clashes_of() reads off a body before it walks it as the rule does:
 * whether anything in it can hold a list (a `for`, an element, a lambda, a
 * function given to a call), and the functions run by the calls that can
 * hand a clash on (call_may_clash). */
typedef struct {
    const Iron_Node  *key;
    const Iron_Node **edges;      /* stb_ds */
    bool              may_hold;
} ScanSlot;

static _Thread_local ClashSlot *g_clashes;
static _Thread_local ScanSlot  *g_clash_scans;
static _Thread_local CallRec  **g_call_recs;   /* stb_ds, each malloc'd */
/* Does a function give a function to a call, by itself or through what it
 * calls (gives_by_value)? `verdict`: 0 not asked, 1 yes, 2 no. */
typedef struct {
    const Iron_Node  *key;
    const Iron_Node **callees;    /* stb_ds */
    bool              direct;
    int               verdict;
} ByValueSlot;
static _Thread_local ByValueSlot *g_by_value;
/* An argument that is a handle with no name (`shared Book()`, `mk()`): the
 * symbol its place is rooted at (temp_place). Kept for the program, as the
 * records that name it are. */
static _Thread_local struct { const Iron_Node *key; Iron_Symbol *value; } *g_temp_symbols;
static _Thread_local int        g_clash_generation;
static _Thread_local bool       g_clash_cycle;

/* The locals of a function that something else may refer to: a lambda
 * captured one (SHARED_CAPTURED), or its address was taken
 * (SHARED_ADDRESS). A function value of an origin the code does not show
 * may change those (unknown_reaches, #2376). Kept for the program. */
#define SHARED_CAPTURED 1
#define SHARED_ADDRESS  2
typedef struct { const Iron_Node *key; SharedLocal *value; bool scanned; } SharedSlot;
static _Thread_local SharedSlot *g_shared_locals;

static void shared_mark(SharedLocal **set, const Iron_Symbol *sym, char how) {
    ptrdiff_t at = hmgeti(*set, sym);
    hmput(*set, sym, (char)((at >= 0 ? (*set)[at].value : 0) | how));
}

static bool shared_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    SharedLocal **set = (SharedLocal **)v->ctx;
    if (n->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        const Iron_Node *e = ((const Iron_UnaryExpr *)n)->operand;
        while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX))
            e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                                  : ((const Iron_IndexExpr *)e)->object;
        if (e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->resolved_sym)
            shared_mark(set, (const Iron_Symbol *)((const Iron_Ident *)e)->resolved_sym,
                        SHARED_ADDRESS);
    } else if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        for (int i = 0; i < le->capture_count; i++)
            if (le->captures[i].sym)
                shared_mark(set, (const Iron_Symbol *)le->captures[i].sym, SHARED_CAPTURED);
    }
    return true;
}

/* How the local `sym` of `decl` is shared (SHARED_*); 0: it is not. */
static int local_shared_how(const Iron_Node *decl, const Iron_Symbol *sym) {
    if (!decl || !sym) return 0;
    ptrdiff_t at = hmgeti(g_shared_locals, decl);
    if (at < 0) {
        SharedSlot slot = { decl, NULL, true };
        Iron_Visitor v = { &slot.value, shared_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)decl, &v);
        hmputs(g_shared_locals, slot);
        at = hmgeti(g_shared_locals, decl);
    }
    SharedLocal *set = g_shared_locals[at].value;
    ptrdiff_t k = set ? hmgeti(set, sym) : -1;
    return k >= 0 ? set[k].value : 0;
}

static bool local_is_shared(const Iron_Node *decl, const Iron_Symbol *sym) {
    return local_shared_how(decl, sym) != 0;
}

/* The lambdas of a function that are bound to a `val` and only ever called
 * by that name (`val h = func() { ... }`, `h()`): each runs where it is
 * called and nowhere else, so its body is read there (run_bound) and the
 * reading where it is written adds nothing about the functions the
 * function was given. One whose name is used any other way (returned,
 * stored, given on, bound again) may run when no caller is asked. Kept for
 * the program. */
typedef struct {
    NodeSet *callees;   /* names in callee position */
    NodeSet *bound;     /* lambdas bound to a local `val` */
    NodeSet *escapes;   /* of those: the name is used otherwise */
} CalledOnly;
typedef struct { const Iron_Node *key; NodeSet *value; } CalledSlot;
static _Thread_local CalledSlot *g_called_only;

static bool called_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    CalledOnly *s = (CalledOnly *)v->ctx;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->callee && ce->callee->kind == IRON_NODE_IDENT)
            hmput(s->callees, (const Iron_Node *)ce->callee, 1);
        /* A lambda that is called where it is written has no name that
         * could be used any other way (#2658). */
        if (ce->callee && ce->callee->kind == IRON_NODE_LAMBDA)
            hmput(s->bound, (const Iron_Node *)ce->callee, 1);
    } else if (n->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)n;
        if (!vd->is_global && vd->init && vd->init->kind == IRON_NODE_LAMBDA)
            hmput(s->bound, (const Iron_Node *)vd->init, 1);
    } else if (n->kind == IRON_NODE_IDENT && hmgeti(s->callees, (const Iron_Node *)n) < 0) {
        const Iron_Node *l = bound_lambda(n);
        if (l) hmput(s->escapes, l, 1);
    }
    return true;
}

static bool lambda_called_only(const Iron_Node *decl, const Iron_Node *lambda) {
    if (!decl || !lambda) return false;
    ptrdiff_t at = hmgeti(g_called_only, decl);
    if (at < 0) {
        CalledOnly scan = { NULL, NULL, NULL };
        Iron_Visitor v = { &scan, called_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)decl, &v);
        for (int i = 0; i < (int)hmlen(scan.escapes); i++)
            (void)hmdel(scan.bound, scan.escapes[i].key);
        hmfree(scan.callees);
        hmfree(scan.escapes);
        CalledSlot slot = { decl, scan.bound };
        hmputs(g_called_only, slot);
        at = hmgeti(g_called_only, decl);
    }
    NodeSet *set = g_called_only[at].value;
    return set && hmgeti(set, lambda) >= 0;
}

/* The views a `for` loop makes in its header over a growable list
 * (`for x in xs.view()`, `.view_mut()`, `.view_mut().as_view()`, and a
 * slice of one with bounds that only read): such a
 * loop is the loop over the list (#2357, for_view_list in hir_to_lir.c),
 * it pins the list and keeps its variable as that loop does, and it holds
 * the list as that loop does (start_for). A function value of an origin
 * the code does not show is held against it the way it is against a loop
 * over the list, not the way it is against a view that is read where
 * nothing is pinned (#2376). Not a list of interface values, a bounded
 * vector, an array of fixed size or a `heap` list: their loops read a
 * view. Kept for the program. */
static _Thread_local CalledSlot *g_header_views;

static bool header_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    NodeSet **set = (NodeSet **)v->ctx;
    if (n->kind != IRON_NODE_FOR) return true;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
    if (fs->is_comptime || fs->is_parallel || !fs->iterable) return true;
    const Iron_Node *e = fs->iterable;
    const Iron_Type *vt = expr_type(e);
    if (!is_view(vt)) return true;
    const Iron_Node *chain[20];
    int count = 0;
    while (count < 8 && e && e->kind == IRON_NODE_METHOD_CALL &&
           ((const Iron_MethodCallExpr *)e)->intrinsic == IRON_INTR_VIEW_AS_READ &&
           ((const Iron_MethodCallExpr *)e)->arg_count == 0) {
        chain[count++] = e;
        e = ((const Iron_MethodCallExpr *)e)->object;
    }
    /* A slice of such a view made there too, with bounds that only read:
     * the loop over the list from the one bound to the other. */
    const Iron_MethodCallExpr *slice = iron_for_header_slice(e);
    if (slice) {
        chain[count++] = e;
        e = slice->object;
        while (count < 18 && e && e->kind == IRON_NODE_METHOD_CALL &&
               ((const Iron_MethodCallExpr *)e)->intrinsic == IRON_INTR_VIEW_AS_READ &&
               ((const Iron_MethodCallExpr *)e)->arg_count == 0) {
            chain[count++] = e;
            e = ((const Iron_MethodCallExpr *)e)->object;
        }
    }
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (mc->arg_count != 0 ||
        (mc->intrinsic != IRON_INTR_LIST_VIEW && mc->intrinsic != IRON_INTR_LIST_VIEW_MUT))
        return true;
    chain[count++] = e;
    const Iron_Type *lt = mc->object ? expr_type(mc->object) : NULL;
    if (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size >= 0 || lt->array.is_bounded ||
        !lt->array.elem || lt->array.elem->kind == IRON_TYPE_INTERFACE ||
        !iron_type_equals(vt->view.elem, lt->array.elem))
        return true;
    for (int i = 0; i < count; i++) hmput(*set, chain[i], 1);
    return true;
}

static bool header_view_of_list(const Iron_Node *decl, const Hold *h) {
    if (!decl || h->kind != HOLD_VIEW || h->view_of != VIEW_OF_LIST || !h->origin ||
        h->place.root_is_list_handle)
        return false;
    ptrdiff_t at = hmgeti(g_header_views, decl);
    if (at < 0) {
        CalledSlot slot = { decl, NULL };
        Iron_Visitor v = { &slot.value, header_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)decl, &v);
        hmputs(g_header_views, slot);
        at = hmgeti(g_header_views, decl);
    }
    NodeSet *set = g_header_views[at].value;
    return set && hmgeti(set, h->origin) >= 0;
}

static void clashes_forget(void) {
    for (int i = 0; i < (int)hmlen(g_header_views); i++) hmfree(g_header_views[i].value);
    hmfree(g_header_views);
    g_header_views = NULL;
    for (int i = 0; i < (int)hmlen(g_called_only); i++) hmfree(g_called_only[i].value);
    hmfree(g_called_only);
    g_called_only = NULL;
    for (int i = 0; i < (int)hmlen(g_shared_locals); i++) hmfree(g_shared_locals[i].value);
    hmfree(g_shared_locals);
    g_shared_locals = NULL;
    for (int i = 0; i < (int)hmlen(g_clashes); i++) arrfree(g_clashes[i].clashes);
    hmfree(g_clashes);
    g_clashes = NULL;
    for (int i = 0; i < (int)hmlen(g_clash_scans); i++) arrfree(g_clash_scans[i].edges);
    hmfree(g_clash_scans);
    g_clash_scans = NULL;
    for (int i = 0; i < (int)arrlen(g_call_recs); i++) free(g_call_recs[i]);
    arrfree(g_call_recs);
    g_call_recs = NULL;
    for (int i = 0; i < (int)hmlen(g_by_value); i++) arrfree(g_by_value[i].callees);
    hmfree(g_by_value);
    g_by_value = NULL;
    for (int i = 0; i < (int)hmlen(g_temp_symbols); i++) free(g_temp_symbols[i].value);
    hmfree(g_temp_symbols);
    g_temp_symbols = NULL;
    g_clash_generation = 0;
}

/* Can a clash of its callee say anything at `call`, in the body of `decl`?
 * A clash has two roots, of which at most one is a global, and the others
 * are filled by the receiver and the arguments. It is reported when both
 * become one root here: an argument is rooted at a global, or two are
 * rooted alike. With `handed` it is also asked whether it can become a
 * clash of `decl`: an argument is rooted at something the callers of
 * `decl` can name. Every other call is passed over, and the clashes of its
 * callee are never computed for it. */
static bool view_source_hold(const Iron_Node *e, Hold *h);
static bool view_argument_hold(const Iron_Node *e, Hold *h);

/* The parameter of `decl` a function-typed expression is: the parameter by
 * its name, or a `val` bound to it (`val h = f`). -1: none. */
static int fn_param_index(const Iron_Node *decl, const Iron_Node *e) {
    const Iron_Type *t = e ? expr_type(e) : NULL;
    if (!t || t->kind != IRON_TYPE_FUNC) return -1;
    const Iron_Node *d = function_value(e);
    if (!d || d->kind != IRON_NODE_PARAM) return -1;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    for (int i = 0; i < count; i++)
        if (params[i] == d) return i;
    return -1;
}

/* A call in a body: is it given a function, and what does it call? */
static bool by_value_visit(Iron_Visitor *v, Iron_Node *n) {
    ByValueSlot *x = (ByValueSlot *)v->ctx;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(n, &receiver, &args, &arg_count);
    for (int i = 0; !x->direct && i < arg_count; i++) {
        const Iron_Type *at = args[i] ? expr_type(args[i]) : NULL;
        while (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
        if (at && at->kind == IRON_TYPE_FUNC) x->direct = true;
    }
    const Iron_Node *target = target_of(g_effect_summaries, n);
    if (!effect_decl(target)) return true;
    for (int i = 0; i < (int)arrlen(x->callees); i++)
        if (x->callees[i] == target) return true;
    arrput(x->callees, target);
    return true;
}

static ptrdiff_t by_value_slot(const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(g_by_value, decl);
    if (at >= 0) return at;
    ByValueSlot slot = { decl, NULL, false, 0 };
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    if (iron_borrow_operand_is_signature(decl)) {
        const Iron_Node **impls = NULL;
        iron_borrow_operand_implementations(g_effect_summaries, decl, &impls);
        for (int i = 0; i < (int)arrlen(impls); i++)
            if (impls[i] != decl && effect_decl(impls[i])) arrput(slot.callees, impls[i]);
        arrfree(impls);
    } else if (body && !iron_borrow_decl_is_foreign(decl)) {
        Iron_Visitor v = { &slot, by_value_visit, NULL };
        iron_ast_walk(body, &v);
    }
    /* (What the line of a library stub says cannot be known without reading
     * it: a clash is all that is asked for when this is true.) */
    if (iron_borrow_stub_clashes_line(decl)) slot.direct = true;
    hmputs(g_by_value, slot);
    return hmgeti(g_by_value, decl);
}

/* Does `decl` give a function to a call, by itself or through a function it
 * reaches by calls? Only such a function changes something through a
 * function it gives by name (Clash.changed): every other one is never asked
 * for its clashes on that account. */
static bool gives_by_value(const Iron_Node *decl) {
    if (!effect_decl(decl)) return false;
    ptrdiff_t at = by_value_slot(decl);
    if (g_by_value[at].verdict) return g_by_value[at].verdict == 1;
    const Iron_Node **reached = NULL;
    struct { const Iron_Node *key; int value; } *seen = NULL;
    arrput(reached, decl);
    hmput(seen, decl, 1);
    bool found = false;
    for (int i = 0; !found && i < (int)arrlen(reached); i++) {
        ptrdiff_t slot = by_value_slot(reached[i]);   /* may move the table */
        if (g_by_value[slot].verdict == 2) continue;
        if (g_by_value[slot].verdict == 1 || g_by_value[slot].direct) {
            found = true;
            break;
        }
        int count = (int)arrlen(g_by_value[slot].callees);
        for (int k = 0; k < count; k++) {
            const Iron_Node *w = g_by_value[by_value_slot(reached[i])].callees[k];
            if (hmgeti(seen, w) >= 0) continue;
            hmput(seen, w, 1);
            arrput(reached, w);
        }
    }
    /* None among all it reaches: none of them reaches one either. */
    if (found) g_by_value[by_value_slot(decl)].verdict = 1;
    else
        for (int i = 0; i < (int)arrlen(reached); i++)
            g_by_value[by_value_slot(reached[i])].verdict = 2;
    arrfree(reached);
    hmfree(seen);
    return found;
}

static int lent_param(const Place *place, const Iron_Node *decl);
static const Iron_Type *stage_list(const Iron_Node *call, const Iron_Node *decl);
static const CallRec *call_rec_of(const CallArg *args, int n);

static bool call_may_clash_named(const Iron_Node *decl, const Iron_Node *call, bool handed);

/* (With every copy of a global handle named as the global.) */
static bool call_may_clash(const Iron_Node *decl, const Iron_Node *call, bool handed) {
    Stretching stretching = { decl, STRETCH_NAME, false, NULL, call };
    Stretching *was = g_stretching;
    g_stretching = &stretching;
    bool may = call_may_clash_named(decl, call, handed);
    g_stretching = was;
    return may;
}

static bool call_may_clash_named(const Iron_Node *decl, const Iron_Node *call, bool handed) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    Place few[8], *places = few;
    if (arg_count + 1 > 8) {
        places = (Place *)malloc(sizeof(Place) * (size_t)(arg_count + 1));
        if (!places) return true;
    }
    int n = 0;
    bool may = false;
    for (int i = -1; !may && i < arg_count; i++) {
        const Iron_Node *a = i < 0 ? receiver : args[i];
        if (a && a->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)a)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            a = ((const Iron_UnaryExpr *)a)->operand;
        if (!a) continue;
        /* A function given by name, or one this function was given: the
         * callee may hold a view of a global while it runs it, or give it
         * one (Clash.runs). */
        const Iron_Type *at = expr_type(a);
        /* (Also a function value read out of storage: what it changes is
         * not known, and the callee may hold a view while it runs it.) */
        if ((at && at->kind == IRON_TYPE_FUNC) || a->kind == IRON_NODE_LAMBDA) {
            may = true;
            break;
        }
        if (!place_of(a, &places[n])) {
            /* A view of the bytes of a String: no list, and a place. */
            Hold of;
            /* Behind a handle that has no name: the callee may hold a view
             * of a list of it while it changes one under another (#2646). */
            if (behind_of(a, &places[n])) { may = true; break; }
            if (!is_view(expr_type(a))) continue;
            /* A view with no one name (a `var` that is assigned): the
             * second walk places it, from the views it may be. */
            if (!view_source_hold(a, &of)) { may = true; break; }
            places[n] = of.place;
        }
        Effect e;
        memset(&e, 0, sizeof(e));
        if (place_is_global(&places[n]) || (handed && (effect_root(&places[n], decl, &e) ||
                                                    lent_param(&places[n], decl) >= 0)))
            may = true;
        /* What a function value the callee runs may reach (a clash with
         * RUNS_UNKNOWN): behind a handle, or a local that is shared. */
        if (places[n].root_is_handle || places[n].root_is_rc || places[n].root_is_list_handle ||
            places[n].through_shared || local_is_shared(decl, places[n].root) ||
            (places[n].depth > 0 && is_handle(expr_type(a))))
            may = true;
        for (int k = 0; !may && k < n; k++) may = same_root(&places[k], &places[n]);
        n++;
    }
    if (places != few) free(places);
    return may;
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    ScanSlot *x = (ScanSlot *)v->ctx;
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_INDEX || n->kind == IRON_NODE_LAMBDA) {
        x->may_hold = true;
        return true;
    }
    /* A view may be held from where it is taken to where it is last read. */
    if ((n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_CALL ||
         n->kind == IRON_NODE_METHOD_CALL) && is_view(expr_type(n)))
        x->may_hold = true;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(n, &receiver, &args, &arg_count);
    /* A function value that is given a function may hold a view while it
     * runs it (Clash.given). */
    for (int i = 0; !x->may_hold && i < arg_count; i++) {
        const Iron_Type *at = args[i] ? expr_type(args[i]) : NULL;
        while (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
        if (at && at->kind == IRON_TYPE_FUNC && value_call_in(g_effect_summaries, n))
            x->may_hold = true;
        /* So may an element of a list, run by a method of the runtime with
         * a function that takes functions (RUNS_STAGE). */
        if (at && at->kind == IRON_TYPE_FUNC) {
            for (int p = 0; p < at->func.param_count; p++) {
                const Iron_Type *pt = at->func.param_types[p];
                while (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
                if (pt && pt->kind == IRON_TYPE_FUNC) x->may_hold = true;
            }
        }
    }
    /* So may a function the function was given and hands to a stage of the
     * runtime, which runs it with the elements of the list (stage_placed). */
    for (int i = 0; !x->may_hold && i < arg_count; i++) {
        if (args[i] && fn_param_index(x->key, args[i]) >= 0 &&
            stage_list(n, target_of(g_effect_summaries, n)))
            x->may_hold = true;
    }
    for (int i = 0; !x->may_hold && i < arg_count; i++) {
        const Iron_Symbol *sym = args[i] && args[i]->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)args[i])->resolved_sym : NULL;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION) x->may_hold = true;
    }
    /* A function the function was given is called: the function behind it
     * may hold a view while it changes something, or while it runs what it
     * is given, and change a global through a function it gives by name
     * (Clash.calls, #2666). */
    if (!x->may_hold && n->kind == IRON_NODE_CALL && value_call_in(g_effect_summaries, n) &&
        fn_param_index(x->key, ((const Iron_CallExpr *)n)->callee) >= 0)
        x->may_hold = true;
    /* A function the function was given is handed to a method (of the
     * runtime, `l.all.forEach(q)`): it is run with the elements, and the
     * record of that is a clash (#2909). */
    for (int i = 0; !x->may_hold && n->kind == IRON_NODE_METHOD_CALL && i < arg_count; i++) {
        const Iron_Type *at = args[i] ? expr_type(args[i]) : NULL;
        while (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
        if (at && at->kind == IRON_TYPE_FUNC && fn_param_index(x->key, args[i]) >= 0)
            x->may_hold = true;
    }
    if (!call_may_clash(x->key, n, true)) {
        /* What the callee changes through a function it gives by name
         * (Clash.changed) may be a global: no argument is needed for it. */
        const Iron_Node *by = target_of(g_effect_summaries, n);
        if (effect_decl(by) && gives_by_value(by) &&
            (arrlen(x->edges) == 0 || x->edges[arrlen(x->edges) - 1] != by))
            arrput(x->edges, by);
        return true;
    }
    /* (Also the function a `val` the call names is bound to: `val h = holdh`,
     * `h(x, f)` hands the clash of `holdh` on as `holdh(x, f)` does.) */
    const Iron_Node *target = target_of(g_effect_summaries, n);
    if (effect_decl(target) && (arrlen(x->edges) == 0 || x->edges[arrlen(x->edges) - 1] != target))
        arrput(x->edges, target);
    return true;
}

/* The scan of a declaration (kept for the program). No body that is run:
 * nothing. */
static ptrdiff_t clash_scan(const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(g_clash_scans, decl);
    if (at >= 0) return at;
    ScanSlot slot = { decl, NULL, false };
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    /* The signature of an interface method has no body that is run: a call
     * through it runs one of the methods that implement it, and has the
     * clashes of each (signature_clashes). */
    if (iron_borrow_operand_is_signature(decl)) {
        const Iron_Node **impls = NULL;
        iron_borrow_operand_implementations(g_effect_summaries, decl, &impls);
        for (int i = 0; i < (int)arrlen(impls); i++)
            if (impls[i] != decl && effect_decl(impls[i])) arrput(slot.edges, impls[i]);
        arrfree(impls);
    } else if (body && !iron_borrow_decl_is_foreign(decl)) {
        Iron_Visitor v = { &slot, scan_visit, NULL };
        PickScope scope = picks_off();
        iron_ast_walk(body, &v);
        picks_on(scope);
    }
    hmputs(g_clash_scans, slot);
    return hmgeti(g_clash_scans, decl);
}

static bool same_clash(const Clash *a, const Clash *b) {
    return a->kind == b->kind && a->view_of == b->view_of && a->owns == b->owns &&
           a->under == b->under && a->copied == b->copied && a->round == b->round &&
           a->turned == b->turned &&
           a->runs == b->runs && a->gives == b->gives && a->given == b->given &&
           a->given_at == b->given_at && a->given_param == b->given_param &&
           a->given_fn == b->given_fn && a->given_lambda == b->given_lambda &&
           a->beside == b->beside && a->beside_named == b->beside_named &&
           a->beside_fresh == b->beside_fresh &&
           /* (The type of a handle given beside: same_effect() reads it for
            * ROOT_BEHIND alone.) */
           (!a->beside || a->hold.behind == b->hold.behind ||
            (a->hold.behind && b->hold.behind &&
             iron_type_equals(a->hold.behind, b->hold.behind))) &&
           a->calls == b->calls && a->run_with == b->run_with &&
           a->given_with == b->given_with &&
           a->changed == b->changed && a->held == b->held &&
           (!a->changed || (a->change.text == b->change.text)) &&
           (a->beside_named || !a->beside ||
            strcmp(a->beside_name ? a->beside_name : "", b->beside_name ? b->beside_name : "") == 0) &&
           a->hold.kept == b->hold.kept && same_effect(&a->hold, &b->hold) &&
           same_effect(&a->change, &b->change);
}

/* Equal for clashes that same_clash() calls the same. */
static uint64_t clash_key(const Clash *k) {
    return (effect_key(&k->hold) * 0x9e3779b97f4a7c15ull) ^ effect_key(&k->change) ^
           (uint64_t)k->kind ^ ((uint64_t)k->runs << 20) ^ ((uint64_t)k->gives << 28) ^
           ((uint64_t)k->given << 36) ^ ((uint64_t)k->given_at << 40) ^
           ((uint64_t)k->given_param << 48) ^ ((uint64_t)(uintptr_t)k->given_fn * 31u) ^
           ((uint64_t)k->beside << 56) ^ (k->calls ? k->calls->hash : 0) ^
           (k->run_with ? k->run_with->hash * 31u : 0) ^
           (k->given_with ? k->given_with->hash * 257u : 0) ^
           (k->held ? k->held->hash * 131u : 0) ^ (k->changed ? 0x5bd1e995u : 0) ^
           (k->hold.kept ? 0x2c1b3c6du : 0) ^ (k->turned ? 0x7a3f9d21u : 0) ^
           (k->round ? 0x1b56c4e9u : 0);
}

static void clash_put(ClashSet *set, const Clash *k) {
    /* Of a copy that is read as the global while it names its object: a hold
     * and a change of the function itself. What a function it was given does,
     * and when, is not numbered here (a view is held to any object of the
     * type without this, one_object). */
    if (g_stretching && g_stretching->mode == STRETCH_COMPARE &&
        (k->runs || k->given || k->calls || k->beside || k->changed))
        return;
    uint64_t key = clash_key(k);
    ptrdiff_t at = hmgeti(set->heads, key);
    int head = at >= 0 ? set->heads[at].value : -1;
    for (int i = head; i >= 0; i = set->next[i])
        if (same_clash(&set->list[i], k)) {
            Clash *had = &set->list[i];
            when_merge(&had->hold, &k->hold);
            when_merge(&had->change, &k->change);
            return;
        }
    arrput(set->list, *k);
    arrput(set->next, head);
    hmput(set->heads, key, (int)arrlen(set->list) - 1);
}

/* The path of a place for the callers of a function: one they may add to. */
static void effect_path(const Place *place, Effect *e) {
    Place p = *place;
    place_grown(&p);
    e->depth = p.depth;
    e->stored = p.stored;
    e->within = p.within;
    e->part = p.part;
    for (int i = 0; i < p.depth; i++) e->path[i] = p.path[i];
}

/* The place as a root and a path of `decl`; false when its callers cannot
 * name it. */
static bool place_effect(const Place *place, const Iron_Node *decl, Effect *e) {
    memset(e, 0, sizeof(*e));
    if (!effect_root(place, decl, e)) return false;
    effect_path(place, e);
    return true;
}

/* The same for a view that is held while a function the function was given
 * runs. A `val` of the function that is bound to a `shared T(...)` and is
 * given away (stored, or given to that function) is a handle the callers
 * cannot name, to an object the function they give may reach: some object
 * of its type (#2646). */
static bool hold_effect(const Place *place, const Iron_Node *decl, Effect *e) {
    if (place_effect(place, decl, e)) return true;
    const Iron_Node *d = place->root ? place->root->decl_node : NULL;
    if (!place->object || !d || d->kind != IRON_NODE_VAL_DECL ||
        ((const Iron_ValDecl *)d)->is_global || handle_known(place->root, decl) != HANDLE_FRESH)
        return false;
    memset(e, 0, sizeof(*e));
    e->root = ROOT_BEHIND;
    e->behind = place->object;
    effect_path(place, e);
    return true;
}

static bool span_in(Iron_Span in, Iron_Span out);

/* The parameter of `decl` that `place` is rooted at, when it is given by
 * value and a list in it has elements a view may read (lends_elements);
 * -1 otherwise. */
static int lent_param(const Place *place, const Iron_Node *decl) {
    const Iron_Node *d = place->root ? place->root->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_PARAM) return -1;
    const Iron_Param *p = (const Iron_Param *)d;
    if (p->is_var || !lent_mode(p->resolved_type)) return -1;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    for (int i = recv; i < count; i++)
        if (params[i] == d) return i;
    return -1;
}

/* The name the place or the view `e` starts at (`t` for `t.xs[0].bytes()`,
 * through a `val` bound to a view); NULL when a call stands in between. */
static const Iron_Ident *source_name(const Iron_Node *e) {
    PickScope scope = picks_off();
    for (int steps = 0; e && steps < PLACE_MAX * 8; steps++) {
        if (e->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
        } else if (is_view(expr_type(e))) {
            bool called = false;
            const Iron_Node *src = view_origin_of(e, true, &called);
            if (called) break;
            if (src && src != e) {
                e = src;
                continue;
            }
            const Iron_Symbol *sym =
                e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global) break;
            e = ((const Iron_ValDecl *)d)->init;
        } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)e)->method &&
                   strcmp(((const Iron_MethodCallExpr *)e)->method, "get") == 0) {
            e = ((const Iron_MethodCallExpr *)e)->object;
        } else {
            picks_on(scope);
            return e->kind == IRON_NODE_IDENT ? (const Iron_Ident *)e : NULL;
        }
    }
    picks_on(scope);
    return NULL;
}

/* Is `id` written in a lambda that captured the object it names as a copy?
 * An object is copied with its lists. One that cannot be copied or that
 * holds an interface value is borrowed by a lambda the callee only runs
 * (Iron_CaptureEntry.is_borrowed), and a list always is. */
typedef struct { const Iron_Ident *id; bool found; } LambdaAround;

static bool lambda_around_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaAround *x = (LambdaAround *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA && span_in(x->id->span, n->span)) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        for (int i = 0; le->captures && i < le->capture_count; i++) {
            const Iron_CaptureEntry *cap = &le->captures[i];
            if (cap->sym == x->id->resolved_sym && !cap->is_borrowed && !cap->is_mutable)
                x->found = true;
        }
    }
    return !x->found;
}

/* Does `source`, an expression in `decl` that a place or a view starts from,
 * name a lambda's own copy of an object (a parameter, the variable of a
 * loop)? A view that was taken outside the lambda and is read in it is one
 * of the value outside. */
static bool captured_copy(const Iron_Node *decl, const Iron_Node *source) {
    const Iron_Ident *id = source ? source_name(source) : NULL;
    const Iron_Type *t = id && id->resolved_sym ? expr_type((const Iron_Node *)id) : NULL;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    if (!body) return false;
    LambdaAround x = { id, false };
    Iron_Visitor v = { &x, lambda_around_visit, NULL };
    iron_ast_walk(body, &v);
    return x.found;
}

/* A `nocopy` object is lent where it lies, and `source`, the argument that
 * is given, may lie in the variable of a `for` loop: the round keeps what
 * that owns and pins its lists, as a call does for a value it can copy. */
static void lent_by_round(Hold *h, const Iron_Node *source) {
    if (h->place.lent != LENT_IN_PLACE) return;
    const Iron_Ident *id = source ? source_name(source) : NULL;
    const Iron_Node *d = id && id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_FOR || !id->name) return;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
    const Iron_Type *t = fs->iterable ? expr_type(fs->iterable) : NULL;
    if (fs->is_comptime || fs->var_name2 || !fs->var_name || strcmp(fs->var_name, id->name) != 0 ||
        !t || (t->kind != IRON_TYPE_ARRAY && !is_view(t)))
        return;
    Place at;
    if (place_of(source, &at) && at.depth <= h->place.depth) h->place.lent = at.depth + 1;
}

/* A place in such a parameter, as a path of `decl`. False for any other. */
static bool lent_effect(const Place *place, const Iron_Node *decl, Effect *e) {
    int param = lent_param(place, decl);
    if (param < 0) return false;
    memset(e, 0, sizeof(*e));
    e->root = param;
    effect_path(place, e);
    int mode = lent_mode(((const Iron_Param *)place->root->decl_node)->resolved_type);
    e->lent = place->lent > 0 ? place->lent : mode;
    path_counts(e->path, e->depth, &e->stored, &e->lent);
    return true;
}

/* The place of the hold `h` for the callers of `decl`. A parameter that is
 * given by value is the callee's own copy, but for what the lists in it
 * hold: those are the caller's lists, which the call pins, and an element
 * of one that is replaced under another name is freed under a view of it
 * (#2966). So a view of a place that lies in an element of such a list, or
 * of an unknown part of the value, is held for the callers. */
static bool held_effect(const Hold *h, const Iron_Node *decl, Effect *e) {
    if (!place_effect(&h->place, decl, e)) {
        if (h->kind != HOLD_VIEW || view_of_param(h->view_of) || h->kept) return false;
        if (!lent_effect(&h->place, decl, e)) return false;
        if (e->lent > 0 && h->place.stored <= 0 && h->view_of != VIEW_OF_PART) return false;
    } else {
        e->lent = h->place.lent;
        path_counts(e->path, e->depth, &e->stored, &e->lent);
    }
    e->kept = h->kept;
    return true;
}

/* The same for a view that is held while a function the function was given
 * runs: hold_effect(). */
static bool held_effect_run(const Hold *h, const Iron_Node *decl, Effect *e) {
    if (held_effect(h, decl, e)) return true;
    return hold_effect(&h->place, decl, e);
}

/* Code that runs at a time the walk does not follow (a lambda that is
 * returned or kept, a task) has what the function had when it was written:
 * a `val` is captured by value, so a handle parameter is the caller's
 * object there too, and a global is the global. A hold and a change of
 * such code under two of those are a clash of the function that wrote it,
 * as they would be in its own body: the call that gives one object for
 * both is the only place where the two names are known to be one (#2667).
 * `self` too: a closure reaches the object the method runs on, not a copy
 * of it (#2547: a view of `self.tag` taken in a lambda the method returns
 * read freed memory after a function gave the global another String).
 * Not a `var` parameter: it is not captured by code that outlives the
 * call (E0271). */
static bool later_root(const Structural *c, const Effect *e) {
    if (e->root == ROOT_GLOBAL || e->root == ROOT_SELF) return true;
    if (e->root < 0) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(c->decl, &params, &count, &recv, &body);
    if (e->root >= count || !params[e->root] || params[e->root]->kind != IRON_NODE_PARAM)
        return false;
    const Iron_Param *p = (const Iron_Param *)params[e->root];
    return !p->is_var && is_handle(p->resolved_type);
}

/* `hold` and `change` have different roots here: a clash of the function
 * when its callers can name both, and may give it one place for the two. */
static void clash_add(Structural *c, const Effect *hold, const Hold *held, Iron_Span span,
                      const Iron_Node *holder, const Effect *change) {
    if (c->later > 0 && !(later_root(c, hold) && later_root(c, change))) return;
    if (hold->root == ROOT_SHARED || change->root == ROOT_SHARED || change->handle) return;
    /* Behind a handle that has no name: a view alone is held to it. */
    if ((hold->root == ROOT_BEHIND || change->root == ROOT_BEHIND) && held->kind != HOLD_VIEW)
        return;
    if (hold->root == ROOT_GLOBAL && change->root == ROOT_GLOBAL) return;
    if (hold->root == change->root && hold->root != ROOT_GLOBAL) return;
    /* The text of a global String, the buffer of a global builder: only a
     * view of its bytes minds. */
    if ((change->text || change->builder) && change->root == ROOT_GLOBAL &&
        held->kind != HOLD_VIEW) {
        bool element = false;
        for (int i = 0; i < change->depth; i++) element = element || is_element_step(change->path[i]);
        if (!element) return;
    }
    Clash k;
    memset(&k, 0, sizeof(k));
    k.hold = *hold;
    k.kind = held->kind;
    k.span = span;
    k.holder = holder;
    k.change = *change;
    k.fixed = held->fixed;
    k.view_of = held->view_of;
    k.owns = held->owns;
    k.under = held->under;
    k.copied = held->copied;
    k.round = held->round;
    k.turned = held->turned;
    if (handle_globals()) {
        k.change.maybe = k.change.maybe || !runs_surely(c->decl, c->site);
        k.hold.maybe = k.change.maybe;
    }
    k.later = c->later > 0 || c->clash_later;
    clash_put(c->collect, &k);
}

/* A loop over a view parameter has no pin, and its variable is the element
 * where the caller's list has it: nothing stops the program when a call
 * whose body is not read here (a method called through an interface)
 * changes that list or the element, and nothing keeps what the variable
 * refers to. So such a loop is held to that call as a view is, when the
 * variable is used after the call `at` in the same round, is lent to it
 * or is read by a task (iron_borrow_operand_round_reads_after): a clash,
 * which the call that gives the view places (#2726). The same for a loop
 * over a list or an array in an element of a view parameter (`for s in
 * v[0].arr`, `for s in h.items` in `for h in v`): the rule for the
 * variable of a loop (borrow_operands.c), which holds any other loop to
 * such a call, cannot name what the parameter is a view of. */
static bool round_reads(Structural *c, const Hold *h, const Iron_Node *loop, const Iron_Node *at);

static bool round_held(Structural *c, const Hold *h, const Iron_Node *at) {
    if (h->kind == HOLD_FOR && h->view_run) return true;
    if (h->kind != HOLD_FOR || !h->view_loop || !at) return false;
    return round_reads(c, h, h->view_loop, at);
}

/* Is the variable of the loop `loop`, which the hold `h` is of, used after
 * the call `at` in the same round, lent to it or read by a task? */
static bool round_reads(Structural *c, const Hold *h, const Iron_Node *loop, const Iron_Node *at) {
    /* A change made in a lambda that a call of the loop runs: the call is
     * the one the round is asked about, when no lambda between names the
     * variable (it then reads the element only through what the call is
     * given, which counts as lent). */
    for (int i = 0; i < (int)arrlen(c->sites); i++) {
        if (c->sites[i].depth < h->lambda_depth) continue;
        if (!c->sites[i].call) return true;
        for (int k = i; k < (int)arrlen(c->sites); k++)
            if (iron_borrow_operand_round_named_in(c->summaries, c->decl, loop, c->sites[k].lambda))
                return true;
        at = c->sites[i].call;
        break;
    }
    return iron_borrow_operand_round_reads_after(c->summaries, c->decl, loop, at);
}

/* Is the loop over something in the variable of an outer one
 * (`for r in d.items`)? True when it cannot be told. Not for a loop over
 * a view of it, which the rule for the variable of a loop answers. */
static bool inner_loop(const Iron_ForStmt *loop) {
    const Iron_Node *e = loop->iterable;
    if (is_view(expr_type(e))) return false;
    for (int guard = 0; e && guard < 256; guard++) {
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX: e = ((const Iron_IndexExpr *)e)->object; break;
            /* (What a map lends, `d.rows.get(k)`.) */
            case IRON_NODE_METHOD_CALL: e = ((const Iron_MethodCallExpr *)e)->object; break;
            case IRON_NODE_IDENT: {
                const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
                return !sym || (sym->decl_node && sym->decl_node->kind == IRON_NODE_FOR);
            }
            default: return true;
        }
    }
    return true;
}

/* Is the place rooted at a parameter given by value? */
static bool by_value_root(const Place *p) {
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    return d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var && !p->root_is_handle;
}

/* A loop over a list written as a place (`for r in self.rows`), for a call
 * that changes it through an interface under another name (`g.rows[0].sb`,
 * with `g` the receiver): the rule for the variable of a loop
 * (borrow_operands.c) compares what has one root in this function, and only
 * a caller knows that two roots are one. So the element is held in a clash,
 * on the terms of that rule: the variable is read after the call in the same
 * round, lent to it or read by a task, and the change reaches the element.
 *
 * A loop of a callee around its call of a function this call gives it
 * (callee_loop_holds) is held in the same way against what that function
 * changes through an interface, unless that loop is done with its variable
 * when it runs the function (Hold.unread).
 *
 * True: `*element` is the hold, for the element alone (Hold.round). */
static bool round_element(Structural *c, const Hold *h, bool one_root, const Iron_Node *at,
                          Hold *element) {
    if (h->kind != HOLD_FOR || h->view_loop || h->view_run || h->is_table || h->elements_only ||
        h->round || !at || !gives_back(h->elem, 0))
        return false;
    if (h->iterator) {
        if (h->unread) return false;
    } else {
        if (one_root || !h->over) return false;
        /* (The method called here: that rule reads each implementation, and
         * leaves it to this one for the inner loop of a nest and for a loop
         * over what a parameter lends.) */
        const Iron_Node *callee = target_of(c->summaries, at);
        if (callee && iron_borrow_operand_is_signature(callee) && !inner_loop(h->over) &&
            !by_value_root(&h->place))
            return false;
        if (!round_reads(c, h, (const Iron_Node *)h->over, at)) return false;
    }
    *element = *h;
    element->round = true;
    return true;
}

/* Is the hold `h` compared with what the call (or the block) at `at`
 * changes through a method called through an interface (EffectSlot.routed)?
 * A view is, and so is a pointer to an element that a call holds: the call
 * has the address whatever it reads later, and the change is the one that
 * is an error when the code names the function (#2788). The pin stops the
 * program there, which is no reason to accept it. A loop over a list is
 * held by its pin alone (manual 6.9.7), but for those round_held() names,
 * and for its element (round_element). */
static bool routed_held(Structural *c, const Hold *h, const Iron_Node *at) {
    return h->kind == HOLD_VIEW || h->kind == HOLD_ELEMENT || round_held(c, h, at);
}

/* A change of `place` was reached while the function is listed: a clash
 * with every hold in force that has another root. */
static void note_clashes(Structural *c, const Place *place, const Effect *how, bool table,
                         Iron_Span cause, const Hold *own, int own_count) {
    if (!c->collect) return;
    Effect change;
    if (!place_effect(place, c->decl, &change)) return;
    change.replaced = how->replaced;
    change.shrinks = how->shrinks;
    change.owned = how->owned;
    change.filled = how->filled;
    change.inside = how->inside;
    change.text = how->text;
    change.builder = how->builder;
    change.reorders = how->reorders;
    change.plain = how->plain;
    change.counted = how->counted;
    change.maybe = how->maybe;
    change.is_table = table;
    change.cause = cause;
    for (int k = (int)arrlen(c->holds) - 1 + own_count; k >= 0; k--) {
        bool mine = k >= (int)arrlen(c->holds);
        if (!mine && k < c->barrier) break;
        const Hold *h = mine ? &own[k - (int)arrlen(c->holds)] : &c->holds[k];
        Hold element;
        if (c->views_only && h->kind != HOLD_VIEW &&
            (c->routed_at ? !routed_held(c, h, c->routed_at) : !round_held(c, h, NULL))) {
            if (!round_element(c, h, same_root(&h->place, place), c->routed_at, &element)) continue;
            h = &element;
        }
        if (h->turned && !how->reorders) continue;
        if (same_root(&h->place, place)) continue;
        /* One object, as far as anyone can tell: compared here. */
        if (h->kind == HOLD_VIEW && one_object(place, &h->place)) continue;
        Effect hold;
        if (!held_effect(h, c->decl, &hold)) continue;
        hold.is_table = h->is_table;
        hold.elem = h->elem;
        clash_add(c, &hold, h, h->span, h->iterator ? h->iterator : c->decl, &change);
    }
}

static const Clash *clashes_of(const Iron_Node *decl);
static bool view_hit(const Effect *e, const Place *place, bool table, const Hold *h);
static bool element_change(const Place *place, bool replaced, bool owned, const Hold *h);
static bool effect_hits(const Effect *e, const Place *place, bool table, const Hold *h);
static const Place *part_hit(const Effect *e, const Place *place, bool table, const Hold *h,
                             Place *may);
static void report_clash(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k, const Hold *hold);

/* A clash whose hold is a loop of the callee over a view parameter: is the
 * argument given for it a view of an array of fixed size or of a bounded
 * vector? The callee could not tell (view_list); the call can, unless the
 * argument is a view parameter in turn. */
static bool held_view_of_fixed(const Clash *k, const Iron_Node *call, const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    if (k->hold.root < 0 || k->hold.depth != 0) return false;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (k->hold.root >= count || count - recv != arg_count || k->hold.root < recv) return false;
    const Iron_Node *p = params[k->hold.root];
    const Iron_Node *arg = args[k->hold.root - recv];
    if (!p || p->kind != IRON_NODE_PARAM || !is_view(((const Iron_Param *)p)->resolved_type) ||
        !arg)
        return false;
    const Iron_Type *t = expr_type(arg);
    bool fixed = false;
    if (is_view(t)) return view_list(arg, &fixed) && fixed;
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size >= 0;
}

/* The argument given for the parameter a clash holds, when the hold is
 * that parameter itself. */
static const Iron_Node *clash_argument(const Clash *k, const Iron_Node *call,
                                       const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    if (k->hold.root < 0 || k->hold.depth != 0) return NULL;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (k->hold.root >= count || count - recv != arg_count || k->hold.root < recv) return NULL;
    return args[k->hold.root - recv];
}

static bool view_in_round(const Hold *h, const Iron_Node *at);
static bool report_ends(Structural *c, const Iron_Node *at, bool told, bool *met);

static void clash_hold_as(const Clash *k, Hold *h) {
    h->kind = k->kind;
    h->kept = k->hold.kept;
    h->elem = k->hold.elem;
    h->fixed = k->fixed;
    h->span = k->span;
    h->is_table = k->hold.is_table;
    h->iterator = k->holder;
    h->under = k->under;
    h->copied = k->copied;
    h->round = k->round;
    h->turned = k->turned;
}

static const Iron_Node *clash_root_argument(const Clash *k, const Iron_Node *call,
                                            const Iron_Node *callee);

/* A view is a view of the place or of something stored anywhere under it:
 * where its elements lie is not known. */
static bool view_is_part(const Hold *h) {
    return h->view_of == VIEW_OF_PART || h->view_of == VIEW_OF_PARAM_PART;
}

/* The clash `k` holds a view of a place under a parameter of the callee,
 * and the argument is, or is reached through, a view that came out of a
 * call which may have returned a view of something under what it was
 * given (`uses(rows_of(g))`, with `uses` taking `q[0].bytes()`, #2547).
 * The place under the argument has no name: the hold is on what that call
 * was given, and on everything under it. */
static bool clash_under_part(const Clash *k, const Iron_Node *call, const Iron_Node *callee,
                             Hold *h) {
    if (view_of_param(k->view_of) || k->hold.root < 0) return false;
    const Iron_Node *arg = clash_root_argument(k, call, callee);
    if (arg && arg->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        arg = ((const Iron_UnaryExpr *)arg)->operand;
    Hold given;
    if (!arg || !view_argument_hold(arg, &given) || !view_is_part(&given)) return false;
    *h = given;
    h->owns = true;
    return true;
}

/* The hold of a clash of the callee of `call`, placed in this function
 * (kind, place, what a view is of). False when the argument is not a place
 * this function can name. */
static bool clash_hold(const Clash *k, const Iron_Node *call, const Iron_Node *callee, Hold *h) {
    bool unused;
    memset(h, 0, sizeof(*h));
    if (k->kind == HOLD_VIEW && view_of_param(k->view_of)) {
        /* The callee reads a view it was given after the change: what
         * that is a view of is known here, from the argument. */
        const Iron_Node *arg = clash_argument(k, call, callee);
        if (!arg || !view_argument_hold(arg, h)) return false;
        if (k->view_of == VIEW_OF_PARAM_PART) hold_part(h);
    } else if (k->kind == HOLD_VIEW && clash_under_part(k, call, callee, h)) {
        /* (Under an argument that came out of a call: somewhere under
         * what that call was given.) */
    } else if (!(k->kind == HOLD_VIEW ? effect_lands(&k->hold, call, callee, &h->place, &unused)
                                      : effect_place(&k->hold, call, callee, &h->place, &unused))) {
        /* (A view of a list of a receiver or an argument that is behind a
         * handle without a name is held as that, #2646.) */
        return false;
    } else {
        h->view_of = k->view_of;
        h->owns = k->owns;
    }
    clash_hold_as(k, h);
    return true;
}

/* A list held under a `shared` handle that has a name: changed by what
 * changes some shared list of its element type. One behind a handle that
 * has no name is held to the object and the field instead (ROOT_BEHIND). */
static bool shared_held(const Hold *h) {
    /* (A loop over a list that is a field of an object behind a handle is
     * over no `shared` list.) */
    return h->place.root_is_rc && !h->place.behind &&
           (h->kind != HOLD_FOR || h->place.root_is_list_handle);
}

/* The changed place and the place of the hold `h` have one root here, or
 * may lie in one object (a view alone is asked, one_object). */
static bool one_root(const Place *changed, const Hold *h) {
    return same_root(changed, &h->place) || (h->kind == HOLD_VIEW && one_object(changed, &h->place));
}

/* Where the change of a clash lands here, for the hold `h`. */
static bool change_lands(const Clash *k, const Iron_Node *call, const Iron_Node *callee,
                         const Hold *h, Place *out, bool *table) {
    return h->kind == HOLD_VIEW ? effect_lands(&k->change, call, callee, out, table)
                                : effect_place(&k->change, call, callee, out, table);
}

static void report_call(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                        const Effect *e, const Hold *hold, const Place *place);
static int param_index(const Iron_Node *decl, const Iron_Node *ident);

static bool is_call_node(const Iron_Node *n);

#define VIEW_LABEL "the view is taken here and read after the call"
#define VIEW_HINT \
    "read what is needed from the view before the call, or take the view again after it"
/* A call that borrows an element through the view (Hold.lent). */
#define VIEW_LENT_LABEL \
    "the view is taken here, and the call borrows an element of it until it returns"
#define VIEW_LENT_HINT \
    "make the change before or after the call, or give the call a copy of the element"

static const char *view_label(const Hold *h) {
    if (h->turned == TURNED_ARGUMENT) return "lent here to a call that returns a view of it";
    return h->lent || h->turned ? VIEW_LENT_LABEL : VIEW_LABEL;
}
static const char *view_hint(const Hold *h) {
    if (h->turned == TURNED_ARGUMENT)
        return "make the change before the call, or give the call a copy bound to a `val`";
    return h->lent || h->turned ? VIEW_LENT_HINT : VIEW_HINT;
}

/* ── A function value of an origin the code does not show (#2376) ────────── */

/* `h.after()`, `fs[i]()`, `f()` with `f` a `var` or a global, or a callee
 * that runs one: a function value read out of storage has no body to read
 * where it runs, and what it changes is not known (the operand rule lists
 * it as IRON_OPW_UNKNOWN, through the callers). A view pins nothing, so one
 * that is read after such a function ran is held to this: the function may
 * have changed every place it can reach, which is every place but a local
 * of the function that nothing else refers to. */

static bool is_function_type(const Iron_Type *t);

static bool effect_or_lambda(const Iron_Node *f) {
    return f->kind == IRON_NODE_LAMBDA || f->kind == IRON_NODE_FUNC_DECL ||
           f->kind == IRON_NODE_METHOD_DECL;
}

/* A function by name that is called in a lambda read with its arguments
 * and given a parameter of the lambda that stands for a function: does the
 * call run a function value nothing shows? The list of the callee says
 * which of its parameters it runs (IRON_OPW_UNKNOWN with the index), as a
 * caller in a function with a name is answered: one that is given a
 * function with a name, a lambda, or a function parameter of the function
 * walked (which its callers fill) runs what is known; a parameter the
 * callee never runs is not asked. */
static bool named_runs_unknown(Structural *c, const Iron_Node *f, Iron_Node **args,
                               int arg_count) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(f);
    Iron_Node **params, *body;
    int count, recv;
    decl_params(f, &params, &count, &recv, &body);
    for (int i = 0; i < (int)arrlen(ws); i++) {
        if (ws[i].kind != IRON_OPW_UNKNOWN) continue;
        if (ws[i].index < recv || ws[i].index >= count || count - recv != arg_count) return true;
        const Iron_Node *a = args[ws[i].index - recv];
        if (!a) return true;
        if (a->kind == IRON_NODE_LAMBDA || !is_function_type(expr_type(a))) continue;
        const Iron_Node *g = function_value(a);
        if (!g) return true;
        if (g->kind == IRON_NODE_LAMBDA) continue;
        if (g->kind == IRON_NODE_FUNC_DECL) {
            if (iron_borrow_operand_function_runs_unknown(c->summaries, g)) return true;
            continue;
        }
        if (fn_param_index(c->decl, a) >= 0) continue;
        return true;
    }
    return false;
}

static bool runs_unknown(Structural *c, const Iron_Node *n) {
    /* A call of a function parameter of a lambda that is read with its
     * arguments (#2677): the parameter stands for a function whose body is
     * read, and the call runs what that function runs. */
    if (g_subst && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL)) {
        const Iron_Node *f = NULL, *receiver = NULL;
        Iron_Node **args;
        int arg_count;
        bool stands = false, known = true;
        call_args(n, &receiver, &args, &arg_count);
        if (n->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            const Iron_Node *raw = !ce->desugared && ce->callee &&
                                           ce->callee->kind == IRON_NODE_IDENT
                                       ? iron_borrow_function_value(ce->callee) : NULL;
            f = raw && raw->kind == IRON_NODE_PARAM ? function_value(ce->callee) : NULL;
            if (f && f != raw && (f->kind == IRON_NODE_FUNC_DECL || f->kind == IRON_NODE_LAMBDA))
                stands = true;
            /* (For a function parameter of the function walked the call is
             * that parameter's, which the callers fill.) */
            else if (f && f != raw && fn_param_index(c->decl, ce->callee) >= 0)
                return false;
            else
                f = NULL;
        }
        /* (Or a function by name that is given such a parameter.) */
        bool named = !f;
        if (!f) f = target_of(c->summaries, n);
        for (int i = 0; i < arg_count; i++) {
            const Iron_Node *a = args[i];
            if (!a || !is_function_type(expr_type(a)) || a->kind == IRON_NODE_LAMBDA) continue;
            const Iron_Node *g = function_value(a);
            stands = stands || g != iron_borrow_function_value(a);
            known = known && g && ((g->kind == IRON_NODE_FUNC_DECL &&
                                    !iron_borrow_operand_function_runs_unknown(c->summaries, g)) ||
                                   g->kind == IRON_NODE_LAMBDA);
        }
        if (stands && named && f && f->kind != IRON_NODE_LAMBDA && effect_or_lambda(f))
            return named_runs_unknown(c, f, args, arg_count);
        if (stands && known && f && effect_or_lambda(f))
            return f->kind != IRON_NODE_LAMBDA &&
                   iron_borrow_operand_function_runs_unknown(c->summaries, f);
    }
    ptrdiff_t at = hmgeti(c->unknown_runs, n);
    if (at >= 0) return c->unknown_runs[at].value == 1;
    bool runs = iron_borrow_operand_runs_unknown(c->summaries, c->decl, (Iron_Node *)n);
    hmput(c->unknown_runs, n, (char)(runs ? 1 : 2));
    return runs;
}

static bool in_bounded_under(const Place *place, const Place *held);

/* May a function value of an origin the code does not show change what the
 * view `h` reads? A global, and what lies behind a pointer or a handle, it
 * may: it was made somewhere that can name them. A local of this function
 * it reaches when a lambda captured it or its address was taken. Not a
 * parameter or the receiver, which the callers answer for (a clash), and
 * not a view parameter. */
static bool unknown_reaches(Structural *c, const Hold *h) {
    /* (What an unknown function does to a lent argument: borrow_operands.c.) */
    if (h->kind != HOLD_VIEW || h->turned || view_of_param(h->view_of)) return false;
    if (header_view_of_list(c->decl, h)) return false;
    const Place *p = &h->place;
    /* An array of fixed size that is in no list, no bounded vector, no
     * optional value and no interface value: no change ends a view of it
     * (view_hit). */
    Place whole = *p;
    whole.depth = 0;
    if (h->view_of == VIEW_OF_FIXED && p->stored <= 0 && p->within <= 0 &&
        !(h->owns && has_element_step(p)) && !in_bounded_under(&whole, p))
        return false;
    if (place_is_global(p)) return true;
    if (p->root_is_handle || p->root_is_rc || p->root_is_list_handle || p->through_shared)
        return true;
    if (!p->root || (p->root_name && strcmp(p->root_name, "self") == 0)) return false;
    const Iron_Node *d = p->root->decl_node;
    if (!d || d->kind == IRON_NODE_PARAM) return false;
    /* A global of a library (library_global_symbol). */
    if (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL) return true;
    return local_is_shared(c->decl, p->root);
}

/* Does `p` lie behind a `shared` handle (#2963)? Every holder of a handle
 * to the object reaches it, a callee that was given nothing among them, so
 * a change made there while a view of it is read is an error of every
 * build, as it is for a global. The handle may have no name in the function
 * (Place.behind), be a binding (Place.object), or lie on the path to what
 * the view reads (Place.through_shared). */
static bool view_behind_handle(const Place *p) {
    return p->behind || p->object || p->through_shared;
}

/* ── A view a callee reaches without being given it, on every build (#2840) ─ */

/* Is `h` a view of a global, of a part of one, or of a local of this
 * function that a closure captured? What a callee
 * changes there it reaches without being given anything, and a view pins
 * nothing, so a default build that let the call through read the storage
 * the source gave back. A change of such a place that the summary of the
 * callee states (or that a function value may make, or a `drop` or `copy`
 * block, or a lambda the call runs) is then an error of every build, the
 * decision of 2026-12-23 on #2840. Views of other locals (one whose address
 * was taken among them), of parameters and of the receiver are left to the
 * checker and to the rules of every build that read the call alone (#2436,
 * the `var` parameter rule). A view of what lies behind a `shared` handle is
 * one of the first kind (view_behind_handle, the decision of 2026-12-25 on
 * #2963). */
/* Is `h` a view of a part of the variable of a `for` loop over a list or
 * an array, or over a view of one, and is `at` in the body of that loop?
 * The generated code keeps what such a view reads for the round, or pins
 * it and stops the program at the change (#2505, #2382, #2136), in every
 * build: nothing reads freed memory there, and a program that the keep
 * makes right is not rejected by a default build. Once the loop is left
 * the view is one of the list like any other; and a loop over a view
 * holds that view itself, which is not this hold. */
static bool view_in_round(const Hold *h, const Iron_Node *at) {
    const Iron_Node *e = h->origin;
    if (!e || !at) return false;
    /* A view of the place or of something stored anywhere under it (the
     * result of a call that was given a list of the variable): where it
     * reads is not known, an element of that list among it. */
    if (view_is_part(h)) return false;
    /* The round keeps a handle in its variable, not the list behind it. */
    if (view_behind_handle(&h->place)) return false;
    PickScope scope = picks_off();
    for (int steps = 0; e && steps < PLACE_MAX * 8; steps++) {
        if (is_view(expr_type(e))) {
            /* (`called`: a call on the way may have returned a view of
             * something stored under its argument, an element of a list
             * in the variable among it: `first(r.items.view())`.) */
            bool called = false;
            const Iron_Node *src = view_origin_of(e, true, &called);
            if (called) {
                e = NULL;
                break;
            }
            if (src && src != e) {
                e = src;
                continue;
            }
            /* A `val` bound to a view (`val v = x.names.view()`, then
             * `v[0].bytes()`): the view it was bound to. */
            const Iron_Symbol *sym =
                e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global) {
                e = NULL;
                break;
            }
            e = ((const Iron_ValDecl *)d)->init;
        } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            /* An element of a list in the variable (`row[0]`,
             * `r.items[0]`, `v[0]` with `v` a view of one) is not kept by
             * the round: the list is pinned against growing and against
             * its replacement, and an element of it that the callee
             * replaces is freed. An array of fixed size lies in the
             * variable and is kept with it. */
            e = ((const Iron_IndexExpr *)e)->object;
            const Iron_Type *ot = e ? expr_type(e) : NULL;
            if (!ot || ot->kind != IRON_TYPE_ARRAY || ot->array.size < 0) {
                e = NULL;
                break;
            }
        } else {
            break;
        }
    }
    picks_on(scope);
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)e;
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_FOR) return false;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
    if (fs->is_comptime || !fs->iterable || !fs->body || !fs->var_name || fs->var_name2 ||
        !id->name || strcmp(fs->var_name, id->name) != 0)
        return false;
    const Iron_Type *t = expr_type(fs->iterable);
    if (!t || (t->kind != IRON_TYPE_ARRAY && !is_view(t))) return false;
    Iron_Span in = at->span, out = fs->body->span;
    if (in.filename != out.filename) return false;
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.line < out.end_line || (in.line == out.end_line && in.col <= out.end_col);
}

/* The type of a binding: its own, or what its declaration says (the symbol
 * of a local has none). NULL when neither does. */
static const Iron_Type *binding_type(const Iron_Symbol *sym) {
    if (!sym || sym->type || !sym->decl_node) return sym ? sym->type : NULL;
    const Iron_Node *d = sym->decl_node;
    if (d->kind == IRON_NODE_PARAM) return ((const Iron_Param *)d)->resolved_type;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        return vd->declared_type ? vd->declared_type : vd->init ? expr_type(vd->init) : NULL;
    }
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        return vd->declared_type ? vd->declared_type : vd->init ? expr_type(vd->init) : NULL;
    }
    return NULL;
}

/* A place under a `val` that is no handle and is reached through none: a
 * `val` is immutable in depth (E0203, E0234, E0235, E0267), so nothing
 * that is called replaces or frees what a view of it reads. The checker
 * still takes a function value read out of storage to change it
 * (unknown_reaches); that is no error of every build. */
static bool place_is_constant(const Place *p) {
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || p->root->is_mutable) return false;
    if (p->root_is_handle || p->root_is_rc || p->root_is_list_handle || p->through_shared ||
        p->behind || p->object || (p->written && p->written != p->root))
        return false;
    const Iron_Type *t = binding_type(p->root);
    return t && !is_handle(t) && t->kind != IRON_TYPE_NULLABLE;
}

static bool view_reached_by_code(Structural *c, const Hold *h);

static bool view_reached_unseen(Structural *c, const Hold *h) {
    if (h->kind != HOLD_VIEW || view_of_param(h->view_of)) return false;
    if (place_is_constant(&h->place)) return false;
    /* A call holds a pointer to an element reached through the view while
     * the event runs (#2821): with the list by its name the pin of that
     * call stops the program, and a view has no list to pin, whatever it
     * is a view of. */
    if (h->under) return true;
    /* The call gives one place for the name the callee has the view under
     * and for the one it makes the change under (#3001). */
    if (h->twice) return true;
    return view_reached_by_code(c, h);
}

/* A view of what code that is called reaches without being given it
 * (#2840). */
static bool view_reached_by_name(Structural *c, const Hold *h) {
    if (h->kind != HOLD_VIEW || view_of_param(h->view_of)) return false;
    const Place *p = &h->place;
    if (place_is_constant(p)) return false;
    /* In a list of a value the callee was given: the call pins that list
     * and not what is in it, wherever the value came from (#2966). */
    if (p->lent != 0) return true;
    if (place_is_global(p)) return true;
    if (!p->root || (p->root_name && strcmp(p->root_name, "self") == 0)) return false;
    /* A global of a library (library_global_symbol). */
    for (int i = 0; i < (int)arrlen(g_library_globals); i++)
        if (g_library_globals[i] == p->root) return true;
    const Iron_Node *d = p->root->decl_node;
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return false;
    return (local_shared_how(c->decl, p->root) & SHARED_CAPTURED) != 0;
}

/* The same, or of what lies behind a `shared` handle (#2963). */
static bool view_reached_by_code(Structural *c, const Hold *h) {
    if (h->kind != HOLD_VIEW || view_of_param(h->view_of)) return false;
    return view_behind_handle(&h->place) || view_reached_by_name(c, h);
}

static bool view_every_build(Structural *c, const Hold *h, const Iron_Node *at) {
    /* (No pin stands for the place the callee takes its view of.) */
    if (h->turned) return true;
    if (!view_reached_unseen(c, h)) return false;
    /* A function value of an origin the code does not show runs at `at`, and
     * what it changes is not known (report_unknown): for a view behind a
     * handle the report stays with the checker. The generated code pins what
     * the view reads while the function value runs and stops the program at
     * a change (#2963), so a function value that changes something else
     * runs. The same where the function that holds the view is itself given
     * to one that runs it, and the change may be of another object
     * (report_given_held): the holder runs a function value there. */
    if (c->unknown_event && !h->under && !view_reached_by_name(c, h)) return false;
    if (!view_in_round(h, at)) return true;
    /* A view of a part of the variable of the round `at` is in is left to
     * the keep of the round, unless another view that is no such view is
     * held as well: the event is reported once, for the hold that is met
     * first, and the other may be the one that reads what was freed
     * (`val a = r.label.bytes()` beside `val b = rows[1].label.bytes()`). */
    ptrdiff_t live = hmgeti(c->views_live, at);
    const Hold *held = live >= 0 ? c->views_live[live].value : NULL;
    for (int k = 0; k < (int)arrlen(held); k++)
        if (view_reached_unseen(c, &held[k]) && !view_in_round(&held[k], at)) return true;
    for (int k = 0; k < (int)arrlen(c->holds); k++)
        if (view_reached_unseen(c, &c->holds[k]) && !view_in_round(&c->holds[k], at)) return true;
    return false;
}

typedef void (*ViolationDoor)(Iron_BorrowFunc *, Iron_Arena *, Iron_DiagList *, int, Iron_Span,
                              const char *, const char *, Iron_Span, const char *, const char *);

/* The two doors, through the macros above: each says where the lambda the
 * report is in was run (subst_note). */
static void door_always(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags, int code,
                        Iron_Span span, const char *msg, const char *label, Iron_Span span2,
                        const char *label2, const char *hint) {
    iron_borrow_violation_always(fn, arena, diags, code, span, msg, label, span2, label2, hint);
}
static void door_labeled(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags, int code,
                         Iron_Span span, const char *msg, const char *label, Iron_Span span2,
                         const char *label2, const char *hint) {
    iron_borrow_violation_labeled(fn, arena, diags, code, span, msg, label, span2, label2, hint);
}

/* The door a report on the view `h` goes through. */
static ViolationDoor view_door(Structural *c, const Hold *h, const Iron_Node *at) {
    return view_every_build(c, h, at) ? door_always : door_labeled;
}

/* Has `at` been reported already (or is nothing reported in this walk)?
 * Notes it otherwise. A node that another hold reported first (a pointer to
 * an element reached through the view, the first walk) keeps that report,
 * which becomes an error of every build when `h` is such a view. */
static bool view_reported(Structural *c, const Iron_Node *at, const Hold *h) {
    if (c->collect) return true;
    if (hmgeti(c->reported, at) >= 0) {
        /* (The view of a clash that its function takes of the variable of a
         * loop and reads in that round is left to the keep of the round, as
         * one that is taken here is: view_in_round.) */
        if (!(h->kept && !h->origin) && view_every_build(c, h, at)) {
            iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_STRUCTURAL, at->span);
            hmput(c->reported, at, 2);
        }
        return true;
    }
    hmput(c->reported, at, view_every_build(c, h, at) ? 2 : 1);
    return false;
}

/* Is the report that was made at `at` one that nothing can add to? One of
 * the checker is made an error of every build by any other hold that is a
 * view a callee reaches (view_reported): what the event does is compared
 * with the holds that are left (#2996). */
static bool report_settled(Structural *c, const Iron_Node *at) {
    if (c->collect) return true;
    ptrdiff_t told = hmgeti(c->reported, at);
    return told >= 0 && c->reported[told].value > 1;
}

/* One hold was compared with what the event `at` does, and `told` says
 * whether that made a report (`met` remembers one). Is the event done? */
static bool report_ends(Structural *c, const Iron_Node *at, bool told, bool *met) {
    if (!told) return false;
    *met = true;
    return report_settled(c, at);
}

#define UNKNOWN_HINT \
    "read what is needed from the view before the call, or take the view again after it; a" \
    " function that is named where it is given, or a lambda written there, is read for what it" \
    " changes"

static void report_unknown_as(Structural *c, const Iron_Node *at, const Iron_Node *callee,
                              const Hold *hold, bool held_by);

/* `callee`: the function that runs the function value (NULL: the call at
 * `at` does). `held_by`: the callee holds the view itself, and `hold` is
 * what it was given a view of. */
static void report_unknown(Structural *c, const Iron_Node *at, const Iron_Node *callee,
                           const Hold *hold, bool held_by) {
    c->unknown_event = true;
    report_unknown_as(c, at, callee, hold, held_by);
    c->unknown_event = false;
}

static void report_unknown_as(Structural *c, const Iron_Node *at, const Iron_Node *callee,
                              const Hold *hold, bool held_by) {
    if (view_reported(c, at, hold) || already_e0370(c, at)) return;
    char name[160], who[200], msg[480];
    place_text(&hold->place, name, sizeof(name));
    if (callee) callee_text(callee, who, sizeof(who));
    if (held_by && callee && c->given_to) {
        char to[200];
        callee_text(c->given_to, to, sizeof(to));
        snprintf(msg, sizeof(msg),
                 "cannot give `%s` here: `%s` calls it with `%s`, and it runs a function value, "
                 "which may change `%s`, while a view of `%s` that it holds is in use",
                 who, to, hold->place.root_name ? hold->place.root_name : "?", name, name);
    } else if (held_by && callee) {
        snprintf(msg, sizeof(msg),
                 "cannot call `%s` here: it runs a function value, which may change `%s`, while a "
                 "view of `%s` that it holds is in use",
                 who, name, name);
        view_door(c, hold, at)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg,
            "what a function value read out of storage changes is not known", hold->span,
            "this view is read after the function value ran",
            "give it a view of a `copy()`, or let it read the view before it runs the function "
            "value");
        return;
    }
    const Iron_MethodDecl *block = callee && callee->kind == IRON_NODE_METHOD_DECL
                                       ? (const Iron_MethodDecl *)callee : NULL;
    if (block && (block->is_drop || block->is_copy))
        snprintf(msg, sizeof(msg),
                 "this value may be copied, replaced or ended here, which runs the `%s` block of "
                 "`%s`: it runs a function value that may change `%s`, while a view of it is in use",
                 block->is_copy ? "copy" : "drop", block->type_name ? block->type_name : "?", name);
    else if (callee && is_call_node(at))
        snprintf(msg, sizeof(msg),
                 "cannot call `%s`, which runs a function value that may change `%s`, while a view "
                 "of it is in use",
                 who, name);
    else if (is_call_node(at))
        snprintf(msg, sizeof(msg),
                 "cannot run a function value, which may change `%s`, while a view of it is in use",
                 name);
    else
        snprintf(msg, sizeof(msg),
                 "this value may be copied, replaced or ended here, which runs a `drop` or `copy` "
                 "block that runs a function value: it may change `%s`, while a view of it is in "
                 "use",
                 name);
    view_door(c, hold, at)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span,
                                  msg, "what a function value read out of storage changes is not known",
                                  hold->span, view_label(hold),
                                  hold->lent ? VIEW_LENT_HINT : UNKNOWN_HINT);
}

/* The view `h` is read after a function value of an origin the code does
 * not show ran, at `at` (by `callee`, when the node is a call of a function
 * the code names; `held_by`: as for report_unknown). In error when such a
 * function may reach what the view reads; a clash of this function when
 * its callers name that place. True when a report was made. */
static bool unknown_held(Structural *c, const Iron_Node *at, const Iron_Node *callee,
                         const Hold *h, Iron_Span span, const Iron_Node *holder, bool held_by) {
    if (h->kind != HOLD_VIEW || header_view_of_list(c->decl, h)) return false;
    if (unknown_reaches(c, h)) {
        if (c->collect) return false;
        report_unknown(c, at, callee, h, held_by);
        return true;
    }
    Clash n;
    memset(&n, 0, sizeof(n));
    if (!c->collect || c->later > 0 || !held_effect(h, c->decl, &n.hold)) return false;
    n.hold.elem = h->elem;
    n.kind = HOLD_VIEW;
    n.span = span;
    n.holder = holder;
    n.view_of = h->view_of;
    n.owns = h->owns;
    n.turned = h->turned;
    n.runs = RUNS_UNKNOWN;
    clash_put(c->collect, &n);
    return false;
}

/* A call written in a lambda that runs at a time this walk does not follow
 * (one that is kept, returned, or given to a function that keeps it), which
 * runs a function the function was given or gives one to its callee: no
 * caller of the function is asked what that function changes when the
 * lambda runs, so it is a function value of an origin the code does not
 * show there. */
static bool later_runs_given(Structural *c, const Iron_Node *call) {
    if (c->later == c->asked_later || !is_call_node(call)) return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    if (call->kind == IRON_NODE_CALL &&
        fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee) >= 0)
        return true;
    for (int i = 0; i < arg_count; i++)
        if (args[i] && fn_param_index(c->decl, args[i]) >= 0) return true;
    return false;
}

/* The node `n` under the views that are held and those in `own`: when it
 * runs a function value of an origin the code does not show, each of them
 * is asked. True when a report was made. */
/* The same for a view the call `at` gives to a function value of an
 * origin the code does not show. It may do what a function with a view
 * parameter does: take a view of something an element owns
 * (`q[0].bytes()`), run a change of the element and read that view
 * (#2547). So the view given stands for the parts of its elements too: a
 * view of an array of fixed size of Strings, which no change of the array
 * ends, is held as one that a change of an element ends. */
static bool unknown_given(Structural *c, const Iron_Node *at, const Hold *h) {
    Hold part = *h;
    hold_part(&part);
    return unknown_held(c, at, NULL, &part, part.span, c->decl, false);
}

/* Does the call `n` name a function the function walked was given: as its
 * callee, among its arguments, or in a lambda it is given or calls by the
 * name of its `val` (and the lambdas bound to a `val` that one names)? */
typedef struct {
    const Iron_Node  *decl;
    const Iron_Node **seen;   /* stb_ds: the bound lambdas whose bodies were read */
    bool              found;
} NamesGiven;

static bool names_given_visit(Iron_Visitor *v, Iron_Node *n) {
    NamesGiven *g = (NamesGiven *)v->ctx;
    if (g->found) return false;
    if (n->kind != IRON_NODE_IDENT) return true;
    if (fn_param_index(g->decl, n) >= 0) {
        g->found = true;
        return false;
    }
    const Iron_Node *l = bound_lambda(n);
    if (!l || l->kind != IRON_NODE_LAMBDA || !((const Iron_LambdaExpr *)l)->body) return true;
    for (int i = 0; i < (int)arrlen(g->seen); i++)
        if (g->seen[i] == l) return true;
    arrput(g->seen, l);
    iron_ast_walk(((const Iron_LambdaExpr *)l)->body, v);
    return true;
}

static bool call_names_given(Structural *c, const Iron_Node *n) {
    if (!is_call_node(n)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(c->decl, &params, &count, &recv, &body);
    bool any = false;
    for (int i = recv; !any && i < count; i++)
        any = params[i] && params[i]->kind == IRON_NODE_PARAM &&
              is_function_type(((const Iron_Param *)params[i])->resolved_type);
    if (!any) return false;
    NamesGiven g = { c->decl, NULL, false };
    Iron_Visitor v = { &g, names_given_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
    arrfree(g.seen);
    return g.found;
}

/* A view of a local of the function that a lambda captured, or whose
 * address was taken: no caller can name the local, so a function the
 * function was given is not asked what it changes of it (a clash has no
 * place for it), and that function may be one that runs the lambda out of
 * the place it was kept in (`keep(func() { s = name(2) })`, then `f()` with
 * `go(call0)`). For such a view a run of a function the function was given
 * is a run of a function value of an origin the code does not show (#2909). */
static bool shared_local_view(Structural *c, const Hold *h) {
    if (h->kind != HOLD_VIEW || view_of_param(h->view_of)) return false;
    const Place *p = &h->place;
    if (!p->root || p->behind || place_is_global(p)) return false;
    const Iron_Node *d = p->root->decl_node;
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return false;
    /* A view behind a handle in a local (`val k = d.shop`,
     * `k.h0(func() { q(k) })`) is one of some object of the type for the
     * callers, and they are asked (hold_effect). */
    Effect behind;
    if (hold_effect(p, c->decl, &behind)) return false;
    /* (An array of fixed size: no change ends a view of it.) */
    return unknown_reaches(c, h) && local_is_shared(c->decl, p->root);
}

/* A function this function was given runs at `n` while the view `h` of a
 * local that a closure of this function captured is in use. */
static void report_shared_local_run(Structural *c, const Iron_Node *n, const Hold *h) {
    /* (Behind a handle: the checker's, as other views of what lies behind a
     * handle that is no global are, #2840.) */
    bool behind = root_object(&h->place) || h->place.root_is_rc || h->place.root_is_handle;
    if (behind) {
        if (c->collect || hmgeti(c->reported, n) >= 0) return;
        hmput(c->reported, n, 1);
    } else if (view_reported(c, n, h)) {
        return;
    }
    if (already_e0370(c, n)) return;
    char name[160], msg[480];
    place_text(&h->place, name, sizeof(name));
    snprintf(msg, sizeof(msg),
             "cannot run a function this function was given while a view of `%s` is in "
             "use: a closure of this function captured `%s`, and the function may be one "
             "that runs it",
             name, h->place.root_name ? h->place.root_name : "?");
    ViolationDoor door = behind ? door_labeled : view_door(c, h, n);
    door(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, n->span, msg,
         "what the function runs is known only where it is given", h->span, view_label(h),
         "read what is needed from the view before the call, or take the view again after it");
}

static bool unknown_run(Structural *c, const Iron_Node *n, const Hold *own, int own_count) {
    int held = (int)arrlen(c->holds);
    bool view = false;
    for (int k = 0; !view && k < own_count; k++) view = own[k].kind == HOLD_VIEW;
    for (int k = held - 1; !view && k >= c->barrier; k--) view = c->holds[k].kind == HOLD_VIEW;
    if (!view) return false;
    bool unknown = runs_unknown(c, n) || later_runs_given(c, n);
    if (!unknown && !call_names_given(c, n)) return false;
    const Iron_Node *callee = is_call_node(n) ? target_of(c->summaries, n) : NULL;
    bool met = false;
    for (int k = held - 1 + own_count; k >= 0; k--) {
        bool mine = k >= held;
        if (!mine && k < c->barrier) break;
        const Hold *h = mine ? &own[k - held] : &c->holds[k];
        if (!unknown) {
            if (!shared_local_view(c, h) || c->collect) continue;
            report_shared_local_run(c, n, h);
            if (report_ends(c, n, true, &met)) return true;
            continue;
        }
        if (report_ends(c, n, unknown_held(c, n, callee, h, h->span, c->decl, false), &met))
            return true;
    }
    return met;
}

/* The place `path[0..depth)` under a view parameter, when the parameter is
 * the view `given`: the same steps under what that is a view of. A place
 * under a view starts at an element of it, and `stored` counts that
 * element as one of a growable list (place_of knows no more of a
 * parameter). Under a view of an array of fixed size or of a bounded
 * vector the element is stored where the array sits (#2547): it is in the
 * buffer of the list the array is stored in, if any. False when nothing
 * lies under such a view: the bytes of a String or of a builder. */
static bool place_under_given(const Hold *given, const char *const *path, int depth, int stored,
                              int within, Place *out) {
    bool sits = given->view_of == VIEW_OF_BOUNDED || given->view_of == VIEW_OF_FIXED ||
                (given->view_of == VIEW_OF_PART && given->whole);
    if (!sits && given->view_of != VIEW_OF_LIST && given->view_of != VIEW_OF_PART &&
        !view_of_param(given->view_of))
        return false;
    Place under = given->place;
    place_extend(&under, path, depth, effect_stored(stored, sits), within, 0, PART_NONE);
    *out = under;
    return true;
}

/* The hold of the clash `k` of a callee, which is on its view parameter or
 * on a place under it, when that parameter is the view `given`: the view
 * itself, or the place under the list it is a view of (a loop over the
 * view, a list in one of its elements). False when what is under the view
 * has no name here. */
static bool hold_under_view(const Clash *k, const Hold *given, Hold *h) {
    *h = *given;
    if (k->kind == HOLD_VIEW && view_of_param(k->view_of) && k->hold.depth == 0) {
        if (k->view_of == VIEW_OF_PARAM_PART) hold_part(h);
        clash_hold_as(k, h);
        return true;
    }
    if (k->kind == HOLD_FOR && k->hold.depth == 0 &&
        (given->view_of == VIEW_OF_BOUNDED || given->view_of == VIEW_OF_FIXED)) {
        /* A loop of the callee over the view it is given, which may be a
         * view of this array or bounded vector: held as the loop over the
         * array is, when a copy of an element refers to memory (start_for;
         * held_view_of_fixed for an argument that has one name). */
        if (!given->owns) return false;
        clash_hold_as(k, h);
        h->fixed = true;
        return true;
    }
    if (k->kind == HOLD_VIEW && view_is_part(given)) {
        /* Under a view of a part: somewhere under the place, as that is. */
        h->owns = true;
        /* (Where under it the callee was lent a value is not known: a list
         * it pins may be any of them but the ones around the place.) */
        if (k->hold.lent != 0) h->place.lent = k->hold.lent > 0 ? 1 : k->hold.lent;
        clash_hold_as(k, h);
        return true;
    }
    if (!place_under_given(given, k->hold.path, k->hold.depth, k->hold.stored,
                           k->hold.within, &h->place))
        return false;
    place_lent(&h->place, given->place.depth, k->hold.lent);
    h->view_of = k->view_of;
    h->owns = k->owns;
    clash_hold_as(k, h);
    return true;
}

/* The argument given for the parameter a clash holds, or holds a place
 * under. */
static const Iron_Node *clash_root_argument(const Clash *k, const Iron_Node *call,
                                            const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    if (k->hold.root < 0) return NULL;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (k->hold.root >= count || count - recv != arg_count || k->hold.root < recv) return NULL;
    return args[k->hold.root - recv];
}

/* A clash that waits for a function it gives a view to (Clash.gives): the
 * callee of `call` calls `fn`, which it was given, with the view `h` as
 * argument `k->gives - 1`. The clashes `fn` has for that parameter are
 * placed as if the view had been given to `fn` here: one that changes a
 * global is compared, or handed to the callers. (One that changes another
 * parameter of `fn` is placed through the record of the arguments
 * (value_fn_placed); one that waits for a function in turn is not placed:
 * what `fn` is given for that only the callee knows.) True when a report
 * was made. */
static bool change_under_view(const Effect *e, const Iron_Node *fn, const Hold *given,
                              const Hold *held, Place *out);

static bool clash_given(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                        const Clash *k, const Hold *h) {
    bool handed = c->collect;
    const Clash *theirs = clashes_of(fn);
    bool met = false;   /* as in call_clashes(), #2996 */
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (kf->given || kf->calls) continue;
        if (kf->runs == RUNS_UNKNOWN && kf->hold.root == k->gives - 1) {
            /* It reads the view after it ran a function value. */
            Hold under;
            if (hold_under_view(kf, h, &under) &&
                report_ends(c, call, unknown_held(c, call, fn, &under, kf->span, kf->holder, true),
                            &met))
                return true;
            continue;
        }
        if (kf->runs) continue;
        Hold held;
        Place place;
        bool table;
        if (kf->hold.root == k->gives - 1) {
            if ((kf->change.root != ROOT_GLOBAL && kf->change.root != ROOT_BEHIND) ||
                !hold_under_view(kf, h, &held) ||
                !change_lands(kf, call, fn, &held, &place, &table))
                continue;
        } else if (k->runs == 0 && kf->change.root == k->gives - 1) {
            /* The other way round, `fn` holds a place it can name by itself
             * and changes what is under the view it is given (#3185). Asked
             * here for a list stage alone: a callee with a body leaves a
             * record of what it calls `fn` with (value_fn_placed). */
            if ((kf->hold.root != ROOT_GLOBAL && kf->hold.root != ROOT_BEHIND) ||
                !clash_hold(kf, call, fn, &held) ||
                !change_under_view(&kf->change, fn, h, &held, &place))
                continue;
            table = false;
        } else {
            continue;
        }
        if (one_root(&place, &held)) {
            if (!effect_hits(&kf->change, &place, table, &held)) continue;
            if (c->collect) continue;
            report_clash(c, call, fn, kf, &held);
            if (report_ends(c, call, true, &met)) return true;
            continue;
        }
        Effect hold, change;
        if (!handed || !held_effect(&held, c->decl, &hold) ||
            !place_effect(&place, c->decl, &change))
            continue;
        hold.is_table = held.is_table;
        hold.elem = held.elem;
        change.replaced = kf->change.replaced;
        change.shrinks = kf->change.shrinks;
        change.owned = kf->change.owned;
        change.filled = kf->change.filled;
        change.inside = kf->change.inside;
        change.text = kf->change.text;
        change.builder = kf->change.builder;
        change.reorders = kf->change.reorders;
        change.plain = kf->change.plain;
        change.counted = kf->change.counted;
        change.maybe = kf->change.maybe;
        change.is_table = table;
        change.cause = kf->change.cause;
        c->clash_later = kf->later;
        clash_add(c, &hold, &held, kf->span, kf->holder, &change);
        c->clash_later = false;
    }
    return met;
}

/* The function `fn`, named where it is given, runs while the view `h` is
 * held and read afterwards: by `runner`, which was given both (Clash.runs),
 * or by a function value the view is given to or is live across (`runner`
 * NULL). What `fn` changes of a global, by itself or through an interface,
 * is compared with the view or made a clash of this function; a function
 * value of an origin the code does not show that it runs is asked as one
 * run here. `span`, `holder`: where the view is held. `with` (or NULL):
 * the arguments `runner` runs `fn` with, as this function says them
 * (Clash.run_with through the call). A change behind a parameter of `fn`
 * whose argument there has a place was compared at that place
 * (run_changes), and is not taken to be behind any handle of its type as
 * well: the parameter route is exact (#2666). True when a report was
 * made. */
typedef struct Av Av;
static bool av_effect_place(const Effect *e, int recv, const Av *av, int n, const Av *self,
                            bool for_view, Place *out, bool *is_table_out);

static bool function_changes_held(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                                  const Iron_Node *runner, const Hold *h, Iron_Span span,
                                  const Iron_Node *holder, const Av *with, int with_count) {
    bool handed = c->collect;
    if (h->kind == HOLD_VIEW && iron_borrow_operand_function_runs_unknown(c->summaries, fn) &&
        unknown_held(c, call, runner ? runner : fn, h, span, holder, runner != NULL))
        return true;
    /* What the function changes, and for the view what it changes through
     * an interface. */
    const Effect *own_effects = effects_of(fn), *routed = routed_of(fn);
    /* (And through a function it gives by name: Clash.changed, #2666.) */
    const Clash *theirs = gives_by_value(fn) ? clashes_of(fn) : NULL;
    int own_count = (int)arrlen(own_effects), routed_count = (int)arrlen(routed);
    for (int i = 0; i < own_count + routed_count + (int)arrlen(theirs); i++) {
        const Effect *src;
        if (i < own_count + routed_count) {
            src = i < own_count ? &own_effects[i] : &routed[i - own_count];
            if (h->kind != HOLD_VIEW && i >= own_count && !src->viewed) continue;
        } else {
            if (!theirs[i - own_count - routed_count].changed) continue;
            src = &theirs[i - own_count - routed_count].change;
        }
        Effect as_value;
        Place place;
        bool table;
        if (with && src->root >= 0) {
            Iron_Node **fparams, *fbody;
            int fcount, frecv;
            decl_params(fn, &fparams, &fcount, &frecv, &fbody);
            if (fcount - frecv == with_count &&
                av_effect_place(src, frecv, with, with_count, NULL, h->kind == HOLD_VIEW, &place,
                                &table))
                continue;
        }
        /* Its parameters are filled by whoever runs it: what it changes
         * behind a `shared` handle parameter is some object of that type. */
        if (!value_effect(fn, src, &as_value))
            continue;
        const Effect *e = &as_value;
        if (e->root == ROOT_SHARED) continue;
        if (e->root == ROOT_BEHIND ? h->kind != HOLD_VIEW || !effect_lands(e, call, fn, &place, &table)
                                   : !effect_place(e, call, fn, &place, &table))
            continue;
        if (one_root(&place, h)) {
            if (!effect_hits(e, &place, table, h)) continue;
            if (c->collect) continue;
            report_call(c, call, fn, e, h, &place);
            return true;
        }
        Effect hold, change;
        if (!handed || e->handle || !held_effect(h, c->decl, &hold) ||
            !place_effect(&place, c->decl, &change))
            continue;
        hold.is_table = h->is_table;
        hold.elem = h->elem;
        change.replaced = e->replaced;
        change.shrinks = e->shrinks;
        change.owned = e->owned;
        change.filled = e->filled;
        change.inside = e->inside;
        change.text = e->text;
        change.builder = e->builder;
        change.reorders = e->reorders;
        change.plain = e->plain;
        change.counted = e->counted;
        change.maybe = e->maybe;
        change.is_table = table;
        change.cause = e->cause;
        clash_add(c, &hold, h, span, holder, &change);
    }
    return false;
}

/* A clash that waits for a function (Clash.runs): the callee of `call`
 * reads the view `h` after it ran what it was given for a parameter. A
 * function given by name is compared here, by the globals it changes; this
 * function's own parameter handed on makes the clash this function's; a
 * lambda gets the hold where its body is walked (runs_holds). True when a
 * report was made. */
static Av *run_with_args(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k);
static bool run_changes(Structural *c, const Iron_Node *call, const Iron_Node *holder,
                        const Iron_Node *fn, const Av *next, int n, const Hold *h, Iron_Span span,
                        bool globals, int depth);
static const CallRec *call_rec_through(Structural *c, const Iron_Node *call,
                                       const Iron_Node *callee, const CallRec *rec);
static void runs_clash_put(Structural *c, const Hold *h, Iron_Span span, const Iron_Node *holder,
                           int runs, const CallRec *with);

static bool clash_runs(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                       const Clash *k, const Hold *h) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    int at = k->runs - 1 - recv;
    if (at < 0 || at >= arg_count || count - recv != arg_count || !args[at]) return false;
    const Iron_Node *arg = args[at];
    bool handed = c->collect && c->later == 0;
    int mine = fn_param_index(c->decl, arg);
    if (mine >= 0) {
        Effect hold;
        /* In a lambda that runs later: no caller is asked what the
         * function changes (later_runs_given). */
        if (c->later > c->asked_later)
            return h->kind == HOLD_VIEW &&
                   unknown_held(c, call, callee, h, k->span, k->holder, true);
        /* A view of a local that a closure of this function captured,
         * which the callee holds while it runs the parameter (`inner(f,
         * s.bytes())`): no caller names the local, and the function given
         * may be one that runs the closure. */
        if (!c->collect && shared_local_view(c, h)) {
            report_shared_local_run(c, call, h);
            return true;
        }
        if (!handed) return false;
        const CallRec *with = k->run_with ? call_rec_through(c, call, callee, k->run_with) : NULL;
        if (h->kind != HOLD_VIEW && !with) return false;
        if (h->kind != HOLD_VIEW ? !held_effect(h, c->decl, &hold)
                                 : !held_effect_run(h, c->decl, &hold)) {
            /* A place of this function's own, which it gives as well. */
            if (!k->gives) runs_clash_put(c, h, k->span, k->holder, mine + 1, with);
            return false;
        }
        hold.is_table = h->is_table;
        hold.elem = h->elem;
        Clash n;
        memset(&n, 0, sizeof(n));
        n.hold = hold;
        n.kind = h->kind;
        n.span = k->span;
        n.holder = k->holder;
        n.fixed = h->fixed;
        n.view_of = h->view_of;
        n.owns = h->owns;
        n.turned = h->turned;
        n.runs = mine + 1;
        n.gives = k->gives;
        n.run_with = with;
        clash_put(c->collect, &n);
        return false;
    }
    const Iron_Node *fn = function_value(arg);
    /* (A loop pins its list: only a function that is named is asked.) */
    if (h->kind != HOLD_VIEW && (!fn || fn->kind != IRON_NODE_FUNC_DECL)) return false;
    if (!fn) {
        /* A function value read out of storage: what it changes, and what
         * it does with a view it is given, is not known. */
        const Iron_Type *at_type = expr_type(arg);
        if (!at_type || at_type->kind != IRON_TYPE_FUNC) return false;
        return unknown_held(c, call, callee, h, k->span, k->holder, true);
    }
    /* A parameter of a lambda (the function's own were asked above): no
     * call names what the lambda is given. */
    if (fn->kind == IRON_NODE_PARAM)
        return unknown_held(c, call, callee, h, k->span, k->holder, true);
    if (fn->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)fn)->body) return false;
    if (k->gives) return clash_given(c, call, fn, k, h);
    Av *next = run_with_args(c, call, callee, k);
    bool reported = run_changes(c, call, k->holder ? k->holder : callee, fn, next,
                                (int)arrlen(next), h, k->span, false, 0) ||
                    (h->kind == HOLD_VIEW &&
                     function_changes_held(c, call, fn, callee, h, k->span, k->holder, next,
                                           (int)arrlen(next)));
    arrfree(next);
    return reported;
}

/* The views the argument `arg` of a call may be when it has no one name
 * (told by the flow, view_is_given): stb_ds of holds, or NULL. */
static const Hold *views_given_for(Structural *c, const Iron_Node *arg) {
    ptrdiff_t at = arg ? hmgeti(c->views_given, arg) : -1;
    return at >= 0 ? c->views_given[at].value : NULL;
}

/* The views the callee of `call` reads after it ran the function it is
 * given for params[index]: held while a lambda written for that parameter
 * runs (stb_ds, appended). The first walk places a view argument that has
 * a name, the second one that has none. */
static void runs_holds(Structural *c, const Iron_Node *call, const Iron_Node *callee, int index,
                       Hold **given) {
    const Clash *theirs = clashes_of(callee);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *k = &theirs[i];
        Hold h;
        /* (The loops of the callee: callee_loop_holds.) */
        if (k->given || k->calls || k->runs != index + 1 || k->gives || k->kind != HOLD_VIEW)
            continue;
        if (!c->view_pass) {
            if (!clash_hold(k, call, callee, &h)) continue;
            h.lambda_depth = c->lambda_depth;
            h.iterator = NULL;
            arrput(*given, h);
            continue;
        }
        const Hold *may_be = views_given_for(c, clash_root_argument(k, call, callee));
        for (int g = 0; g < (int)arrlen(may_be); g++) {
            if (!hold_under_view(k, &may_be[g], &h)) continue;
            h.lambda_depth = c->lambda_depth;
            h.iterator = NULL;
            arrput(*given, h);
        }
    }
}

/* Has `decl` a clash that waits for the function it is given for
 * params[index] (Clash.runs)? It holds a view while something runs that
 * function, whatever the list of what it runs says: a parameter bound to a
 * `val` before it is handed on (`val f2 = f`, `go(apply, f2)`) is not in
 * that list. */
static bool clash_waits_for(const Iron_Node *decl, int index) {
    if (!effect_decl(decl)) return false;
    const Clash *theirs = clashes_of(decl);
    for (int i = 0; i < (int)arrlen(theirs); i++)
        if (!theirs[i].given && !theirs[i].calls && theirs[i].runs == index + 1 &&
            theirs[i].kind == HOLD_VIEW)
            return true;
    return false;
}

/* The callee of `call` gives a view to the function it is given for
 * params[index], and here that is the lambda `lambda`: the view parameter
 * of the lambda is that view (Clash.gives). Kept for the flow, which knows
 * the parameter by its declaration (view_may_change, view_is_live). */
static void lambda_view_params(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                               int index, const Iron_Node *lambda) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    const Clash *theirs = clashes_of(callee);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *k = &theirs[i];
        Hold h;
        if (k->given || k->calls || k->runs != index + 1 || !k->gives ||
            k->gives > le->param_count ||
            !le->params[k->gives - 1] || !clash_hold(k, call, callee, &h))
            continue;
        const Iron_Node *param = le->params[k->gives - 1];
        ptrdiff_t at = hmgeti(c->lambda_views, param);
        Hold *held = at >= 0 ? c->lambda_views[at].value : NULL;
        bool known = false;
        for (int g = 0; !known && g < (int)arrlen(held); g++)
            known = held[g].view_of == h.view_of && equal_place(&held[g].place, &h.place);
        if (known) continue;
        h.iterator = NULL;
        arrput(held, h);
        hmput(c->lambda_views, param, held);
    }
}

/* The same for a holder that is not the callee: it was given the lambda by
 * a function value (`gog(hgive, b, func(v) { ... })`, #2645). False when
 * the lambda has no such parameter. */
static bool lambda_view_is(Structural *c, const Iron_Node *lambda, int gives, const Hold *h) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    if (lambda->kind != IRON_NODE_LAMBDA || gives < 1 || gives > le->param_count ||
        !le->params[gives - 1] || le->params[gives - 1]->kind != IRON_NODE_PARAM ||
        !is_view(((const Iron_Param *)le->params[gives - 1])->resolved_type))
        return false;
    const Iron_Node *param = le->params[gives - 1];
    ptrdiff_t at = hmgeti(c->lambda_views, param);
    Hold *held = at >= 0 ? c->lambda_views[at].value : NULL;
    for (int g = 0; g < (int)arrlen(held); g++)
        if (held[g].view_of == h->view_of && equal_place(&held[g].place, &h->place)) return true;
    Hold mine = *h;
    mine.iterator = NULL;
    arrput(held, mine);
    hmput(c->lambda_views, param, held);
    return true;
}

/* `call` runs the lambda `lambda` itself (one bound to a `val` and called
 * by that name, or called where it is written) and gives it views: each
 * view parameter of the lambda is the view it is given here (#2696). What
 * the body does while it reads the parameter is then compared with what
 * the argument is a view of, or is a clash of the function for its
 * callers when the argument is its own view parameter. */
static void called_lambda_view_params(Structural *c, const Iron_Node *call,
                                      const Iron_Node *lambda) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    for (int i = 0; i < ce->arg_count && i < le->param_count; i++) {
        const Iron_Node *param = le->params[i];
        Hold h;
        if (!param || !ce->args[i] || !is_view(expr_type(ce->args[i])) ||
            !view_argument_hold(ce->args[i], &h))
            continue;
        ptrdiff_t at = hmgeti(c->lambda_views, param);
        Hold *held = at >= 0 ? c->lambda_views[at].value : NULL;
        bool known = false;
        for (int g = 0; !known && g < (int)arrlen(held); g++)
            known = held[g].view_of == h.view_of && equal_place(&held[g].place, &h.place);
        if (known) continue;
        h.iterator = NULL;
        arrput(held, h);
        hmput(c->lambda_views, param, held);
    }
}

/* `call` is a list stage of the runtime that is given views beside the
 * lambda `lambda` (`reduce` with a view as its start value): each view
 * parameter of the lambda may be each of those views (#2651). */
static void stage_lambda_view_params(Structural *c, const Iron_Node *call,
                                     const Iron_Node *lambda) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    for (int a = 0; a < mc->arg_count; a++) {
        Hold h;
        if (!mc->args[a] || !is_view(expr_type(mc->args[a])) ||
            !view_argument_hold(mc->args[a], &h))
            continue;
        h.iterator = NULL;
        for (int i = 0; i < le->param_count; i++) {
            const Iron_Node *param = le->params[i];
            const Iron_Type *pt = param && param->kind == IRON_NODE_PARAM
                                      ? ((const Iron_Param *)param)->resolved_type : NULL;
            if (pt && !is_view(pt)) continue;
            if (!pt && i > 0) continue;
            ptrdiff_t at = hmgeti(c->lambda_views, param);
            Hold *held = at >= 0 ? c->lambda_views[at].value : NULL;
            bool known = false;
            for (int g = 0; !known && g < (int)arrlen(held); g++)
                known = held[g].view_of == h.view_of && equal_place(&held[g].place, &h.place);
            if (known) continue;
            arrput(held, h);
            hmput(c->lambda_views, param, held);
        }
    }
}

/* A clash of the callee that reads a view after it ran a function value
 * (RUNS_UNKNOWN), where the receiver or the argument the view is under is
 * a handle read out of a field or an element: the place has no name here
 * (effect_place), and whatever else holds the handle reaches the object,
 * a function value among it. True when a report was made. */
static bool unknown_behind_handle(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                                  const Clash *k) {
    if (c->collect || k->kind != HOLD_VIEW || view_of_param(k->view_of)) return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    const Iron_Node *arg = k->hold.root == ROOT_SELF ? receiver
                                                      : clash_root_argument(k, call, callee);
    if (arg && arg->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        arg = ((const Iron_UnaryExpr *)arg)->operand;
    Hold h;
    memset(&h, 0, sizeof(h));
    if (!arg || !is_handle(expr_type(arg)) || !place_of(arg, &h.place) || h.place.depth == 0)
        return false;
    place_extend(&h.place, k->hold.path, k->hold.depth, k->hold.stored, 0, 0, PART_NONE);
    h.place.through_shared = true;
    h.view_of = k->view_of;
    h.owns = k->owns;
    clash_hold_as(k, &h);
    return unknown_held(c, call, callee, &h, k->span, k->holder, true);
}

/* ── One place given for two names, as it is written (#3001) ─────────────── */

/* Places are compared without their subscripts (I4): `cs[0]` and `cs[1]`
 * are one place for the rule, and only the checker says so. Two arguments
 * that are written as one place are that place for certain, as one name
 * given twice is (E0328, list_ownership.c). */

/* `xs.len()` of a list, an array or a String, which runs no code: `xs`. */
static const Iron_Node *length_of(const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
    if (!t || (t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_STRING)) return NULL;
    return mc->method && strcmp(mc->method, "len") == 0 && mc->arg_count == 0 ? mc->object : NULL;
}

/* Does a call, or a lambda, stand in `e`? A binding may then change
 * between the reading of one argument and the next. */
static bool finds_call(Iron_Visitor *v, Iron_Node *n) {
    bool *found = (bool *)v->ctx;
    if ((is_call_node(n) && !length_of(n)) || n->kind == IRON_NODE_LAMBDA) *found = true;
    return !*found;
}

static bool runs_code(const Iron_Node *e) {
    bool found = false;
    Iron_Visitor v = { &found, finds_call, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return found;
}

static const Iron_Node *plain_place(const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        return ((const Iron_UnaryExpr *)e)->operand;
    return e;
}

/* One value whenever the two are read: the same literal, the same binding,
 * a field of one, the length of one, arithmetic over those. `still`: no code runs between the
 * two readings, so a binding that can be assigned has one value too. */
static bool same_value(const Iron_Node *a, const Iron_Node *b, bool still) {
    if (!a || !b || a->kind != b->kind) return false;
    switch ((int)a->kind) {
    case IRON_NODE_INT_LIT: {
        const char *x = ((const Iron_IntLit *)a)->value, *y = ((const Iron_IntLit *)b)->value;
        return x && y && strcmp(x, y) == 0;
    }
    case IRON_NODE_IDENT: {
        const Iron_Ident *x = (const Iron_Ident *)a, *y = (const Iron_Ident *)b;
        if (x->resolved_sym != y->resolved_sym || !x->name || !y->name ||
            strcmp(x->name, y->name) != 0)
            return false;
        if (!x->resolved_sym) return strcmp(x->name, "self") == 0;
        return still || !x->resolved_sym->is_mutable;
    }
    case IRON_NODE_FIELD_ACCESS: {
        const Iron_FieldAccess *x = (const Iron_FieldAccess *)a, *y = (const Iron_FieldAccess *)b;
        return still && x->field && y->field && strcmp(x->field, y->field) == 0 &&
               same_value(x->object, y->object, still);
    }
    case IRON_NODE_METHOD_CALL: {
        const Iron_Node *x = length_of(a), *y = length_of(b);
        return still && x && y && same_value(x, y, still);
    }
    case IRON_NODE_BINARY: {
        const Iron_BinaryExpr *x = (const Iron_BinaryExpr *)a, *y = (const Iron_BinaryExpr *)b;
        return x->op == y->op && same_value(x->left, y->left, still) &&
               same_value(x->right, y->right, still);
    }
    default:
        return false;
    }
}

/* The place `e` is a step of, and for an element its subscript (`xs[i]`,
 * and `xs.get(i)`, which place_of() reads as the same); NULL at the root. */
static const Iron_Node *written_step(const Iron_Node *e, const Iron_Node **index) {
    *index = NULL;
    if (!e) return NULL;
    if (e->kind == IRON_NODE_FIELD_ACCESS) return ((const Iron_FieldAccess *)e)->object;
    if (e->kind == IRON_NODE_INDEX) {
        *index = ((const Iron_IndexExpr *)e)->index;
        return ((const Iron_IndexExpr *)e)->object;
    }
    if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->method && strcmp(mc->method, "get") == 0 && mc->arg_count == 1) {
            *index = mc->args[0];
            return mc->object;
        }
    }
    return NULL;
}

static int place_steps(const Iron_Node *e) {
    const Iron_Node *index;
    int n = 0;
    while ((e = written_step(e, &index)) != NULL) n++;
    return n;
}

/* Are `a` and `b`, of as many steps, one place as they are written? */
static bool written_alike(const Iron_Node *a, const Iron_Node *b, bool still) {
    for (;;) {
        const Iron_Node *i, *j;
        const Iron_Node *p = written_step(a, &i), *q = written_step(b, &j);
        if (!p || !q) return p == q && a && b && a->kind == IRON_NODE_IDENT && same_value(a, b, still);
        if ((i != NULL) != (j != NULL)) return false;
        if (i) {
            if (!same_value(i, j, still)) return false;
        } else {
            const char *f = ((const Iron_FieldAccess *)a)->field;
            const char *g = ((const Iron_FieldAccess *)b)->field;
            if (!f || !g || strcmp(f, g) != 0) return false;
        }
        a = p;
        b = q;
    }
}

/* What the call gives for the root of an effect of its callee. */
static const Iron_Node *given_for_root(const Effect *e, const Iron_Node *call,
                                       const Iron_Node *callee) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (e->root == ROOT_SELF) return plain_place(receiver);
    if (e->root < recv || e->root >= count || count - recv != arg_count) return NULL;
    return plain_place(args[e->root - recv]);
}

/* Does `call` give one place for the name its callee has the view of the
 * clash `k` under and for the one it makes the change under? The two
 * arguments are written alike (`run(w.c, w.c)`, `run(cs[i], cs[i])`,
 * `self.c.run(self.c)`), or one lies in the other (`run(c, c.hs)`). In the
 * second case the callee names the rest of the way itself, and an element
 * it names there may be another one (`run(cs[0], cs)` with a change of
 * `l[1]`): then it is not said. An element that both names of the callee
 * step into below one argument is, as it is for one name given twice. */
static bool given_twice(const Clash *k, const Iron_Node *call, const Iron_Node *callee) {
    const Iron_Node *held = given_for_root(&k->hold, call, callee);
    const Iron_Node *changed = given_for_root(&k->change, call, callee);
    if (!held || !changed || held == changed) return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    bool still = !runs_code(receiver);
    for (int i = 0; still && i < arg_count; i++) still = !runs_code(args[i]);
    int n = place_steps(held), m = place_steps(changed);
    /* The longer of the two, and what the callee adds to the shorter. */
    const Iron_Node *in = n >= m ? held : changed;
    int below = n >= m ? k->change.depth : k->hold.depth;
    for (int over = n >= m ? n - m : m - n; over > 0; over--) {
        const Iron_Node *index;
        in = written_step(in, &index);
        /* (`over` - 1 steps of the way lie before this one.) */
        if (index && below > over - 1) return false;
    }
    return n >= m ? written_alike(in, changed, still) : written_alike(held, in, still);
}

/* One clash of the callee of `call` whose hold is `h` here. True when a
 * report was made. */
static bool clash_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k, Hold *h) {
    Place changed_place;
    bool table;
    if (k->runs == RUNS_UNKNOWN) return unknown_held(c, call, callee, h, k->span, k->holder, true);
    if (k->runs) return clash_runs(c, call, callee, k, h);
    if (!change_lands(k, call, callee, h, &changed_place, &table)) return false;
    const Iron_Node *source = clash_root_argument(k, call, callee);
    if (!source && k->hold.root == ROOT_SELF && call->kind == IRON_NODE_METHOD_CALL)
        source = ((const Iron_MethodCallExpr *)call)->object;
    lent_by_round(h, source);
    h->kept = h->kind == HOLD_VIEW &&
              (h->kept || view_in_round(h, call) || captured_copy(c->decl, source));
    if (!h->fixed && k->kind == HOLD_FOR && held_view_of_fixed(k, call, callee)) {
        /* As a loop over the array itself: held when a copy of an
         * element refers to memory (start_for). */
        if (!gives_back(k->hold.elem, 0)) return false;
        h->fixed = true;
    }
    if (one_root(&changed_place, h)) {
        /* One root: the callee's two names are told apart, or not, here. */
        if (!effect_hits(&k->change, &changed_place, table, h)) return false;
        if (c->collect) return false;
        /* (What the call keeps, a value given to a parameter that is no
         * `var` or the variable of a round, frees nothing under the view,
         * and what a call inside the callee is lent may be a copy.) */
        h->twice = h->kind == HOLD_VIEW && !h->kept && !h->copied && h->place.lent == 0 &&
                   given_twice(k, call, callee);
        report_clash(c, call, callee, k, h);
        return true;
    }
    if (!c->collect) return false;
    Effect hold, change;
    if (!held_effect(h, c->decl, &hold) ||
        !place_effect(&changed_place, c->decl, &change))
        return false;
    hold.is_table = h->is_table;
    change.replaced = k->change.replaced;
    change.shrinks = k->change.shrinks;
    change.owned = k->change.owned;
    change.filled = k->change.filled;
    change.inside = k->change.inside;
    change.text = k->change.text;
    change.builder = k->change.builder;
    change.reorders = k->change.reorders;
    change.plain = k->change.plain;
    change.counted = k->change.counted;
    change.maybe = k->change.maybe;
    change.is_table = table;
    change.cause = k->change.cause;
    hold.elem = k->hold.elem;
    c->clash_later = k->later;
    clash_add(c, &hold, h, k->span, k->holder, &change);
    c->clash_later = false;
    return false;
}

/* The clash `k` of the callee is of a function it runs, and the call gives
 * it one this function was given: what this function's callers read is all
 * that comes of it here (clash_runs), but for a view of a local of its own
 * and in code that runs later. */
static bool clash_handed_on(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                            const Clash *k) {
    if (c->view_pass || c->later != 0 || k->given || k->calls || k->changed || !k->runs ||
        k->runs == RUNS_UNKNOWN)
        return false;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    int at = k->runs - 1 - recv;
    return at >= 0 && at < arg_count && count - recv == arg_count && args[at] &&
           fn_param_index(c->decl, args[at]) >= 0;
}

/* The clashes of the callee of `call`, placed in this function. True when
 * a report was made. The second walk (view_pass) places only what the
 * first could not: a view parameter of the callee whose argument has no
 * one name, for each view the flow says it may be. */
static bool given_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k);
static bool calls_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k);
static bool value_change_met(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                             const Iron_Node *via, bool direct, const Effect *e,
                             const Place *place, bool table);
static bool runs_on_temporary(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                              const Clash *k);

static const Iron_Node *local_lambda(const Iron_Node *a);

/* The type of the list `call` is a stage of the runtime of (`xs.map(f)`,
 * `reduce`): a method `decl` of a list that list.iron declares for the type
 * checker, with an empty body. NULL for any other call. */
static const Iron_Type *stage_list(const Iron_Node *call, const Iron_Node *decl) {
    if (call->kind != IRON_NODE_METHOD_CALL || !decl || decl->kind != IRON_NODE_METHOD_DECL)
        return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    /* (A list that is written there, `[1, 2].reduce(v, f)`, has its type on
     * its own node: expr_type() is about places.) */
    const Iron_Type *rt = !mc->object ? NULL
                          : mc->object->kind == IRON_NODE_ARRAY_LIT
                              ? ((const Iron_ExprNode *)mc->object)->resolved_type
                              : reached(expr_type(mc->object));
    if (!rt || rt->kind != IRON_TYPE_ARRAY) return NULL;
    const Iron_Node *body = ((const Iron_MethodDecl *)decl)->body;
    if (body && (body->kind != IRON_NODE_BLOCK || ((const Iron_Block *)body)->stmt_count > 0))
        return NULL;
    return rt;
}

/* A stage of the runtime runs what it is given with the elements of its
 * list, each lent by value as a call lends an argument (#2966): it has no
 * body to read, so the record a function with one would leave (Clash.calls)
 * is made here. The element is the last parameter of what runs. True when a
 * report was made. */
static bool stage_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee) {
    const Iron_Type *list = stage_list(call, callee);
    if (!list || !lent_mode(list->array.elem)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    for (int i = 0; i < mc->arg_count; i++) {
        const Iron_Type *ft = mc->args[i] ? expr_type(mc->args[i]) : NULL;
        int n = 0;
        if (mc->args[i] && mc->args[i]->kind == IRON_NODE_LAMBDA)
            n = ((const Iron_LambdaExpr *)mc->args[i])->param_count;
        else if (ft && ft->kind == IRON_TYPE_FUNC)
            n = ft->func.param_count;
        if (n < 1 || n > 2) continue;
        CallArg given[2];
        memset(given, 0, sizeof(given));
        CallArg *el = &given[n - 1];
        el->kind = CARG_PLACE;
        el->type = list->array.elem;
        el->named = true;
        el->at.root = ROOT_SELF;
        el->at.path[0] = ELEMENT;
        el->at.depth = 1;
        el->at.stored = list->array.size < 0 ? 1 : 0;
        Clash k;
        memset(&k, 0, sizeof(k));
        k.kind = HOLD_VIEW;
        k.hold.root = ROOT_GLOBAL;
        k.change.root = ROOT_GLOBAL;
        k.span = call->span;
        k.runs = recv + i + 1;
        k.calls = call_rec_of(given, n);
        if (k.calls && calls_placed(c, call, callee, &k)) return true;
    }
    return false;
}

/* How many of the clashes of `callee` its callers placed on the last pass
 * over the cycle that is computed. */
static int clashes_settled(const Iron_Node *callee) {
    ptrdiff_t at = hmgeti(g_clashes, callee);
    return at >= 0 && g_clashes[at].open && !g_clashes[at].final ? g_clashes[at].settled : 0;
}

/* Does the clash `k` of the callee say, for the callers of this function,
 * what one before it said: the place it holds, or the one it changes, is
 * cut under its argument to the same first steps? With k parts of its own
 * type in a type that two parameters have, there are k * k pairs of paths
 * for each step they grow by. Each of the two is cut by itself. */
static bool clash_said_again(CutAgain *a, const Clash *k, const Iron_Node *call,
                             const Iron_Node *callee) {
    const Effect *ends[2] = { &k->hold, &k->change };
    int left[2];
    for (int i = 0; i < 2; i++) {
        const Effect *e = ends[i];
        const signed char *under = cut_under(a, e->root);
        Place place;
        bool table;
        if (under && *under == 0 && e->depth >= PLACE_KEPT &&
            effect_place(e, call, callee, &place, &table))
            cut_again_place(a, e->root, e->path, e->depth, &place);
        left[i] = cut_again_left(a, e->root, e->path, e->depth);
    }
    if (left[0] < 0 && left[1] < 0) return false;
    Clash one = *k;
    if (left[1] >= 0) cut_again_reduce(left[1], one.change.path, &one.change.depth, &one.change.stored);
    if (left[0] >= 0) cut_again_reduce(left[0], one.hold.path, &one.hold.depth, &one.hold.stored);
    return cut_again_known(a, cut_again_hash(CUT_AGAIN_HASH, (const char *)&one,
                                             (const char *)(&one + 1)));
}

static bool call_clashes(Structural *c, const Iron_Node *call, const Iron_Node *callee) {
    bool handed = c->collect;
    bool any = true;
    if (c->view_pass) {
        Iron_Node **args;
        int arg_count;
        const Iron_Node *receiver;
        any = false;
        call_args(call, &receiver, &args, &arg_count);
        for (int i = 0; !any && i < arg_count; i++)
            any = views_given_for(c, args[i]) != NULL || local_lambda(args[i]) != NULL;
        if (!any) {
            /* What the call changes through a function it gives, or lets a
             * function this one was given change (#2666): against the views
             * that are held here. */
            bool held = false;
            for (int k = 0; !held && k < c->call_own_count; k++)
                held = c->call_own[k].kind == HOLD_VIEW;
            for (int k = (int)arrlen(c->holds) - 1; !held && k >= c->barrier; k--)
                held = c->holds[k].kind == HOLD_VIEW;
            if (!held || (!call_may_clash(c->decl, call, handed) && !gives_by_value(callee)))
                return false;
        }
    } else if (!call_may_clash(c->decl, call, handed)) {
        /* (A view that a callee holds around the lambda the call is in.) */
        bool held = handed;
        for (int k = (int)arrlen(c->holds) - 1; !held && k >= c->barrier; k--)
            held = c->holds[k].kind == HOLD_VIEW;
        if (!held || !gives_by_value(callee)) return false;
    }
    const Clash *theirs = clashes_of(callee);
    int count = (int)arrlen(theirs);
    int settled = c->known ? clashes_settled(callee) : 0;
    /* A clash that was reported to the checker is not the last one that is
     * asked: `for s in v` with `v` a view of a list of the receiver is a
     * loop over that list and then a view of it, and only the second is an
     * error of every build (report_settled, #2996). */
    bool met = false;
    if (report_ends(c, call, stage_placed(c, call, callee), &met)) return true;
    /* (What the callee holds itself first, then what a function it is
     * given does: the report that names the callee is the plainer one.) */
    CutAgain again = { { 0 }, NULL, NULL, 0 };
    int on_runs = 0;
    bool runs_given = false;
    for (int i = 0; i < 2 * count; i++) {
        const Clash *k = &theirs[i % count];
        Hold h;
        if ((k->calls != NULL) != (i >= count)) continue;
        /* (One answer for each parameter that is run.) */
        bool plain = !k->given && !k->changed && !k->calls;
        if (plain && k->runs != on_runs) {
            on_runs = k->runs;
            runs_given = clash_handed_on(c, call, callee, k);
        }
        bool on = plain && k->runs && runs_given;
        int left = on && c->collect
                       ? cut_again_left(&again, k->hold.root, k->hold.path, k->hold.depth) : -1;
        if (left >= 0 && cut_again_seen(&again, left, k, sizeof(*k), k->hold.path, &k->hold.depth,
                                        &k->hold.stored))
            continue;
        if (plain && !k->runs && c->collect && !c->view_pass &&
            (i < settled ||
             (!view_of_param(k->view_of) && clash_said_again(&again, k, call, callee))))
            continue;
        if (k->changed) {
            Place place;
            bool table;
            if (effect_place(&k->change, call, callee, &place, &table) &&
                report_ends(c, call, value_change_met(c, call, NULL, NULL, true, &k->change, &place,
                                                      table), &met))
                goto done;
            continue;
        }
        if (k->calls) {
            if (report_ends(c, call, calls_placed(c, call, callee, k), &met))
                goto done;
            continue;
        }
        if (!any) continue;
        if (k->given) {
            if (!c->view_pass && report_ends(c, call, given_placed(c, call, callee, k), &met))
                goto done;
            continue;
        }
        if (!c->view_pass) {
            bool told = false;
            if (clash_hold(k, call, callee, &h)) {
                Effect named;
                if (on && c->collect && k->hold.depth >= PLACE_KEPT &&
                    held_effect_run(&h, c->decl, &named)) {
                    Place placed = h.place;
                    cut_again_place(&again, k->hold.root, k->hold.path, k->hold.depth, &placed);
                }
                told = clash_placed(c, call, callee, k, &h);
            } else if (k->runs == RUNS_UNKNOWN && unknown_behind_handle(c, call, callee, k))
                told = true;
            else if (k->runs && k->runs != RUNS_UNKNOWN && !k->gives)
                told = runs_on_temporary(c, call, callee, k);
            if (report_ends(c, call, told, &met)) goto done;
            continue;
        }
        const Hold *may_be = views_given_for(c, clash_root_argument(k, call, callee));
        for (int g = 0; g < (int)arrlen(may_be); g++)
            if (hold_under_view(k, &may_be[g], &h) &&
                report_ends(c, call, clash_placed(c, call, callee, k, &h), &met))
                goto done;
    }
done:
    hmfree(again.seen);
    return met;
}

/* ── A function given to a function value (#2570) ────────────────────────── */

/* `r(grow)` with `r` a function value: no view is live at the call and
 * none is given beside `grow`, but the function behind `r` may hold one
 * while it runs what it is given (`func apply(f) { val v = xs.view(); f();
 * v[0] }`, a clash of `apply` that waits for a function, Clash.runs). The
 * call names no function whose clashes could be placed, so:
 *
 *   - `r` is a parameter of the function around the call: that function
 *     has a clash "gives this to what it is given for `r`" (Clash.given),
 *     placed where a caller names the function (given_meets): exact;
 *   - `r` is read out of storage: what is behind it is not known, and it is
 *     taken to hold a view of every place a function can reach by itself
 *     (a global, what lies behind a handle). The call is in error when what
 *     it is given changes such a place.
 *
 * A lambda needs no such answer as the function behind the value: a
 * parameter of a lambda is a function value of an origin the code does not
 * show, so a lambda that reads a view after it ran one, or hands it to a
 * callee that does, is reported where it is written (#2376). What is left
 * behind a function value is a function with a name, which holds views of
 * globals, of what it is given (the operand rule and the views given
 * beside, at the call) and of what lies behind handles. */

typedef enum { GIVEN_NONE, GIVEN_FN, GIVEN_PARAM, GIVEN_UNKNOWN, GIVEN_CHANGE } GivenKind;

static void view_change_text(const Effect *e, const Place *place, const Hold *hold,
                             bool third_person, char *does, size_t does_size, char *of,
                             size_t of_size);
static void behind_text(const Place *p, char *buf, size_t size);

/* What a call gives to a function value, in the function that is walked. */
typedef struct {
    GivenKind        kind;
    const Iron_Node *fn;      /* GIVEN_FN: the function named */
    int              param;   /* GIVEN_PARAM: params[param] of the function walked */
    /* GIVEN_CHANGE: a change the body of a lambda makes. `named`: `change`
     * says it as an effect of the function walked. `has_place`: where it
     * lands here. `far`: behind a handle that no name here follows. */
    Effect           change;
    bool             named;
    Place            place;
    bool             table;
    bool             has_place;
    bool             far;
    bool             lambda;  /* it comes from a lambda written at the call */
    const Iron_Node *node;    /* that lambda, when it is written in the function walked */
    bool             stage;   /* it is given to a method of the runtime (RUNS_STAGE) */
    bool             beside_view; /* stage: and that method is given a view beside it */
    const Iron_Node *via;     /* the callee that gives it (NULL: the call itself) */
    bool             via_given; /* `via` is not called here: it is given, and run elsewhere */
    /* GIVEN_CHANGE: it is made behind the handle that is given beside
     * (#2645). `change` has the root ROOT_BESIDE and the path from the
     * handle, `place` is where it lands here (has_place). Only where a
     * handle is given beside (given_meets_beside). */
    bool             local;
    const Place     *beside;  /* that handle, for a message */
    /* GIVEN_PARAM, of a lambda: the lambda calls the parameter with these
     * arguments, as the function walked says them (#2697). */
    const CallRec   *with;
    /* GIVEN_CHANGE: the lambda makes it by calling this function, which a
     * caller named for the parameter the lambda calls (givens_with). */
    const Iron_Node *through;
} Given;

typedef enum { HOLDER_UNKNOWN, HOLDER_PARAM, HOLDER_FN, HOLDER_STAGE } HolderKind;

static bool is_function_type(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

/* A place a function reaches by itself: a global, or behind a handle. */
static bool place_is_far(const Place *p) {
    return place_is_global(p) || p->root_is_handle || p->root_is_rc || p->root_is_list_handle ||
           p->through_shared;
}

/* The change `how` of `place`, which lies behind the handle `beside`, as a
 * change behind a handle given beside (ROOT_BESIDE: the path from the
 * handle on). `out` may be `how`. */
static void change_behind(const Effect *how, const Place *place, const Place *beside,
                          Effect *out) {
    Effect e = *how;
    e.root = ROOT_BESIDE;
    e.global = NULL;
    e.whole = false;
    e.depth = 0;
    path_rest(place, beside->depth, e.path, &e.depth);
    e.stored = place->stored > beside->depth ? place->stored - beside->depth : 0;
    e.part = part_below(place->part, beside->depth);
    if (place->stored == STORED_FAR) e.stored = STORED_FAR;
    *out = e;
}

/* Where a change behind a handle given beside (ROOT_BESIDE) lands when the
 * handle is `beside` here. */
static void beside_behind_place(const Effect *e, const Place *beside, Place *out) {
    *out = *beside;
    place_extend(out, e->path, e->depth, e->stored, 0, 0, e->part);
}

/* A call of what the function walked was given for params[param], with the
 * arguments `rec` as that function says them. */
typedef struct ParamCall {
    int            param;
    const CallRec *rec;
} ParamCall;

static void param_call_put(ParamCall **list, int param, const CallRec *rec) {
    if (!rec) return;
    /* (A handle that is no place the function can say, one read through a
     * handle in a field, is an argument all the same: the function behind
     * the parameter changes what lies behind it, #2909.) */
    bool any = false;
    for (int i = 0; !any && i < rec->count; i++)
        any = rec->args[i].kind != CARG_NONE || is_handle(rec->args[i].type);
    if (!any) return;
    for (int i = 0; i < (int)arrlen(*list); i++)
        if ((*list)[i].param == param && (*list)[i].rec == rec) return;
    ParamCall pc = { param, rec };
    arrput(*list, pc);
}

/* A call of what the function walked was given for params[fparam] whose
 * argument is under `param`, a parameter of a lambda that stands for
 * nothing where the call was read. */
typedef struct {
    const Iron_Node *param;
    int              fparam;
    const CallRec   *rec;
} GivenWait;

/* What the listing of a closure's givens knows of the lambdas its body
 * names. A lambda whose every run is read with its places (#2677) changes
 * nothing behind its parameters where it is written, and a call it makes
 * with a parameter says nothing a caller can place: both are said by the
 * readings with the places it is run with. The listing makes those
 * readings for a lambda that is called by the name of its `val` and for one
 * that is given to a function whose records say what it calls it with. A
 * name of a lambda that it does not read so (`ref_nodes` less `handled`)
 * leaves the lambda as one that runs with handles nobody names. */
typedef struct GivenRead {
    const Iron_Node **ref_nodes;     /* stb_ds: an identifier or a lambda written in the body */
    const Iron_Node **ref_lambdas;   /* stb_ds, parallel: the lambda it is */
    NodeSet          *handled;       /* of ref_nodes: read with places, or no run at all */
    GivenWait        *waits;         /* stb_ds */
    bool              cut;           /* a reading was not made: too deep */
    int               depth;
    int               readings;
} GivenRead;

static void given_ref(Structural *c, const Iron_Node *node, const Iron_Node *lambda) {
    GivenRead *rd = c->given_read;
    if (!rd || !node || !lambda) return;
    for (int i = 0; i < (int)arrlen(rd->ref_nodes); i++)
        if (rd->ref_nodes[i] == node) return;
    arrput(rd->ref_nodes, node);
    arrput(rd->ref_lambdas, lambda);
}

static void given_ref_handled(Structural *c, const Iron_Node *node) {
    GivenRead *rd = c->given_read;
    if (rd && node) hmput(rd->handled, node, 1);
}

/* The parameter of a lambda that an argument of `call` is under and that
 * stands for nothing here; NULL when every argument is a place as the
 * function walked says it. */
static const Iron_Node *given_arg_waits(Structural *c, const Iron_Node *call) {
    Iron_Node **args, **params, *body;
    int arg_count, count, recv;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    decl_params(c->decl, &params, &count, &recv, &body);
    for (int i = 0; i < arg_count; i++) {
        Place p;
        bool fixed = false;
        const Iron_Node *a = args[i];
        if (a && a->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)a)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            a = ((const Iron_UnaryExpr *)a)->operand;
        if (!a || is_function_type(expr_type(a)) || !arg_place(a, false, &p, &fixed) || !p.root)
            continue;
        const Iron_Node *d = p.root->decl_node;
        if (!d || d->kind != IRON_NODE_PARAM) continue;
        bool mine = false, stands = false;
        for (int k = 0; !mine && k < count; k++) mine = params[k] == d;
        for (int k = (int)arrlen(g_subst) - 1; !stands && k >= 0; k--) stands = g_subst[k].param == d;
        if (!mine && !stands) return d;
    }
    return NULL;
}

typedef struct {
    Structural      *c;
    const Iron_Node *lambda;
    bool             runs_unknown;
    int             *params;    /* stb_ds: parameters of the function walked that it names */
    const Iron_Node **bound;    /* stb_ds: the bound lambdas whose bodies were read */
    ParamCall       *calls;     /* stb_ds: the calls of those parameters that give something */
    int              depth;     /* bound lambdas entered with what they are called with */
} GivenScan;

#define GIVEN_SCAN_DEPTH_MAX 8
/* The lambdas in lambdas that lambda_value_changes() reads with the places
 * they are run with, and how many readings one closure gets. */
#define GIVEN_READ_DEPTH_MAX 24
#define GIVEN_READINGS_MAX 400
static int subst_args_push(const Iron_Node *decl, const Iron_Node *lambda, const Iron_Node *call,
                           int env);

static const CallRec *value_call_rec(Structural *c, const Iron_Node *call);

static const CallRec *call_rec_of(const CallArg *args, int n);

static bool given_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenScan *s = (GivenScan *)v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        int mine = fn_param_index(s->c->decl, n);
        bool known = false;
        for (int i = 0; !known && i < (int)arrlen(s->params); i++) known = s->params[i] == mine;
        if (mine >= 0 && !known) arrput(s->params, mine);
        /* A lambda bound to a `val`, called by that name or handed on: it
         * may run here, and what its body names and runs this lambda does. */
        const Iron_Node *bound = mine >= 0 ? NULL : bound_lambda(n);
        if (bound && bound->kind == IRON_NODE_LAMBDA && bound != s->lambda) {
            given_ref(s->c, n, bound);
            bool seen = false;
            for (int i = 0; !seen && i < (int)arrlen(s->bound); i++) seen = s->bound[i] == bound;
            if (!seen && ((const Iron_LambdaExpr *)bound)->body) {
                arrput(s->bound, bound);
                iron_ast_walk(((const Iron_LambdaExpr *)bound)->body, v);
            }
        }
        return true;
    }
    /* A call of a function the function walked was given: with these
     * arguments (#2697). */
    /* A lambda written in the body, and a name that is bound to one: no run
     * of the lambda where it is bound. */
    if (n->kind == IRON_NODE_LAMBDA && n != s->lambda) given_ref(s->c, n, n);
    if (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->init)
        given_ref_handled(s->c, ((const Iron_ValDecl *)n)->init);
    if (n->kind == IRON_NODE_CALL) {
        int mine = fn_param_index(s->c->decl, ((const Iron_CallExpr *)n)->callee);
        if (mine >= 0) {
            /* With an argument under a parameter of a lambda that stands for
             * nothing here, the record waits: the readings of that lambda
             * with its places say the call (lambda_givens). */
            const Iron_Node *waits = s->c->given_read ? given_arg_waits(s->c, n) : NULL;
            const CallRec *rec = value_call_rec(s->c, n);
            if (waits && rec) {
                GivenWait w = { waits, mine, rec };
                arrput(s->c->given_read->waits, w);
            } else {
                param_call_put(&s->calls, mine, rec);
            }
        }
        /* A lambda bound to a `val`, called by that name with places: the
         * calls its body makes of those functions are made with the places
         * its parameters stand for (`val k = func(o) { q(o) }`, `k(gs)`). */
        const Iron_Node *called = mine >= 0 || ((const Iron_CallExpr *)n)->desugared
                                      ? NULL : bound_lambda(((const Iron_CallExpr *)n)->callee);
        if (called && called->kind == IRON_NODE_LAMBDA && called != s->lambda &&
            ((const Iron_LambdaExpr *)called)->body && s->depth < GIVEN_SCAN_DEPTH_MAX) {
            int had = (int)arrlen(g_subst);
            int env = lambda_env_of(((const Iron_CallExpr *)n)->callee);
            if (subst_args_push(s->c->decl, called, n, env) > 0) {
                /* (Read with its places here: this name of it, and the
                 * lambdas it is given, which its body calls by the names of
                 * its parameters.) */
                Iron_Node **cargs;
                int carg_count;
                const Iron_Node *crecv = NULL;
                call_args(n, &crecv, &cargs, &carg_count);
                given_ref_handled(s->c, ((const Iron_CallExpr *)n)->callee);
                for (int i = 0; i < carg_count; i++)
                    if (cargs[i] && local_lambda(cargs[i])) given_ref_handled(s->c, cargs[i]);
                s->depth++;
                iron_ast_walk(((const Iron_LambdaExpr *)called)->body, v);
                s->depth--;
            }
            arrsetlen(g_subst, had);
        }
    }
    /* A function the function walked was given, handed to a method of the
     * runtime (`x.all.forEach(q)`): it is run with the elements, handles
     * nobody names. Recorded as a call with arguments that are no places. */
    const Iron_Node *runtime = n->kind == IRON_NODE_METHOD_CALL
                                   ? iron_borrow_callee_of(s->c->summaries, n) : NULL;
    /* (As stage_gives() knows it: a declaration the runtime implements.) */
    if (runtime ? iron_borrow_decl_is_foreign(runtime) && !iron_borrow_operand_is_signature(runtime)
                : n->kind == IRON_NODE_METHOD_CALL && !iron_borrow_bound_callee(n) &&
                  !iron_borrow_field_call(s->c->summaries, n)) {
        Iron_Node **margs;
        int marg_count;
        const Iron_Node *mrecv = NULL;
        call_args(n, &mrecv, &margs, &marg_count);
        for (int i = 0; i < marg_count; i++) {
            int mine = margs[i] ? fn_param_index(s->c->decl, margs[i]) : -1;
            const Iron_Type *ft = mine >= 0 ? expr_type(margs[i]) : NULL;
            while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
            if (!ft || ft->kind != IRON_TYPE_FUNC || ft->func.param_count <= 0 ||
                ft->func.param_count > 8)
                continue;
            CallArg none[8];
            memset(none, 0, sizeof(none));
            for (int k = 0; k < ft->func.param_count; k++) none[k].type = ft->func.param_types[k];
            param_call_put(&s->calls, mine, call_rec_of(none, ft->func.param_count));
        }
    }
    if (!is_call_node(n) || s->runs_unknown) return true;
    if (n->kind == IRON_NODE_CALL) {
        /* A parameter of the lambda itself: whoever runs the lambda gave
         * it, and answers for what it holds meanwhile. */
        const Iron_Node *d = function_value(((const Iron_CallExpr *)n)->callee);
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)s->lambda;
        for (int i = 0; d && i < le->param_count; i++)
            if (le->params[i] == d) return true;
    }
    if (iron_borrow_operand_runs_unknown(s->c->summaries, s->c->decl, n)) s->runs_unknown = true;
    return true;
}

static void lambda_value_changes(Structural *c, const Iron_Node *lambda, const Place *beside,
                                 Effect **out, ParamCall **calls);

/* What the body of `lambda` does when it runs: the changes its callers can
 * name or a function reaches by itself, the function parameters of the
 * function walked that it names, and whether it runs a function value of
 * an origin the code does not show. Appended to `out` (stb_ds). */
/* What the body of `lambda` changes, as the Effect walk lists it for the
 * function walked: `lists[0]` what it finds, `lists[1]` what is routed
 * (stb_ds, the caller's). */
static void lambda_body_effects(Structural *c, const Iron_Node *lambda, const Place *beside,
                                Effect *lists[2]) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    EffectWalk w = { c->decl, { NULL, NULL, NULL }, 0, NULL, NULL, NULL, NULL,
                     iron_borrow_operand_any_blocks(), 0, { NULL, NULL, 0, NULL },
                     { NULL, NULL, NULL }, NULL, 0, false, NULL };
    w.bound.decl = w.decl;
    Iron_Visitor v = { &w, effect_visit, effect_leave };
    /* `beside`: the handle the lambda is given beside. What the body
     * changes behind it is listed as such (ROOT_BESIDE), a local handle
     * the lambda captured among it, which is no effect of the function. */
    const Place *beside_place = g_beside_place;
    const Iron_Node *beside_decl = g_beside_decl;
    g_beside_place = beside;
    g_beside_decl = c->decl;
    iron_ast_walk(le->body, &v);
    g_beside_place = beside_place;
    g_beside_decl = beside_decl;
    bound_free(&w.bound);
    arrfree(w.keeps);
    arrfree(w.writes);
    hmfree(w.run_now);
    hmfree(w.run_by_value);
    hmfree(w.read_in_place);
    lists[0] = effect_set_take(&w.found);
    lists[1] = effect_set_take(&w.routed);
}

static void effects_append(Effect **out, Effect *more) {
    for (int i = 0; i < (int)arrlen(more); i++) {
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(*out); k++) known = same_effect(&(*out)[k], &more[i]);
        if (!known) arrput(*out, more[i]);
    }
    arrfree(more);
}

static void lambda_givens(Structural *c, const Iron_Node *lambda, const Place *beside,
                          Given **out) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    if (!le->body) return;
    GivenRead rd;
    memset(&rd, 0, sizeof(rd));
    GivenRead *rd_was = c->given_read;
    c->given_read = &rd;
    Effect *lists[2];
    lambda_body_effects(c, lambda, beside, lists);
    /* (And what it changes through functions it gives by name, #2666; the
     * functions the function walked was given that a callee of the body
     * calls for it, with their arguments, #2697; what the lambdas it gives
     * to such functions change and call when they are run, #2909.) */
    ParamCall *through = NULL;
    lambda_value_changes(c, lambda, beside, &lists[0], &through);
    GivenScan s = { c, lambda, false, NULL, NULL, NULL, 0 };
    Iron_Visitor sv = { &s, given_scan_visit, NULL };
    iron_ast_walk(le->body, &sv);
    /* A lambda the body names where the listing did not read it with its
     * places (given to a function value, to a function that keeps it, to a
     * method of the runtime, called where it is written): its parameters
     * are handles nobody names there, and what it changes behind them is
     * some object of the type. */
    const Iron_Node **unread = NULL;
    for (int i = 0; i < (int)arrlen(rd.ref_nodes); i++) {
        if (hmgeti(rd.handled, rd.ref_nodes[i]) >= 0) continue;
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(unread); k++) known = unread[k] == rd.ref_lambdas[i];
        if (!known) arrput(unread, rd.ref_lambdas[i]);
    }
    for (int i = 0; i < (int)arrlen(unread); i++) {
        const Iron_LambdaExpr *ul = (const Iron_LambdaExpr *)unread[i];
        if (!ul->body) continue;
        int had = (int)arrlen(g_subst);
        bool any = false;
        for (int k = 0; k < ul->param_count; k++) {
            const Iron_Param *up = ul->params[k] && ul->params[k]->kind == IRON_NODE_PARAM
                                       ? (const Iron_Param *)ul->params[k] : NULL;
            if (!up || !lambda_param_seen(c->decl, ul->params[k])) continue;
            Subst none;
            memset(&none, 0, sizeof(none));
            none.param = ul->params[k];
            none.owner = unread[i];
            none.none = true;
            arrput(g_subst, none);
            any = true;
        }
        if (any) {
            Effect *more[2];
            lambda_body_effects(c, unread[i], beside, more);
            effects_append(&lists[0], more[0]);
            effects_append(&lists[1], more[1]);
        }
        arrsetlen(g_subst, had);
    }
    /* The calls that waited for a reading: said by the readings when every
     * name of the lambda in the body was read with its places, and with the
     * parameter as a handle nobody names otherwise. */
    for (int i = 0; i < (int)arrlen(rd.waits); i++) {
        const Iron_Node *owner = NULL;
        for (int k = 0; !owner && k < (int)arrlen(rd.ref_lambdas); k++) {
            const Iron_LambdaExpr *ol = (const Iron_LambdaExpr *)rd.ref_lambdas[k];
            for (int q = 0; !owner && q < ol->param_count; q++)
                if (ol->params[q] == rd.waits[i].param) owner = rd.ref_lambdas[k];
        }
        bool read = owner != NULL && lambda_param_seen(c->decl, rd.waits[i].param);
        for (int k = 0; read && k < (int)arrlen(unread); k++) read = unread[k] != owner;
        if (!read) param_call_put(&s.calls, rd.waits[i].fparam, rd.waits[i].rec);
    }
    bool cut = rd.cut;
    arrfree(unread);
    arrfree(rd.ref_nodes);
    arrfree(rd.ref_lambdas);
    arrfree(rd.waits);
    hmfree(rd.handled);
    c->given_read = rd_was;
    for (int l = 0; l < 2; l++) {
        for (int i = 0; i < (int)arrlen(lists[l]); i++) {
            Given g;
            memset(&g, 0, sizeof(g));
            g.kind = GIVEN_CHANGE;
            g.lambda = true;
            g.node = lambda;
            g.change = lists[l][i];
            g.table = g.change.is_table;
            if (g.change.root == ROOT_BESIDE) {
                /* The path the walk gave it starts at the root of the
                 * handle: as a place here, and from the handle on. */
                g.place = *beside;
                g.place.stored = g.change.stored;
                Place whole = *beside;
                whole.depth = g.change.depth;
                for (int k = 0; k < whole.depth; k++) whole.path[k] = g.change.path[k];
                path_rest(&whole, beside->depth, g.place.path, &g.place.depth);
                g.place.part = g.change.part;
                place_part_cut(&g.place);
                change_behind(&g.change, &g.place, beside, &g.change);
                g.has_place = true;
                g.local = true;
                g.beside = beside;
                arrput(*out, g);
                continue;
            }
            g.named = true;
            if (g.change.root == ROOT_SHARED || (g.change.root == ROOT_GLOBAL && !g.change.global))
                g.far = true;
            else if (g.change.root == ROOT_GLOBAL)
                g.has_place = effect_place(&g.change, NULL, NULL, &g.place, &g.table);
            else if (g.change.root == ROOT_BEHIND)
                /* Some object of the type (#2646): a view behind a handle
                 * may be of it (given_meets_hold, #2909). */
                g.has_place = effect_lands(&g.change, NULL, NULL, &g.place, &g.table);
            arrput(*out, g);
        }
        arrfree(lists[l]);
    }
    /* The lambda calls a parameter of the function walked with arguments,
     * itself or through a callee: what the function behind the parameter
     * changes under them the lambda changes, and the caller that names that
     * function knows what (givens_with, #2697). Beside the given above,
     * which says that the lambda runs the parameter. */
    for (int i = 0; i < (int)arrlen(through); i++)
        param_call_put(&s.calls, through[i].param, through[i].rec);
    arrfree(through);
    for (int i = 0; i < (int)arrlen(s.calls); i++) {
        Given g;
        memset(&g, 0, sizeof(g));
        g.kind = GIVEN_PARAM;
        g.lambda = true;
        g.node = lambda;
        g.param = s.calls[i].param;
        g.with = s.calls[i].rec;
        arrput(*out, g);
    }
    /* (After the calls with their arguments: where both reject, the report
     * of the call says what is changed, and this one what may be.) */
    for (int i = 0; i < (int)arrlen(s.params); i++) {
        Given g;
        memset(&g, 0, sizeof(g));
        g.kind = GIVEN_PARAM;
        g.lambda = true;
        g.node = lambda;
        g.param = s.params[i];
        arrput(*out, g);
    }
    arrfree(s.calls);
    arrfree(s.params);
    arrfree(s.bound);
    /* (A reading that was not made, more than the listing follows: it may
     * be one that changes anything.) */
    if (s.runs_unknown || cut) {
        Given g;
        memset(&g, 0, sizeof(g));
        g.kind = GIVEN_UNKNOWN;
        g.lambda = true;
        g.node = lambda;
        arrput(*out, g);
    }
}

/* What the argument `a` of a call gives, when it is a function: appended
 * to `out` (stb_ds). */
static void givens_beside(Structural *c, const Iron_Node *a, const Place *beside, Given **out) {
    if (!a) return;
    const Iron_Node *lambda = a->kind == IRON_NODE_LAMBDA ? a : bound_lambda(a);
    if (lambda) {
        lambda_givens(c, lambda, beside, out);
        return;
    }
    if (!is_function_type(expr_type(a))) return;
    Given g;
    memset(&g, 0, sizeof(g));
    int mine = fn_param_index(c->decl, a);
    const Iron_Node *fn = mine >= 0 ? NULL : function_value(a);
    if (mine >= 0) {
        g.kind = GIVEN_PARAM;
        g.param = mine;
    } else if (fn && fn->kind == IRON_NODE_FUNC_DECL) {
        /* (One without a body says nothing of what it changes: not
         * followed, as everywhere in B3.) */
        if (!((const Iron_FuncDecl *)fn)->body) return;
        g.kind = GIVEN_FN;
        g.fn = fn;
    } else {
        /* Read out of storage, or a parameter of a lambda. */
        g.kind = GIVEN_UNKNOWN;
    }
    arrput(*out, g);
}

static void givens_of(Structural *c, const Iron_Node *a, Given **out) {
    givens_beside(c, a, NULL, out);
}

static void given_text(const Given *g, char *buf, size_t size) {
    if (g->kind == GIVEN_FN) {
        char who[200];
        callee_text(g->fn, who, sizeof(who));
        snprintf(buf, size, "`%s`", who);
    } else if (g->lambda && g->through) {
        char who[200];
        callee_text(g->through, who, sizeof(who));
        snprintf(buf, size, "a closure that calls `%s`", who);
    } else if (g->lambda) {
        snprintf(buf, size, "this closure");
    } else {
        snprintf(buf, size, "a function value");
    }
}

#define GIVEN_HINT \
    "call the function by its name where one will do, or give it a function that leaves this " \
    "alone: a function that is named where it is called is read for the views it holds"

#define GIVEN_RUNS_HINT \
    "call the function by its name with the function it is to run, where both are named: a " \
    "function that is called by name is read with what it is given"

/* What is given changes `place` (`e` says how; NULL: it runs a function
 * value, and what that changes is not known), and the function value it is
 * given to is one read out of storage. */
static void report_given_unknown(Structural *c, const Iron_Node *call, const Given *g,
                                 const Effect *e, const Place *place) {
    if (c->collect || hmgeti(c->reported, call) >= 0) return;
    hmput(c->reported, call, 1);
    char what[240], msg[640], lead[280], name[160];
    given_text(g, what, sizeof(what));
    if (g->via) {
        char who[200];
        callee_text(g->via, who, sizeof(who));
        snprintf(lead, sizeof(lead), "cannot %s `%s` here: it gives %s",
                 g->via_given ? "give" : "call", who, what);
    } else {
        snprintf(lead, sizeof(lead), "cannot give %s", what);
    }
    Iron_Span cause = e ? e->cause : (Iron_Span){0};
    if (!e && g->stage) {
        snprintf(msg, sizeof(msg),
                 "%s to a method that runs it for the elements of a list of functions: neither "
                 "is known here, and the one may hold a view of what the other changes",
                 lead);
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg,
                                      "the functions in the list are not known here", cause, "",
                                      GIVEN_RUNS_HINT);
        return;
    }
    if (!e) {
        if (g->kind == GIVEN_UNKNOWN && !g->lambda)
            snprintf(msg, sizeof(msg),
                     "%s to a function value read out of storage: what the one changes is not "
                     "known, and the function behind the other may hold a view while it runs it",
                     lead);
        else
            snprintf(msg, sizeof(msg),
                     "%s, which runs a function value, to a function value read out of storage: "
                     "what it changes is not known, and the function behind the value may hold a "
                     "view while it runs it",
                     lead);
    } else if (!place) {
        snprintf(msg, sizeof(msg),
                 "%s, which may add to or remove from a shared list, to a function value read "
                 "out of storage: the function behind the value may hold a view of that list "
                 "while it runs it",
                 lead);
    } else {
        place_text(place, name, sizeof(name));
        const char *verb = e->reorders ? "reorders" : e->builder ? "changes" : e->replaced ? "replaces"
                         : e->inside ? "changes" : e->counted ? "removes from" : "adds to or removes from";
        if (g->beside) {
            char handle[160];
            place_text(g->beside, handle, sizeof(handle));
            snprintf(msg, sizeof(msg),
                     "%s, which %s `%s`, to a function value read out of storage that is given "
                     "`%s` as well: the function behind the value may hold a view of `%s` while "
                     "it runs it",
                     lead, verb, name, handle, name);
        } else if (place->behind) {
            /* Behind a handle that has no name: `items` of a `shared Shop`. */
            char what_of[200];
            behind_text(place, what_of, sizeof(what_of));
            snprintf(msg, sizeof(msg),
                     "%s, which %s %s, to a function value read out of storage: the function "
                     "behind the value may hold a view of it while it runs it",
                     lead, verb, what_of);
        } else {
            snprintf(msg, sizeof(msg),
                     "%s, which %s `%s`, to a function value read out of storage: the function "
                     "behind the value may hold a view of `%s` while it runs it",
                     lead, verb, name, name);
        }
    }
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg,
                                  "what the function behind a function value holds is not known",
                                  cause, "the change is made here", GIVEN_HINT);
}

/* The function `holder`, named here, holds the view `h` while it runs what
 * it is given, and through `via` (or at this call) that is `g`. */
static void report_given_held(Structural *c, const Iron_Node *call, const Iron_Node *holder,
                              const Given *g, const Effect *e, const Place *place,
                              const Hold *h) {
    if (view_reported(c, call, h)) return;
    char what[240], msg[640], who[200], name[160], does[240], of[200], by[240];
    given_text(g, what, sizeof(what));
    callee_text(holder, who, sizeof(who));
    place_text(&h->place, name, sizeof(name));
    if (g->via) {
        char via[200];
        callee_text(g->via, via, sizeof(via));
        snprintf(by, sizeof(by), "`%s` gives it %s", via, what);
    } else {
        snprintf(by, sizeof(by), "it is given %s", what);
    }
    if (e) {
        view_change_text(e, place, h, true, does, sizeof(does), of, sizeof(of));
        snprintf(msg, sizeof(msg),
                 "cannot give `%s` here: %s, which %s, while `%s` holds a view of %s", who, by,
                 does, who, of);
    } else {
        snprintf(msg, sizeof(msg),
                 "cannot give `%s` here: %s, which runs a function value that may change `%s`, "
                 "while `%s` holds a view of it",
                 who, by, name, who);
    }
    char label[320];
    snprintf(label, sizeof(label), "`%s` reads this view after it ran what it was given", who);
    c->unknown_event = !e || !place || place->behind || h->place.behind ||
                       !same_root(place, &h->place);
    ViolationDoor door = view_door(c, h, call);
    c->unknown_event = false;
    door(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg,
                                  "the function given here runs a function it is handed",
                                  h->span, label,
                                  "give it a function that reads what it needs from the view "
                                  "before it runs the function it is handed, or hand it a "
                                  "function that leaves this alone");
}

/* The function `g->fn`, given to a function value read out of storage,
 * is one that the function behind the value may run with any function for
 * its own function parameters: `k` is its clash that waits for one (`hold`:
 * the view it holds meanwhile, NULL when it gives something on to it). */
static void report_given_runs(Structural *c, const Iron_Node *call, const Given *g,
                              const Clash *k, const Hold *hold) {
    if (c->collect || hmgeti(c->reported, call) >= 0) return;
    hmput(c->reported, call, 1);
    char what[240], msg[720], lead[280], name[160];
    given_text(g, what, sizeof(what));
    if (g->via) {
        char who[200];
        callee_text(g->via, who, sizeof(who));
        snprintf(lead, sizeof(lead), "cannot %s `%s` here: it gives %s",
                 g->via_given ? "give" : "call", who, what);
    } else {
        snprintf(lead, sizeof(lead), "cannot give %s", what);
    }
    const char *to = g->stage ? "to a method that runs it for the elements of a list of functions"
                              : "to a function value read out of storage";
    const char *who = g->stage ? "an element" : "the function behind the value";
    const char *label = g->stage ? "the functions in the list are not known here"
                                 : "what the function behind a function value gives it is not known";
    if (hold) {
        if (hold->place.root_name) {
            place_text(&hold->place, name, sizeof(name));
            snprintf(msg, sizeof(msg),
                     "%s %s: it holds a view of `%s` while it runs a function it is given, and "
                     "%s may be one that changes `%s`",
                     lead, to, name,
                     g->stage ? who : "what the function behind the value gives it", name);
        } else {
            /* The view is one the method gives it (the start value of
             * `reduce`). */
            snprintf(msg, sizeof(msg),
                     "%s %s: it reads a view it is given after it ran a function it is given, "
                     "and %s may be one that changes what the view is of",
                     lead, to, who);
        }
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg, label, hold->span,
                                      "this view is read after it ran what it was given",
                                      GIVEN_RUNS_HINT);
        return;
    }
    snprintf(msg, sizeof(msg),
             "%s %s: it hands a function on to a function it is given, and %s may be one that "
             "holds a view of what that changes",
             lead, to, g->stage ? who : "what the function behind the value gives it");
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg, label, k->span,
                                  "the function is handed on here", GIVEN_RUNS_HINT);
}

static bool given_meets(Structural *c, const Iron_Node *call, HolderKind kind, int param,
                        const Iron_Node *fn, const Given *g, int at, Iron_Span span,
                        const Iron_Node *holder, int depth);

/* `g->fn` is given to a function value read out of storage. The function
 * behind that value runs it when it likes, with what it likes for the
 * parameters: so every clash of `g->fn` that waits for a function it is
 * given meets a function nobody names here. `go` behind `k.h` in
 * `k.h(apply)`, with `func go(r) { r(grow) }`, is the function that gives
 * `apply` the one that changes what it holds a view of. True when a report
 * was made. */
static bool given_run_by_unknown(Structural *c, const Iron_Node *call, const Given *g,
                                 int depth) {
    if (!effect_decl(g->fn)) return false;
    const Clash *theirs = clashes_of(g->fn);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        /* (A record of what a closure calls, #2697: the clash without the
         * record stands for it where no caller names the function.) */
        if (kf->calls || kf->given_with) continue;
        if (kf->given && kf->beside) {
            /* It gives a handle and something to a function value: to one
             * it was given, that may be a function that holds a view of
             * what lies behind the handle (`func giver(h) { val x = shared
             * Book(); h(x, func() { x.more() }) }`, #2645). To one read
             * out of storage, the handle is one its callers name, and no
             * caller is named here. */
            if (c->collect) return false;
            report_given_runs(c, call, g, kf, NULL);
            return true;
        }
        if (kf->given) {
            /* It gives something to a function value. To one read out of
             * storage: what is left as a clash is what its callers name (a
             * parameter, a change under one), and no caller is named here.
             * To one it was given, which is not known here either: that
             * may hold a view of anything a function reaches. */
            if (kf->runs != RUNS_UNKNOWN && kf->given == GIVEN_FN && depth <= 6) {
                Given next;
                memset(&next, 0, sizeof(next));
                next.kind = GIVEN_FN;
                next.fn = kf->given_fn;
                next.via = g->via ? g->via : g->fn;
                next.via_given = g->via ? g->via_given : true;
                /* (What it is given is an element or is behind the value:
                 * a function value read out of storage either way.) */
                if (given_meets(c, call, HOLDER_UNKNOWN, -1, NULL, &next, kf->given_at, kf->span,
                                kf->holder, depth + 1))
                    return true;
                continue;
            }
            if (c->collect) return false;
            report_given_runs(c, call, g, kf, NULL);
            return true;
        }
        if (kf->kind != HOLD_VIEW || !kf->runs || kf->runs == RUNS_UNKNOWN) continue;
        /* It holds a view while it runs a function it was given (or gives
         * it the view). A view of what it is given itself is one the call
         * of the function value that gives it answers for, as for a named
         * callee (given_meets). */
        if (kf->hold.root != ROOT_GLOBAL || kf->view_of == VIEW_OF_PARAM) {
            /* A method of the runtime gives it the view too: the start
             * value of `reduce`, which no call of a function value
             * compared (`gs.reduce(xs.view(), step)`). */
            if (g->stage && g->beside_view && kf->view_of == VIEW_OF_PARAM) {
                Hold h;
                if (c->collect) return false;
                memset(&h, 0, sizeof(h));
                h.span = kf->span;
                report_given_runs(c, call, g, kf, &h);
                return true;
            }
            /* A view of what lies behind a handle it is given (`func
             * holdh(b: shared Book, f) { b.flush(f) }`): the function
             * behind the value gives it the handle and the function, and
             * that may be one that changes what is behind the handle
             * (`func mk(h) { val b = shared Book(); h(b, func() {
             * b.more() }) }` behind `k.h` in `k.h(holdh)`, #2645). */
            Iron_Node **params, *body;
            int count, recv;
            decl_params(g->fn, &params, &count, &recv, &body);
            if (kf->view_of == VIEW_OF_PARAM || kf->hold.root < recv || kf->hold.root >= count ||
                !params[kf->hold.root] || params[kf->hold.root]->kind != IRON_NODE_PARAM)
                continue;
            Hold h;
            memset(&h, 0, sizeof(h));
            const char *pname = ((const Iron_Param *)params[kf->hold.root])->name;
            h.place.root_name = pname ? pname : "?";
            h.place.root_is_handle = true;
            for (int d = 0; d < kf->hold.depth; d++) h.place.path[h.place.depth++] = kf->hold.path[d];
            h.view_of = kf->view_of;
            h.owns = kf->owns;
            clash_hold_as(kf, &h);
            if (c->collect) return false;
            report_given_runs(c, call, g, kf, &h);
            return true;
        }
        Hold h;
        bool unused;
        memset(&h, 0, sizeof(h));
        if (!effect_place(&kf->hold, NULL, NULL, &h.place, &unused)) continue;
        h.view_of = kf->view_of;
        h.owns = kf->owns;
        clash_hold_as(kf, &h);
        if (!unknown_reaches(c, &h)) continue;
        if (c->collect) return false;
        report_given_runs(c, call, g, kf, &h);
        return true;
    }
    return false;
}

static void given_clash_put(Structural *c, int runs, int at, const Given *g, Iron_Span span,
                            const Iron_Node *holder) {
    if (!c->collect) return;
    Clash n;
    memset(&n, 0, sizeof(n));
    n.kind = HOLD_VIEW;
    n.hold.root = ROOT_GLOBAL;   /* no hold: the function it is given to has it */
    n.change.root = ROOT_GLOBAL; /* and no change, but that of a lambda (below) */
    n.span = span;
    n.holder = holder;
    n.runs = runs;
    n.given = (int)g->kind;
    n.given_at = at;
    if (g->kind == GIVEN_FN) n.given_fn = g->fn;
    if (g->kind == GIVEN_PARAM) {
        n.given_param = g->param + 1;
        n.given_with = g->with;
    }
    if (g->kind == GIVEN_CHANGE) {
        /* One that no caller can name is one a function value makes. */
        if (!g->named) {
            if (!g->far) return;
            n.given = (int)GIVEN_UNKNOWN;
        } else {
            n.change = g->change;
        }
    }
    n.given_lambda = g->lambda;
    /* (RUNS_STAGE: `gives` says the method is given a view beside it.) */
    if (runs == RUNS_STAGE && g->beside_view) n.gives = 1;
    clash_put(c->collect, &n);
}

static bool given_meets_beside(Structural *c, const Iron_Node *call, HolderKind kind, int param,
                               const Iron_Node *fn, const Given *g, int at, int beside_at,
                               const Place *beside, bool made, Iron_Span span,
                               const Iron_Node *holder, int depth);

/* The clash `kf` of `fn`, which is behind a function value, gives a handle
 * and something else to a function value (Clash.beside). `g` is what `fn`
 * was given at `at`, and `beside` the handle it was given at `beside_at`
 * (NULL: none). True when a report was made. */
static bool giver_meets(Structural *c, const Iron_Node *call, const Iron_Node *fn, int recv,
                        const Clash *kf, const Given *g, int at, int beside_at,
                        const Place *beside, bool made, int depth) {
    if (!kf->beside || kf->runs == RUNS_STAGE) return false;
    /* The handle `fn` gives beside: the one it was given at
     * `beside_at`, a global, a local of its own, or something else
     * it was given, which is not known here and is one place with
     * nothing but itself. */
    Place theirs_beside;
    bool theirs_made = false, unused;
    bool ours = beside && kf->beside_named && kf->hold.depth == 0 && kf->hold.root >= recv &&
                kf->hold.root - recv + 1 == beside_at;
    if (ours) {
        theirs_beside = *beside;
        theirs_made = made;
    } else if (kf->beside_named && kf->hold.root == ROOT_GLOBAL) {
        if (!effect_place(&kf->hold, NULL, NULL, &theirs_beside, &unused)) return false;
    } else {
        memset(&theirs_beside, 0, sizeof(theirs_beside));
        theirs_beside.root_name = kf->beside_name ? kf->beside_name : "?";
        theirs_beside.root_is_handle = true;
        theirs_made = true;
    }
    if (kf->runs == RUNS_UNKNOWN || kf->runs - recv != at) {
        /* It hands what it was given at `at` on, beside the handle
         * it was given, to a function value read out of storage, or
         * to one it was given, which is not known here either. */
        if (!ours || kf->given != GIVEN_PARAM || kf->given_param - recv != at) return false;
        Given on = *g;
        on.via = fn;
        on.via_given = true;
        if (given_meets_beside(c, call, HOLDER_UNKNOWN, -1, NULL, &on, kf->given_at,
                               kf->beside, beside, made, kf->span, kf->holder, depth + 1))
            return true;
        return false;
    }
    /* It gives something to what it was given at `at`, which is
     * `g`: the function behind the value there. A lambda answers
     * for itself. */
    if (g->lambda || g->kind == GIVEN_CHANGE || g->kind == GIVEN_NONE) return false;
    Given next;
    memset(&next, 0, sizeof(next));
    next.kind = (GivenKind)kf->given;
    next.lambda = kf->given_lambda;
    next.via = fn;
    next.via_given = true;
    next.beside = &theirs_beside;
    if (kf->given == GIVEN_FN) {
        next.fn = kf->given_fn;
    } else if (kf->given == GIVEN_PARAM) {
        /* What the function value gave it is not known here. */
        next.kind = GIVEN_UNKNOWN;
    } else if (kf->given == GIVEN_CHANGE) {
        next.change = kf->change;
        next.table = kf->change.is_table;
        if (kf->change.root == ROOT_BESIDE) {
            beside_behind_place(&kf->change, &theirs_beside, &next.place);
        } else if (kf->change.root == ROOT_GLOBAL && kf->change.global && !ours) {
            /* A global is behind the handle when the handle is it. */
            if (!effect_place(&kf->change, NULL, NULL, &next.place, &next.table) ||
                !may_be_under(&next.place, &theirs_beside))
                return false;
            change_behind(&kf->change, &next.place, &theirs_beside, &next.change);
        } else {
            /* Under something else it was given, or a global when
             * the handle is one it was given: whether that is
             * behind the handle only the call of the function value
             * knows, and it is taken to be. */
            if (kf->change.root == ROOT_SHARED || kf->change.handle) return false;
            next.change.root = ROOT_BESIDE;
            next.change.global = NULL;
            beside_behind_place(&next.change, &theirs_beside, &next.place);
        }
        next.has_place = true;
        next.local = true;
    }
    HolderKind hk = g->kind == GIVEN_FN ? HOLDER_FN
                  : g->kind == GIVEN_PARAM ? HOLDER_PARAM : HOLDER_UNKNOWN;
    return given_meets_beside(c, call, hk, g->param, g->fn, &next, kf->given_at, kf->beside,
                              &theirs_beside, theirs_made, kf->span, kf->holder, depth + 1);
}

/* What `fn` changes through a function it gives by name (Clash.changed,
 * #2666), as effects of `fn`: stb_ds, the caller's. */
static Effect *changed_effects_of(const Iron_Node *fn) {
    Effect *out = NULL;
    if (!gives_by_value(fn)) return NULL;
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; i < (int)arrlen(theirs); i++)
        if (theirs[i].changed) arrput(out, theirs[i].change);
    return out;
}

/* The function `fn`, which is behind the function value, holds the view
 * `h` (its clash `kf`) while it runs what it is given, and that is `g`.
 * True when a report was made. */
static bool given_meets_hold(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                             const Clash *kf, const Given *g, const Hold *h) {
    /* The holder gives its view to what it is given (Clash.gives), and
     * that is a lambda written in this function: the view parameter of the
     * lambda is that view, and the second walk compares what the body does
     * while it reads it, as for a call that names the holder
     * (lambda_view_params): a change after the last read is none, and a
     * function parameter the lambda runs before it reads the view is a
     * clash of this function. */
    if (kf->gives && g->node && lambda_view_is(c, g->node, kf->gives, h)) return false;
    switch (g->kind) {
        case GIVEN_FN: {
            if (kf->gives) {
                if (clash_given(c, call, g->fn, kf, h)) return true;
                break;
            }
            if (iron_borrow_operand_function_runs_unknown(c->summaries, g->fn) &&
                unknown_reaches(c, h)) {
                if (c->collect) break;
                report_given_held(c, call, fn, g, NULL, NULL, h);
                return true;
            }
            Effect *through = changed_effects_of(g->fn);
            bool told = false;
            /* (The changes with a name first, in every list: the report
             * that names the place is the plainer one.) */
            for (int list = 0; !told && list < 6; list++) {
                const Effect *es = list % 3 == 0 ? effects_of(g->fn)
                                 : list % 3 == 1 ? routed_of(g->fn) : through;
                for (int e = 0; e < (int)arrlen(es); e++) {
                    Place place;
                    bool table;
                    if ((es[e].root == ROOT_BEHIND) != (list >= 3)) continue;
                    if (es[e].root == ROOT_BEHIND && h->kind == HOLD_VIEW) {
                        /* Behind a handle that has no name in the function
                         * (read out of a field of what it is given, the
                         * result of a call): some object of the type, which
                         * the view may be of (function_changes_held, #2909).
                         * What it changes under a parameter the record of
                         * the call places (givens_with). */
                        const Effect some = es[e];
                        if (!effect_lands(&some, NULL, NULL, &place, &table) ||
                            !one_root(&place, h) || !effect_hits(&some, &place, table, h))
                            continue;
                        if (c->collect) break;
                        report_given_held(c, call, fn, g, &es[e], &place, h);
                        told = true;
                        break;
                    }
                    if (es[e].root != ROOT_GLOBAL ||
                        !effect_place(&es[e], NULL, NULL, &place, &table))
                        continue;
                    /* (A view behind a handle without a name may be of the
                     * global, one_root.) */
                    if (!one_root(&place, h)) {
                        /* The view is under a handle the callers of this
                         * function give (#2645): they may give the global
                         * the function changes. */
                        Effect hold, change;
                        if (!c->collect || c->later > 0 || es[e].handle ||
                            !held_effect(h, c->decl, &hold) ||
                            !place_effect(&place, c->decl, &change))
                            continue;
                        hold.is_table = h->is_table;
                        hold.elem = h->elem;
                        change.replaced = es[e].replaced;
                        change.shrinks = es[e].shrinks;
                        change.owned = es[e].owned;
                        change.filled = es[e].filled;
                        change.inside = es[e].inside;
                        change.text = es[e].text;
                        change.builder = es[e].builder;
                        change.reorders = es[e].reorders;
                        change.plain = es[e].plain;
                        change.counted = es[e].counted;
                        change.maybe = es[e].maybe;
                        change.is_table = table;
                        change.cause = es[e].cause;
                        clash_add(c, &hold, h, kf->span, kf->holder, &change);
                        continue;
                    }
                    if (!effect_hits(&es[e], &place, table, h)) continue;
                    if (c->collect) break;
                    report_given_held(c, call, fn, g, &es[e], &place, h);
                    told = true;
                    break;
                }
            }
            arrfree(through);
            if (told) return true;
            break;
        }
        case GIVEN_UNKNOWN:
            if (!unknown_reaches(c, h) || c->collect) break;
            report_given_held(c, call, fn, g, NULL, NULL, h);
            return true;
        case GIVEN_PARAM: {
            /* The caller that names it knows what it changes. */
            Clash n;
            memset(&n, 0, sizeof(n));
            if (!held_effect(h, c->decl, &n.hold)) {
                /* A view of a local that a closure of this function
                 * captured, which the function called holds while it runs
                 * the parameter (`inner(f, s.bytes())`): no caller names
                 * the local, and the function given may run the closure. */
                if (!c->collect && shared_local_view(c, h)) {
                    report_shared_local_run(c, call, h);
                    return true;
                }
                /* A place no caller names, in a lambda that runs later (the
                 * handle is its parameter): no caller is asked what the
                 * function changes, as for a call by name (clash_runs). */
                if (c->later <= c->asked_later || !unknown_reaches(c, h) || c->collect) break;
                report_given_held(c, call, fn, g, NULL, NULL, h);
                return true;
            }
            if (!c->collect) break;
            n.hold.is_table = h->is_table;
            n.hold.elem = h->elem;
            n.kind = h->kind;
            n.span = kf->span;
            n.holder = kf->holder;
            n.fixed = h->fixed;
            n.view_of = h->view_of;
            n.owns = h->owns;
            n.turned = h->turned;
            n.runs = g->param + 1;
            n.gives = kf->gives;
            /* The lambda that is given calls the parameter with these. */
            if (!kf->gives) n.run_with = g->with;
            clash_put(c->collect, &n);
            break;
        }
        case GIVEN_CHANGE: {
            /* One root, or two handles that may be to one object: a change
             * behind a handle that has no name where the holder is named
             * (read out of a field, the result of a call, the parameter of
             * a function that is given) is of some object of the type, and
             * the view is held to it as at a call by name (one_root, #2909). */
            if (g->has_place && one_root(&g->place, h)) {
                if (!effect_hits(&g->change, &g->place, g->table, h) || c->collect) break;
                report_given_held(c, call, fn, g, &g->change, &g->place, h);
                return true;
            }
            if (g->far) {
                /* Behind a handle: the view may be of what it names. (A
                 * view under a global handle is placed from the clash, which
                 * says the object and not the binding.) */
                if (!(h->place.root_is_handle || h->place.root_is_rc ||
                      h->place.root_is_list_handle || h->place.through_shared ||
                      root_object(&h->place)) || c->collect)
                    break;
                report_given_held(c, call, fn, g, NULL, NULL, h);
                return true;
            }
            Effect hold;
            /* (A change of a global: a clash when the view is under a
             * handle the callers give, #2645; clash_add drops two globals.) */
            if (!c->collect || !g->named || (g->change.root == ROOT_GLOBAL && !g->change.global) ||
                !held_effect(h, c->decl, &hold))
                break;
            hold.is_table = h->is_table;
            hold.elem = h->elem;
            clash_add(c, &hold, h, kf->span, kf->holder, &g->change);
            break;
        }
        case GIVEN_NONE:
            break;
    }
    return false;
}

/* The function value a call runs with `g` as its argument `at` (from 1) is
 * `kind`: one read out of storage, the parameter `param` of the function
 * walked, or the function `fn`, named here. True when a report was made. */
static bool given_meets(Structural *c, const Iron_Node *call, HolderKind kind, int param,
                        const Iron_Node *fn, const Given *g, int at, Iron_Span span,
                        const Iron_Node *holder, int depth) {
    if (kind == HOLDER_PARAM) {
        given_clash_put(c, param + 1, at, g, span, holder);
        return false;
    }
    if (kind == HOLDER_FN && depth > 6) kind = HOLDER_UNKNOWN;
    if (kind == HOLDER_STAGE) {
        /* Nothing holds a view: what is given is run with functions nobody
         * names. A lambda answers for what it does with its parameters. */
        if (g->lambda) return false;
        Given staged = *g;
        staged.stage = true;
        switch (g->kind) {
            case GIVEN_FN:
                return given_run_by_unknown(c, call, &staged, depth);
            case GIVEN_PARAM:
                given_clash_put(c, RUNS_STAGE, at, g, span, holder);
                return false;
            case GIVEN_UNKNOWN:
                if (c->collect) return false;
                report_given_unknown(c, call, &staged, NULL, NULL);
                return true;
            case GIVEN_CHANGE:
            case GIVEN_NONE:
                return false;
        }
    }
    if (kind == HOLDER_UNKNOWN) {
        switch (g->kind) {
            case GIVEN_FN: {
                if (iron_borrow_operand_function_runs_unknown(c->summaries, g->fn)) {
                    if (c->collect) return false;
                    report_given_unknown(c, call, g, NULL, NULL);
                    return true;
                }
                Effect *through = changed_effects_of(g->fn);
                for (int list = 0; list < 3; list++) {
                    const Effect *theirs = list == 0 ? effects_of(g->fn)
                                         : list == 1 ? routed_of(g->fn) : through;
                    for (int i = 0; i < (int)arrlen(theirs); i++) {
                        const Effect *e = &theirs[i];
                        /* (Behind a handle that has no name in the function,
                         * ROOT_BEHIND, is where a function reaches by itself
                         * as well: #2909.) */
                        if (e->root != ROOT_GLOBAL && e->root != ROOT_SHARED &&
                            e->root != ROOT_BEHIND)
                            continue;
                        /* (No view minds it. That the unknown function calls
                         * this one with the address of a number it has through
                         * a view is let be: to sort numbers is common.) */
                        if (e->reorders && e->plain) continue;
                        if (c->collect) { arrfree(through); return false; }
                        Place place;
                        bool table;
                        bool placed = e->root == ROOT_BEHIND
                                          ? effect_lands(e, NULL, NULL, &place, &table)
                                          : effect_place(e, NULL, NULL, &place, &table);
                        report_given_unknown(c, call, g, e, placed ? &place : NULL);
                        arrfree(through);
                        return true;
                    }
                }
                arrfree(through);
                return given_run_by_unknown(c, call, g, depth);
            }
            case GIVEN_UNKNOWN:
                if (c->collect) return false;
                report_given_unknown(c, call, g, NULL, NULL);
                return true;
            case GIVEN_PARAM:
                given_clash_put(c, RUNS_UNKNOWN, at, g, span, holder);
                return false;
            case GIVEN_CHANGE:
                if (g->change.reorders && g->change.plain) return false;
                if (g->far || (g->has_place && place_is_far(&g->place))) {
                    if (c->collect) return false;
                    report_given_unknown(c, call, g, &g->change, g->has_place ? &g->place : NULL);
                    return true;
                }
                if (g->named && g->change.root != ROOT_GLOBAL && g->change.root != ROOT_BEHIND)
                    given_clash_put(c, RUNS_UNKNOWN, at, g, span, holder);
                return false;
            case GIVEN_NONE:
                return false;
        }
    }
    /* A function with a name: its clashes that wait for the function it is
     * given at `at`. */
    if (!effect_decl(fn)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    if (!body) return false;
    bool met = false;
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        /* (A record of what a closure calls, #2697: the clash without the
         * record stands for it where no caller names the function.) */
        if (kf->calls || kf->given_with) continue;
        if (kf->given && kf->beside) {
            /* It gives a handle beside what it gives: to `g`, which may
             * hold a view of what lies behind it (#2645). */
            if (giver_meets(c, call, fn, recv, kf, g, at, 0, NULL, false, depth)) return true;
            continue;
        }
        if (kf->given) {
            /* It hands something on to what it is given at `at`: that is
             * `g`, and a lambda answers for itself. */
            if (kf->runs == RUNS_STAGE) {
                /* To a method of the runtime, which runs it with the
                 * elements of a list. */
                if (kf->given != GIVEN_PARAM || kf->given_param - recv != at) continue;
                Given on = *g;
                on.via = fn;
                on.via_given = true;
                on.beside_view = kf->gives != 0;
                if (report_ends(c, call,
                                given_meets(c, call, HOLDER_STAGE, -1, NULL, &on, kf->given_at,
                                            kf->span, kf->holder, depth + 1), &met))
                    return true;
                continue;
            }
            if (kf->runs == RUNS_UNKNOWN) {
                /* To a function value read out of storage. What it was
                 * given at `at`: that is `g`, given on by this function. A
                 * change under what it was given otherwise (a lambda that
                 * captured a parameter): no call names that here, and it
                 * is taken to lie where a function reaches by itself. */
                Given on = *g;
                if (kf->given == GIVEN_PARAM) {
                    if (kf->given_param - recv != at) continue;
                } else {
                    memset(&on, 0, sizeof(on));
                    on.kind = GIVEN_CHANGE;
                    on.lambda = kf->given_lambda;
                    on.change = kf->change;
                    on.table = kf->change.is_table;
                    on.far = true;
                }
                on.via = fn;
                on.via_given = true;
                if (report_ends(c, call,
                                given_meets(c, call, HOLDER_UNKNOWN, -1, NULL, &on, kf->given_at,
                                            kf->span, kf->holder, depth + 1), &met))
                    return true;
                continue;
            }
            if (kf->runs - recv != at || g->lambda) continue;
            Given next;
            memset(&next, 0, sizeof(next));
            next.kind = (GivenKind)kf->given;
            next.lambda = kf->given_lambda;
            next.via = fn;
            next.via_given = true;
            if (kf->given == GIVEN_FN) {
                next.fn = kf->given_fn;
            } else if (kf->given == GIVEN_PARAM) {
                /* What the function value gave it is not known here. */
                next.kind = GIVEN_UNKNOWN;
            } else if (kf->given == GIVEN_CHANGE) {
                next.change = kf->change;
                next.table = kf->change.is_table;
                if (kf->change.root == ROOT_GLOBAL && kf->change.global) {
                    next.named = true;
                    next.has_place = effect_place(&kf->change, NULL, NULL, &next.place, &next.table);
                } else {
                    /* Under what the function value gave it, or behind a
                     * handle. */
                    next.far = true;
                }
            }
            HolderKind hk = g->kind == GIVEN_FN ? HOLDER_FN
                          : g->kind == GIVEN_PARAM ? HOLDER_PARAM : HOLDER_UNKNOWN;
            if (report_ends(c, call, given_meets(c, call, hk, g->param, g->fn, &next, kf->given_at,
                                                 kf->span, kf->holder, depth + 1), &met))
                return true;
            continue;
        }
        if (!kf->runs || kf->runs == RUNS_UNKNOWN || kf->runs - recv != at) continue;
        if (kf->kind != HOLD_VIEW) continue;
        /* A view of a global. (One of what it is given: the call that gave
         * it, a call of a function value, has no view live across it and
         * gives none, or was compared there, #2376; what it lends by value
         * the operand rule compares.) */
        /* Or a view behind a handle that has no name in the holder: one it
         * reads out of what it is given (`d.shop.items`, an element of a
         * list, the payload of an enum value), the result of a call. No
         * handle given beside is that one (given_meets_beside), so it is a
         * view of some object of the type (one_object, #2909). */
        if ((kf->hold.root != ROOT_GLOBAL && kf->hold.root != ROOT_BEHIND) ||
            kf->view_of == VIEW_OF_PARAM)
            continue;
        Hold h;
        bool unused;
        memset(&h, 0, sizeof(h));
        if (!effect_lands(&kf->hold, NULL, NULL, &h.place, &unused)) continue;
        h.view_of = kf->view_of;
        h.owns = kf->owns;
        clash_hold_as(kf, &h);
        if (report_ends(c, call, given_meets_hold(c, call, fn, kf, g, &h), &met)) return true;
    }
    return met;
}

/* ── A handle given beside the function (#2645) ──────────────────────────── */

/* `r(b, f)` with `b` a handle: the function behind `r` may hold a view of
 * what lies behind `b` while it runs `f` (`func holdh(b: shared Book, f) {
 * b.flush(f) }`, whose clash holds a place under its own parameter). The
 * call names no function whose parameter the handle could be placed for,
 * so the clash "gives this to what it is given for `r`" carries the handle
 * (Clash.beside), one clash for each handle the call gives, and where a
 * call names the function behind `r` the hold is placed under it:
 *
 *   - `beside` is that handle where the given is compared: the place of
 *     the argument in the function walked, or, when the handle is a local
 *     of the function that has the clash (`made`), a place of that name
 *     which is one place with nothing but itself;
 *   - what a lambda changes behind the handle is found with it
 *     (lambda_givens, Given.local), a local handle the lambda captured
 *     among it;
 *   - a function value read out of storage is taken to hold a view of
 *     everything behind the handle it is given.
 *
 * The clash without a handle is made as before, and says what the function
 * behind the value may hold by itself. */

static void given_beside_put(Structural *c, int runs, int at, const Given *g, int beside_at,
                             const Place *beside, bool made, Iron_Span span,
                             const Iron_Node *holder) {
    if (!c->collect) return;
    Clash n;
    memset(&n, 0, sizeof(n));
    n.kind = HOLD_VIEW;
    /* A handle read out of a field or an element is no place a caller
     * gives (effect_place). */
    bool named = !made && beside->depth == 0 && beside->root && place_effect(beside, c->decl, &n.hold);
    if (!named) {
        memset(&n.hold, 0, sizeof(n.hold));
        n.hold.root = ROOT_GLOBAL;
    }
    n.change.root = ROOT_GLOBAL;
    n.span = span;
    n.holder = holder;
    n.runs = runs;
    n.given = (int)g->kind;
    n.given_at = at;
    n.given_lambda = g->lambda;
    n.beside = beside_at;
    n.beside_named = named;
    n.beside_name = beside->root_name ? beside->root_name : "?";
    if (named && c->beside_object) n.hold.behind = c->beside_object;
    /* The type of the object the handle is to, for a caller in which the
     * handle has no name (given_placed). */
    const Iron_Type *to = made ? NULL : beside->behind ? beside->behind : c->beside_object;
    /* Without a name and without a type it is a local of another function,
     * behind which nothing but what is said to be there (Given.local) lies. */
    if (!named && to && !(g->kind == GIVEN_CHANGE && g->local)) {
        n.hold.behind = to;
        HandleKnown known = beside->root ? handle_known(beside->root, c->decl) : HANDLE_UNKNOWN;
        n.beside_fresh = beside->depth == 0 &&
                         (beside->behind ? beside->behind_fresh
                                         : known == HANDLE_FRESH || known == HANDLE_PRIVATE);
    }
    switch (g->kind) {
        case GIVEN_FN:
            /* A function with a name changes nothing behind a local of
             * another function. */
            if (!named && !to) return;
            n.given_fn = g->fn;
            break;
        case GIVEN_PARAM:
            if (!named && !to) return;
            n.given_param = g->param + 1;
            n.given_with = g->with;
            break;
        case GIVEN_UNKNOWN:
            break;
        case GIVEN_CHANGE:
            if (g->local) {
                n.change = g->change;
            } else if ((named || to) && g->named && g->change.root != ROOT_SHARED) {
                /* Under another root the callers name: they may give one
                 * handle for both. Or behind some object of a type, as what
                 * a lambda changes behind its own parameter is. A handle
                 * without a name here (read out of a field, the result of a
                 * call) is one to some object of its type, which the change
                 * may be of. */
                n.change = g->change;
            } else {
                return;
            }
            break;
        case GIVEN_NONE:
            return;
    }
    clash_put(c->collect, &n);
}

/* As given_meets(), for the handle `beside` that the function value is
 * given as its argument `beside_at` (from 1) beside `g`. True when a report
 * was made. */
static bool given_meets_beside(Structural *c, const Iron_Node *call, HolderKind kind, int param,
                               const Iron_Node *fn, const Given *g, int at, int beside_at,
                               const Place *beside, bool made, Iron_Span span,
                               const Iron_Node *holder, int depth) {
    if (kind == HOLDER_STAGE) return false;
    /* In a lambda that runs later no caller is asked which function the
     * parameter is, nor what the function it gives changes: the handle may
     * be a parameter of that lambda, which no caller names. Both are taken
     * as read out of storage. */
    bool later = c->later > c->asked_later;
    if (kind == HOLDER_PARAM && later) kind = HOLDER_UNKNOWN;
    if (kind == HOLDER_PARAM) {
        given_beside_put(c, param + 1, at, g, beside_at, beside, made, span, holder);
        return false;
    }
    if (kind == HOLDER_FN && depth > 6) kind = HOLDER_UNKNOWN;
    if (kind == HOLDER_UNKNOWN) {
        /* The function behind the value may hold a view of everything
         * behind the handle. A function with a name, and one read out of
         * storage, change what a function reaches by itself, which the
         * clash without the handle answers. */
        switch (g->kind) {
            case GIVEN_CHANGE:
                if (g->change.reorders && g->change.plain) return false;
                if (g->local) {
                    if (c->collect) return false;
                    report_given_unknown(c, call, g, &g->change, g->has_place ? &g->place : NULL);
                    return true;
                }
                given_beside_put(c, RUNS_UNKNOWN, at, g, beside_at, beside, made, span, holder);
                return false;
            case GIVEN_PARAM:
                if (later) {
                    /* (Said as a function value of an origin the code does
                     * not show, which it is here.) */
                    Given unknown = *g;
                    unknown.kind = GIVEN_UNKNOWN;
                    if (c->collect) return false;
                    report_given_unknown(c, call, &unknown, NULL, NULL);
                    return true;
                }
                given_beside_put(c, RUNS_UNKNOWN, at, g, beside_at, beside, made, span, holder);
                return false;
            case GIVEN_FN:
            case GIVEN_UNKNOWN:
                /* (Where the callers are asked, the clash without the
                 * handle answers.) */
                if (later)
                    return given_meets(c, call, HOLDER_UNKNOWN, -1, NULL, g, at, span, holder,
                                       depth);
                return false;
            case GIVEN_NONE:
                return false;
        }
    }
    if (!effect_decl(fn)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    if (!body) return false;
    bool met = false;
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (kf->calls || kf->given_with) continue;
        if (kf->given) {
            if (report_ends(c, call, giver_meets(c, call, fn, recv, kf, g, at, beside_at, beside,
                                                 made, depth), &met))
                return true;
            continue;
        }
        /* A view it holds of what lies behind the handle, while it runs
         * what it is given at `at`. */
        if (!kf->runs || kf->runs == RUNS_UNKNOWN || kf->runs - recv != at) continue;
        if (kf->kind != HOLD_VIEW || kf->view_of == VIEW_OF_PARAM) continue;
        if (kf->hold.root < recv || kf->hold.root - recv + 1 != beside_at) continue;
        Hold h;
        memset(&h, 0, sizeof(h));
        beside_behind_place(&kf->hold, beside, &h.place);
        h.view_of = kf->view_of;
        h.owns = kf->owns;
        clash_hold_as(kf, &h);
        if (report_ends(c, call, given_meets_hold(c, call, fn, kf, g, &h), &met)) return true;
    }
    return met;
}

/* What `arg`, given for the function a clash hands on, is in the function
 * walked: appended to `out` (stb_ds), each marked as given by `via`. */
static void givens_at(Structural *c, const Iron_Node *arg, const Iron_Node *via,
                      const Place *beside, Given **out) {
    int before = (int)arrlen(*out);
    givens_beside(c, arg, beside, out);
    for (int i = before; i < (int)arrlen(*out); i++) (*out)[i].via = via;
}

static bool givens_with(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                        const Clash *k, const Iron_Node *arg, Given **out);
static int subst_push(Structural *c, const Iron_Node *decl, const Iron_Node *lambda,
                      const Av *av, int n, const Iron_Node *call, char *label,
                      size_t label_size);

/* A clash of the callee of `call` that gives a function to a function
 * value (Clash.given), placed in this function. True when a report was
 * made. */
static bool given_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k) {
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    if (count - recv != arg_count) return false;
    /* The handle it gives beside (Clash.beside): the place of the argument
     * here, or a local of the callee. */
    Place beside;
    bool has_beside = k->beside != 0, made = false, unused;
    memset(&beside, 0, sizeof(beside));
    if (k->beside && k->beside_named) {
        if (!effect_place(&k->hold, call, callee, &beside, &unused) || !beside.root) {
            /* A handle with no name here (an object made where it is
             * given, the result of a call): some object of its type. */
            const Iron_Param *hp = k->hold.root >= recv && k->hold.root < count && params[k->hold.root] &&
                                   params[k->hold.root]->kind == IRON_NODE_PARAM
                                       ? (const Iron_Param *)params[k->hold.root] : NULL;
            const Iron_Type *object = k->hold.behind ? k->hold.behind
                                    : hp ? rc_object(hp->resolved_type) : NULL;
            if (!object) return false;
            behind_place(object, NULL, &beside);
            const Iron_Node *given_here = k->hold.depth == 0 && k->hold.root >= recv &&
                                          k->hold.root - recv < arg_count
                                              ? args[k->hold.root - recv] : NULL;
            beside.behind_fresh = given_here && given_here->kind == IRON_NODE_RC;
        }
    } else if (k->beside && k->hold.behind) {
        /* A handle without a name in the callee: some object of its type. */
        behind_place(k->hold.behind, NULL, &beside);
        beside.behind_fresh = k->beside_fresh;
    } else if (k->beside) {
        beside.root_name = k->beside_name ? k->beside_name : "?";
        beside.root_is_handle = true;
        made = true;
    }
    /* What is given. */
    Given *given = NULL;
    Given g;
    memset(&g, 0, sizeof(g));
    g.kind = (GivenKind)k->given;
    g.lambda = k->given_lambda;
    g.via = callee;
    if (k->given == GIVEN_FN) {
        g.fn = k->given_fn;
        arrput(given, g);
    } else if (k->given == GIVEN_UNKNOWN) {
        arrput(given, g);
    } else if (k->given == GIVEN_PARAM && k->given_with) {
        /* A closure that calls it with arguments (#2697). */
        int at = k->given_param - 1 - recv;
        if (at < 0 || at >= arg_count || !args[at]) return false;
        if (givens_with(c, call, callee, k, args[at], &given)) {
            arrfree(given);
            return true;
        }
    } else if (k->given == GIVEN_PARAM) {
        int at = k->given_param - 1 - recv;
        if (at < 0 || at >= arg_count || !args[at]) return false;
        givens_at(c, args[at], callee, has_beside && !made ? &beside : NULL, &given);
    } else if (k->given == GIVEN_CHANGE && k->change.root == ROOT_BESIDE) {
        /* Behind the handle the callee gives beside. */
        g.change = k->change;
        g.table = k->change.is_table;
        if (!has_beside) return false;
        beside_behind_place(&k->change, &beside, &g.place);
        g.has_place = true;
        g.local = true;
        arrput(given, g);
    } else if (k->given == GIVEN_CHANGE && k->change.root == ROOT_BEHIND) {
        /* Behind a handle that has no name in the callee (read out of a
         * field or an element, the result of a call): some object of the
         * type, here as there, which a view the holder has behind a handle
         * may be of (#2909). */
        g.change = k->change;
        (void)effect_lands(&k->change, NULL, NULL, &g.place, &g.table);
        g.has_place = true;
        g.named = true;
        arrput(given, g);
    } else if (k->given == GIVEN_CHANGE) {
        g.change = k->change;
        g.table = k->change.is_table;
        if (k->change.root == ROOT_SHARED) {
            g.far = true;
            g.named = true;
        } else if (effect_place(&k->change, call, callee, &g.place, &g.table)) {
            g.has_place = true;
            Effect mine;
            if (place_effect(&g.place, c->decl, &mine)) {
                mine.replaced = k->change.replaced;
                mine.shrinks = k->change.shrinks;
                mine.owned = k->change.owned;
                mine.filled = k->change.filled;
                mine.inside = k->change.inside;
                mine.text = k->change.text;
                mine.builder = k->change.builder;
                mine.reorders = k->change.reorders;
                mine.plain = k->change.plain;
                mine.counted = k->change.counted;
                mine.is_table = g.table;
                mine.cause = k->change.cause;
                g.change = mine;
                g.named = true;
            }
        } else {
            /* No name here: behind a handle read out of a field, or a
             * value that nothing else refers to. */
            const Iron_Node *arg = k->change.root == ROOT_SELF ? receiver
                                 : k->change.root >= recv && k->change.root - recv < arg_count
                                       ? args[k->change.root - recv] : NULL;
            if (arg && arg->kind == IRON_NODE_UNARY &&
                ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                arg = ((const Iron_UnaryExpr *)arg)->operand;
            if (!arg || !is_handle(expr_type(arg))) return false;
            g.far = true;
        }
        arrput(given, g);
    }
    /* The function value it is given to. */
    HolderKind kind = HOLDER_UNKNOWN;
    int param = -1;
    const Iron_Node *fn = NULL;
    if (k->runs == RUNS_STAGE) {
        kind = HOLDER_STAGE;
        for (int i = 0; i < (int)arrlen(given); i++) given[i].beside_view = k->gives != 0;
    } else if (k->runs != RUNS_UNKNOWN) {
        int at = k->runs - 1 - recv;
        const Iron_Node *arg = at >= 0 && at < arg_count ? args[at] : NULL;
        if (!arg) { arrfree(given); return false; }
        /* A lambda answers for itself. */
        if (arg->kind == IRON_NODE_LAMBDA || bound_lambda(arg)) {
            arrfree(given);
            return false;
        }
        param = fn_param_index(c->decl, arg);
        const Iron_Node *d = param >= 0 ? NULL : function_value(arg);
        if (param >= 0) {
            kind = HOLDER_PARAM;
        } else if (d && d->kind == IRON_NODE_FUNC_DECL) {
            if (!((const Iron_FuncDecl *)d)->body) { arrfree(given); return false; }
            kind = HOLDER_FN;
            fn = d;
        } else if (!is_function_type(expr_type(arg))) {
            arrfree(given);
            return false;
        }
    }
    bool met = false, reported = false;
    for (int i = 0; !reported && i < (int)arrlen(given); i++) {
        if (!has_beside) {
            reported = report_ends(c, call,
                                   given_meets(c, call, kind, param, fn, &given[i], k->given_at,
                                               k->span, k->holder, 0), &met);
            continue;
        }
        Given *gb = &given[i];
        gb->beside = &beside;
        if (gb->kind == GIVEN_CHANGE && !gb->local && gb->has_place &&
            may_be_under(&gb->place, &beside)) {
            /* A change the callee names that lands behind the handle here
             * (it was given one handle for both). */
            change_behind(&gb->change, &gb->place, &beside, &gb->change);
            gb->local = true;
            gb->named = false;
        }
        reported = report_ends(c, call,
                               given_meets_beside(c, call, kind, param, fn, gb, k->given_at,
                                                  k->beside, &beside, made, k->span, k->holder, 0),
                               &met);
    }
    arrfree(given);
    return met;
}

/* A call of a function value that is given functions: each is given to
 * the function behind the value. */
static void value_call_gives(Structural *c, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    HolderKind kind = HOLDER_UNKNOWN;
    int param = call->kind == IRON_NODE_CALL
                    ? fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee) : -1;
    if (param >= 0) kind = HOLDER_PARAM;
    bool met = false, reported = false;
    for (int i = 0; !reported && i < arg_count; i++) {
        Given *given = NULL;
        givens_of(c, args[i], &given);
        for (int g = 0; !reported && g < (int)arrlen(given); g++)
            reported = report_ends(c, call,
                                   given_meets(c, call, kind, param, NULL, &given[g], i + 1,
                                               call->span, c->decl, 0), &met);
        arrfree(given);
    }
    /* And beside each handle the call gives: the function behind the value
     * may hold a view of what lies behind it (#2645). */
    for (int j = 0; !reported && j < arg_count; j++) {
        const Iron_Node *handle = args[j];
        if (handle && handle->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)handle)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            handle = ((const Iron_UnaryExpr *)handle)->operand;
        Place beside;
        if (!handle) continue;
        const Iron_Type *ht = expr_type(handle);
        if (!ht && handle->kind == IRON_NODE_RC)
            ht = ((const Iron_RcExpr *)handle)->resolved_type;   /* `shared T(..)` */
        if (!is_handle(ht)) continue;
        /* (A handle that is no place, the result of a call or an object
         * made there: some object of its type, and nothing a lambda
         * changes is found behind it by a name.) */
        bool placed = place_of(handle, &beside) && !place_is_cut(&beside);
        if (!placed) {
            if (!rc_object(ht)) continue;
            behind_place(rc_object(ht), NULL, &beside);
            beside.behind_fresh = handle->kind == IRON_NODE_RC;
        }
        for (int i = 0; !reported && i < arg_count; i++) {
            if (i == j) continue;
            Given *given = NULL;
            givens_beside(c, args[i], placed ? &beside : NULL, &given);
            /* (What is changed behind the handle by its name first: the
             * report that names the place is the plainer one.) */
            for (int pass = 0; !reported && pass < 2; pass++) {
                for (int g = 0; !reported && g < (int)arrlen(given); g++) {
                    if ((given[g].kind == GIVEN_CHANGE && given[g].local) != (pass == 0)) continue;
                    given[g].beside = &beside;
                    c->beside_object = rc_object(ht);
                    reported = report_ends(c, call,
                                           given_meets_beside(c, call, kind, param, NULL, &given[g],
                                                              i + 1, j + 1, &beside, false,
                                                              call->span, c->decl, 0), &met);
                    c->beside_object = NULL;
                }
            }
            arrfree(given);
        }
    }
}

static const Iron_Node *lambda_given(const Iron_Node *arg);

/* Does a function of type `t` take a function? */
static bool takes_function(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    for (int i = 0; i < t->func.param_count; i++)
        if (is_function_type(t->func.param_types[i])) return true;
    return false;
}

/* `hs.forEach(callgrow)`, `hs.map(f)`: a method of the runtime that is
 * given a function which takes functions runs it with the elements of the
 * list, which nobody names: `callgrow` gives an element the function that
 * changes what the element holds a view of, and `gs.forEach(apply)` runs
 * `apply` with one that does. No call of a function value is written. */
static void stage_gives(Structural *c, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    bool met = false, reported = false, view = false;
    for (int i = 0; i < arg_count; i++) view = view || (args[i] && is_view(expr_type(args[i])));
    for (int i = 0; !reported && i < arg_count; i++) {
        const Iron_Node *a = args[i];
        if (!a || lambda_given(a) || !takes_function(expr_type(a))) continue;
        Given *given = NULL;
        givens_of(c, a, &given);
        for (int g = 0; g < (int)arrlen(given); g++) given[g].beside_view = view;
        for (int g = 0; !reported && g < (int)arrlen(given); g++)
            reported = report_ends(c, call,
                                   given_meets(c, call, HOLDER_STAGE, -1, NULL, &given[g], i + 1,
                                               call->span, c->decl, 0), &met);
        arrfree(given);
    }
}

/* ── A view read after its source changed (#2228) ────────────────────────── */

/* A view is a pointer into the storage of what it is a view of, and a
 * length. It pins nothing and retains nothing, so it is held like a pointer
 * to an element, for as long as it is read: from where it is taken to its
 * last read in the order the function runs (the flow of view_check.c, which
 * E0370 uses for the changes that name the source). A change made by a
 * function that is called in between is found here, from the Effects.
 *
 * What ends the storage depends on what the view is a view of (`place`):
 *
 *   - a growable list: the buffer moves or is given back when the list is
 *     added to, removed from or replaced, when a list on the way to it loses
 *     the element it is in, and when anything it is in is replaced. A
 *     pointer to an element of the list (HOLD_ELEMENT) ends the same way;
 *   - a String: the text is given back when the String, or anything it is
 *     in, is given another value;
 *   - a StringBuilder (`bytes()`, `spare(n)`): the buffer moves when the
 *     builder is added to, is the String's after `finish()`, and is given
 *     back when the builder, or anything it is in, is given another value
 *     or a list on the way to it loses the element it is in. The builder
 *     itself may move with the list it is stored in: the buffer stays;
 *   - an array of fixed size: it is stored where it sits, and what replaces
 *     it is written to the same bytes, which the view then reads. Nothing
 *     ends it there;
 *   - a bounded vector: stored the same way, and it has a length. When it
 *     loses elements, or is given another value, which may be shorter, the
 *     view may read past its end: elements it no longer has (#3167), given
 *     back when they own memory. An element that is assigned, added or
 *     moved leaves every index of the view with an element;
 *   - any of the last three stored in an element of a growable list (a
 *     String of 23 bytes or less is stored where it sits as well): the view
 *     points into the buffer of that list, and ends as a pointer to an
 *     element of it does (`inner`). A list or a bounded vector on the way
 *     that loses the element ends the view.
 *
 * An element that is given another value where it sits ends nothing: a view
 * reads the element that is there (the variable of a `for` loop over a view
 * is a copy of it, which the rule of #1538 holds). */

static const Iron_Node *lambda_given(const Iron_Node *arg);
static bool is_stage_given_view(Structural *c, const Iron_Node *call);
static void direct_change(Structural *c, Iron_Node *n);

/* The growable list whose buffer the view points into. */
static bool view_inner(const Hold *h, Place *inner) {
    *inner = h->place;
    if (h->view_of == VIEW_OF_LIST || h->view_of == VIEW_OF_PART) return true;
    /* The buffer of a builder is its own, wherever the builder is stored. */
    if (h->view_of == VIEW_OF_BUILDER || h->place.stored <= 0) return false;
    /* (Past the cut: somewhere under the place, as that says of itself.) */
    if (h->place.stored <= inner->depth) inner->depth = h->place.stored - 1;
    return true;
}

static const Iron_Type *type_of_elements(const Iron_Type *t) {
    t = reached(t);
    if (!t) return NULL;
    return t->kind == IRON_TYPE_ARRAY ? t->array.elem : is_view(t) ? t->view.elem : NULL;
}

/* The type of what is at path[0..depth) of a place whose root has the type
 * `t`, by the declarations of the fields; NULL when it is not known that way
 * (`self`, a value read as one of its implementors). `element` is the step
 * of an element in `path`. */
static const Iron_Type *path_type(const Iron_Type *t, const char *const *path, int depth,
                                  const char *element) {
    for (int i = 0; i < depth; i++) {
        if (path[i] == element) {
            t = type_of_elements(t);
            continue;
        }
        t = reached(t);
        if (!t) return NULL;
        const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
        t = NULL;
        for (int k = 0; od && !t && k < od->field_count; k++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[k];
            if (fd && fd->kind == IRON_NODE_FIELD && fd->name && strcmp(fd->name, path[i]) == 0)
                t = fd->resolved_type;
        }
    }
    return t;
}

/* Two types of elements that no list has both of: objects of two
 * declarations, or an object and a String or a list. Anything else (a type
 * parameter, an instance of a generic object, an interface) is not told. */
static bool other_elem(const Iron_Type *a, const Iron_Type *b) {
    if (!a || !b) return false;
    const Iron_Type *both[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        const Iron_Type *t = both[i];
        if (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_ARRAY) continue;
        if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name ||
            t->object.decl->generic_param_count > 0)
            return false;
    }
    if (a->kind != b->kind) return true;
    return a->kind == IRON_TYPE_OBJECT && a->object.decl != b->object.decl &&
           strcmp(a->object.decl->name, b->object.decl->name) != 0;
}

bool iron_borrow_elements_differ(const Iron_Type *a, const Iron_Type *b) {
    return other_elem(a, b);
}

/* Is the list at path[0..depth) of a place whose root has the type `root`
 * known to be none a view of elements of type `elem` can be a view of? */
bool iron_borrow_other_elements(const Iron_Type *root, const char *const *path, int depth,
                                const char *element, const Iron_Type *elem) {
    return other_elem(elem, type_of_elements(path_type(root, path, depth, element)));
}

/* Can what lies at path[0..depth) of such a place be, or have under it, the
 * list a view of elements of type `elem` is a view of? */
bool iron_borrow_may_hold_elements(const Iron_Type *root, const char *const *path, int depth,
                                   const char *element, const Iron_Type *elem) {
    return iron_type_may_hold_list_of(path_type(root, path, depth, element), elem);
}

/* `place` is changed, and goes through a view that came out of a call
 * (PartPath): the next (`*n`) of the places it may be, as far as a hold on `held`
 * can tell. What follows the element of the view is known, and what lies
 * between the place the call was given and the view is not: it is taken to
 * be the first 0, 1, 2 ... steps of what is held, one after another (but for
 * a list on the way whose elements are not of the type of the view's, and for
 * what is held itself when no such list can lie in it). A place
 * that leaves the path of the hold in between is neither around what is held
 * nor under it. (For a hold on a view of anything under a place, all of them
 * are under it: the last one says so.) `*out` is first the place as it
 * is named, which every hold was always compared with. False after the last
 * one. */
static bool part_place(const Place *place, const Place *held, int *n, Place *out) {
    int at = (*n)++;
    if (at == 0) { *out = *place; return true; }
    if (!place->part.from) return false;
    int known = place->part.from - 1, cut = known + at - 1, past = place->part.past;
    if (past == place->depth && place_is_cut(place)) {
        /* Nothing is known after the place the call was given: that place,
         * and then any place under it. */
        if (at > 2 || known > held->depth || !same_root(place, held)) return false;
        for (int i = 0; i < known; i++)
            if (strcmp(place->path[i], held->path[i]) != 0) return false;
        *out = *place;
        out->part = PART_NONE;
        out->depth = known;
        out->stored = held->stored < known ? held->stored : known;
        if (at == 2) {
            path_push(out->path, &out->depth, CUT_STEP, PLACE_WRITTEN);
            out->stored = STORED_FAR;
        }
        return true;
    }
    const Iron_Type *root = held->behind ? held->behind : binding_type(held->root);
    while (cut < held->depth && past < place->depth &&
           iron_borrow_other_elements(root, held->path, cut, ELEMENT, place->part.elem)) {
        cut++;
        (*n)++;
    }
    if (cut > held->depth || !same_root(place, held)) return false;
    if (cut == held->depth && past < place->depth &&
        !iron_borrow_may_hold_elements(root, held->path, cut, ELEMENT, place->part.elem))
        return false;
    for (int i = 0; i < known; i++)
        if (strcmp(place->path[i], held->path[i]) != 0) return false;
    *out = *place;
    out->part = PART_NONE;
    out->depth = 0;
    for (int i = 0; i < cut; i++) out->path[out->depth++] = held->path[i];
    /* (A path that is too long to name is one below the hold all the same.) */
    for (int i = past; i < place->depth; i++)
        path_push(out->path, &out->depth, place->path[i], PLACE_WRITTEN);
    /* The element of the view may be in the buffer of a list, whatever the
     * call was given. */
    int stored = place->stored > past ? place->stored - past : past < place->depth ? 1 : 0;
    out->stored = place->stored == STORED_FAR ? STORED_FAR
                  : stored > 0                ? cut + stored
                  : held->stored < cut        ? held->stored
                                              : cut;
    path_counts(out->path, out->depth, &out->stored, &out->lent);
    return true;
}

static bool view_hit_at(const Effect *e, const Place *place, bool table, const Hold *h);

/* Is what `held` names in an element of a bounded vector that lies in
 * `place`, or is it? The vector that is written there may be a shorter one,
 * without that element. (Where a place was cut, it may be.) */
static bool in_bounded_under(const Place *place, const Place *held) {
    if (!may_be_prefix(place, held)) return false;
    const Iron_Type *root = held->behind ? held->behind : binding_type(held->root);
    for (int i = place->depth - (place_is_cut(place) ? 1 : 0); i < held->depth; i++) {
        if (is_cut_step(held->path[i])) return true;
        if (!is_element_step(held->path[i])) continue;
        const Iron_Type *t = path_type(root, held->path, i, ELEMENT);
        if (!t || is_bounded(t)) return true;
    }
    return false;
}

static bool view_hit(const Effect *e, const Place *place, bool table, const Hold *h) {
    if (e->handle || view_of_param(h->view_of)) return false;
    /* Two handles that may be to one object (#2646). */
    Place onto, may;
    if (place_onto(place, &h->place, &onto)) place = &onto;
    for (int n = 0; part_place(place, &h->place, &n, &may);)
        if (view_hit_at(e, &may, table, h)) return true;
    return false;
}

static bool view_hit_at(const Effect *e, const Place *place, bool table, const Hold *h) {
    /* A view parameter is changed by nothing the function can name: it is
     * held for the callers (a clash). */
    if (e->handle || view_of_param(h->view_of)) return false;
    if (h->turned && !e->reorders) return false;
    /* A part of an array stored where it sits: the array itself, as the
     * view of it that the call was given ends, or something under it. */
    if (h->view_of == VIEW_OF_PART && h->whole) {
        Hold whole = *h;
        whole.view_of = h->whole;
        whole.whole = 0;
        if (view_hit_at(e, place, table, &whole)) return true;
    }
    /* The view is of something in a value the callee was given (#2966): the
     * call keeps the value and pins its lists, so a change of the value, of
     * a part of it that is in no list, of a list of it or of what it lies
     * in frees nothing the view reads, or stops the program at the pin. Nor
     * does a change in the round of a loop of the callee that the view was
     * taken in: the round keeps what a part of its variable reads. */
    if (h->place.lent != 0 && h->kept) return false;
    if (h->place.lent > 0 && place->stored < h->place.lent) return false;
    /* A view of the place or of something stored under it: any change of
     * the place or under it may have ended what the view reads (#2695). */
    if (h->view_of == VIEW_OF_PART && may_be_prefix(&h->place, place)) return true;
    /* An element of what the view is of: another one lies there once they
     * change places, and, in an array that sits where it is, once those of
     * a list around it do. A bounded vector is let be: the manual says of
     * one that is reversed while an element is lent that the call goes on
     * with the value that is there (#3160). */
    if (h->turned == TURNED_ELEMENT)
        return !h->kept && h->view_of != VIEW_OF_BOUNDED &&
               (((place->depth == h->place.depth + 1 || place_is_cut(place) ||
                  place_is_cut(&h->place)) && may_be_prefix(&h->place, place)) ||
                (h->view_of == VIEW_OF_FIXED && may_be_prefix(place, &h->place) &&
                 (place_is_cut(place) || place->depth >= h->place.stored) && has_element_step(place)));
    /* Elements that change places take along what lies in a buffer of their
     * own: only bytes in the element itself are left to another value. (A
     * view of a part of the list was answered above.) The variable of a loop
     * is a copy of those bytes, which stays as it is for the round. */
    if (e->reorders)
        return !h->kept &&
               (h->view_of == VIEW_OF_TEXT || h->view_of == VIEW_OF_PART ||
                h->view_of == VIEW_OF_BOUNDED || (h->turned && h->owns)) &&
               may_be_prefix(place, &h->place) &&
               /* (Past the cut of `place` nothing says where the bytes lie.) */
               (place_is_cut(place) || place->depth >= h->place.stored);
    Place inner;
    bool has_inner = view_inner(h, &inner);
    bool counted = h->view_of == VIEW_OF_BOUNDED;
    if (e->replaced) {
        if (has_inner && may_be_prefix(place, &inner)) return true;
        /* The array lies in an optional value or in an interface value
         * (#2609, #3021): it ends with that value, and with anything that
         * is in, but not when the optional itself is given a value that is
         * not null, whose array lies where the view points. */
        if ((h->view_of == VIEW_OF_FIXED || h->view_of == VIEW_OF_BOUNDED) &&
            place->depth < h->place.within && may_be_prefix(place, &h->place) &&
            (place->depth < h->place.within - 1 || !e->filled))
            return true;
        if (h->view_of == VIEW_OF_FIXED) return in_bounded_under(place, &h->place);
        return (h->view_of == VIEW_OF_TEXT || h->view_of == VIEW_OF_BUILDER || counted) &&
               may_be_prefix(place, &h->place);
    }
    /* A builder that is added to, emptied or finished: its buffer moved or
     * was given away. */
    if (e->builder) return h->view_of == VIEW_OF_BUILDER && may_be_same(place, &h->place);
    /* What is left is a list that is added to or removed from. */
    if (table || e->inside) return false;
    if (has_inner && may_be_same(place, &inner)) return true;
    if (!e->shrinks) return false;
    if (has_inner && may_hold_element_to(place, &inner)) return true;
    if (may_hold_element_to(place, &h->place)) return true;
    return counted && may_be_same(place, &h->place);
}

/* The hold of a view of `e`: a view-typed expression, or what a view was
 * taken of (a list, an array, a String, a builder). False when it has no
 * place, when it is the result of a function value, and when
 * nothing a function can do ends it (an array of fixed size outside every
 * growable list whose elements own nothing). */
static bool view_source_hold_of(const Iron_Node *e, Hold *h, bool behind);

static bool view_source_hold(const Iron_Node *e, Hold *h) {
    return view_source_hold_of(e, h, false);
}

/* The same for a view given to a call, which may be a view of a list
 * behind a handle that has no name (bound to a name it is E0370): a place
 * of some object of the type of that object (#2646). */
static bool view_argument_hold(const Iron_Node *e, Hold *h) {
    return view_source_hold_of(e, h, true);
}

static bool view_hold_by_type(const Iron_Type *t, Hold *h);
static bool view_source_hold_at(const Iron_Node *src, Hold *h, bool behind);

/* The place `src` goes through a view that came out of a call which may
 * have returned a view of something under its argument (`r[0].name` with
 * `val r = rows_of(g)`, #2547): where an element of such a view lies is
 * not known, only that it is under the argument. That argument, for the
 * view nearest the root of the place; NULL when there is no such view. */
static const Iron_Node *part_view_on_way(const Iron_Node *src) {
    const Iron_Node *found = NULL;
    for (int steps = 0; src && steps < 64; steps++) {
        if (is_view(expr_type(src))) {
            bool called = false;
            const Iron_Node *of = view_origin_of(src, true, &called);
            if (!of || of == src) break;
            if (called) found = of;
            src = of;
        } else if (src->kind == IRON_NODE_FIELD_ACCESS) {
            src = ((const Iron_FieldAccess *)src)->object;
        } else if (src->kind == IRON_NODE_INDEX) {
            src = ((const Iron_IndexExpr *)src)->object;
        } else if (src->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)src;
            if (!mc->method || strcmp(mc->method, "get") != 0 || mc->arg_count != 1) break;
            src = mc->object;
        } else {
            break;
        }
    }
    return found;
}

static bool view_source_hold_of(const Iron_Node *e, Hold *h, bool behind) {
    memset(h, 0, sizeof(*h));
    h->kind = HOLD_VIEW;
    h->span = e->span;
    h->origin = e;
    bool called = false;
    const Iron_Node *src = is_view(expr_type(e)) ? view_origin_of(e, true, &called) : e;
    const Iron_Node *under = src ? part_view_on_way(src) : NULL;
    if (under) {
        /* A view of something under the argument of that call. */
        if (!view_source_hold_at(under, h, behind)) return false;
        hold_part(h);
        if (h->view_of == VIEW_OF_LIST) h->view_of = VIEW_OF_PART;
        if (h->view_of == VIEW_OF_PARAM) h->view_of = VIEW_OF_PARAM_PART;
        h->owns = true;
        return true;
    }
    if (!view_source_hold_at(src, h, behind)) return false;
    if (called) hold_part(h);
    return true;
}

/* What the result of a call may be a view of, when the call was given
 * what `h` holds: that, or a list, an array or a String stored anywhere
 * under it when a view of a part of an element may end (parts_end). A String and a builder have
 * nothing under them. */
static void hold_part(Hold *h) {
    if (h->view_of == VIEW_OF_PARAM) {
        const Iron_Node *d = h->place.root ? h->place.root->decl_node : NULL;
        const Iron_Type *t = d && d->kind == IRON_NODE_PARAM ? ((const Iron_Param *)d)->resolved_type
                                                             : NULL;
        if (!is_view(t) || parts_end(t->view.elem)) h->view_of = VIEW_OF_PARAM_PART;
    } else if (h->view_of == VIEW_OF_LIST) {
        if (parts_end(h->elem)) { h->view_of = VIEW_OF_PART; h->owns = true; }
    } else if ((h->view_of == VIEW_OF_BOUNDED || h->view_of == VIEW_OF_FIXED) && h->owns) {
        h->whole = h->view_of;
        h->view_of = VIEW_OF_PART;
    }
}

static bool view_source_hold_at(const Iron_Node *src, Hold *h, bool behind) {
    const Iron_Type *t = src ? expr_type(src) : NULL;
    if (!t) return false;
    if (is_view(t)) {
        /* A view parameter (view_origin_of ends at nothing else). */
        if (src->kind != IRON_NODE_IDENT || !place_of(src, &h->place)) return false;
        h->view_of = VIEW_OF_PARAM;
        /* The view parameter of a lambda that is read with its arguments:
         * the view it was given (#2677). */
        const Subst *is = g_subst ? subst_of(((const Iron_Ident *)src)->resolved_sym) : NULL;
        if (is && is->view && !is->fn) {
            h->view_of = is->view_of;
            h->owns = is->owns;
            h->elem = is->elem;
        }
        return true;
    }
    if (!place_of(src, &h->place) && !(behind && behind_of(src, &h->place))) return false;
    if (view_hold_by_type(t, h)) return true;
    /* An array of elements that own nothing, in the receiver or in what a
     * `var` parameter is given: that may lie in an optional value or in an
     * element of a list, which only a caller can see (a clash). */
    if (t->kind != IRON_TYPE_ARRAY || h->place.behind || !h->place.root) return false;
    const Iron_Node *d = h->place.root->decl_node;
    return (d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var) ||
           (h->place.root_name && strcmp(h->place.root_name, "self") == 0);
}

/* The rest of the hold of a view of what is at `h->place`, a list, an
 * array, a String or a builder of type `t`. */
static bool view_hold_by_type(const Iron_Type *t, Hold *h) {
    if (t->kind == IRON_TYPE_STRING) {
        h->view_of = VIEW_OF_TEXT;
        h->owns = true;
        return true;
    }
    if (is_builder(t)) {
        h->view_of = VIEW_OF_BUILDER;
        h->owns = true;
        return true;
    }
    if (t->kind != IRON_TYPE_ARRAY) return false;
    if (t->array.size < 0) {
        h->view_of = VIEW_OF_LIST;
        h->elem = t->array.elem;
        return true;
    }
    /* (The stub of a library is written after the lowering, which has every
     * array of fixed size as a bounded vector.) */
    h->view_of = t->array.is_bounded && !t->array.was_fixed ? VIEW_OF_BOUNDED : VIEW_OF_FIXED;
    h->owns = parts_end(t->array.elem);
    return true;
}

/* The hold of the view taken at `origin`, as the flow names it: the
 * expression that takes a view of something that is not a view, a place
 * read through a view (`rows[i].items`), or a view parameter. NULL: none. */
static const Hold *view_hold(Structural *c, const Iron_Node *origin) {
    ptrdiff_t at = hmgeti(c->view_holds, origin);
    if (at >= 0) return c->view_holds[at].value.origin ? &c->view_holds[at].value : NULL;
    Hold h;
    bool held;
    /* (Kept for every reading of a site: as it is named by itself.) */
    PickScope scope = picks_off();
    if (origin->kind == IRON_NODE_PARAM) {
        const Iron_Param *p = (const Iron_Param *)origin;
        memset(&h, 0, sizeof(h));
        held = is_view(p->resolved_type) && p->name;
        if (held) {
            /* The flow knows the parameter by its declaration; a place is
             * rooted at a symbol, and same_root() takes one with the same
             * declaration and name for the parameter's own. */
            Iron_Symbol *sym = (Iron_Symbol *)calloc(1, sizeof(*sym));
            if (!sym) iron_oom_abort("view hold");
            sym->name = p->name;
            sym->sym_kind = IRON_SYM_PARAM;
            sym->decl_node = (Iron_Node *)origin;
            arrput(c->made_symbols, sym);
            h.kind = HOLD_VIEW;
            h.view_of = VIEW_OF_PARAM;
            h.span = origin->span;
            h.origin = origin;
            h.place.root = sym;
            h.place.written = sym;
            h.place.root_name = p->name;
        }
    } else {
        bool named = g_name_payload;
        g_name_payload = true;
        held = view_argument_hold(origin, &h);
        g_name_payload = named;
    }
    picks_on(scope);
    if (!held) h.origin = NULL;
    hmput(c->view_holds, origin, h);
    at = hmgeti(c->view_holds, origin);
    return held ? &c->view_holds[at].value : NULL;
}

static bool is_call_node(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
           n->kind == IRON_NODE_CONSTRUCT;
}

/* May the event `n` end what the view taken at `origin` reads (the flow
 * asks, for every view made before `n`)? Yes is taken for a call that runs
 * a function it is given or a `drop` or `copy` block that reaches away from
 * its value; the second walk then compares what they change. For a call of
 * a function the code names the answer is the one that walk gives. */
static bool view_hold_may_change(Structural *c, Iron_Node *n, const Hold *h);
static bool lambda_root(const Structural *c, const Place *place);

/* ── A view of a part of an element of a view that has no one name (#2721) ── */

/* `r[0].bytes()`, `r[0].tags.view()` and the same of the variable of a
 * loop over `r` are views of storage inside an element of what `r` is a
 * view of. place_of() names that through `r`, and has no name when `r` is
 * a `var` view that is assigned or given to a `var` parameter, which is a
 * view of one list or another. The flow knows which where the element is
 * named (Iron_ViewLive.element): the view is then held under each of
 * them, as it is held under the one list of a `val` view. */

static const Hold *view_holds_of(Structural *c, const Iron_Node *origin, int *count, bool *made);

/* The flow: the view indexed at `at`, or looped over by `at`, may be the
 * one taken at `origin`. */
static void view_element(void *ctx, Iron_Node *at, Iron_Node *origin, bool part) {
    Structural *c = (Structural *)ctx;
    bool fresh = false;
    if (part) {
        ptrdiff_t p = hmgeti(c->part_elements, (const Iron_Node *)at);
        const Iron_Node **parts = p >= 0 ? c->part_elements[p].value : NULL;
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(parts); k++) known = parts[k] == origin;
        if (!known) {
            arrput(parts, (const Iron_Node *)origin);
            hmput(c->part_elements, (const Iron_Node *)at, parts);
            fresh = true;
        }
    }
    ptrdiff_t i = hmgeti(c->view_elements, (const Iron_Node *)at);
    const Iron_Node **origins = i >= 0 ? c->view_elements[i].value : NULL;
    bool known = false;
    for (int k = 0; !known && k < (int)arrlen(origins); k++) known = origins[k] == origin;
    if (!known) {
        arrput(origins, (const Iron_Node *)origin);
        hmput(c->view_elements, (const Iron_Node *)at, origins);
        fresh = true;
    }
    if (!fresh) return;
    /* What was named with fewer of them is named again. */
    for (int k = 0; k < (int)hmlen(c->views_named); k++) arrfree(c->views_named[k].value);
    hmfree(c->views_named);
    c->views_named = NULL;
    c->elements_placed = false;
    hmfree(c->may_change);
    hmfree(c->told_live);
    hmfree(c->told_given);
    c->may_change = NULL;
    c->told_live = NULL;
    c->told_given = NULL;
}

/* A place as a number: the same for two places equal_place() takes for one
 * (a root is one declaration and one name, a step is its text). */
static uint64_t place_hash(const Place *p) {
    uint64_t h = 0xcbf29ce484222325ull;
    const char *name = p->root && p->root->name ? p->root->name : p->root_name;
    for (const char *q = name ? name : ""; *q; q++) h = (h ^ (uint64_t)(unsigned char)*q) * 0x100000001b3ull;
    h = (h ^ (uint64_t)p->depth) * 0x100000001b3ull;
    h = (h ^ (uint64_t)p->stored ^ ((uint64_t)p->within << 8)) * 0x100000001b3ull;
    for (int i = 0; i < p->depth; i++) {
        for (const char *q = p->path[i]; *q; q++)
            h = (h ^ (uint64_t)(unsigned char)*q) * 0x100000001b3ull;
        h = (h ^ 0x2full) * 0x100000001b3ull;
    }
    return h;
}

/* Adds a place the set does not hold yet. True when it was added. */
static bool place_add(PlaceSet *out, const Place *p) {
    uint64_t h = place_hash(p);
    ptrdiff_t at = hmgeti(out->seen, h);
    if (at >= 0) {
        const Place *first = &out->items[out->seen[at].value];
        if (equal_place(first, p) && first->stored == p->stored && first->within == p->within)
            return false;
        /* Two places of one number: the whole set is read. */
        for (int i = 0; i < (int)arrlen(out->items); i++)
            if (equal_place(&out->items[i], p) && out->items[i].stored == p->stored &&
                out->items[i].within == p->within)
                return false;
    } else {
        hmput(out->seen, h, (int)arrlen(out->items));
    }
    arrput(out->items, *p);
    return true;
}

static void places_free(PlaceSet *set) {
    arrfree(set->items);
    hmfree(set->seen);
    set->items = NULL;
    set->seen = NULL;
}

/* A place with one more step, as place_of() takes it. */
static bool place_step(const Place *from, const char *step, bool grows, PlaceSet *out) {
    Place p = *from;
    place_push(&p, step, grows, PLACE_WRITTEN);
    place_grown(&p);
    return place_add(out, &p);
}

static void places_step(const PlaceSet *sub, const char *step, bool grows, PlaceSet *out) {
    for (int i = 0; i < (int)arrlen(sub->items); i++) place_step(&sub->items[i], step, grows, out);
}

static bool view_is_part(const Hold *h);

/* The node `node` may be an element of the view `h`, a view of a part:
 * one that came out of a call which may have returned a view of something
 * under what it was given (`r = tags_of(g)` on one path, #2547). Where
 * such an element lies is not known, only that it is under the place of
 * the hold: a view taken through it is held there, and on everything
 * under it. True when the hold is new for the node. */
static bool element_parts_add(Structural *c, const Iron_Node *node, const Hold *h) {
    ptrdiff_t at = hmgeti(c->element_parts, node);
    Hold *parts = at >= 0 ? c->element_parts[at].value : NULL;
    for (int i = 0; i < (int)arrlen(parts); i++)
        if (parts[i].view_of == h->view_of && parts[i].whole == h->whole &&
            equal_place(&parts[i].place, &h->place) && parts[i].place.stored == h->place.stored &&
            parts[i].place.within == h->place.within)
            return false;
    Hold part = *h;
    part.owns = true;
    arrput(parts, part);
    hmput(c->element_parts, node, parts);
    return true;
}

/* The elements of the view that `at` indexes or loops over: an element of
 * each list, array or view parameter it may be a view of. Read from a
 * table of every such `at` of the function, which is filled until nothing
 * is added: a view that is made from an element of itself
 * (`r = r[0].subs.view()` in a loop) has origins that name themselves,
 * and each round adds a step to a place, which is cut in the end. So
 * such a view is named as deep as that and is somewhere under there from
 * then on. */
static void element_places(Structural *c, const Iron_Node *at, PlaceSet *out) {
    if (!c->elements_placed) {
        /* (Set first: the holds of an origin ask for the table as it is.
         * What it held for fewer pairs stays: a pair only adds places.) */
        c->elements_placed = true;
        c->placing_elements = true;
        for (bool added = true; added;) {
            added = false;
            for (int i = 0; i < (int)hmlen(c->view_elements); i++) {
                const Iron_Node *node = c->view_elements[i].key;
                ptrdiff_t at_node = hmgeti(c->element_places, node);
                PlaceSet known = { NULL, NULL };
                if (at_node >= 0) known = c->element_places[at_node].value;
                bool more = false;
                ptrdiff_t at_parts = hmgeti(c->part_elements, node);
                const Iron_Node **parts = at_parts >= 0 ? c->part_elements[at_parts].value : NULL;
                for (int k = 0; k < (int)arrlen(c->view_elements[i].value); k++) {
                    int count;
                    bool made, part_of = false;
                    for (int q = 0; !part_of && q < (int)arrlen(parts); q++)
                        part_of = parts[q] == c->view_elements[i].value[k];
                    const Hold *holds = view_holds_of(c, c->view_elements[i].value[k], &count, &made);
                    for (int b = 0; b < count; b++) {
                        Hold as_part = holds[b];
                        if (part_of) hold_part(&as_part);
                        const Hold *h = &as_part;
                        if (view_is_part(h)) {
                            /* (No place: element_parts.) */
                            if (!h->place.behind && element_parts_add(c, node, h)) added = true;
                            continue;
                        }
                        bool grows = h->view_of == VIEW_OF_LIST || h->view_of == VIEW_OF_PARAM;
                        if (!grows && h->view_of != VIEW_OF_BOUNDED && h->view_of != VIEW_OF_FIXED)
                            continue;
                        /* (A list behind a handle that has no name is no
                         * source of a view that is bound: E0370.) */
                        if (h->place.behind) continue;
                        if (!place_step(&h->place, ELEMENT, grows, &known)) continue;
                        /* (The table has the set as it is now: the holds
                         * of the next origin may read it.) */
                        hmput(c->element_places, node, known);
                        more = true;
                    }
                    if (made) arrfree(holds);
                }
                if (more) added = true;
            }
        }
        c->placing_elements = false;
    }
    ptrdiff_t i = hmgeti(c->element_places, at);
    if (i < 0) return;
    const Place *places = c->element_places[i].value.items;
    for (int k = 0; k < (int)arrlen(places); k++) place_add(out, &places[k]);
}

/* The places `e` may be, with `e` a path of fields and elements from an
 * element of a view the flow has named: what place_of() gives when the
 * view has one name, for each view it may be. Nothing for any other
 * expression. Appended to `out` (stb_ds). */
static void named_places(Structural *c, const Iron_Node *e, PlaceSet *out) {
    if (!e) return;
    PlaceSet sub = { NULL, NULL };
    if (e->kind == IRON_NODE_IDENT) {
        /* The variable of a loop: an element of what the loop is over
         * (loop_variable_place). */
        const Iron_Ident *id = (const Iron_Ident *)e;
        const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_FOR || !id->name) return;
        const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
        if (fs->is_comptime || !fs->iterable || !fs->var_name || fs->var_name2 ||
            strcmp(fs->var_name, id->name) != 0)
            return;
        const Iron_Type *t = expr_type(fs->iterable);
        if (!t || (!is_view(t) && t->kind != IRON_TYPE_ARRAY)) return;
        const Iron_Type *elem = is_view(t) ? t->view.elem : t->array.elem;
        if (is_handle(elem) || (elem && elem->kind == IRON_TYPE_NULLABLE)) return;
        if (is_view(t)) {
            element_places(c, d, out);
        } else {
            named_places(c, fs->iterable, &sub);
            places_step(&sub, ELEMENT, t->array.size < 0, out);
        }
    } else if (e->kind == IRON_NODE_INDEX) {
        const Iron_Node *list = ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *ot = list ? expr_type(list) : NULL;
        if (!ot) return;
        if (is_view(ot)) {
            element_places(c, e, out);
        } else {
            if (ot->kind != IRON_TYPE_ARRAY) return;
            named_places(c, list, &sub);
            places_step(&sub, ELEMENT, ot->array.size < 0, out);
        }
    } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        const Iron_Type *ot = fa->object ? expr_type(fa->object) : NULL;
        if (!ot || !fa->field) return;
        if (fa->object->kind != IRON_NODE_IDENT) {
            /* An object stored in place, and nothing else (place_of). */
            while (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
            if (!ot || ot->kind != IRON_TYPE_OBJECT) return;
        }
        named_places(c, fa->object, &sub);
        places_step(&sub, fa->field, false, out);
    }
    /* (Place.within, as place_of() has it. A place that is in the set twice
     * for it is held twice.) */
    if (holds_one_of(e, expr_type(e)))
        for (int i = 0; i < (int)arrlen(out->items); i++)
            out->items[i].within = place_is_cut(&out->items[i]) ? STORED_FAR
                                                                : out->items[i].depth + 1;
    places_free(&sub);
}

/* The holds of the views of a part that `e` may lie under, with `e` a
 * path as named_places() reads it: those of the element of a view the
 * path starts at (element_parts). Appended to `*out` (stb_ds) as holds of
 * the view taken at `origin`. */
static void named_parts(Structural *c, const Iron_Node *e, const Iron_Node *origin, Hold **out) {
    const Iron_Node *leaf = NULL;
    for (int steps = 0; e && !leaf && steps < 64; steps++) {
        if (e->kind == IRON_NODE_IDENT) {
            const Iron_Ident *id = (const Iron_Ident *)e;
            const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
            if (!d || d->kind != IRON_NODE_FOR) return;
            const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
            const Iron_Type *t = fs->iterable ? expr_type(fs->iterable) : NULL;
            if (!t) return;
            if (is_view(t)) leaf = d;
            else if (t->kind == IRON_TYPE_ARRAY) e = fs->iterable;
            else return;
        } else if (e->kind == IRON_NODE_INDEX) {
            const Iron_Node *list = ((const Iron_IndexExpr *)e)->object;
            const Iron_Type *ot = list ? expr_type(list) : NULL;
            if (!ot) return;
            if (is_view(ot)) leaf = e;
            else if (ot->kind == IRON_TYPE_ARRAY) e = list;
            else return;
        } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else {
            return;
        }
    }
    if (!leaf) return;
    /* (Fills the table.) */
    PlaceSet unused = { NULL, NULL };
    element_places(c, leaf, &unused);
    places_free(&unused);
    ptrdiff_t at = hmgeti(c->element_parts, leaf);
    const Hold *parts = at >= 0 ? c->element_parts[at].value : NULL;
    for (int i = 0; i < (int)arrlen(parts); i++) {
        Hold h = parts[i];
        h.origin = origin;
        h.span = origin->span;
        arrput(*out, h);
    }
}

/* The holds of the view taken at `origin`, which has no hold of its own
 * (view_hold): one under each view the flow has named on the way to it.
 * NULL when there is none. Kept until the flow names another. */
static const Hold *view_holds_named(Structural *c, const Iron_Node *origin) {
    if (!hmlen(c->view_elements) || origin->kind == IRON_NODE_PARAM) return NULL;
    bool top = !c->placing_elements;
    ptrdiff_t at = top ? hmgeti(c->views_named, origin) : -1;
    if (at >= 0) return c->views_named[at].value;
    const Iron_Node *src = is_view(expr_type(origin)) ? view_origin_of(origin, true, NULL) : origin;
    const Iron_Type *t = src ? expr_type(src) : NULL;
    if (!t || is_view(t)) return NULL;
    PlaceSet places = { NULL, NULL };
    Hold *holds = NULL;
    named_places(c, src, &places);
    for (int i = 0; i < (int)arrlen(places.items); i++) {
        Hold h;
        memset(&h, 0, sizeof(h));
        h.kind = HOLD_VIEW;
        h.span = origin->span;
        h.origin = origin;
        h.place = places.items[i];
        if (view_hold_by_type(t, &h)) arrput(holds, h);
    }
    places_free(&places);
    named_parts(c, src, origin, &holds);
    /* (While the table of element_places() is filled the answer is not
     * the last one.) */
    if (top) hmput(c->views_named, origin, holds);
    return holds;
}

/* The holds of the view taken at `origin`, which names a view that has no
 * one list (`v[0].note.bytes()` with `v` a `var` view that was given
 * another view): its hold under each view the name may be. Kept. */
typedef struct { Hold *holds; } ReadHolds;

static void view_hold_read(void *ctx, Iron_Node *origin) {
    ReadHolds *r = (ReadHolds *)ctx;
    Hold h;
    /* (The first reading, with no name read as a view, lists the names.) */
    bool named = g_name_payload;
    g_name_payload = true;
    bool held = view_argument_hold(origin, &h);
    g_name_payload = named;
    if (!held || (int)arrlen(g_picks) <= g_pick_base) return;
    for (int i = 0; i < (int)arrlen(r->holds); i++)
        if (r->holds[i].view_of == h.view_of && equal_place(&r->holds[i].place, &h.place)) return;
    arrput(r->holds, h);
}

static const Hold *view_holds_read(Structural *c, const Iron_Node *origin) {
    if (origin->kind == IRON_NODE_PARAM) return NULL;
    ptrdiff_t at = hmgeti(c->views_read, origin);
    if (at < 0) {
        ReadHolds r = { NULL };
        read_site(c->decl, view_hold_read, &r, (Iron_Node *)origin, NULL);
        hmput(c->views_read, origin, r.holds);
        at = hmgeti(c->views_read, origin);
    }
    return c->views_read[at].value;
}

/* Two holds of the view taken at one origin that say the same: whatever is
 * asked of one is answered as it is for the other. */
static bool same_view_hold(const Hold *a, const Hold *b) {
    const Place *p = &a->place, *q = &b->place;
    if (p->root != q->root || p->depth != q->depth || p->root_is_handle != q->root_is_handle ||
        p->root_is_list_handle != q->root_is_list_handle || p->root_is_rc != q->root_is_rc ||
        p->written != q->written || p->stored != q->stored || p->within != q->within ||
        p->through_shared != q->through_shared || p->behind != q->behind ||
        p->behind_fresh != q->behind_fresh || p->object != q->object || p->lent != q->lent ||
        p->arm != q->arm || p->arm_depth != q->arm_depth || p->part.from != q->part.from ||
        p->part.past != q->part.past || p->part.elem != q->part.elem)
        return false;
    for (int i = 0; i < p->depth; i++)
        if (strcmp(p->path[i], q->path[i]) != 0) return false;
    return a->kind == b->kind && a->fixed == b->fixed && a->iterator == b->iterator &&
           a->is_table == b->is_table && a->plain == b->plain && a->elem == b->elem &&
           a->lambda_depth == b->lambda_depth && a->far == b->far &&
           a->elements_only == b->elements_only && a->view_of == b->view_of &&
           a->whole == b->whole && a->owns == b->owns && a->origin == b->origin &&
           a->lent == b->lent && a->under == b->under && a->view_loop == b->view_loop &&
           a->view_run == b->view_run && a->round == b->round && a->kept == b->kept;
}

/* The hold `h`, when the root of its place is the view parameter of a
 * lambda that is given views (lambda_views): the same under each of them,
 * appended to `*out` (stb_ds); `h` itself otherwise. A view a lambda is
 * given may be the view parameter of the lambda that calls it
 * (`val k = func(q2: View[T]) { f(q2) }`), which is each view that one is
 * given in turn (#2547). `way` (stb_ds) holds the parameters gone through:
 * a lambda bound to a `val` cannot call itself, so none comes twice, and
 * one that did is left as it is. */
static void holds_under_given(Structural *c, const Hold *h, Hold **out, const Iron_Node ***way) {
    const Iron_Node *param = h->place.root ? (const Iron_Node *)h->place.root->decl_node : NULL;
    ptrdiff_t at = param && hmlen(c->lambda_views) ? hmgeti(c->lambda_views, param) : -1;
    for (int i = 0; at >= 0 && i < (int)arrlen(*way); i++)
        if ((*way)[i] == param) at = -1;
    if (at < 0) {
        for (int i = 0; i < (int)arrlen(*out); i++)
            if ((*out)[i].view_of == h->view_of && (*out)[i].whole == h->whole &&
                (*out)[i].owns == h->owns && equal_place(&(*out)[i].place, &h->place))
                return;
        arrput(*out, *h);
        return;
    }
    /* Under the parameter of the calling lambda too, as before: a change
     * written through that name is compared with it. A hold that is there
     * already was followed when it was put there: a chain of n lambdas that
     * each hand their view parameter on has 2^n ways through it, since the
     * parameter of each is given the view of every lambda around it, and
     * all of them end at the same holds (#3060). */
    if (arrlen(*way) > 0) {
        for (int i = 0; i < (int)arrlen(*out); i++)
            if (same_view_hold(&(*out)[i], h)) return;
        arrput(*out, *h);
    }
    arrput(*way, param);
    const Hold *given = c->lambda_views[at].value;
    for (int i = 0; i < (int)arrlen(given); i++) {
        Hold u = *h;
        if (view_of_param(h->view_of) && h->place.depth == 0) {
            /* The parameter itself: the view it was given. */
            u = given[i];
            u.origin = h->origin;
            u.span = h->span;
            if (h->view_of == VIEW_OF_PARAM_PART) hold_part(&u);
        } else if (view_is_part(&given[i])) {
            /* Under a view of a part: somewhere under the place, as that
             * is. */
            u = given[i];
            u.origin = h->origin;
            u.span = h->span;
            u.owns = true;
        } else if (!place_under_given(&given[i], h->place.path, h->place.depth, h->place.stored,
                                      h->place.within, &u.place)) {
            continue;
        }
        holds_under_given(c, &u, out, way);
    }
    (void)arrpop(*way);
}

/* The holds the view taken at `origin` stands for. One, its own
 * (view_hold), but for the view parameter of a lambda that a callee gives
 * a view to (lambda_views): the views it is given, and for a view of a
 * place under such a parameter (`v[0].list.view()`) that place under each
 * of them; and for a view of a part of an element of a view that has no
 * one name, that part under each view it may be (view_holds_named).
 * `*made` is set when the result is an stb_ds array to free. */
static const Hold *view_holds_of(Structural *c, const Iron_Node *origin, int *count, bool *made) {
    *made = false;
    /* The view parameter of a lambda that is read with its arguments is the
     * view it is given there, and nothing where no such reading is made
     * (#2677). */
    for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--) {
        if (g_subst[i].param != origin) continue;
        if (g_subst[i].none || !g_subst[i].view) break;
        static _Thread_local Hold given_view;
        memset(&given_view, 0, sizeof(given_view));
        given_view.kind = HOLD_VIEW;
        given_view.place = g_subst[i].place;
        given_view.view_of = g_subst[i].view_of;
        given_view.owns = g_subst[i].owns;
        given_view.elem = g_subst[i].elem;
        given_view.span = g_subst[i].span;
        *count = 1;
        return &given_view;
    }
    ptrdiff_t at = hmlen(c->lambda_views) ? hmgeti(c->lambda_views, origin) : -1;
    if (at >= 0) {
        /* Each view it is given; one that is the view parameter of the
         * lambda that calls this one is each view that one is given. */
        const Hold *given = c->lambda_views[at].value;
        bool handed = false;
        for (int i = 0; !handed && i < (int)arrlen(given); i++)
            handed = given[i].place.root && given[i].place.root->decl_node &&
                     hmgeti(c->lambda_views, (const Iron_Node *)given[i].place.root->decl_node) >= 0;
        if (!handed) {
            *count = (int)arrlen(given);
            return given;
        }
        Hold *each = NULL;
        const Iron_Node **way = NULL;
        arrput(way, origin);
        for (int i = 0; i < (int)arrlen(given); i++) holds_under_given(c, &given[i], &each, &way);
        arrfree(way);
        *count = (int)arrlen(each);
        *made = true;
        return each;
    }
    const Hold *h = view_hold(c, origin);
    /* No hold of its own, or one that is rooted at the variable of a loop
     * place_of() could not place in what the loop is over: such a variable
     * is a name for nothing a function changes. */
    bool at_variable = h && h->place.root && h->place.root->decl_node &&
                       h->place.root->decl_node->kind == IRON_NODE_FOR;
    if (!h || (at_variable && hmlen(c->view_elements))) {
        const Hold *named = view_holds_named(c, origin);
        if (!named && !h) {
            named = view_holds_read(c, origin);
            *count = (int)arrlen(named);
            return named;
        }
        if (!named) {
            *count = 1;
            return h;
        }
        *count = (int)arrlen(named);
        /* Kept by views_named, but while the table of elements is filled. */
        *made = named && c->placing_elements;
        return named;
    }
    *count = h ? 1 : 0;
    if (!h || !hmlen(c->lambda_views) || !h->place.root || !h->place.root->decl_node) return h;
    at = hmgeti(c->lambda_views, (const Iron_Node *)h->place.root->decl_node);
    if (at < 0) return h;
    Hold *under = NULL;
    const Iron_Node **way = NULL;
    holds_under_given(c, h, &under, &way);
    arrfree(way);
    *count = (int)arrlen(under);
    *made = true;
    return under;
}

/* The hold `h` of a view of a payload as it is while the arm runs, which
 * holds the subject: on the binding, a name of its own (Place.arm). False
 * when nothing a function can do ends such a view. */
static bool hold_in_arm(const Hold *h, Hold *out) {
    const Place *p = &h->place;
    *out = *h;
    memset(&out->place, 0, sizeof(out->place));
    out->place.root = p->arm;
    out->place.written = p->arm;
    out->place.root_name = p->arm->name;
    for (int i = p->arm_depth; i < p->depth; i++) out->place.path[out->place.depth++] = p->path[i];
    if (p->stored > p->arm_depth)
        out->place.stored = p->stored == STORED_FAR ? STORED_FAR : p->stored - p->arm_depth;
    if (p->within > p->arm_depth)
        out->place.within = p->within == STORED_FAR ? STORED_FAR : p->within - p->arm_depth;
    return h->view_of != VIEW_OF_FIXED || h->owns || out->place.stored > 0 || out->place.within > 0;
}

/* Is `origin` an argument that is held for the view its call hands out? */
static bool lent_argument(const Structural *c, const Iron_Node *origin) {
    return hmlen(c->lent_args) > 0 && hmgeti(((Structural *)c)->lent_args, origin) >= 0;
}

/* What a call holds that is given the address of bytes in an element of the
 * view `h`: the element as it lies there, which a reverse() or a sort()
 * leaves to another one. The view itself goes on, and every other change
 * under it is a change under `h`. */
static bool element_held(const Hold *h, Hold *element) {
    if (h->turned || h->kept ||
        (h->view_of != VIEW_OF_LIST && h->view_of != VIEW_OF_FIXED && h->view_of != VIEW_OF_PARAM))
        return false;
    *element = *h;
    element->turned = TURNED_ELEMENT;
    element->owns = true;
    return true;
}

typedef struct { Structural *c; const Hold *h; bool may; } MayAsk;

static void may_change_site(void *ctx, Iron_Node *n) {
    MayAsk *ask = (MayAsk *)ctx;
    if (!ask->may) ask->may = view_hold_may_change(ask->c, n, ask->h);
}

static bool view_may_change(void *ctx, Iron_Node *n, Iron_Node *origin, bool part) {
    Structural *c = (Structural *)ctx;
    /* (An assignment changes what it names in every program, also in one
     * with no `drop` or `copy` block: a library has no prelude.) */
    if (!is_call_node(n) && n->kind != IRON_NODE_ASSIGN && !c->blocks) return false;
    /* The flow asks again on every pass and for every binding that has the
     * value. The answer is the same until it names another view on the
     * way to an element (view_element), and a view of a part of such an
     * element, or one a lambda was given by another lambda, may stand for
     * many holds: kept. */
    MayChange asked = { { n, origin, part }, false };
    ptrdiff_t at = hmgeti(c->may_change, asked.key);
    if (at >= 0) return c->may_change[at].value;
    int count;
    bool made, may = false;
    const Hold *holds = view_holds_of(c, origin, &count, &made);
    for (int i = 0; !may && i < count; i++) {
        Hold h = holds[i];
        if (part) hold_part(&h);
        h.turned = lent_argument(c, origin) ? TURNED_ARGUMENT : TURNED_NOT;
        /* (For each view a name of the event may be: read_site.) */
        MayAsk ask = { c, &h, false };
        read_site(c->decl, may_change_site, &ask, n, NULL);
        may = ask.may;
        /* (Which of the two it is held on is known where it is read.) */
        Hold in_arm;
        if (!may && h.place.arm && hold_in_arm(&h, &in_arm)) {
            ask.h = &in_arm;
            read_site(c->decl, may_change_site, &ask, n, NULL);
            may = ask.may;
        }
        Hold element;
        if (may || !c->in_element || !element_held(&h, &element)) continue;
        ask.h = &element;
        read_site(c->decl, may_change_site, &ask, n, NULL);
        may = ask.may;
    }
    if (made) arrfree(holds);
    hmput(c->may_change, asked.key, may);
    return may;
}

/* May one of these `drop` and `copy` blocks change something away from the
 * value it is of? */
static bool blocks_reach_far(Structural *c, const Iron_Node *const *blocks, int count) {
    bool far = false;
    for (int b = 0; !far && b < count; b++) {
        if (blocks[b] == c->decl || !effect_decl(blocks[b])) continue;
        const Effect *effects = effects_of(blocks[b]);
        for (int i = 0; !far && i < (int)arrlen(effects); i++) far = effect_is_far(&effects[i]);
        effects = routed_of(blocks[b]);
        for (int i = 0; !far && i < (int)arrlen(effects); i++) far = effect_is_far(&effects[i]);
        if (!far) far = iron_borrow_operand_function_runs_unknown(c->summaries, blocks[b]);
    }
    return far;
}

/* Iron_ViewLive.may_end: the second walk compares what the blocks change
 * with the view. */
static bool view_may_end(void *ctx, const Iron_ViewEnd *end) {
    return blocks_reach_far((Structural *)ctx, end->blocks, end->block_count);
}

/* Iron_ViewLive.kept. For the function that is checked only: read for its
 * callers it is an error of the checked modes itself. */
static void view_kept(void *ctx, const Iron_Node *n, const Iron_Node ***blocks) {
    Structural *c = (Structural *)ctx;
    if (!c->fn) return;
    if (!c->kept_read) {
        c->kept_read = true;
        iron_borrow_kept_operands(c->fn, c->summaries, c->arena, c->diags, &c->kept_operands);
    }
    for (int i = 0; i < (int)arrlen(c->kept_operands); i++)
        if (c->kept_operands[i].op == n) iron_borrow_blocks_of_kept(c->kept_operands[i].operand, blocks);
}

static bool view_hold_may_change(Structural *c, Iron_Node *n, const Hold *h) {
    bool call = is_call_node(n);
    if (c->blocks) {
        const Iron_Node **blocks = NULL;
        iron_borrow_blocks_at(n, c->read_in_place, &blocks);
        iron_borrow_blocks_replaced(c->decl, n, &blocks);
        bool far = blocks_reach_far(c, blocks, (int)arrlen(blocks));
        arrfree(blocks);
        if (far) return true;
    }
    if (n->kind == IRON_NODE_ASSIGN || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CALL) {
        /* A statement of the function itself: a change the view check did
         * not see (it compares the names as they are written), and a
         * change under another root, which is a clash for the callers. */
        int count = (int)arrlen(c->holds), barrier = c->barrier;
        c->barrier = count;
        arrput(c->holds, *h);
        c->probing = true;
        c->probe_hit = false;
        direct_change(c, n);
        c->probing = false;
        arrsetlen(c->holds, count);
        c->barrier = barrier;
        if (c->probe_hit) return true;
    }
    /* A function value of an origin the code does not show is run: the
     * second walk says whether it reaches what the view reads. */
    if (runs_unknown(c, n)) {
        Effect a;
        if (unknown_reaches(c, h)) return true;
        if (c->collect && c->later == 0 &&
            (held_effect(h, c->decl, &a) || lambda_root(c, &h->place)))
            return true;
    }
    if (!call) return false;
    if (n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->desugared) return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(n, &receiver, &args, &arg_count);
    for (int i = 0; i < arg_count; i++)
        if (args[i] && (lambda_given(args[i]) || function_value(args[i]))) return true;
    if (n->kind == IRON_NODE_CALL && called_lambda(((const Iron_CallExpr *)n)->callee))
        return true;
    /* A function this function was given, run here or handed to a callee:
     * what it changes the callers know (Clash.runs). */
    {
        Effect a;
        bool given = n->kind == IRON_NODE_CALL &&
                     fn_param_index(c->decl, ((const Iron_CallExpr *)n)->callee) >= 0;
        for (int i = 0; !given && i < arg_count; i++)
            given = args[i] && fn_param_index(c->decl, args[i]) >= 0;
        if (given && c->collect && held_effect_run(h, c->decl, &a)) return true;
        /* (Of a parameter of a lambda: some place where the lambda is run,
         * which the second walk names, #2966.) */
        if (given && c->collect && lambda_root(c, &h->place)) return true;
        /* It is given a place of this function's own that the view is of:
         * the callers know what it does there (Clash.held, #2666). */
        for (int i = 0; given && c->collect && i < arg_count; i++) {
            Place p;
            const Iron_Node *arg = args[i];
            if (arg && arg->kind == IRON_NODE_UNARY &&
                ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                arg = ((const Iron_UnaryExpr *)arg)->operand;
            if (arg && place_of(arg, &p) && same_root(&p, &h->place)) return true;
        }
        /* In a lambda that runs later no caller is asked (the second walk
         * knows where the call is written: later_runs_given). */
        if (given && unknown_reaches(c, h)) return true;
    }
    const Iron_Node *callee = target_of(c->summaries, n);
    if (!callee) return iron_borrow_field_call(c->summaries, n) != NULL;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, callee);
    if (s && s->calls_field) return true;
    /* What the callee changes, and what it changes through an interface
     * (for a call through one, the callee is the signature and that is what
     * its implementations change). */
    const Effect *own_effects = effects_of(callee), *routed = routed_of(callee);
    int own_count = (int)arrlen(own_effects);
    for (int i = 0; i < own_count + (int)arrlen(routed); i++) {
        const Effect *e = i < own_count ? &own_effects[i] : &routed[i - own_count];
        if (e->root == ROOT_SHARED) {
            if (h->elem && shared_held(h) && iron_type_equals(h->elem, e->elem)) return true;
            continue;
        }
        Place place;
        bool table;
        if (!effect_lands(e, n, callee, &place, &table)) continue;
        if (view_hit(e, &place, table, h)) return true;
        /* Two roots the callers can name: a clash of this function. */
        Effect a, b;
        if (c->collect && !e->handle && !same_root(&place, &h->place) &&
            held_effect(h, c->decl, &a) && place_effect(&place, c->decl, &b))
            return true;
        /* Two roots of which one is a parameter of a lambda: one place where
         * the lambda is run with it (#2677). The second walk says. */
        if (!e->handle && !same_root(&place, &h->place) &&
            (lambda_root(c, &place) || lambda_root(c, &h->place)))
            return true;
    }
    /* What it changes through a function it gives by name (Clash.changed). */
    const Clash *theirs = gives_by_value(callee) ? clashes_of(callee) : NULL;
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *k = &theirs[i];
        Place place;
        bool table;
        if (!k->changed || !effect_place(&k->change, n, callee, &place, &table)) continue;
        if (view_hit(&k->change, &place, table, h)) return true;
        Effect a, b;
        if (c->collect && !k->change.handle && !same_root(&place, &h->place) &&
            held_effect(h, c->decl, &a) && place_effect(&place, c->decl, &b))
            return true;
    }
    return false;
}

/* MayChange.part of what the flow tells: a view of the payload of a `match`
 * is told of twice when it is read in its arm and after it. */
static uintptr_t told_as(bool part, bool past) { return (uintptr_t)part | (uintptr_t)past << 1; }

/* `h` is held in `*live`, the holds of what happens at `n`. */
static void hold_live(Structural *c, const Iron_Node *n, const Hold *h, bool lent, bool under,
                      bool copied, Hold **live) {
    Hold *held = *live;
    for (int i = 0; i < (int)arrlen(held); i++) {
        if (held[i].origin != h->origin || held[i].view_of != h->view_of ||
            held[i].turned != h->turned ||
            !equal_place(&held[i].place, &h->place))
            continue;
        /* Read after the call as well: that is what is said. */
        if (!lent) held[i].lent = false;
        if (under) held[i].under = true;
        if (!copied) held[i].copied = false;
        return;
    }
    arrput(held, *h);
    arrlast(held).lent = lent;
    arrlast(held).under = under;
    arrlast(held).copied = copied;
    arrlast(held).kept = view_in_round(h, n) || captured_copy(c->decl, h->origin);
    *live = held;
}

/* Adds the holds of the views made at `origin` to `*live`, those that are
 * read after what happens at `n`. One of the payload of a `match` that is
 * read while the arm runs (`past` is not set) reads what the arm keeps,
 * whatever happens to the subject: it is held on the binding alone
 * (hold_in_arm), and what a checked build says about a change of the subject
 * is the operand rule's (E0377). */
static void add_live_holds(Structural *c, const Iron_Node *n, const Iron_Node *origin, bool part,
                           int lent, bool under, bool past, bool copied, Hold **live) {
    int count;
    bool made;
    const Hold *may_be = view_holds_of(c, origin, &count, &made);
    for (int b = 0; b < count; b++) {
        /* (The second walk says which of them the event changes.) */
        Hold as_part = may_be[b], element;
        if (part) hold_part(&as_part);
        as_part.turned = lent_argument(c, origin) ? TURNED_ARGUMENT : TURNED_NOT;
        const Hold *h = &as_part;
        Hold in_arm;
        if (h->place.arm && !past) {
            if (!hold_in_arm(h, &in_arm)) continue;
            h = &in_arm;
        }
        hold_live(c, n, h, lent != 0, under, copied, live);
        /* (The element is given by its address: it is read where it lies.) */
        if (lent == 2 && element_held(h, &element))
            hold_live(c, n, &element, true, under, false, live);
    }
    if (made) arrfree(may_be);
}

/* Iron_ViewLive.live_end. */
static void view_end_is_live(void *ctx, const Iron_ViewEnd *end, Iron_Node *origin, bool part,
                             bool lent, bool under, bool past, bool copied) {
    Structural *c = (Structural *)ctx;
    ptrdiff_t at = hmgeti(c->views_ended, end->at);
    EndHolds *ends = at >= 0 ? c->views_ended[at].value : NULL;
    int i = 0;
    while (i < (int)arrlen(ends) && ends[i].end != end) i++;
    if (i == (int)arrlen(ends)) {
        EndHolds one = { end, NULL };
        arrput(ends, one);
    }
    add_live_holds(c, end->at, origin, part, lent, under, past, copied, &ends[i].holds);
    hmput(c->views_ended, end->at, ends);
}

/* The view taken at `origin` is read after `n`, which may change it. */
static void view_is_live(void *ctx, Iron_Node *n, Iron_Node *origin, bool part, int lent,
                         bool under, bool past, bool copied) {
    Structural *c = (Structural *)ctx;
    /* Told once for a pair, as long as the flow names no other view on
     * the way to an element (the holds of `origin` are then the same). */
    MayChange told = { { n, origin, told_as(part, past) },
                       (unsigned char)(TOLD | (under ? TOLD_UNDER : 0) | (copied ? 0 : TOLD_READ) |
                                       (lent == 2 ? TOLD_ELEMENT : 0)) };
    if (!part && hmlen(c->view_elements)) {
        /* (told again when it is under a pointer, read where it lies,
         * or held as an element, and was not before) */
        unsigned char before = hmget(c->told_live, told.key);
        if ((before | told.value) == before) return;
        hmput(c->told_live, told.key, (unsigned char)(before | told.value));
    }
    ptrdiff_t at = hmgeti(c->views_live, (const Iron_Node *)n);
    Hold *held = at >= 0 ? c->views_live[at].value : NULL;
    add_live_holds(c, n, origin, part, lent, under, past, copied, &held);
    if (held) hmput(c->views_live, (const Iron_Node *)n, held);
}

/* A call of a function value: one this function was given, or one read out
 * of storage (`h.after()`, `fs[i]()`, a `var`). No body is read for it
 * where it is called. Not a lambda bound to a `val` or a function a `val`
 * names, which are read. */
static bool is_value_call(Structural *c, const Iron_Node *call) {
    return value_call_in(c->summaries, call);
}

/* A method of the runtime (`reduce` and the other list stages) that is
 * given a view beside a function: it has no body to read, and it hands
 * the view to the function, so the view is held against that function as
 * one given to a function value is (#2651). */
static bool is_stage_given_view(Structural *c, const Iron_Node *call) {
    if (!stage_list(call, target_of(c->summaries, call))) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    bool view = false, fn = false;
    for (int i = 0; i < mc->arg_count; i++) {
        const Iron_Type *t = mc->args[i] ? expr_type(mc->args[i]) : NULL;
        view = view || is_view(t);
        fn = fn || (t && t->kind == IRON_TYPE_FUNC) ||
             (mc->args[i] && mc->args[i]->kind == IRON_NODE_LAMBDA);
    }
    return view && fn;
}

/* The operand `operand` of `n` may be the view taken at `origin`. Kept for
 * an argument that has no one name (a `var` view that is assigned), which
 * the first walk could not place for the clashes of the callee, and for
 * a view this function gives to a function it was given (Clash.gives). */
static void view_is_given(void *ctx, Iron_Node *n, Iron_Node *operand, Iron_Node *origin,
                          bool part, bool past) {
    Structural *c = (Structural *)ctx;
    if (!is_call_node(n)) return;
    MayChange told = { { operand, origin, told_as(part, past) }, true };
    if (hmlen(c->view_elements)) {
        if (hmgeti(c->told_given, told.key) >= 0) return;
        hmput(c->told_given, told.key, true);
    }
    Hold named;
    /* (Also a view given to a function value read out of storage, and one
     * given beside a function: start_call, #2376.) */
    bool to_given = is_value_call(c, n) || is_stage_given_view(c, n);
    int count;
    bool made;
    const Hold *may_be = view_holds_of(c, origin, &count, &made);
    /* Its own hold and a name: the first walk placed it. */
    bool own = !made && count == 1 && may_be == view_hold(c, origin);
    if (own && !to_given && view_argument_hold(operand, &named)) count = 0;
    for (int b = 0; b < count; b++) {
        Hold as_part = may_be[b];
        if (part) hold_part(&as_part);
        const Hold *h = &as_part;
        Hold in_arm;
        if (h->place.arm && !past) {
            if (!hold_in_arm(h, &in_arm)) continue;
            h = &in_arm;
        }
        ptrdiff_t at = hmgeti(c->views_given, (const Iron_Node *)operand);
        Hold *held = at >= 0 ? c->views_given[at].value : NULL;
        bool known = false;
        for (int i = 0; !known && i < (int)arrlen(held); i++)
            known = held[i].origin == h->origin && held[i].view_of == h->view_of &&
                    equal_place(&held[i].place, &h->place);
        if (known) continue;
        arrput(held, *h);
        hmput(c->views_given, (const Iron_Node *)operand, held);
    }
    if (made) arrfree(may_be);
}

static bool span_in(Iron_Span in, Iron_Span out) {
    if (in.filename != out.filename &&
        (!in.filename || !out.filename || strcmp(in.filename, out.filename) != 0))
        return false;
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.end_line < out.end_line || (in.end_line == out.end_line && in.end_col <= out.end_col);
}

static void hold_live_views(Structural *c, const Hold *held, Hold **holds);

/* The views read after `n` that it may change, appended to `holds`. The
 * flow read the body of a lambda where it is written: a view of the
 * function that is read after that is not one that is read after the
 * lambda ran. Where the lambda runs, the call that runs it holds the views
 * that are live there; with nothing held (Structural.own_views) the views
 * the lambda took itself are the only ones (#2547). */
static void views_live_at(Structural *c, const Iron_Node *n, Hold **holds) {
    ptrdiff_t at = c->view_pass ? hmgeti(c->views_live, n) : -1;
    hold_live_views(c, at >= 0 ? c->views_live[at].value : NULL, holds);
}

static void hold_live_views(Structural *c, const Hold *held, Hold **holds) {
    for (int i = 0; i < (int)arrlen(held); i++) {
        Hold h = held[i];
        if (c->own_views &&
            !span_in(h.origin ? h.origin->span : h.span, c->own_views->span))
            continue;
        h.lambda_depth = c->lambda_depth;
        /* (The flow named it before any lambda was read with its arguments.) */
        subst_place(&h.place);
        arrput(*holds, h);
    }
}


/* What a change does to the source of a held view, for a message: `does`
 * (`adds to or removes from list `gs``) and `of`, what the view is of (`it`
 * when that is what is changed). */
/* A place for a message about a view behind a handle: `x.items`, and for a
 * handle that is known by its type alone, `items` of a `shared Book`. */
static void behind_text(const Place *p, char *buf, size_t size) {
    char name[160];
    if (!p->behind || p->root_name[0] != '(') {
        place_text(p, name, sizeof(name));
        snprintf(buf, size, "`%s`", name);
        return;
    }
    /* "(shared Book)": the type between the brackets. */
    char type[120];
    snprintf(type, sizeof(type), "%.*s", (int)strlen(p->root_name) - 2, p->root_name + 1);
    size_t at = 0;
    name[0] = '\0';
    for (int i = p->root_is_list_handle ? 1 : 0; i < p->depth && at < sizeof(name); i++)
        at += (size_t)snprintf(name + at, sizeof(name) - at,
                               is_element_step(p->path[i]) || at == 0 ? "%s" : ".%s", p->path[i]);
    if (name[0]) snprintf(buf, size, "`%s` of a `%s`", name, type);
    else snprintf(buf, size, "a `%s`", type);
}

static void view_change_text(const Effect *e, const Place *place, const Hold *hold,
                             bool third_person, char *does, size_t does_size, char *of,
                             size_t of_size) {
    char changed_name[160], name[160];
    place_text(&hold->place, name, sizeof(name));
    /* (Through a view that came out of a call: what lies under the place
     * that was given to it has no name.) */
    bool under = place && place->part.from;
    if (place) {
        Place given = *place;
        if (under) given.depth = place->part.from - 1;
        place_text(&given, changed_name, sizeof(changed_name));
    }
    bool same = !place || (!under && may_be_same(place, &hold->place));
    /* Behind a handle that has no name, or behind two handles that may be
     * to one object (#2646): what is changed may be what the view reads. */
    bool may = place && (place->behind || hold->place.behind || one_object(place, &hold->place));
    if (may) {
        /* The change as a place under the root of the view, and the handle
         * it is made through when that is another one. */
        Place shown = *place;
        char through[200], shown_name[200], held_name[200];
        through[0] = '\0';
        if (place_onto(place, &hold->place, &shown)) {
            if (place->behind && place->root_name[0] == '(')
                snprintf(through, sizeof(through), " through another `shared` handle");
            else
                snprintf(through, sizeof(through), " through `%s`", place->root_name);
        } else {
            shown.root_name = hold->place.root_name;
        }
        shown.root_is_list_handle = hold->place.root_is_list_handle;
        behind_text(&shown, shown_name, sizeof(shown_name));
        behind_text(&hold->place, held_name, sizeof(held_name));
        const char *what = e->builder ? "change" : e->reorders ? "reorder" : e->replaced ? "replace" : "add to or remove from";
        if (e->counted || (!may_be_same(&shown, &hold->place) && !e->replaced && !e->builder))
            what = "remove from";
        snprintf(does, does_size, "%s%s %s%s", third_person ? "may " : "", what, shown_name, through);
        if (may_be_same(&shown, &hold->place)) snprintf(of, of_size, "it");
        else snprintf(of, of_size, "%s", held_name);
        return;
    }
    const char *verb;
    if (e->reorders)
        verb = third_person ? "reorders" : "reorder";
    else if (e->builder)
        verb = third_person ? "changes" : "change";
    else if (e->root == ROOT_SHARED)
        verb = third_person ? "may add to or remove from" : "add to or remove from";
    else if (e->replaced)
        verb = third_person ? "replaces" : "replace";
    else if (e->counted || (!same && place && may_hold_element_to(place, &hold->place) && e->shrinks))
        verb = third_person ? "removes from" : "remove from";
    else
        verb = third_person ? "adds to or removes from" : "add to or remove from";
    if (e->root == ROOT_SHARED)
        snprintf(does, does_size, "%s a shared list of this type", verb);
    else
        snprintf(does, does_size, "%s %s`%s`", verb, under ? "something under " : "",
                 place ? changed_name : name);
    if (same && e->root != ROOT_SHARED) snprintf(of, of_size, "it");
    else snprintf(of, of_size, "`%s`", name);
}

static void report_view_change(Structural *c, const Iron_Node *at, const Hold *hold,
                               const Place *place, const Effect *how);

/* ── An element changed under the loop that reads it (#1538) ─────────────── */

/* The variable of a `for` loop over a list or an array is the element as it
 * sits there: a copy of its bytes, which nothing retains. A string, a list,
 * a handle in it is the one the list owns. So while the loop runs, nothing
 * may give back memory the element holds where it is:
 *
 *   - the element is assigned (`xs[i] = v`, `xs.set(i, v)`, `xs[i] += t`),
 *     or a place stored in it is (`xs[i].name = v`), and what was there owned
 *     memory (gives_back);
 *   - a list, a map or a set stored in it is added to, removed from or
 *     replaced (`xs[i].items.push(v)`): the copy has the old buffer;
 *   - a StringBuilder stored in it, or that is the element, is added to,
 *     emptied or finished (`xs[i].sb.push_str(s)`, Effect.builder): the
 *     copy has the address of the buffer the builder left (#2344).
 *
 * Which element is not asked: an index names another element after any
 * change of the order, and the loop variable is some element. What lies
 * behind a growable list inside the element (`xs[i].items[k] = v`) is not in
 * the copy, which reads the buffer the list has now. A number, a Bool or an
 * enum of plain variants written into an element frees nothing.
 *
 * `place` is what is changed; `replaced` and `owned` as in an Effect. */
static bool element_change(const Place *place, bool replaced, bool owned, const Hold *h) {
    if (h->kind != HOLD_FOR || h->is_table) return false;
    if (!may_hold_element_to(&h->place, place)) return false;
    int d = h->place.depth;
    /* Behind a list stored in the element: not in the loop's copy. (Not
     * known when the step to the element is past a cut.) */
    if (!place_is_cut(&h->place) && d < place->depth && place->stored > d + 1) return false;
    return !replaced || owned;
}

/* What an element change does, for a message: `replaces an element of`,
 * `replaces a part of an element of`, `adds to or removes from a list inside
 * an element of`, `changes a StringBuilder inside an element of`. */
static const char *element_change_text(const Place *place, bool replaced, bool table,
                                       bool builder, const Hold *h, bool third_person) {
    bool whole = place->depth == h->place.depth + 1;
    if (builder && whole)
        return third_person ? "changes a StringBuilder that is an element of"
                            : "change a StringBuilder that is an element of";
    if (builder)
        return third_person ? "changes a StringBuilder inside an element of"
                            : "change a StringBuilder inside an element of";
    if (replaced && whole) return third_person ? "replaces an element of" : "replace an element of";
    if (replaced)
        return third_person ? "replaces a part of an element of" : "replace a part of an element of";
    if (table)
        return third_person ? "changes a map or set inside an element of"
                            : "change a map or set inside an element of";
    if (whole)
        return third_person ? "adds to or removes from an element of"
                            : "add to or remove from an element of";
    return third_person ? "adds to or removes from a list inside an element of"
                        : "add to or remove from a list inside an element of";
}

static const char *held_thing(const Hold *h) {
    return h->is_table ? "the map or set" : h->fixed ? "array" : "list";
}

#define ELEMENT_LABEL "iterated here: the loop variable is the element as it sits in the list"
#define ELEMENT_HINT \
    "loop over indices and read the element where it is (`for i in range(xs.len()) { ... xs[i] ... }`)," \
    " collect the changes and apply them after the loop, or loop over a `copy()` of the list"

/* A statement of the function changes an element of a list its own `for`
 * loop is over. `always`: the statement is in the body of that loop, where
 * nothing stops the program at run time (the list does not change), so it
 * is an error of every build (the decision recorded on #1538). */
static void report_element(Structural *c, const Iron_Node *at, const Hold *hold, const Place *place,
                           bool replaced, bool table, bool builder, bool always) {
    if (c->collect || hmgeti(c->reported, at) >= 0) return;
    hmput(c->reported, at, 1);
    if (already_e0370(c, at)) return;
    char name[160], msg[400];
    Place list = hold->place;
    /* `l.lines` for the list behind the handle `l.lines`. */
    if (hold->elements_only && !place_is_cut(&list)) list.depth--;
    place_text(&list, name, sizeof(name));
    if (hold->iterator) {
        char who[120];
        callee_text(hold->iterator, who, sizeof(who));
        snprintf(msg, sizeof(msg), "cannot %s %s `%s` while `%s` iterates it",
                 element_change_text(place, replaced, table, builder, hold, false), held_thing(hold), name,
                 who);
    } else {
        snprintf(msg, sizeof(msg), "cannot %s %s `%s` while a `for` loop over it is running",
                 element_change_text(place, replaced, table, builder, hold, false), held_thing(hold), name);
    }
    if (always)
        iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                     at->span, msg, NULL, hold->span, ELEMENT_LABEL, ELEMENT_HINT);
    else
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      at->span, msg, NULL, hold->span, ELEMENT_LABEL, ELEMENT_HINT);
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

#define MAP_ON_THE_WAY "change the map that lends"

/* Is `place` a map (`table`) that lends what the loop of `hold` reads? */
static bool lends_loop(const Hold *hold, const Place *place, bool table) {
    return table && place && may_hold_element_to(place, &hold->place);
}

/* What a function or a block does to the list or the table of `hold`, for
 * "`f` ... it": `place` is what it changes, or NULL when that has no name. */
static const char *change_does(const Hold *hold, const Place *place, bool replaced, bool table) {
    if (replaced) return "replaces";
    if (lends_loop(hold, place, table)) return "changes the map that lends";
    return hold->is_table ? "changes the entries of" : "adds to or removes from";
}

static void report(Structural *c, const Iron_Node *at, const Hold *hold, const char *what) {
    if (c->collect || hmgeti(c->reported, at) >= 0) return;
    hmput(c->reported, at, 1);
    if (already_e0370(c, at)) return;
    char name[160], msg[320];
    place_text(&hold->place, name, sizeof(name));
    const char *thing = held_thing(hold);
    if (hold->kind == HOLD_FOR && hold->iterator) {
        char label[200], who[120];
        callee_text(hold->iterator, who, sizeof(who));
        snprintf(msg, sizeof(msg), "cannot %s %s `%s` while `%s` iterates it", what, thing, name,
                 who);
        snprintf(label, sizeof(label),
                 hold->far ? "`%s` runs the function it is given in this `for` loop over it"
                           : "given to `%s`, which runs the closure in a `for` loop over it",
                 who);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
            hold->span, label,
            "collect the changes and apply them after the call, or pass a `copy()` of the list");
    } else if (hold->kind == HOLD_FOR) {
        snprintf(msg, sizeof(msg), "cannot %s %s `%s` while a `for` loop over it is running",
                 what, thing, name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
            hold->span, "iterated here",
            "collect the changes and apply them after the loop, or loop over a `copy()` of it"
            " or over indices with `while`");
    } else {
        snprintf(msg, sizeof(msg),
                 "cannot %s list `%s` while a pointer to one of its elements is in use", what,
                 name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
            hold->span, "this element is borrowed until the call returns",
            "make the change before or after the call, or pass a copy of the element");
    }
}

/* A statement of a lambda that runs during a call changes the source of a
 * view that is read after the call. */
static void report_view_change(Structural *c, const Iron_Node *at, const Hold *hold,
                               const Place *place, const Effect *how) {
    if (view_reported(c, at, hold) || already_e0370(c, at)) return;
    char does[240], of[200], msg[480];
    view_change_text(how, place, hold, false, does, sizeof(does), of, sizeof(of));
    snprintf(msg, sizeof(msg), "cannot %s while a view of %s is in use", does, of);
    view_door(c, hold, at)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span,
                                  msg, NULL, hold->span, view_label(hold), view_hint(hold));
}

/* Is `place` rooted at a parameter of a lambda of the function walked that
 * stands for a place where the lambda is run (subst_push)? */
static bool lambda_root(const Structural *c, const Place *place) {
    const Iron_Node *d = place->root ? place->root->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_PARAM) return false;
    const Iron_Param *p = (const Iron_Param *)d;
    if (!p->is_var && !is_handle(p->resolved_type) && !is_view(p->resolved_type) &&
        !lends_builder(p->resolved_type, 0) && !lent_mode(p->resolved_type))
        return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(c->decl, &params, &count, &recv, &body);
    for (int i = 0; i < count; i++)
        if (params[i] == d) return false;
    return true;
}

/* ── Two elements of one list with constant indices (#3283) ──────────────── */

/* `for x in books[0] { books[1].push(x) }`: a place has no index, because an
 * index names another element after anything that moves the elements of the
 * list. Where nothing does that while the loop runs, two constant indices
 * that differ are two elements for the whole of the loop. This is asked for
 * a change written in the body of the loop itself and for nothing else (no
 * callee, no closure), and the proof is read off the source:
 *
 *   1. The list of the loop and the changed place are written as paths from
 *      one binding, through fields and elements that lie in place (no
 *      handle, no view, no name that stands for another place), with the
 *      same fields up to a step where both have a constant index and the
 *      two differ (`parts_at`).
 *   2. While the body runs, from its first statement to its last and so
 *      also on the way back to the top, no statement of it names the list
 *      of that step or something that list lies in, but to go on to an
 *      element or a part beside it or to ask for `len()` (`loop_reach_of`).
 *      A statement that can move its elements has to name it.
 *   3. Nothing else can: the binding is a local that no closure, task,
 *      `defer`, pointer or view of the function refers to (lent_root); or
 *      it is `self`, a `var` parameter or a global, which other code may
 *      reach, and the body runs no other code and writes to nothing but
 *      locals and places under the binding (quiet_body).
 *
 * A path is a tree of values, so two elements of one list share no storage.
 * Steps before the one that parts them are not compared by index: whatever
 * `i` and `j` are, `g[i][0]` and `g[j][1]` are two lists, as long as (2)
 * holds for the lists on both. */
typedef struct {
    const Iron_Ident *root;
    const char       *field[PLACE_MAX];   /* NULL: an element */
    const Iron_Node  *index[PLACE_MAX];
    int               depth;
} WrittenPath;

/* A value that lies where it is named. */
static bool lies_in_place(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_OBJECT);
}

static bool written_path(const Iron_Node *e, WrittenPath *out) {
    memset(out, 0, sizeof(*out));
    for (;;) {
        if (!e) return false;
        if (e->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
            continue;
        }
        const Iron_Node *in = NULL, *index = NULL;
        const char *field = NULL;
        if (e->kind == IRON_NODE_IDENT) {
            out->root = (const Iron_Ident *)e;
            break;
        }
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            in = ((const Iron_FieldAccess *)e)->object;
            field = ((const Iron_FieldAccess *)e)->field;
            if (!field) return false;
        } else if (e->kind == IRON_NODE_INDEX) {
            in = ((const Iron_IndexExpr *)e)->object;
            index = ((const Iron_IndexExpr *)e)->index;
            if (!in || !index || !expr_type(in) || expr_type(in)->kind != IRON_TYPE_ARRAY)
                return false;
        } else {
            return false;
        }
        const Iron_Node *under = in;
        while (under && under->kind == IRON_NODE_UNARY &&
               ((const Iron_UnaryExpr *)under)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            under = ((const Iron_UnaryExpr *)under)->operand;
        if (!under || !lies_in_place(expr_type(under)) || out->depth >= PLACE_MAX) return false;
        out->field[out->depth] = field;
        out->index[out->depth++] = index;
        e = in;
    }
    for (int i = 0, j = out->depth - 1; i < j; i++, j--) {
        const char *f = out->field[i];
        const Iron_Node *x = out->index[i];
        out->field[i] = out->field[j];
        out->index[i] = out->index[j];
        out->field[j] = f;
        out->index[j] = x;
    }
    return true;
}

static bool one_written_root(const Iron_Ident *a, const Iron_Ident *b) {
    if (a->resolved_sym || b->resolved_sym) return a->resolved_sym == b->resolved_sym;
    return a->name && b->name && strcmp(a->name, "self") == 0 && strcmp(b->name, "self") == 0;
}

/* The value of an index that is a decimal literal, or a `val` bound to one:
 * -1 for any other. */
static long constant_index(const Iron_Node *e) {
    for (int i = 0; e && e->kind == IRON_NODE_IDENT && i < 8; i++) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count > 0)
            return -1;
        e = ((const Iron_ValDecl *)d)->init;
    }
    const char *v = e && e->kind == IRON_NODE_INT_LIT ? ((const Iron_IntLit *)e)->value : NULL;
    if (!v || !*v) return -1;
    long n = 0;
    for (; *v; v++) {
        if (*v == '_') continue;
        if (*v < '0' || *v > '9' || n > 100000000) return -1;
        n = n * 10 + (*v - '0');
    }
    return n;
}

/* The first step at which the two paths are two elements of one list for
 * certain, with the same fields before it; -1 when there is none. */
static int parts_at(const WrittenPath *a, const WrittenPath *b) {
    for (int i = 0; i < a->depth && i < b->depth; i++) {
        if (!a->field[i] != !b->field[i]) return -1;
        if (a->field[i]) {
            if (strcmp(a->field[i], b->field[i]) != 0) return -1;
            continue;
        }
        long x = constant_index(a->index[i]), y = constant_index(b->index[i]);
        if (x >= 0 && y >= 0 && x != y) return i;
    }
    return -1;
}

/* The locals of the function that something beside their own name may reach
 * while a loop runs. Read once for a function. */
typedef struct { const Iron_Node *node; int count; } LentScope;
typedef struct {
    LentRoot       **out;
    int              later;       /* closures, tasks, `defer`s and parallel loops entered */
    LentScope       *scopes;      /* stb_ds: loops and matches entered, and what they are over */
    const Iron_Symbol **over;     /* stb_ds */
} LentScan;

typedef struct { LentRoot **out; const Iron_Symbol ***list; } LentMark;

static bool lent_mark_visit(Iron_Visitor *v, Iron_Node *n) {
    LentMark *m = (LentMark *)v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && m->out) hmput(*m->out, sym, 1);
    if (sym && m->list) arrput(*m->list, sym);
    return true;
}

static void lent_mark(LentRoot **out, const Iron_Node *e, const Iron_Symbol ***list) {
    if (!e) return;
    LentMark m = { out, list };
    Iron_Visitor v = { &m, lent_mark_visit, NULL };
    iron_ast_walk((Iron_Node *)e, &v);
}

static bool lent_out(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool lent_visit(Iron_Visitor *v, Iron_Node *n) {
    LentScan *x = (LentScan *)v->ctx;
    if (lent_out(n)) x->later++;
    if (n->kind == IRON_NODE_IDENT) {
        if (x->later && ((const Iron_Ident *)n)->resolved_sym)
            hmput(*x->out, ((const Iron_Ident *)n)->resolved_sym, 1);
        return true;
    }
    /* A pointer or a view made of a place of it, also as the result of a
     * call that was given it. (A `var` parameter is given no such node: it
     * ends with its call, and what keeps its address is E0376.) */
    if (n->kind == IRON_NODE_UNARY) {
        if (is_handle(((const Iron_UnaryExpr *)n)->resolved_type)) lent_mark(x->out, n, NULL);
        return true;
    }
    const Iron_Type *t = expr_type(n);
    if (is_view(t) || is_handle(t)) lent_mark(x->out, n, NULL);
    /* The variable of a loop and the binding of an arm are second names of
     * what lies in the list and in the subject. */
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_MATCH) {
        const Iron_Node *of = n->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)n)->iterable
                                                       : ((const Iron_MatchStmt *)n)->subject;
        const Iron_Symbol **mine = NULL;
        lent_mark(NULL, of, &mine);
        for (int i = 0; n->kind == IRON_NODE_FOR && i < (int)arrlen(mine); i++)
            for (int k = 0; k < (int)arrlen(x->over); k++)
                if (x->over[k] == mine[i]) {
                    hmput(*x->out, mine[i], 1);
                    break;
                }
        LentScope s = { n, (int)arrlen(mine) };
        for (int i = 0; i < s.count; i++) arrput(x->over, mine[i]);
        arrput(x->scopes, s);
        arrfree(mine);
    }
    return true;
}

static void lent_leave(Iron_Visitor *v, Iron_Node *n) {
    LentScan *x = (LentScan *)v->ctx;
    if (lent_out(n)) x->later--;
    if (arrlen(x->scopes) > 0 && x->scopes[arrlen(x->scopes) - 1].node == n) {
        LentScope s = arrpop(x->scopes);
        arrsetlen(x->over, arrlen(x->over) - s.count);
    }
}

static bool lent_root(Structural *c, const Iron_Symbol *sym) {
    if (!c->lent_scanned) {
        LentScan x = { &c->lent_roots, 0, NULL, NULL };
        Iron_Visitor v = { &x, lent_visit, lent_leave };
        iron_ast_walk((Iron_Node *)c->decl, &v);
        arrfree(x.scopes);
        arrfree(x.over);
        c->lent_scanned = true;
    }
    return hmgeti(c->lent_roots, sym) >= 0;
}

/* What the body of a loop says of the binding its list is reached from: the
 * fewest steps with which it names something the list lies in, other than
 * for `len()` (PLACE_MAX + 1: nowhere). */
typedef struct {
    const WrittenPath *list;
    int                least;
    NodeSet           *judged;    /* names read as the root of a longer path */
} ReachScan;

static bool reach_visit(Iron_Visitor *v, Iron_Node *n) {
    ReachScan *x = (ReachScan *)v->ctx;
    WrittenPath p;
    bool length = false;
    const Iron_Node *e = n;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
        if (!t || t->kind != IRON_TYPE_ARRAY || !mc->method || strcmp(mc->method, "len") != 0 ||
            mc->arg_count != 0)
            return true;
        length = true;
        e = mc->object;
    } else if (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_FIELD_ACCESS &&
               n->kind != IRON_NODE_INDEX) {
        return true;
    }
    if (!written_path(e, &p) || !one_written_root(p.root, x->list->root)) return true;
    if (hmgeti(x->judged, (const Iron_Node *)p.root) >= 0) return true;
    hmput(x->judged, (const Iron_Node *)p.root, 1);
    if (length) return true;
    for (int i = 0; i < p.depth && i < x->list->depth; i++) {
        /* Another part of the value. */
        if (!p.field[i] != !x->list->field[i]) break;
        if (p.field[i] && strcmp(p.field[i], x->list->field[i]) != 0) return true;
    }
    if (p.depth < x->least) x->least = p.depth;
    return true;
}

/* The binding of a path: a local of the function that holds the value
 * itself. */
static bool plain_local(const Iron_Ident *id) {
    const Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAR_DECL) return !((const Iron_VarDecl *)d)->is_global;
    return d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global;
}

typedef struct { Structural *c; const Iron_Ident *root; bool ok; } QuietScan;

/* Is `e` a number, a Bool or a String, or made of such values by operators
 * (whose operands are asked themselves)? */
static bool plain_value(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT: case IRON_NODE_INTERP_STRING: case IRON_NODE_BINARY:
        case IRON_NODE_UNARY:
            return true;
        default: break;
    }
    const Iron_Type *t = expr_type(e);
    return t && (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_BOOL ||
                 iron_type_is_numeric(t));
}

/* `println(s)` and `print(s)`, the built-in ones. */
static bool prints(const Iron_CallExpr *ce) {
    if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT || ce->arg_count != 1 || !ce->args[0] ||
        !plain_value(ce->args[0]))
        return false;
    const Iron_Ident *id = (const Iron_Ident *)ce->callee;
    return id->name && id->resolved_sym && !id->resolved_sym->decl_node &&
           id->resolved_sym->sym_kind == IRON_SYM_FUNCTION &&
           (strcmp(id->name, "println") == 0 || strcmp(id->name, "print") == 0);
}

static bool quiet_visit(Iron_Visitor *v, Iron_Node *n) {
    QuietScan *x = (QuietScan *)v->ctx;
    if (!x->ok) return false;
    const Iron_Node *written = NULL;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_WHILE:
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE: case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_STRING_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_IDENT:
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_TYPE_ANNOTATION:
            break;
        case IRON_NODE_INDEX: {
            const Iron_Node *in = ((const Iron_IndexExpr *)n)->object;
            const Iron_Type *t = in ? expr_type(in) : NULL;
            if (!t || t->kind != IRON_TYPE_ARRAY) x->ok = false;
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *is = (const Iron_InterpString *)n;
            for (int i = 0; i < is->part_count; i++)
                if (!is->parts[i] || !plain_value(is->parts[i])) x->ok = false;
            break;
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            if (!b->left || !b->right || !plain_value(b->left) || !plain_value(b->right))
                x->ok = false;
            break;
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)n;
            if (u->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS &&
                (is_handle(u->resolved_type) || !u->operand || !plain_value(u->operand)))
                x->ok = false;
            break;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
            const Iron_Type *t = fs->iterable ? expr_type(fs->iterable) : NULL;
            if (fs->is_parallel || fs->is_comptime || !t || t->kind != IRON_TYPE_ARRAY) x->ok = false;
            break;
        }
        case IRON_NODE_CALL:
            if (!((const Iron_CallExpr *)n)->is_primitive_cast && !prints((const Iron_CallExpr *)n))
                x->ok = false;
            break;
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
            const char *m = mc->method;
            if (!t || t->kind != IRON_TYPE_ARRAY || !m || target_of(x->c->summaries, n)) {
                x->ok = false;
                break;
            }
            if (strcmp(m, "len") == 0 || strcmp(m, "get") == 0) break;
            if (!is_change(m, false) || strcmp(m, "spare") == 0) {
                x->ok = false;
                break;
            }
            written = mc->object;
            break;
        }
        case IRON_NODE_ASSIGN:
            written = ((const Iron_AssignStmt *)n)->target;
            if (!written) x->ok = false;
            break;
        default:
            x->ok = false;
            break;
    }
    if (written) {
        WrittenPath p;
        if (!written_path(written, &p) ||
            !(one_written_root(p.root, x->root) || plain_local(p.root)) ||
            is_handle(expr_type((const Iron_Node *)p.root)) || is_view(expr_type(written)))
            x->ok = false;
    }
    if (x->ok && x->c->blocks) {
        const Iron_Node **blocks = NULL;
        iron_borrow_blocks_at(n, x->c->read_in_place, &blocks);
        if (arrlen(blocks) > 0) x->ok = false;
        arrfree(blocks);
    }
    return x->ok;
}

/* `self`, a `var` parameter or a global `var` that is reached by its name
 * alone while the loop runs: its body runs no code but its own statements,
 * and each write of it is to a local or under the binding. */
static bool quiet_body(Structural *c, const Iron_ForStmt *fs, const Iron_Ident *root) {
    ptrdiff_t at = hmgeti(c->loop_quiet, fs);
    if (at >= 0) return c->loop_quiet[at].value != 0;
    QuietScan x = { c, root, true };
    Iron_Visitor v = { &x, quiet_visit, NULL };
    iron_ast_walk(fs->body, &v);
    hmput(c->loop_quiet, fs, x.ok ? 1 : 0);
    return x.ok;
}

/* How many steps the body of `fs` has to go down from the binding of the
 * list it is over before nothing can move what is there (above): the
 * elements of the list `n` steps down stay where they are when n is less
 * than this. 0: not known. */
static int loop_reach_of(Structural *c, const Iron_ForStmt *fs, const WrittenPath *list) {
    ptrdiff_t at = hmgeti(c->loop_reach, fs);
    if (at >= 0) return c->loop_reach[at].value;
    int reach = 0;
    const Iron_Ident *root = list->root;
    const Iron_Node *d = root->resolved_sym ? root->resolved_sym->decl_node : NULL;
    bool known;
    if (plain_local(root)) {
        known = !lent_root(c, root->resolved_sym);
    } else {
        bool global = d && d->kind == IRON_NODE_VAR_DECL;
        bool var_param = d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var;
        bool self = root->name && strcmp(root->name, "self") == 0;
        known = (global || var_param || self) && c->lambda_depth == 0 &&
                quiet_body(c, fs, root);
    }
    if (known) {
        ReachScan x = { list, PLACE_MAX + 1, NULL };
        Iron_Visitor v = { &x, reach_visit, NULL };
        iron_ast_walk(fs->body, &v);
        hmfree(x.judged);
        reach = x.least;
    }
    hmput(c->loop_reach, fs, reach);
    return reach;
}

/* The place a statement changes, as it is written. */
static const Iron_Node *changed_node(const Iron_Node *at) {
    if (at->kind == IRON_NODE_METHOD_CALL) return ((const Iron_MethodCallExpr *)at)->object;
    if (at->kind == IRON_NODE_ASSIGN) return ((const Iron_AssignStmt *)at)->target;
    return NULL;
}

/* Is what the statement `at` of the body of the loop of `h` changes another
 * element of a list than the one the loop reads, for certain (above)? */
static bool element_apart(Structural *c, const Iron_Node *at, const Hold *h, const Place *place,
                          const Effect *how) {
    if (h->kind != HOLD_FOR || !h->loop || h->view_loop || h->elements_only ||
        place->through_shared || g_subst)
        return false;
    WrittenPath list, change;
    const Iron_Node *target = changed_node(at);
    if (!target || !written_path(h->loop->iterable, &list) || !written_path(target, &change) ||
        !one_written_root(list.root, change.root) || is_handle(expr_type((const Iron_Node *)list.root)))
        return false;
    /* What the statement changes is what it names: `xs.set(i, v)` names the
     * list. */
    if (change.depth != place->depth || list.depth != h->place.depth) return false;
    int d = parts_at(&list, &change);
    if (d < 0) return false;
    /* A change of an element under the loop that reads it has no pin to
     * stop it, so it is asked of a local alone, which no other task has, in a body
     * that runs no code but its own: that holds without the checker too,
     * which this error does not need either. */
    if (element_change(place, how->replaced, how->owned, h) &&
        (!plain_local(list.root) || !quiet_body(c, h->loop, list.root)))
        return false;
    return d < loop_reach_of(c, h->loop, &list);
}

/* A change of `place` was reached: is it held? `direct` when E0346 looks
 * at this kind of change. */
static void changed(Structural *c, const Iron_Node *at, const Place *named, const Effect *how,
                    const char *what) {
    const Place *place = named;
    Place may;
    bool replaced = how->replaced, shrinks = how->shrinks, table = how->is_table;
    if (c->probing) {
        /* view_may_change(): one view is held. Does this statement end what
         * it reads, or is it a change under another root that the callers
         * may give the root of the view for? */
        for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier && !c->probe_hit; i--) {
            const Hold *h = &c->holds[i];
            Effect a, b;
            c->probe_hit = view_hit(how, place, table, h) ||
                           (c->collect && !same_root(place, &h->place) &&
                            held_effect(h, c->decl, &a) &&
                            place_effect(place, c->decl, &b)) ||
                           (!same_root(place, &h->place) &&
                            (lambda_root(c, place) || lambda_root(c, &h->place)));
        }
        return;
    }
    note_clashes(c, place, how, table, at->span, NULL, 0);
    bool met = false;
    for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier; i--) {
        const Hold *h = &c->holds[i];
        place = part_hit(how, named, table, h, &may);
        /* The loop's own body, and no lambda in between: nothing else
         * stops this program. */
        bool own_body = h->kind == HOLD_FOR && !h->iterator && !h->far &&
                        c->lambda_depth == h->lambda_depth;
        /* A place behind a `shared` handle in a field is compared with the
         * holds on the elements of such a list, and those with nothing
         * else, in the body of their loop. */
        if (place->through_shared != h->elements_only) continue;
        if (h->elements_only && !own_body) continue;
        if (h->kind == HOLD_VIEW) {
            if (!view_hit(how, place, table, h)) continue;
            report_view_change(c, at, h, place, how);
            if (report_ends(c, at, true, &met)) return;
            continue;
        }
        if (own_body && element_apart(c, at, h, place, how)) continue;
        if (how->counted) continue;      /* for a view alone */
        if (element_change(place, replaced, how->owned, h)) {
            report_element(c, at, h, place, replaced, table, how->builder, own_body);
            if (report_ends(c, at, true, &met)) return;
            continue;
        }
        if (how->inside || h->elements_only) continue;
        if (h->fixed) {
            /* The array, or a place it is in, is given another value: the
             * elements the loop reads are ended, and no pin stops it.
             * A bounded vector that loses elements (`pop`, `remove`,
             * `clear`), or a list on the way to the array that loses the
             * element it is in, ends them as well. Adding to a bounded
             * vector moves nothing. */
            bool same = !replaced && shrinks && !table && may_be_same(place, &h->place);
            bool outer = !replaced && (shrinks || table) && may_hold_element_to(place, &h->place);
            if (!(replaced ? may_be_prefix(place, &h->place) : same || outer)) continue;
            if (h->pinned) {
                report(c, at, h, replaced ? what : table ? MAP_ON_THE_WAY
                                                         : "remove an element on the way to");
                if (report_ends(c, at, true, &met)) return;
                continue;
            }
            if (c->collect) return;
            if (hmgeti(c->reported, at) >= 0) continue;
            hmput(c->reported, at, 1);
            if (already_e0370(c, at)) return;
            char name[160], msg[320];
            place_text(&h->place, name, sizeof(name));
            const char *does =
                replaced ? "replace" : same ? "remove from" : "remove an element on the way to";
            if (h->iterator) {
                /* The loop is the callee's, which runs the code this is in. */
                char who[120];
                callee_text(h->iterator, who, sizeof(who));
                snprintf(msg, sizeof(msg), "cannot %s array `%s` while `%s` iterates it", does,
                         name, who);
            } else {
                snprintf(msg, sizeof(msg),
                         "cannot %s array `%s` while a `for` loop over it is running", does, name);
            }
            if (own_body)
                iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                             at->span, msg, NULL, h->span, ELEMENT_LABEL,
                                             ELEMENT_HINT);
            else
                iron_borrow_violation_labeled(c->fn, c->arena, c->diags,
                                              IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
                                              h->span, ELEMENT_LABEL, ELEMENT_HINT);
            if (report_ends(c, at, true, &met)) return;
            continue;
        }
        /* A list that loses an element ends the lists inside it. A map that
         * lends the loop what it reads is pinned: any change of it stops
         * the program. */
        if (!replaced && (shrinks || table) && may_hold_element_to(place, &h->place)) {
            report(c, at, h, table ? MAP_ON_THE_WAY : "remove an element on the way to");
            if (report_ends(c, at, true, &met)) return;
            continue;
        }
        if (replaced ? !may_be_prefix(place, &h->place) : !may_be_same(place, &h->place)) continue;
        if (!replaced && h->is_table != table) continue;
        /* The body of a loop over a plain binding is E0346's: any change of
         * a list, and a `put` into a map that lends its values. */
        if (h->kind == HOLD_FOR && h->plain && (!h->is_table || (!replaced && !shrinks)) &&
            place->depth == 0 &&
            place->written == h->place.written && c->lambda_depth == h->lambda_depth)
            continue;
        report(c, at, h, what);
        if (report_ends(c, at, true, &met)) return;
        continue;
    }
}

/* ── The walk ────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_Symbol *sym;
    bool found;
    const Iron_Node *at;
    const Iron_BorrowSummaries *summaries;
    BoundWalk bound;   /* with `summaries`: lambdas bound to a `val` that the code runs */
} AssignedCtx;

/* An assignment of the whole variable, or a call of a function whose
 * summary says it may assign it (a global, through what it calls). */
static bool assigned_visit(Iron_Visitor *v, Iron_Node *n) {
    AssignedCtx *x = (AssignedCtx *)v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
        if (t && t->kind == IRON_NODE_IDENT && ((const Iron_Ident *)t)->resolved_sym == x->sym) {
            x->found = true;
            x->at = n;
        }
    } else if ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && x->summaries) {
        /* The function called, also through a `val` bound to it, and the
         * lambdas bound to a `val` that the call runs (#1763). */
        const Iron_Node *callee = iron_borrow_callee_of(x->summaries, n);
        if (!callee) callee = iron_borrow_bound_callee(n);
        if (iron_borrow_summary_assigns_global(iron_borrow_summary_of(x->summaries, callee),
                                               x->sym->decl_node)) {
            x->found = true;
            x->at = n;
        } else {
            bound_lambdas_walk(x->summaries, n, v, &x->bound, NULL, 0);
        }
    }
    return !x->found;
}

/* `g.m(func() { g = ... })` on a global interface variable `g`: the value
 * the method runs on is replaced while it runs (a local is borrow_loans.c's,
 * which follows it by row). */
static void global_receiver_replaced(Structural *c, const Iron_Node *call, const Iron_Node *receiver,
                                     const Iron_Node *decl, const Iron_Node *lambda) {
    if (!receiver || receiver->kind != IRON_NODE_IDENT) return;
    const Iron_Symbol *sym = ((const Iron_Ident *)receiver)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAR_DECL || !((const Iron_VarDecl *)d)->is_global) return;
    const Iron_Type *t = reached(expr_type(receiver));
    if (!t || t->kind != IRON_TYPE_INTERFACE) return;
    AssignedCtx x = { sym, false, NULL, c->summaries, { NULL, NULL, 0, NULL } };
    Iron_Visitor v = { &x, assigned_visit, NULL };
    iron_ast_walk((Iron_Node *)((const Iron_LambdaExpr *)lambda)->body, &v);
    bound_free(&x.bound);
    if (c->collect || !x.found || hmgeti(c->reported, call) >= 0) return;
    hmput(c->reported, call, 1);
    char msg[400], who[120], label[160];
    callee_text(decl, who, sizeof(who));
    const char *name = ((const Iron_Ident *)receiver)->name;
    snprintf(msg, sizeof(msg),
             "`%s` is assigned by a closure that `%s` runs, while that method is still running "
             "on the value `%s` held", name, who, name);
    if (x.at->kind == IRON_NODE_ASSIGN)
        snprintf(label, sizeof(label), "`%s` is assigned here", name);
    else
        snprintf(label, sizeof(label), "this call may assign `%s`", name);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                                  msg, NULL, x.at->span, label,
                                  "assign it after the call, or let the method return the new value");
}

/* A handle that is pointed elsewhere under the hold names another list
 * from then on: such a hold is not started. */
static bool root_is_stable(const Place *place, Iron_Node *within) {
    if (!place->root || !place->root_is_handle) return true;
    /* (Which object it names where is what the numbers say.) */
    if (place->at && g_stretching && g_stretching->mode == STRETCH_COMPARE) return true;
    AssignedCtx x = { place->root, false, NULL, NULL, { NULL, NULL, 0, NULL } };
    Iron_Visitor v = { &x, assigned_visit, NULL };
    iron_ast_walk(within, &v);
    /* (Such a hold is on what the global names up to the assignment.) */
    if (x.found && is_handle_global(place->root)) copy_left(place->root->decl_node);
    return !x.found;
}

/* An assignment in `within` of a place that `handle` lies in or is: the
 * handle may name another object afterwards. */
typedef struct { const Place *handle; bool found; } RepointCtx;

static bool repoint_visit(Iron_Visitor *v, Iron_Node *n) {
    RepointCtx *x = (RepointCtx *)v->ctx;
    if (n->kind != IRON_NODE_ASSIGN) return !x->found;
    const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
    Place place;
    if (!t) return true;
    if (!place_of(t, &place) && !shared_place(t, &place)) return true;
    /* (A handle that is pointed elsewhere for certain: the elements are
     * held otherwise.) */
    if (is_prefix_known(&place, x->handle)) x->found = true;
    return !x->found;
}

/* `for s in l.lines` with `lines` a `shared [T]` kept in a field (or
 * reached through `shared` handles kept in fields): no hold on the list,
 * which the field may be given another of, and which the pin of the loop
 * guards at run time. Its elements are another matter (#2135): `s` is the
 * bytes of one, nothing stops `l.lines[0] = v` at run time, and the
 * statement names the list as the loop does. Held for element_change()
 * alone, against the statements of the body of the loop (an error on every
 * build, as for any other list), when that body assigns no handle on the
 * way to the list, whose name would then stand for another list. What a
 * callee does to the elements is read by the rule for the loop variable in
 * borrow_operands.c, with the borrow checker. */
static void for_hold_put(Structural *c, const Iron_Node *body, const Hold *h);

static void start_for_shared(Structural *c, Iron_ForStmt *fs) {
    /* The loop is written over the handle and reads its `items`. */
    const Iron_Node *handle = fs->iterable;
    if (handle->kind == IRON_NODE_FIELD_ACCESS && !rc_list_items(expr_type(handle)) &&
        ((const Iron_FieldAccess *)handle)->field &&
        strcmp(((const Iron_FieldAccess *)handle)->field, "items") == 0)
        handle = ((const Iron_FieldAccess *)handle)->object;
    const Iron_Type *items = handle ? rc_list_items(expr_type(handle)) : NULL;
    if (!items || !is_growable_list(items) || handle->kind != IRON_NODE_FIELD_ACCESS) return;
    const Iron_Type *elem = reached(items)->array.elem;
    if (!gives_back(elem, 0)) return;
    Hold h;
    memset(&h, 0, sizeof(h));
    /* The handle: a place of its own, or one behind other handles. */
    if (!place_of(handle, &h.place) && !shared_place(handle, &h.place)) return;
    if (h.place.depth == 0) return;
    if (!root_is_stable(&h.place, fs->body)) return;
    RepointCtx x = { &h.place, false };
    Iron_Visitor v = { &x, repoint_visit, NULL };
    iron_ast_walk(fs->body, &v);
    if (x.found) return;
    /* The list behind it, as an element of it is written: `l.lines.items`. */
    place_push(&h.place, "items", false, PLACE_WRITTEN);
    h.place.through_shared = true;
    h.kind = HOLD_FOR;
    h.elements_only = true;
    h.span = fs->iterable->span;
    h.elem = elem;
    for_hold_put(c, (const Iron_Node *)fs->body, &h);
}

/* Is the place rooted at a parameter that is a view: something of the
 * caller's that this function cannot name? */
/* Is the place the receiver's or a `var` parameter's: the caller's, which
 * the caller names? */
static bool caller_root(const Iron_Node *decl, const Place *p) {
    if (has_own_self(decl) && p->root_name && strcmp(p->root_name, "self") == 0) return true;
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    return d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var && !p->root_is_handle;
}

static bool view_param_root(const Place *p) {
    const Iron_Node *d = p->root ? p->root->decl_node : NULL;
    return d && d->kind == IRON_NODE_PARAM && is_view(((const Iron_Param *)d)->resolved_type);
}

/* The hold of a loop, started where its body is entered. A loop over a
 * view that has no one list holds each list it may be a view of
 * (read_site): one hold for each reading. */
static void for_hold_put(Structural *c, const Iron_Node *body, const Hold *h) {
    ptrdiff_t at = hmgeti(c->for_bodies, body);
    if (at < 0 || !c->again) {
        hmput(c->for_bodies, body, *h);
        return;
    }
    const Hold *first = &c->for_bodies[at].value;
    if (equal_place(&first->place, &h->place) && first->fixed == h->fixed) return;
    ptrdiff_t more = hmgeti(c->for_more, body);
    Hold *others = more >= 0 ? c->for_more[more].value : NULL;
    for (int i = 0; i < (int)arrlen(others); i++)
        if (equal_place(&others[i].place, &h->place) && others[i].fixed == h->fixed) return;
    arrput(others, *h);
    hmput(c->for_more, body, others);
}

static void start_for(Structural *c, Iron_ForStmt *fs) {
    if (fs->is_comptime || !fs->iterable || !fs->body) return;
    const Iron_Type *t = expr_type(fs->iterable);
    if (is_view(t)) {
        /* A loop over a view reads the elements where its source has them:
         * it holds the source as a loop over the source does (#2204). */
        bool of_fixed;
        if (!view_list(fs->iterable, &of_fixed)) return;
        if (of_fixed && !gives_back(t->view.elem, 0)) return;
        Hold h;
        memset(&h, 0, sizeof(h));
        h.fixed = of_fixed;
        unsigned picked = g_pick_uses;
        if (!place_of(fs->iterable, &h.place)) return;
        if (!root_is_stable(&h.place, fs->body)) return;
        h.kind = HOLD_FOR;
        h.span = fs->iterable->span;
        h.elem = t->view.elem;
        /* (Also a loop over a view that has no one list, read as one of
         * them: the rule for the variable of a loop does not hold it.) */
        if (view_param_root(&h.place) || picked != g_pick_uses)
            h.view_loop = (const Iron_Node *)fs;
        h.over = fs;
        /* Not `plain`: E0346 does not look at a loop over a view. */
        for_hold_put(c, (const Iron_Node *)fs->body, &h);
        return;
    }
    bool table = is_table(t);
    /* An array of fixed size and a bounded vector are read in place too:
     * held when a copy of an element refers to memory (element_change). */
    bool fixed = !table && t && t->kind == IRON_TYPE_ARRAY && t->array.size >= 0;
    if (!table && !fixed && !is_growable_list(t)) {
        start_for_shared(c, fs);
        return;
    }
    Hold h;
    memset(&h, 0, sizeof(h));
    h.fixed = fixed;
    unsigned steps = g_map_steps;
    unsigned picked = g_pick_uses;
    bool was = g_map_values;
    g_map_values = true;
    bool named = local_place(c, fs->iterable, &h.place);
    g_map_values = was;
    h.pinned = named && steps != g_map_steps;
    if (!named || (fixed && !h.pinned && !gives_back(t->array.elem, 0))) {
        start_for_shared(c, fs);
        return;
    }
    /* An `rc` list in a field: the field may be given another list. Its
     * elements are held all the same (start_for_shared). */
    if (h.place.depth > 0 && is_handle(t)) {
        start_for_shared(c, fs);
        return;
    }
    if (!root_is_stable(&h.place, fs->body)) return;
    h.kind = HOLD_FOR;
    h.span = fs->iterable->span;
    h.is_table = table;
    h.elem = table ? NULL : reached(t)->array.elem;
    h.plain = h.place.depth == 0 && !fixed;
    h.loop = h.over = fs;
    /* A list or an array in an element of a view parameter; an array of
     * fixed size or a bounded vector that is the caller's (under `self`
     * or a `var` parameter), which has no pin and no name here either. */
    if (view_param_root(&h.place) || (fixed && caller_root(c->decl, &h.place)) ||
        picked != g_pick_uses)
        h.view_loop = (const Iron_Node *)fs;
    for_hold_put(c, (const Iron_Node *)fs->body, &h);
}

/* `f(&xs[i], xs)` with `xs` given to a `var` parameter, and `s.grow(&s.xs[i])`
 * on a method that changes its receiver, are E0330 on every build
 * (list_ownership.c, which runs first), reported at the borrowed element. */
static bool already_e0330(const Structural *c, const Hold *hold) {
    if (!c->diags || hold->kind != HOLD_ELEMENT) return false;
    for (int i = 0; i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code == IRON_ERR_PTR_INTO_LIST && d->span.line == hold->span.line &&
            d->span.col == hold->span.col &&
            (d->span.filename == hold->span.filename ||
             (d->span.filename && hold->span.filename &&
              strcmp(d->span.filename, hold->span.filename) == 0)))
            return true;
    }
    return false;
}

/* The source of a live view changed by name is E0370 on every build
 * (view_check.c, which runs first), at the statement that makes the change:
 * a loop over the view holds the same list, and the statement gets no
 * second error for it. */
static bool already_e0370(const Structural *c, const Iron_Node *at) {
    for (int i = 0; c->diags && i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code == IRON_ERR_VIEW_SOURCE && d->span.line >= at->span.line &&
            d->span.line <= (at->span.end_line ? at->span.end_line : at->span.line) &&
            (d->span.filename == at->span.filename ||
             (d->span.filename && at->span.filename &&
              strcmp(d->span.filename, at->span.filename) == 0)))
            return true;
    }
    return false;
}

/* A change the callee of `call` makes was found to land on `hold`. */
static void report_call(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                        const Effect *e, const Hold *hold, const Place *place) {
    Place may;
    place = part_hit(e, place, e->is_table, hold, &may);
    if (view_reported(c, call, hold) || already_e0330(c, hold) || already_e0370(c, call)) return;
    char name[160], who[200], label[480], msg[400], where[320];
    place_text(&hold->place, name, sizeof(name));
    callee_text(callee, who, sizeof(who));
    where[0] = '\0';
    if (e->cause.line != 0) {
        const char *file = e->cause.filename ? e->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file,
                 (unsigned)e->cause.line);
    }
    if (hold->kind == HOLD_VIEW) {
        char does[240], of[200];
        view_change_text(e, place, hold, true, does, sizeof(does), of, sizeof(of));
        snprintf(msg, sizeof(msg), "cannot call `%s`, which %s, while a view of %s is in use", who,
                 does, of);
        snprintf(label, sizeof(label), "`%s` does that%s", who, where);
        view_door(c, hold, call)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                           call->span, msg, label, hold->span, view_label(hold), view_hint(hold));
        return;
    }
    const char *thing = held_thing(hold);
    const char *changes = e->root == ROOT_SHARED ? "may change"
                          : lends_loop(hold, place, e->is_table && !e->replaced)
                              ? "changes the map that lends" : "changes";
    if (place && e->root != ROOT_SHARED && element_change(place, e->replaced, e->owned, hold)) {
        /* An element of the list the loop is over (#1538). */
        const char *does = element_change_text(place, e->replaced, e->is_table, e->builder, hold, true);
        snprintf(label, sizeof(label), "`%s` %s it%s", who, does, where);
        if (hold->iterator) {
            char runner[120];
            callee_text(hold->iterator, runner, sizeof(runner));
            snprintf(msg, sizeof(msg), "cannot call `%s`, which %s %s `%s`, while `%s` iterates it",
                     who, does, thing, name, runner);
        } else {
            snprintf(msg, sizeof(msg),
                     "cannot call `%s`, which %s %s `%s`, while a `for` loop over it is running",
                     who, does, thing, name);
        }
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg, label, hold->span, ELEMENT_LABEL,
                                      ELEMENT_HINT);
        return;
    }
    if (e->root == ROOT_SHARED)
        snprintf(label, sizeof(label),
                 "`%s` adds to or removes from a shared list of this type%s", who, where);
    else if (place && !e->replaced && !e->is_table && may_hold_element_to(place, &hold->place))
        snprintf(label, sizeof(label), "`%s` removes from a list it is an element of%s", who,
                 where);
    else
        snprintf(label, sizeof(label), "`%s` %s it%s", who,
                 change_does(hold, place, e->replaced, e->is_table), where);
    if (hold->kind == HOLD_FOR) {
        snprintf(msg, sizeof(msg),
                 "cannot call `%s`, which %s %s `%s`, while a `for` loop over it is running",
                 who, changes, thing, name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg, label,
            hold->span, "iterated here",
            "collect the changes and apply them after the loop, or loop over a `copy()` of it"
            " or over indices with `while`");
    } else {
        snprintf(msg, sizeof(msg),
                 "cannot call `%s`, which %s list `%s`, while a pointer to one of its"
                 " elements is in use",
                 who, changes, name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg, label,
            hold->span, "this element is borrowed until the call returns",
            "make the change before or after the call, or pass a copy of the element");
    }
}

/* A place given twice to a call that may change it is E0328 or E0330 on
 * every build (list_ownership.c, which runs first), reported at one of the
 * arguments. */
static bool already_given_twice(const Structural *c, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    for (int i = 0; c->diags && i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code != IRON_ERR_PTR_INTO_LIST && d->code != IRON_ERR_LIST_IMPLICIT_COPY) continue;
        for (int k = -1; k < arg_count; k++) {
            const Iron_Node *a = k < 0 ? receiver : args[k];
            if (a && d->span.line == a->span.line && d->span.col == a->span.col &&
                (d->span.filename == a->span.filename ||
                 (d->span.filename && a->span.filename &&
                  strcmp(d->span.filename, a->span.filename) == 0)))
                return true;
        }
    }
    return false;
}

/* The callee of `call` holds a list and changes it under another name,
 * and this call gives it one place for both (#1765). */
/* The clash is of a closure the callee returns or keeps (Clash.later): the
 * callee does neither thing while the call runs, and the report says where
 * to look. */
static void clash_later_text(const Clash *k, char *msg, size_t size) {
    size_t used = strlen(msg);
    if (k->later && used < size)
        snprintf(msg + used, size - used, ", in a closure that it returns or keeps");
}

/* The clash `k` holds a loop of the callee over one of its view parameters
 * (the view itself, not a list in an element of it). */
static bool clash_loop_over_view(const Clash *k, const Iron_Node *callee) {
    Iron_Node **params, *body;
    int count, recv;
    if (k->kind != HOLD_FOR || k->hold.root < 0 || k->hold.depth != 0) return false;
    decl_params(callee, &params, &count, &recv, &body);
    if (k->hold.root >= count) return false;
    const Iron_Node *p = params[k->hold.root];
    return p && p->kind == IRON_NODE_PARAM && is_view(((const Iron_Param *)p)->resolved_type);
}

static void report_clash(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k, const Hold *hold) {
    /* A loop of the callee over a view it is given pins nothing: when the
     * callee adds to, removes from or replaces the list under another
     * name, the loop reads the buffer the list gave back. For the door it
     * is the view the call gave (#2840); a change of an element is kept
     * for the round, and an array of fixed size has no buffer to leave. */
    Hold as_view;
    const Hold *door = hold;
    Place landed, landed_may;
    bool fixed_unused;
    if (hold->kind == HOLD_FOR && clash_loop_over_view(k, callee) &&
        !held_view_of_fixed(k, call, callee) &&
        !(effect_place(&k->change, call, callee, &landed, &fixed_unused) &&
          element_change(part_hit(&k->change, &landed, fixed_unused, hold, &landed_may),
                         k->change.replaced, k->change.owned, hold))) {
        as_view = *hold;
        as_view.kind = HOLD_VIEW;
        as_view.view_of = VIEW_OF_LIST;
        as_view.origin = NULL;
        door = &as_view;
    }
    if (hold->kind == HOLD_ELEMENT && hold->under) {
        /* The callee has a pointer to an element it reached through a view
         * while it changes the list under another name: nothing is pinned
         * (#2821). */
        as_view = *hold;
        as_view.kind = HOLD_VIEW;
        as_view.view_of = VIEW_OF_LIST;
        as_view.origin = NULL;
        door = &as_view;
    }
    if (view_reported(c, call, door) || already_given_twice(c, call) || already_e0370(c, call))
        return;
    char name[160], who[200], label[480], msg[480], where[320];
    place_text(&hold->place, name, sizeof(name));
    callee_text(callee, who, sizeof(who));
    where[0] = '\0';
    if (k->change.cause.line != 0) {
        const char *file = k->change.cause.filename ? k->change.cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file,
                 (unsigned)k->change.cause.line);
    }
    const char *thing = held_thing(hold);
    Place changed_place;
    bool unused;
    if (hold->kind == HOLD_VIEW) {
        char does[240], of[200];
        bool placed = effect_lands(&k->change, call, callee, &changed_place, &unused);
        view_change_text(&k->change, placed ? &changed_place : NULL, hold, true, does, sizeof(does),
                         of, sizeof(of));
        snprintf(msg, sizeof(msg),
                 "cannot call `%s` here: it %s while a view of %s that it holds is in use", who,
                 does, of);
        clash_later_text(k, msg, sizeof(msg));
        snprintf(label, sizeof(label), "`%s` does that under another name%s", who, where);
        view_door(c, hold, call)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg, label,
            hold->span, "this view is read after the change",
            "give it a view of a `copy()`, or let it make the change before it takes the view or"
            " after it has read it");
        return;
    }
    Place may;
    const Place *hit = effect_place(&k->change, call, callee, &changed_place, &unused)
                           ? part_hit(&k->change, &changed_place, unused, hold, &may) : NULL;
    if (hit && element_change(hit, k->change.replaced, k->change.owned, hold)) {
        /* An element of the list the callee's loop is over (#1538). */
        const char *does =
            element_change_text(hit, k->change.replaced, k->change.is_table,
                                k->change.builder, hold, true);
        snprintf(label, sizeof(label), "`%s` %s it under another name%s", who, does, where);
        snprintf(msg, sizeof(msg),
                 "cannot call `%s` here: it %s %s `%s` while its own `for` loop over it is running",
                 who, does, thing, name);
        clash_later_text(k, msg, sizeof(msg));
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg, label, hold->span, ELEMENT_LABEL,
                                      ELEMENT_HINT);
        return;
    }
    snprintf(label, sizeof(label), "`%s` %s it under another name%s", who,
             change_does(hold, hit, k->change.replaced, k->change.is_table), where);
    if (hold->kind == HOLD_FOR) {
        snprintf(msg, sizeof(msg),
                 "cannot call `%s` here: it changes %s `%s` while its own `for` loop over it is"
                 " running",
                 who, thing, name);
        clash_later_text(k, msg, sizeof(msg));
        view_door(c, door, call)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg, label,
            hold->span, "iterated here",
            "let it loop over a `copy()` of the list or over indices with `while`, or make the"
            " change after the loop");
    } else {
        snprintf(msg, sizeof(msg),
                 "cannot call `%s` here: it changes list `%s` while it has a pointer to one of"
                 " its elements in use",
                 who, name);
        clash_later_text(k, msg, sizeof(msg));
        view_door(c, door, call)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg, label,
            hold->span, "this element is borrowed until the call it is given to returns",
            "make the change before or after that call, or give it a copy of the element");
    }
}

/* A value of a type whose `drop` or `copy` block changes a held list is
 * used where it may end, be replaced or be copied. */
#define VIEW_END_HINT \
    "read what is needed from the view before the value ends, or take the view after that; a" \
    " value declared around everything that reads the view ends later"

/* What ends (Structural.ending) and the block `who` it runs, which `what`
 * (view_change_text) while a view of `of` is in use. */
static void end_text(const Iron_ViewEnd *end, const char *who, const char *what, const char *of,
                     char *msg, size_t size) {
    char subject[200];
    const char *name = end->name ? end->name : "?";
    switch (end->kind) {
        case IRON_VIEW_END_LOCAL:
            snprintf(subject, sizeof(subject), "`%s` ends with the block it is declared in", name);
            break;
        case IRON_VIEW_END_PAYLOAD:
            snprintf(subject, sizeof(subject), "`%s` ends with the match arm that binds it", name);
            break;
        case IRON_VIEW_END_ROUND:
            snprintf(subject, sizeof(subject), "`%s` ends with each round of the loop", name);
            break;
        case IRON_VIEW_END_LEFT:
            snprintf(subject, sizeof(subject),
                     "this value ends when the `for` or the `match` it is made for is left");
            break;
        case IRON_VIEW_END_ARGUMENT:
            snprintf(subject, sizeof(subject), "a value made or kept for this call ends when it returns");
            break;
        case IRON_VIEW_END_TEMPORARY:
        default:
            snprintf(subject, sizeof(subject),
                     "a value made in this expression and not kept ends with the statement");
            break;
    }
    snprintf(msg, size, "%s, which runs %s: it %s, while a view of %s is in use", subject, who,
             what, of);
}

static void report_block(Structural *c, const Iron_Node *at, const Iron_Node *block,
                         const Effect *e, const Hold *hold) {
    /* Once per block and function: every later use of such a value under
     * the hold says the same. */
    if (c->collect) return;
    /* (And per door: a block that was reported for a hold of the checker
     * is reported again for a view that is an error of every build.) */
    bool every = view_every_build(c, hold, at);
    ptrdiff_t told = hmgeti(c->block_reported, block);
    if (told >= 0 && (!every || c->block_reported[told].value > 1)) return;
    bool was = hmgeti(c->reported, at) >= 0;
    if (view_reported(c, at, hold)) {
        if (every && was) hmput(c->block_reported, block, 2);
        return;
    }
    hmput(c->block_reported, block, every ? 2 : 1);
    char name[160], who[200], label[480], msg[480], where[320];
    place_text(&hold->place, name, sizeof(name));
    if (block->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)block;
        snprintf(who, sizeof(who), "the `%s` block of `%s`", md->is_copy ? "copy" : "drop",
                 md->type_name ? md->type_name : "?");
    } else {
        snprintf(who, sizeof(who), "a `drop` or `copy` block of a library");
    }
    where[0] = '\0';
    if (e->cause.line != 0) {
        const char *file = e->cause.filename ? e->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file,
                 (unsigned)e->cause.line);
    }
    const char *thing = held_thing(hold);
    const char *does = e->root == ROOT_SHARED ? "may change" : "changes";
    Place place;
    memset(&place, 0, sizeof(place));
    if (e->root == ROOT_GLOBAL && e->global) {
        place.root = e->global;
        place.written = e->global;
        place.root_name = e->global->name ? e->global->name : "?";
        place.object = global_object(e->global);
        place.depth = e->depth;
        place.stored = e->stored;
        place.part = e->part;
        for (int d = 0; d < e->depth; d++) place.path[d] = e->path[d];
    }
    if (lends_loop(hold, place.root ? &place : NULL, e->is_table && !e->replaced))
        does = "changes the map that lends";
    if (hold->kind == HOLD_VIEW) {
        char what[240], of[200];
        bool table, behind = e->root == ROOT_BEHIND && effect_lands(e, NULL, NULL, &place, &table);
        view_change_text(e, place.root || behind ? &place : NULL, hold, true, what, sizeof(what), of,
                         sizeof(of));
        if (c->ending)
            end_text(c->ending, who, what, of, msg, sizeof(msg));
        else
            snprintf(msg, sizeof(msg),
                     "this value may be copied, replaced or ended here, which runs %s: it %s, while "
                     "a view of %s is in use",
                     who, what, of);
        snprintf(label, sizeof(label), "%s does that%s", who, where);
        view_door(c, hold, at)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                           at->span, msg, label, hold->span,
                           c->ending ? "the view is taken here and read after that"
                                     : view_label(hold),
                           c->ending ? VIEW_END_HINT : view_hint(hold));
        return;
    }
    Place may;
    if (place.root) place = *part_hit(e, &place, e->is_table, hold, &may);
    bool element = place.root && element_change(&place, e->replaced, e->owned, hold);
    if (element) does = element_change_text(&place, e->replaced, e->is_table, e->builder, hold, true);
    if (e->root == ROOT_SHARED)
        snprintf(label, sizeof(label), "%s adds to or removes from a shared list of this type%s",
                 who, where);
    else
        snprintf(label, sizeof(label), "%s %s it%s", who,
                 element ? does : change_does(hold, place.root ? &place : NULL, e->replaced, e->is_table),
                 where);
    snprintf(msg, sizeof(msg),
             "this value may be copied, replaced or ended here, which runs %s: it %s %s `%s`, "
             "while %s",
             who, does, thing, name,
             hold->kind == HOLD_FOR ? "a `for` loop over it is running"
                                    : "a pointer to one of its elements is in use");
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, label, hold->span,
        element ? ELEMENT_LABEL
                : hold->kind == HOLD_FOR ? "iterated here"
                                         : "this element is borrowed until the call returns",
        hold->kind == HOLD_FOR
            ? "make, copy and end such values before or after the loop, or loop over a `copy()`"
              " of the list or over indices with `while`"
            : "make, copy and end such values before or after the call");
}

/* ── A function value that is given places (#2666) ───────────────────────── */

/* `q(x, x)` with `q` a function the function was given: the function behind
 * `q` may hold a view of what lies behind its first parameter while it
 * changes what lies behind its second (`func w2(x, y) { x.both(y) }`, an
 * ordinary clash of `w2`, #1765), or a global that a caller gives as the
 * handle. A call that names `w2` places that clash on its arguments. The
 * call through `q` names no function, so the function around it says what
 * it gives (Clash.calls: the arguments of the call, each as its callers can
 * name it or as a place of its own), and a call that names a function for
 * `q` places the clashes of that function on those arguments, as the call
 * by name would (value_fn_placed):
 *
 *   - a clash that holds one place and changes another: the two land on
 *     the arguments of the record. One root: E0377. Two roots the callers
 *     of the function walked name: a clash of that function;
 *   - a clash that reads a view after it ran a function value read out of
 *     storage (RUNS_UNKNOWN): the view lands on the argument;
 *   - a record of that function in turn (it hands the arguments on to a
 *     function it was given): the record is placed on the arguments, and
 *     the function it names for that parameter is asked;
 *   - the function given for `q` is a parameter of the function walked: a
 *     record of that function, with the arguments as it names them.
 *
 * A clash that waits for a function it is given (Clash.runs) is the rule of
 * #2570 and #2645, which carry the function and one handle. */

typedef struct SunkChange {
    Effect how;
    Place  place;
    bool   table;
} SunkChange;

/* An argument of a call, in the function walked. */
typedef struct Av {
    CallArgKind      kind;
    Place            place;    /* CARG_PLACE: here */
    bool             temp;     /* a handle with no name: a place of its own (temp_place) */
    bool             far;
    const Iron_Type *type;
    bool             view;
    ViewOf           view_of;
    bool             owns;
    const Iron_Type *elem;
    const Iron_Node *fn;       /* CARG_FN; CARG_LAMBDA: the lambda */
    int              param;    /* CARG_PARAM: params[param] of the function walked */
    Iron_Span        span;     /* of the argument, when it is written here */
    int              env;      /* CARG_LAMBDA: lambda_env_of() where it is given */
} Av;

/* A handle that is given where it is made or returned (`zp(grow, shared
 * Book())`, `zp(grow, mk())`) has no name, and is one object all the same:
 * what the callee holds under the parameter and what it gives on of it are
 * that object. Its place is rooted at a symbol of its own. */
static bool temp_place(const Iron_Node *a, const Iron_Type *t, Place *out) {
    /* (`shared T()`, `heap T()`: the node has its type itself.) */
    if (a && !t && a->kind == IRON_NODE_RC) t = ((const Iron_RcExpr *)a)->resolved_type;
    if (a && !t && a->kind == IRON_NODE_HEAP) t = ((const Iron_HeapExpr *)a)->resolved_type;
    if (!a || !is_handle(t) ||
        (a->kind != IRON_NODE_CALL && a->kind != IRON_NODE_METHOD_CALL &&
         a->kind != IRON_NODE_CONSTRUCT && a->kind != IRON_NODE_RC && a->kind != IRON_NODE_HEAP))
        return false;
    ptrdiff_t at = hmgeti(g_temp_symbols, a);
    Iron_Symbol *sym = at >= 0 ? g_temp_symbols[at].value : NULL;
    if (!sym) {
        sym = (Iron_Symbol *)calloc(1, sizeof(*sym));
        if (!sym) return false;
        sym->name = "the object given";
        sym->sym_kind = IRON_SYM_VARIABLE;
        sym->decl_node = (Iron_Node *)a;
        hmput(g_temp_symbols, a, sym);
    }
    const Iron_Type *rt = t;
    while (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
    memset(out, 0, sizeof(*out));
    out->root = sym;
    out->written = sym;
    out->root_name = sym->name;
    out->root_is_handle = true;
    out->root_is_rc = rt && rt->kind == IRON_TYPE_RC;
    /* The object it is to, for a view held behind another handle of the
     * type (one_object): the result of a call may be an object that has
     * other handles, one made here (`shared T()`) has none (handle_known). */
    out->object = rc_object(t);
    return true;
}

typedef struct PendingRun {
    const Iron_Node *call;     /* the call of the function walked that is read */
    const Iron_Node *lambda;
    Av              *av;       /* malloc'd: what the lambda is called with */
    int              n;
    bool             done;
    int              env;      /* of the lambda (Av.env) */
    Hold            *loops;    /* stb_ds: the loops that are running then (#2130) */
} PendingRun;

static void pending_free(PendingRun *run) {
    free(run->av);
    arrfree(run->loops);
}

/* The lambda an argument is when its body is in the function walked: one
 * written there, or the lambda a local `val` it names is bound to. */
static const Iron_Node *local_lambda(const Iron_Node *a) {
    if (!a) return NULL;
    if (a->kind == IRON_NODE_LAMBDA) return a;
    const Iron_Node *l = bound_lambda(a);
    if (!l || a->kind != IRON_NODE_IDENT) return NULL;
    /* (A parameter that stands for a lambda of the function walked.) */
    if (!iron_borrow_bound_lambda(a)) return l;
    const Iron_Symbol *sym = ((const Iron_Ident *)a)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global) return NULL;
    return l;
}

static void av_of_arg(const Iron_Node *decl, const Iron_Node *a, Av *out) {
    memset(out, 0, sizeof(*out));
    if (a && a->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)a)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        a = ((const Iron_UnaryExpr *)a)->operand;
    if (!a) return;
    const Iron_Type *t = expr_type(a);
    out->type = t;
    out->span = a->span;
    if (a->kind == IRON_NODE_LAMBDA || bound_lambda(a)) {
        const Iron_Node *lambda = local_lambda(a);
        if (lambda) {
            out->kind = CARG_LAMBDA;
            out->fn = lambda;
            out->env = lambda_env_of(a);
        }
        return;
    }
    if (is_function_type(t)) {
        int mine = fn_param_index(decl, a);
        const Iron_Node *fn = mine >= 0 ? NULL : function_value(a);
        if (mine >= 0) {
            out->kind = CARG_PARAM;
            out->param = mine;
        } else if (fn && fn->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)fn)->body) {
            out->kind = CARG_FN;
            out->fn = fn;
        }
        return;
    }
    if (is_view(t)) {
        Hold h;
        if (!view_source_hold(a, &h)) return;
        out->kind = CARG_PLACE;
        out->place = h.place;
        if (view_is_part(&h)) part_open(&out->place, expr_type(a)->view.elem);
        out->view = true;
        out->view_of = h.view_of;
        out->owns = h.owns;
        out->elem = h.elem;
        return;
    }
    if (!place_of(a, &out->place)) {
        if (!temp_place(a, t, &out->place)) return;
        out->temp = true;
    }
    out->kind = CARG_PLACE;
    out->far = out->place.depth > 0 && is_handle(t);
}

/* Where an effect of a function lands when its parameters are `av` (and
 * its receiver `self`): effect_place() for arguments that are no nodes. */
static bool av_effect_place(const Effect *e, int recv, const Av *av, int n, const Av *self,
                            bool for_view, Place *out, bool *is_table_out) {
    memset(out, 0, sizeof(*out));
    *is_table_out = e->is_table;
    if (e->root == ROOT_SHARED || e->root == ROOT_BESIDE) return false;
    if (e->root == ROOT_GLOBAL) {
        if (e->whole || !e->global) return false;
        out->root = e->global;
        out->written = e->global;
        out->root_name = e->global->name ? e->global->name : "?";
        /* (As effect_place() says it, for one_object().) */
        out->object = global_object(e->global);
        out->at = stretch_of_call(e->global, e->late, e->maybe, NULL, NULL);
    } else if (e->root == ROOT_BEHIND) {
        /* Some object of this type, as effect_lands() says it. */
        if (!for_view) return false;
        behind_place(e->behind, NULL, out);
        out->root_is_list_handle = e->depth > 0 && strcmp(e->path[0], "items") == 0 &&
                                   e->behind && e->behind->kind == IRON_TYPE_OBJECT &&
                                   e->behind->object.decl && e->behind->object.decl->name &&
                                   strncmp(e->behind->object.decl->name, "__RcList__", 10) == 0;
    } else {
        const Av *base = e->root == ROOT_SELF ? self
                       : e->root - recv >= 0 && e->root - recv < n ? &av[e->root - recv] : NULL;
        if (!base || base->view) return false;
        bool own_handle = e->inside && e->depth == 0;
        if (base->kind == CARG_PLACE && !(base->far && !own_handle)) {
            *out = base->place;
            if (e->whole) {
                *is_table_out = is_table(base->type);
                if (!*is_table_out && !is_growable_list(base->type)) return false;
            }
        } else if (base->kind == CARG_PLACE || base->kind == CARG_NONE) {
            /* A handle that has no name where the call is made (one read
             * out of a field or an element, the result of an expression):
             * the object behind it is some object of its type, as at a
             * call by name (effect_behind, #2646). */
            const Iron_Type *object = rc_object(base->type);
            if (!for_view || !object || e->handle || e->whole || own_handle) return false;
            behind_place(object, NULL, out);
        } else {
            return false;
        }
    }
    if (out->behind && !for_view) return false;
    place_extend(out, e->path, e->depth, e->stored, e->within, e->lent, e->part);
    return true;
}

/* The hold of the clash `k` of a function whose parameters are `av`:
 * clash_hold() for arguments that are no nodes. */
static bool av_clash_hold(const Clash *k, int recv, const Av *av, int n, const Av *self, Hold *h) {
    bool unused;
    memset(h, 0, sizeof(*h));
    const Av *base = k->hold.root >= recv && k->hold.root - recv < n ? &av[k->hold.root - recv]
                                                                     : NULL;
    if (base && base->kind == CARG_PLACE && base->view) {
        /* The parameter is a view, and the argument says what it is a view
         * of: the view itself, or a place under what it reads. */
        Hold given;
        memset(&given, 0, sizeof(given));
        given.kind = HOLD_VIEW;
        given.place = base->place;
        given.view_of = base->view_of;
        given.owns = base->owns;
        given.elem = base->elem;
        if (k->kind == HOLD_FOR && k->hold.depth == 0 &&
            (base->view_of == VIEW_OF_FIXED || base->view_of == VIEW_OF_BOUNDED)) {
            /* A loop over a view of an array of fixed size: held when a
             * copy of an element refers to memory (held_view_of_fixed). */
            if (!gives_back(k->hold.elem, 0)) return false;
            *h = given;
            clash_hold_as(k, h);
            h->fixed = true;
            return true;
        }
        return hold_under_view(k, &given, h);
    }
    if (k->kind == HOLD_VIEW && k->view_of == VIEW_OF_PARAM) return false;
    if (!av_effect_place(&k->hold, recv, av, n, self, k->kind == HOLD_VIEW, &h->place, &unused))
        return false;
    h->view_of = k->view_of;
    h->owns = k->owns;
    clash_hold_as(k, h);
    return true;
}

/* Where the change `e` of a function lands that it makes through a view
 * parameter, when that parameter is the view `base` (#3185): the same steps
 * under what that is a view of, as effect_place() says it for an argument
 * that is a node.
 *
 * A view that came out of a call may be of any list under what the call was
 * given, which is a list, an array or a view parameter: what is changed
 * lies somewhere in one of its elements, and is taken for that element. */
static bool av_view_change(const Effect *e, const Av *base, Place *out) {
    if (e->handle || e->whole) return false;
    Hold given;
    memset(&given, 0, sizeof(given));
    given.kind = HOLD_VIEW;
    given.place = base->place;
    given.view_of = base->view_of;
    given.owns = base->owns;
    given.elem = base->elem;
    if (!view_is_part(&given))
        return place_under_given(&given, e->path, e->depth, e->stored, e->within, out);
    *out = base->place;
    /* (The element type is said of a growable list alone.) */
    place_push(out, ELEMENT, base->elem || view_of_param(base->view_of), PLACE_WRITTEN);
    return true;
}

/* A change `e` that `fn` makes through its view parameter `param` lands on
 * an element of what a call was given that returned the view
 * (av_view_change): can it still not be one that ends the hold `h`? The
 * types say so in two cases. A String that is assigned holds no list, no
 * array and no builder, so a view of one of those does not end with it.
 * And a loop over the list the call was given is not over the one the view
 * is of when their elements have different types: that one is stored in an
 * element, and its elements are not in the loop's copy. */
static bool part_change_misses(const Effect *e, const Iron_Node *param, const Av *base,
                               const Hold *h) {
    if (base->view_of != VIEW_OF_PART && base->view_of != VIEW_OF_PARAM_PART) return false;
    const Iron_Type *vt = param && param->kind == IRON_NODE_PARAM
                              ? ((const Iron_Param *)param)->resolved_type : NULL;
    const Iron_Type *elem = is_view(vt) ? vt->view.elem : NULL;
    if (!elem) return false;
    if (h->kind == HOLD_FOR)
        return base->elem && same_place_known(&base->place, &h->place) &&
               !iron_type_equals(elem, base->elem);
    if (h->kind != HOLD_VIEW || h->view_of == VIEW_OF_TEXT || view_is_part(h)) return false;
    const Iron_Type *t = elem;
    for (int i = 1; t && i < e->depth; i++) {
        const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
        t = NULL;
        for (int f = 0; od && f < od->field_count; f++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[f];
            if (fd && fd->kind == IRON_NODE_FIELD && fd->name && strcmp(fd->name, e->path[i]) == 0)
                t = fd->resolved_type;
        }
    }
    return t && t->kind == IRON_TYPE_STRING;
}

static uint64_t call_arg_hash(uint64_t h, const CallArg *a) {
    h = (h ^ (uint64_t)a->kind ^ (a->named ? 1u << 4 : 0) ^ (a->far ? 1u << 5 : 0) ^
         (a->view ? 1u << 6 : 0) ^ ((uint64_t)a->view_of << 8) ^ (a->owns ? 1u << 16 : 0) ^
         ((uint64_t)(uint32_t)a->param << 20)) * 0x100000001b3ull;
    if (a->kind == CARG_PLACE && a->named) {
        /* (By what it says, not by an address: the hash of the clashes of a
         * function is a key of the summary cache.) */
        h = (h ^ (uint64_t)(uint32_t)a->at.root ^ ((uint64_t)a->at.depth << 32) ^
             ((uint64_t)a->at.stored << 40) ^ ((uint64_t)a->at.within << 48)) * 0x100000001b3ull;
        for (const char *s = a->at.global && a->at.global->name ? a->at.global->name : ""; *s; s++)
            h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        for (int i = 0; i < a->at.depth; i++) {
            for (const char *s = a->at.path[i]; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
            h = (h ^ 0x2e) * 0x100000001b3ull;
        }
    } else if (a->kind == CARG_PLACE) {
        for (const char *s = a->own.root_name ? a->own.root_name : ""; *s; s++)
            h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = (h ^ (uint64_t)(uint32_t)a->own.within) * 0x100000001b3ull;
        for (int i = 0; i < a->own.depth; i++) {
            for (const char *s = a->own.path[i]; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
            h = (h ^ 0x2e) * 0x100000001b3ull;
        }
    } else if (a->kind == CARG_FN) {
        char who[200];
        callee_text(a->fn, who, sizeof(who));
        for (const char *s = who; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    } else if (a->kind == CARG_NONE && is_handle(a->type)) {
        /* (same_call_arg: a handle that is no place, by its object.) */
        const Iron_Type *o = rc_object(a->type);
        const char *name = o && o->kind == IRON_TYPE_OBJECT && o->object.decl && o->object.decl->name
                               ? o->object.decl->name : "?";
        h = (h ^ 0x68) * 0x100000001b3ull;
        for (const char *s = name; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    }
    return h;
}

static bool same_call_arg(const CallArg *a, const CallArg *b) {
    if (a->kind != b->kind || a->named != b->named || a->far != b->far || a->view != b->view ||
        a->view_of != b->view_of || a->owns != b->owns || a->fn != b->fn || a->param != b->param)
        return false;
    if (a->kind == CARG_NONE) {
        /* An argument that is no place is one all the same when it is a
         * handle: what is changed behind it is behind some object of its
         * type (param_call_put, #2909). */
        if (is_handle(a->type) != is_handle(b->type)) return false;
        return !is_handle(a->type) || a->type == b->type || iron_type_equals(a->type, b->type);
    }
    if (a->kind != CARG_PLACE) return true;
    if ((a->type != b->type && !(a->type && b->type && iron_type_equals(a->type, b->type))) ||
        (a->elem != b->elem && !(a->elem && b->elem && iron_type_equals(a->elem, b->elem))))
        return false;
    if (a->named) return same_effect(&a->at, &b->at);
    return a->own.root == b->own.root && a->own.stored == b->own.stored &&
           same_part(&a->own.part, &b->own.part) &&
           a->own.within == b->own.within &&
           equal_place(&a->own, &b->own);
}

/* The record of these arguments (the one kept, when there is one). */
static const CallRec *call_rec_of(const CallArg *args, int n) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)n;
    for (int i = 0; i < n; i++) h = call_arg_hash(h, &args[i]);
    for (int i = 0; i < (int)arrlen(g_call_recs); i++) {
        const CallRec *r = g_call_recs[i];
        if (r->hash != h || r->count != n) continue;
        bool same = true;
        for (int k = 0; same && k < n; k++) same = same_call_arg(&r->args[k], &args[k]);
        if (same) return r;
    }
    CallRec *r = (CallRec *)calloc(1, sizeof(CallRec) + sizeof(CallArg) * (size_t)n);
    if (!r) return NULL;
    r->hash = h;
    r->count = n;
    for (int i = 0; i < n; i++) r->args[i] = args[i];
    arrput(g_call_recs, r);
    return r;
}

/* The record of the arguments `av`, as the function walked says them to
 * its callers. Also when none of them is a place, or there is none: the
 * function behind the value may hold a view of a global, or of a place of
 * its own, while it runs a function it is given, and may change a global
 * through a function it gives by name. */
static const CallRec *call_rec_from(Structural *c, const Av *av, int n) {
    if (n < 0) return NULL;
    CallArg few[8], *args = few;
    if (n > 8) {
        args = (CallArg *)malloc(sizeof(CallArg) * (size_t)n);
        if (!args) return NULL;
    }
    for (int i = 0; i < n; i++) {
        CallArg *a = &args[i];
        memset(a, 0, sizeof(*a));
        /* (A lambda of the function walked is nothing its callers name.) */
        a->kind = av[i].kind == CARG_LAMBDA ? CARG_NONE : av[i].kind;
        a->type = av[i].type;
        if (av[i].kind == CARG_FN) {
            a->fn = av[i].fn;
        } else if (av[i].kind == CARG_PARAM) {
            a->param = av[i].param;
        } else if (av[i].kind == CARG_PLACE) {
            a->far = av[i].far;
            a->view = av[i].view;
            a->view_of = av[i].view_of;
            a->owns = av[i].owns;
            a->elem = av[i].elem;
            a->named = place_effect(&av[i].place, c->decl, &a->at) ||
                       (!a->view && lent_mode(a->type) &&
                        lent_effect(&av[i].place, c->decl, &a->at));
            if (!a->named) {
                memset(&a->at, 0, sizeof(a->at));
                a->own = av[i].place;
                /* A place with no symbol has no one identity. */
                if (!a->own.root) {
                    memset(a, 0, sizeof(*a));
                    a->type = av[i].type;
                    continue;
                }
            }
        }
    }
    const CallRec *rec = call_rec_of(args, n);
    if (args != few) free(args);
    return rec;
}

/* The function walked calls what it was given for params[runs - 1] with
 * `av`: its clash that says so, when one of the arguments is a place. */
static void call_record_put(Structural *c, int runs, const Av *av, int n, Iron_Span span,
                            const Iron_Node *holder) {
    if (!c->collect) return;
    const CallRec *rec = call_rec_from(c, av, n);
    if (!rec) return;
    Clash k;
    memset(&k, 0, sizeof(k));
    k.kind = HOLD_VIEW;
    k.hold.root = ROOT_GLOBAL;     /* no hold and no change: the function */
    k.change.root = ROOT_GLOBAL;   /* behind the value has them */
    k.span = span;
    k.holder = holder;
    k.runs = runs;
    k.calls = rec;
    clash_put(c->collect, &k);
}

/* The argument `a` of a record of a function whose parameters are `av`, in
 * the function walked. */
static void av_through(const CallArg *a, int recv, const Av *av, int n, const Av *self, Av *out) {
    bool unused;
    memset(out, 0, sizeof(*out));
    out->type = a->type;
    switch (a->kind) {
        case CARG_NONE:
        case CARG_LAMBDA:   /* (never in a record) */
            return;
        case CARG_FN:
            out->kind = CARG_FN;
            out->fn = a->fn;
            return;
        case CARG_PARAM:
            if (a->param - recv >= 0 && a->param - recv < n &&
                (av[a->param - recv].kind == CARG_FN || av[a->param - recv].kind == CARG_PARAM ||
                 av[a->param - recv].kind == CARG_LAMBDA))
                *out = av[a->param - recv];
            return;
        case CARG_PLACE:
            break;
    }
    if (!a->named) {
        out->place = a->own;
    } else if (a->view && a->view_of == VIEW_OF_PARAM) {
        /* A view the function was given itself: what the argument says. */
        const Av *base = a->at.root - recv >= 0 && a->at.root - recv < n ? &av[a->at.root - recv]
                                                                         : NULL;
        if (a->at.depth == 0 && base && base->kind == CARG_PLACE && base->view) *out = *base;
        return;
    } else {
        Effect e = a->at;
        /* (The place of the handle itself, not a change through it.) */
        e.whole = false;
        const Av *base = e.root == ROOT_SELF ? self
                       : e.root - recv >= 0 && e.root - recv < n ? &av[e.root - recv] : NULL;
        (void)base;
        if (!av_effect_place(&e, recv, av, n, self, true, &out->place, &unused)) return;
    }
    out->kind = CARG_PLACE;
    out->far = a->far;
    out->view = a->view;
    out->view_of = a->view_of;
    out->owns = a->owns;
    out->elem = a->elem;
}

/* How a report about `fn` starts: `direct`, the function is named at this
 * call, which gives it to `via`. Otherwise a function further down names
 * it, and this call gives the places. */
static void value_lead(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                       const Iron_Node *via, bool direct, char *lead, size_t size) {
    char who[200], to[200];
    callee_text(fn, who, sizeof(who));
    if (via) callee_text(via, to, sizeof(to));
    else snprintf(to, sizeof(to), "a function");
    if (direct) {
        snprintf(lead, size, "cannot give `%s` here: `%s` calls it", who, to);
    } else {
        char outer[200];
        const Iron_Node *callee = target_of(c->summaries, call);
        if (callee) callee_text(callee, outer, sizeof(outer));
        else snprintf(outer, sizeof(outer), "this function");
        snprintf(lead, size, "cannot call `%s` here: through it `%s` calls `%s`", outer, to, who);
    }
}

/* `lead` calls `fn` so that it makes the change `e` of `place`, a list the
 * loop `hold` is over (or one around it): `loop` says whose loop. (The
 * caller has noted the report.) */
static void report_loop_change(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                               const char *lead, const Effect *e, const Hold *hold,
                               const Place *place, const char *loop) {
    char name[160], who[200], where[320], label[560], msg[1000];
    /* (The list of a `shared` list handle is the handle by its name.) */
    Place shown = hold->place;
    const Iron_Type *in = shown.object;
    if (in && in->kind == IRON_TYPE_OBJECT && in->object.decl && in->object.decl->name &&
        strncmp(in->object.decl->name, "__RcList__", 10) == 0)
        shown.root_is_list_handle = true;
    place_text(&shown, name, sizeof(name));
    callee_text(fn, who, sizeof(who));
    where[0] = '\0';
    if (e->cause.line != 0) {
        const char *file = e->cause.filename ? e->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)e->cause.line);
    }
    Place may;
    place = part_hit(e, place, e->is_table, hold, &may);
    const char *thing = held_thing(hold), *at = "iterated here";
    const char *does = "changes";
    if (element_change(place, e->replaced, e->owned, hold)) {
        does = element_change_text(place, e->replaced, e->is_table, e->builder, hold, true);
        at = ELEMENT_LABEL;
    }
    snprintf(msg, sizeof(msg), "%s so that it %s %s `%s` while %s over it is running", lead, does,
             thing, name, loop);
    snprintf(label, sizeof(label), "`%s` makes the change%s", who, where);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg, label, hold->span, at,
                                  "give it a function that leaves this alone, make the change after "
                                  "the loop, or loop over a `copy()`");
}

/* The function `fn`, which `via` calls with places this call gives, makes
 * the change `e` of `place`, which the view `hold` of this function is of. */
static void report_value_change(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                                const Iron_Node *via, bool direct, const Effect *e,
                                const Hold *hold, const Place *place) {
    if (view_reported(c, call, hold) || already_e0370(c, call)) return;
    char who[200], lead[520], does[240], of[200], msg[1000], label[480], where[320];
    callee_text(fn, who, sizeof(who));
    value_lead(c, call, fn, via, direct, lead, sizeof(lead));
    if (hold->kind == HOLD_FOR) {
        report_loop_change(c, call, fn, lead, e, hold, place, "a `for` loop");
        return;
    }
    where[0] = '\0';
    if (e->cause.line != 0) {
        const char *file = e->cause.filename ? e->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)e->cause.line);
    }
    view_change_text(e, place, hold, true, does, sizeof(does), of, sizeof(of));
    snprintf(msg, sizeof(msg), "%s so that it %s while a view of %s is in use", lead, does, of);
    snprintf(label, sizeof(label), "`%s` does that%s", who, where);
    view_door(c, hold, call)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg,
                       label, hold->span, hold->turned ? view_label(hold) : VIEW_LABEL,
                       hold->turned ? view_hint(hold) : VIEW_HINT);
}

/* A change the call that is being placed makes through a function it gives
 * (`ap1(grow, o)`: `grow` is called with `o`), or that its callee makes so
 * (Clash.changed): `e`, of `place` here. It is an effect of the call that
 * what a function changes (effects_of) does not say, so it is compared
 * here, with the views and the `for` loops: a list that changes under a
 * pointer to an element stops the program at its pin. The first walk makes
 * it a change of this function for its callers and compares it with the
 * loops; the second compares it with the views that are held. `fn` NULL: the callee of the call itself
 * makes it. True when a report was made. */
static bool value_change_met(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                             const Iron_Node *via, bool direct, const Effect *e,
                             const Place *place, bool table) {
    bool handed = c->collect && c->later == 0;
    if (c->change_sink) {
        SunkChange sunk = { *e, *place, table };
        arrput(*c->change_sink, sunk);
        return false;
    }
    Clash k;
    memset(&k, 0, sizeof(k));
    if (!c->view_pass && handed && place_effect(place, c->decl, &k.change)) {
        k.change.replaced = e->replaced;
        k.change.shrinks = e->shrinks;
        k.change.owned = e->owned;
        k.change.filled = e->filled;
        k.change.inside = e->inside;
        k.change.text = e->text;
        k.change.builder = e->builder;
        k.change.reorders = e->reorders;
        k.change.plain = e->plain;
        k.change.counted = e->counted;
        k.change.handle = e->handle;
        k.change.is_table = table;
        k.change.cause = e->cause;
        k.kind = HOLD_VIEW;
        k.hold.root = ROOT_GLOBAL;
        k.span = e->cause;
        k.holder = fn ? fn : target_of(c->summaries, call);
        k.changed = true;
        k.calls = call_rec_of(NULL, 0);
        if (k.calls) clash_put(c->collect, &k);
    }
    /* A `for` loop of this function that the call is in, as at a call that
     * makes the change by name (#2130). What is changed through an
     * interface is left to the pin (routed_changes), and what a function
     * given here changes of a global is compared where it is given
     * (function_value_restructures). */
    bool loops = !c->view_pass && !c->collect && !c->change_routed &&
                 !(fn && direct && e->root == ROOT_GLOBAL);
    /* (The first walk holds the views a callee holds around a lambda the
     * call is in: runs_holds.) */
    if (handed && !e->handle) {
        c->views_only = c->view_pass || c->change_routed;
        note_clashes(c, place, e, table, e->cause, c->call_own, c->call_own_count);
        c->views_only = false;
    }
    int held = (int)arrlen(c->holds);
    bool met = false;
    for (int v = held - 1 + c->call_own_count; v >= 0; v--) {
        bool mine = v >= held;
        if (!mine && v < c->barrier) break;
        const Hold *h = mine ? &c->call_own[v - held] : &c->holds[v];
        if (h->kind == HOLD_FOR ? !loops || !effect_hits(e, place, table, h)
                                : h->kind != HOLD_VIEW || !view_hit(e, place, table, h))
            continue;
        if (fn) report_value_change(c, call, fn, via, direct, e, h, place);
        else report_call(c, call, target_of(c->summaries, call), e, h, place);
        if (report_ends(c, call, true, &met)) return true;
    }
    return met;
}

/* The function `fn`, which `via` calls with `av`, holds `hold` (its clash
 * `k`) while it changes `place`, and here both are one place. */
static void report_value_clash(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                               const Iron_Node *via, bool direct, const Clash *k,
                               const Hold *hold, const Place *place) {
    if (view_reported(c, call, hold) || already_given_twice(c, call) || already_e0370(c, call))
        return;
    char name[160], who[200], label[480], msg[1000], where[320], lead[520];
    place_text(&hold->place, name, sizeof(name));
    callee_text(fn, who, sizeof(who));
    value_lead(c, call, fn, via, direct, lead, sizeof(lead));
    where[0] = '\0';
    if (k->change.cause.line != 0) {
        const char *file = k->change.cause.filename ? k->change.cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file,
                 (unsigned)k->change.cause.line);
    }
    snprintf(label, sizeof(label), "`%s` does that under another name%s", who, where);
    const char *hint =
        "give it a function that makes the change before it takes hold of this or after it has "
        "let go of it, or call the function by its name with two objects";
    if (hold->kind == HOLD_VIEW) {
        char does[240], of[200];
        view_change_text(&k->change, place, hold, true, does, sizeof(does), of, sizeof(of));
        snprintf(msg, sizeof(msg), "%s so that it %s while a view of %s that it holds is in use",
                 lead, does, of);
        view_door(c, hold, call)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                           msg, label, hold->span, "this view is read after the change", hint);
        return;
    }
    Place may;
    place = part_hit(&k->change, place, k->change.is_table, hold, &may);
    const char *thing = held_thing(hold);
    if (element_change(place, k->change.replaced, k->change.owned, hold)) {
        const char *does = element_change_text(place, k->change.replaced, k->change.is_table,
                                               k->change.builder, hold, true);
        snprintf(label, sizeof(label), "`%s` %s it under another name%s", who, does, where);
        snprintf(msg, sizeof(msg),
                 "%s so that it %s %s `%s` while its own `for` loop over it is running", lead,
                 does, thing, name);
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg, label, hold->span, ELEMENT_LABEL, hint);
        return;
    }
    if (hold->kind == HOLD_FOR)
        snprintf(msg, sizeof(msg),
                 "%s so that it changes %s `%s` while its own `for` loop over it is running", lead,
                 thing, name);
    else
        snprintf(msg, sizeof(msg),
                 "%s so that it changes list `%s` while it has a pointer to one of its elements in "
                 "use",
                 lead, name);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg, label, hold->span,
                                  hold->kind == HOLD_FOR ? "iterated here"
                                                         : "this element is borrowed here",
                                  hint);
}

static bool call_record_meets(Structural *c, const Iron_Node *call, const Iron_Node *owner,
                              const Clash *k, const Av *av, int n, const Av *self, int depth);

#define VALUE_DEPTH_MAX 8

/* The view `h`, or the list a loop is over, as the one argument of a record
 * (Clash.held). */
static const CallRec *held_rec(const Hold *h) {
    CallArg a;
    memset(&a, 0, sizeof(a));
    a.kind = CARG_PLACE;
    a.own = h->place;
    a.view = h->kind == HOLD_VIEW;
    a.view_of = h->view_of;
    a.owns = h->owns;
    a.elem = h->elem;
    return call_rec_of(&a, 1);
}

/* The function walked reads the view `h` after it ran, or let a callee
 * run, or is in the loop `h` while it runs or lets a callee run, what it was
 * given for params[runs - 1], with the arguments `with` (NULL: none of them
 * a place): its clash that says so (Clash.runs). A view
 * of a place its callers cannot name is one of its own, and matters to them
 * when the function is given that place as well (Clash.held). */
static void runs_clash_put(Structural *c, const Hold *h, Iron_Span span, const Iron_Node *holder,
                           int runs, const CallRec *with) {
    if (!c->collect || c->later > 0) return;
    if (h->kind != HOLD_VIEW && (h->kind != HOLD_FOR || h->elements_only || !with)) return;
    Clash n;
    memset(&n, 0, sizeof(n));
    n.kind = h->kind;
    n.span = span;
    n.holder = holder;
    n.runs = runs;
    if (held_effect(h, c->decl, &n.hold)) {
        n.hold.is_table = h->is_table;
        n.hold.elem = h->elem;
        n.fixed = h->fixed;
        n.view_of = h->view_of;
        n.owns = h->owns;
        n.turned = h->turned;
        n.run_with = with;
        clash_put(c->collect, &n);
        return;
    }
    if (!with || !h->place.root) return;
    bool same = false;
    for (int i = 0; !same && i < with->count; i++)
        same = with->args[i].kind == CARG_PLACE && !with->args[i].named &&
               with->args[i].own.root == h->place.root;
    if (!same) return;
    memset(&n.hold, 0, sizeof(n.hold));
    n.hold.root = ROOT_GLOBAL;
    n.change.root = ROOT_GLOBAL;
    if (h->kind == HOLD_FOR) {
        n.hold.is_table = h->is_table;
        n.fixed = h->fixed;
    }
    n.calls = with;
    n.held = held_rec(h);
    if (n.held) clash_put(c->collect, &n);
}

/* The loops that are running where the function walked calls, or lets a
 * callee call, what it was given for params[runs - 1] with the arguments
 * `with`: a clash each, for the caller that names the function (#2130). A
 * function that is given no place changes nothing under a parameter, and
 * what it changes by name is held against the loops (callee_loop_holds). */
static void loops_run(Structural *c, int runs, const CallRec *with) {
    if (!c->collect || c->view_pass || !with) return;
    bool place = false;
    for (int i = 0; !place && i < with->count; i++) place = with->args[i].kind == CARG_PLACE;
    if (!place) return;
    for (int k = (int)arrlen(c->holds) - 1; k >= c->barrier; k--) {
        const Hold *h = &c->holds[k];
        if (h->kind == HOLD_FOR)
            runs_clash_put(c, h, h->span, h->iterator ? h->iterator : c->decl, runs, with);
    }
}

static void report_run_with(Structural *c, const Iron_Node *call, const Iron_Node *holder,
                            const Iron_Node *fn, const Effect *e, const Hold *hold,
                            const Place *place);

/* `holder` reads the view `h` after it ran `fn`, which this call names,
 * with the arguments `next` (the function walked says them). What `fn`
 * changes under its own parameters lands on them: one root with the view,
 * E0377; two roots the callers of the function walked name, its clash.
 * What `fn` changes through a function it gives by name counts as well
 * (Clash.changed), and so does what a function changes that `fn` calls
 * because it was given it (a record of `fn`, whose function is among
 * `next`). With `globals`, what `fn` changes of a global by itself is asked
 * here too (function_changes_held). True when a report was made. */
static bool run_changes(Structural *c, const Iron_Node *call, const Iron_Node *holder,
                        const Iron_Node *fn, const Av *next, int n, const Hold *h, Iron_Span span,
                        bool globals, int depth) {
    if (!effect_decl(fn)) return false;
    Iron_Node **fparams, *body;
    int fcount, frecv;
    decl_params(fn, &fparams, &fcount, &frecv, &body);
    if (!body) return false;
    if (fcount - frecv != n) n = 0;
    if (globals && function_changes_held(c, call, fn, holder, h, span, holder, next, n))
        return true;
    const Effect *own_effects = effects_of(fn), *routed = routed_of(fn);
    const Clash *theirs = clashes_of(fn);
    int own_count = (int)arrlen(own_effects), routed_count = (int)arrlen(routed);
    int total = own_count + routed_count + (int)arrlen(theirs);
    for (int i = 0; i < total; i++) {
        const Effect *e;
        if (i < own_count + routed_count) {
            e = i < own_count ? &own_effects[i] : &routed[i - own_count];
            if (e->root < 0) continue;
            /* (Made through an interface, under a loop: left to its pin, as
             * for a call by name, routed_changes.) */
            if (h->kind != HOLD_VIEW && i >= own_count && !e->viewed) continue;
        } else {
            const Clash *kf = &theirs[i - own_count - routed_count];
            if (!kf->changed) continue;
            e = &kf->change;
        }
        Place place;
        bool table;
        if (!av_effect_place(e, frecv, next, n, NULL, h->kind == HOLD_VIEW, &place, &table))
            continue;
        if (one_root(&place, h)) {
            if (!effect_hits(e, &place, table, h) || c->collect) continue;
            report_run_with(c, call, holder, fn, e, h, &place);
            return true;
        }
        Effect hold, change;
        if (!c->collect || c->later > 0 || e->handle ||
            !held_effect(h, c->decl, &hold) || !place_effect(&place, c->decl, &change))
            continue;
        hold.is_table = h->is_table;
        hold.elem = h->elem;
        change.replaced = e->replaced;
        change.shrinks = e->shrinks;
        change.owned = e->owned;
        change.filled = e->filled;
        change.inside = e->inside;
        change.text = e->text;
        change.builder = e->builder;
        change.reorders = e->reorders;
        change.plain = e->plain;
        change.counted = e->counted;
        change.maybe = e->maybe;
        change.is_table = table;
        change.cause = e->cause;
        clash_add(c, &hold, h, span, holder, &change);
    }
    /* The functions `fn` calls because it was given them. */
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (!kf->calls || kf->changed || kf->held) continue;
        int at = kf->runs - 1 - frecv;
        if (at < 0 || at >= n || (next[at].kind != CARG_FN && next[at].kind != CARG_PARAM)) continue;
        Av *args = NULL;
        for (int a = 0; a < kf->calls->count; a++) {
            Av one;
            av_through(&kf->calls->args[a], frecv, next, n, NULL, &one);
            arrput(args, one);
        }
        bool reported = false;
        if (next[at].kind == CARG_PARAM)
            runs_clash_put(c, h, span, holder, next[at].param + 1,
                           call_rec_from(c, args, (int)arrlen(args)));
        else if (depth < VALUE_DEPTH_MAX)
            reported = run_changes(c, call, holder, next[at].fn, args, (int)arrlen(args), h, span,
                                   true, depth + 1);
        arrfree(args);
        if (reported) return true;
    }
    return false;
}

/* The clash `k` of `owner`, whose parameters are `av` here: `owner` reads
 * the view `h` after it ran what it was given for params[k->runs - 1], with
 * the arguments of `k->run_with`. A function by name is asked what it
 * changes; a parameter of the function walked makes the clash that
 * function's. True when a report was made. */
static bool value_runs_placed(Structural *c, const Iron_Node *call, const Iron_Node *owner,
                              const Clash *k, int recv, const Av *av, int n, const Av *self,
                              const Hold *h, int depth) {
    int at = k->runs - 1 - recv;
    if (at < 0 || at >= n || (av[at].kind != CARG_FN && av[at].kind != CARG_PARAM)) return false;
    Av *next = NULL;
    for (int i = 0; k->run_with && i < k->run_with->count; i++) {
        Av one;
        av_through(&k->run_with->args[i], recv, av, n, self, &one);
        arrput(next, one);
    }
    const Iron_Node *holder = k->holder ? k->holder : owner;
    bool reported = false;
    if (av[at].kind == CARG_PARAM)
        runs_clash_put(c, h, k->span, holder, av[at].param + 1,
                       call_rec_from(c, next, (int)arrlen(next)));
    else if (depth < VALUE_DEPTH_MAX)
        reported = run_changes(c, call, holder, av[at].fn, next, (int)arrlen(next), h, k->span,
                               true, depth + 1);
    arrfree(next);
    return reported;
}

/* What `fn`, which `via` calls with `av`, changes by itself: each change
 * as value_change_met() takes it. */
static bool value_fn_changes(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                             const Iron_Node *via, int recv, const Av *av, int n, bool direct) {
    const Effect *own_effects = effects_of(fn), *routed = routed_of(fn);
    int own_count = (int)arrlen(own_effects);
    bool met = false;
    for (int i = 0; i < own_count + (int)arrlen(routed); i++) {
        const Effect *e = i < own_count ? &own_effects[i] : &routed[i - own_count];
        Place place;
        bool table;
        if (e->root == ROOT_SHARED) {
            /* Some shared list of this element type, as at a call by name. */
            int held = (int)arrlen(c->holds);
            for (int k = held - 1 + c->call_own_count; c->view_pass && k >= 0; k--) {
                bool mine = k >= held;
                if (!mine && k < c->barrier) break;
                const Hold *h = mine ? &c->call_own[k - held] : &c->holds[k];
                if (h->kind != HOLD_VIEW || h->is_table || !h->elem || !h->place.root_is_rc ||
                    !iron_type_equals(h->elem, e->elem))
                    continue;
                report_call(c, call, fn, e, h, NULL);
                if (report_ends(c, call, true, &met)) return true;
            }
            continue;
        }
        if (!av_effect_place(e, recv, av, n, NULL, true, &place, &table)) continue;
        c->change_routed = i >= own_count && !e->viewed;
        bool told = value_change_met(c, call, fn, via, direct, e, &place, table);
        c->change_routed = false;
        if (report_ends(c, call, told, &met)) return true;
    }
    return met;
}

/* The clashes of `fn`, which is not called here by its name: `via` calls
 * it with `av`. Placed as call_clashes() places those of a callee. True
 * when a report was made. */
static bool value_fn_placed(Structural *c, const Iron_Node *call, const Iron_Node *fn,
                            const Iron_Node *via, const Av *av, int n, int depth) {
    if (!effect_decl(fn)) return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    if (!body || count - recv != n) return false;
    const Clash *theirs = clashes_of(fn);
    bool met = false;   /* as in call_clashes(), #2996 */
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (kf->changed) {
            Place place;
            bool table;
            if (av_effect_place(&kf->change, recv, av, n, NULL, true, &place, &table) &&
                report_ends(c, call, value_change_met(c, call, fn, via, depth == 1, &kf->change,
                                                      &place, table), &met))
                return true;
            continue;
        }
        if (kf->calls) {
            if (report_ends(c, call, call_record_meets(c, call, fn, kf, av, n, NULL, depth), &met))
                return true;
            continue;
        }
        /* (One that gives something to a function it is given: #2570,
         * #2645.) */
        if (kf->given || kf->gives) continue;
        Hold h;
        if (!av_clash_hold(kf, recv, av, n, NULL, &h)) continue;
        if (kf->runs && kf->runs != RUNS_UNKNOWN) {
            /* It reads a view after it ran a function it was given, which
             * the arguments name here. */
            if (report_ends(c, call,
                            value_runs_placed(c, call, fn, kf, recv, av, n, NULL, &h, depth), &met))
                return true;
            continue;
        }
        if (kf->runs == RUNS_UNKNOWN) {
            const Iron_Node *was = c->given_to;
            c->given_to = via;
            bool told = unknown_held(c, call, fn, &h, kf->span, kf->holder, true);
            c->given_to = was;
            if (report_ends(c, call, told, &met)) return true;
            continue;
        }
        Place changed_place;
        bool table;
        int changes = kf->change.root - recv;
        if (kf->change.root >= recv && changes < n && av[changes].kind == CARG_PLACE &&
            av[changes].view) {
            table = false;
            if (!av_view_change(&kf->change, &av[changes], &changed_place) ||
                part_change_misses(&kf->change, params[kf->change.root], &av[changes], &h))
                continue;
        } else if (!av_effect_place(&kf->change, recv, av, n, NULL, h.kind == HOLD_VIEW,
                                    &changed_place, &table)) {
            continue;
        }
        if (one_root(&changed_place, &h)) {
            if (!effect_hits(&kf->change, &changed_place, table, &h) || c->collect) continue;
            report_value_clash(c, call, fn, via, depth == 1, kf, &h, &changed_place);
            if (report_ends(c, call, true, &met)) return true;
            continue;
        }
        if (!c->collect || c->later > 0) continue;
        Effect hold, change;
        if (!held_effect(&h, c->decl, &hold) ||
            !place_effect(&changed_place, c->decl, &change))
            continue;
        hold.is_table = h.is_table;
        hold.elem = kf->hold.elem;
        change.replaced = kf->change.replaced;
        change.shrinks = kf->change.shrinks;
        change.owned = kf->change.owned;
        change.filled = kf->change.filled;
        change.inside = kf->change.inside;
        change.text = kf->change.text;
        change.builder = kf->change.builder;
        change.reorders = kf->change.reorders;
        change.plain = kf->change.plain;
        change.counted = kf->change.counted;
        change.maybe = kf->change.maybe;
        change.is_table = table;
        change.cause = kf->change.cause;
        clash_add(c, &hold, &h, kf->span, kf->holder, &change);
    }
    return value_fn_changes(c, call, fn, via, recv, av, n, depth == 1) || met;
}

/* The record `k` of `owner`, whose parameters are `av` here: `owner` calls
 * what it was given for params[k->runs - 1] with the arguments of the
 * record. True when a report was made. */
static bool call_record_meets(Structural *c, const Iron_Node *call, const Iron_Node *owner,
                              const Clash *k, const Av *av, int n, const Av *self, int depth) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(owner, &params, &count, &recv, &body);
    const CallRec *rec = k->calls;
    int at = k->runs - 1 - recv;
    if (count - recv != n || at < 0 || at >= n) return false;
    const Av *target = &av[at];
    if (target->kind != CARG_FN && target->kind != CARG_PARAM && target->kind != CARG_LAMBDA)
        return false;
    Av few[8], *next = few;
    if (rec->count > 8) {
        next = (Av *)malloc(sizeof(Av) * (size_t)rec->count);
        if (!next) return false;
    }
    for (int i = 0; i < rec->count; i++) av_through(&rec->args[i], recv, av, n, self, &next[i]);
    bool reported = false;
    if (target->kind == CARG_LAMBDA) {
        /* A lambda of the function walked is called with these: its body is
         * read with them (run_pending, #2677), under the views the call
         * gives it (runs_holds). */
        PendingRun run;
        memset(&run, 0, sizeof(run));
        run.call = call;
        run.lambda = target->fn;
        run.n = rec->count;
        run.env = target->env;
        if (k->held && k->kind == HOLD_FOR) {
            /* A loop over a list of an object of the callee's own, which it
             * gives the lambda. */
            Av list;
            av_through(&k->held->args[0], recv, av, n, self, &list);
            Hold own;
            memset(&own, 0, sizeof(own));
            own.kind = HOLD_FOR;
            own.place = list.place;
            own.is_table = k->hold.is_table;
            own.fixed = k->fixed;
            own.elem = list.elem;
            own.span = k->span;
            own.iterator = k->holder ? k->holder : owner;
            own.lambda_depth = c->lambda_depth;
            if (list.kind == CARG_PLACE) arrput(run.loops, own);
        }
        /* The loops of `owner` that are running when it calls the parameter
         * with these arguments. */
        const Clash *theirs = k->held ? NULL : clashes_of(owner);
        for (int i = 0; i < (int)arrlen(theirs); i++) {
            const Clash *kf = &theirs[i];
            Hold h;
            if (kf->kind != HOLD_FOR || kf->calls || kf->given || kf->runs != k->runs ||
                kf->run_with != rec || !av_clash_hold(kf, recv, av, n, self, &h))
                continue;
            h.lambda_depth = c->lambda_depth;
            arrput(run.loops, h);
        }
        run.av = (Av *)malloc(sizeof(Av) * (size_t)(rec->count > 0 ? rec->count : 1));
        if (run.av) {
            for (int i = 0; i < rec->count; i++) run.av[i] = next[i];
            arrput(c->pending, run);
        }
    } else if (k->held) {
        /* `owner` reads a view of a place of its own after the call. */
        Av view;
        Hold h;
        av_through(&k->held->args[0], recv, av, n, self, &view);
        memset(&h, 0, sizeof(h));
        h.kind = k->kind;
        h.is_table = k->hold.is_table;
        h.fixed = k->fixed;
        h.place = view.place;
        h.view_of = view.view_of;
        h.owns = view.owns;
        h.elem = view.elem;
        h.span = k->span;
        const Iron_Node *holder = k->holder ? k->holder : owner;
        if (view.kind != CARG_PLACE || view.view != (k->kind == HOLD_VIEW)) {
            /* (No place here.) */
        } else if (target->kind == CARG_PARAM) {
            runs_clash_put(c, &h, k->span, holder, target->param + 1,
                           call_rec_from(c, next, rec->count));
        } else if (depth < VALUE_DEPTH_MAX) {
            reported = run_changes(c, call, holder, target->fn, next, rec->count, &h, k->span,
                                   true, depth + 1);
        }
    } else if (target->kind == CARG_PARAM) {
        if (c->param_sink)
            param_call_put(c->param_sink, target->param, call_rec_from(c, next, rec->count));
        call_record_put(c, target->param + 1, next, rec->count, k->span, k->holder);
        /* The views this function reads after the call: read after the
         * function it was given ran with these arguments. The first walk
         * has the views a callee holds around the lambda the call is
         * written in (runs_holds: `hg(func() { ap1(q, gs) })`, #2697). */
        int held = (int)arrlen(c->holds);
        const CallRec *with = c->view_pass || c->lambda_depth > 0
                                  ? call_rec_from(c, next, rec->count) : NULL;
        for (int v = held - 1 + c->call_own_count; with && v >= 0; v--) {
            bool mine = v >= held;
            if (!mine && (v < c->barrier || c->lambda_depth == 0)) break;
            const Hold *h = mine ? &c->call_own[v - held] : &c->holds[v];
            if (h->kind == HOLD_VIEW) runs_clash_put(c, h, h->span, c->decl, target->param + 1, with);
        }
        loops_run(c, target->param + 1, call_rec_from(c, next, rec->count));
    } else if (depth < VALUE_DEPTH_MAX)
        reported = value_fn_placed(c, call, target->fn, k->holder ? k->holder : owner, next,
                                   rec->count, depth + 1);
    else
        c->value_cut = true;
    if (next != few) free(next);
    return reported;
}

/* The arguments of `call` in the function walked: `av` (stb_ds), and the
 * receiver. */
static Av *av_of_call(Structural *c, const Iron_Node *call, Av *self) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    Av *av = NULL;
    for (int i = 0; i < arg_count; i++) {
        Av one;
        av_of_arg(c->decl, args[i], &one);
        arrput(av, one);
    }
    av_of_arg(c->decl, receiver, self);
    return av;
}

static void av_of_view(const Hold *h, Av *out) {
    memset(out, 0, sizeof(*out));
    out->kind = CARG_PLACE;
    out->place = h->place;
    out->view = true;
    out->view_of = h->view_of;
    out->owns = h->owns;
    out->elem = h->elem;
}

/* Where the change `e`, which `fn` makes through a view parameter, lands
 * when that parameter is the view `given`; false when it is nowhere, or
 * cannot end `held`. */
static bool change_under_view(const Effect *e, const Iron_Node *fn, const Hold *given,
                              const Hold *held, Place *out) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    Av base;
    av_of_view(given, &base);
    return e->root >= 0 && e->root < count && av_view_change(e, &base, out) &&
           !part_change_misses(e, params[e->root], &base, held);
}

/* A clash of the callee of `call` that calls a function it was given with
 * places (Clash.calls), placed in this function. True when a report was
 * made. The second walk places what the first could not: a view argument
 * that has no one name (a `var` that is assigned), once for each view the
 * flow says it may be. */
static bool calls_placed(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    Av self;
    Av *av = av_of_call(c, call, &self);
    bool reported = false;
    reported = call_record_meets(c, call, callee, k, av, arg_count, &self, 0);
    if (c->view_pass) {
        for (int i = 0; !reported && i < arg_count; i++) {
            if (av[i].kind != CARG_NONE) continue;
            const Hold *may_be = views_given_for(c, args[i]);
            for (int g = 0; !reported && g < (int)arrlen(may_be); g++) {
                av_of_view(&may_be[g], &av[i]);
                reported = call_record_meets(c, call, callee, k, av, arg_count, &self, 0);
                /* (A clash is about two of the arguments: with each view a
                 * second one that has no name may be.) */
                for (int j = i + 1; !reported && j < arg_count; j++) {
                    if (av[j].kind != CARG_NONE) continue;
                    const Hold *other = views_given_for(c, args[j]);
                    for (int o = 0; !reported && o < (int)arrlen(other); o++) {
                        av_of_view(&other[o], &av[j]);
                        reported = call_record_meets(c, call, callee, k, av, arg_count, &self, 0);
                    }
                    memset(&av[j], 0, sizeof(av[j]));
                }
            }
            memset(&av[i], 0, sizeof(av[i]));
        }
    }
    arrfree(av);
    return reported;
}

/* A clash of the callee of `call` that reads a view after it ran what it
 * was given, where the view is under an argument that is a handle with no
 * name: placed through the arguments as they are for a record. True when a
 * report was made. */
static bool runs_on_temporary(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                              const Clash *k) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    Av self;
    Av *av = av_of_call(c, call, &self);
    int n = (int)arrlen(av);
    const Av *base = k->hold.root == ROOT_SELF ? &self
                   : k->hold.root >= recv && k->hold.root - recv < n ? &av[k->hold.root - recv]
                                                                      : NULL;
    Hold h;
    bool reported = false;
    if (base && base->temp && count - recv == n && av_clash_hold(k, recv, av, n, &self, &h))
        reported = value_runs_placed(c, call, callee, k, recv, av, n, &self, &h, 0);
    arrfree(av);
    return reported;
}

typedef struct {
    Structural       *c;
    const Iron_Node **seen;   /* stb_ds: the bound lambdas whose bodies were walked */
    int               pending_had;
    const Iron_Node **read;   /* stb_ds: lambdas written here that are read where they run */
} ValueScan;

static bool given_not_kept(const Iron_BorrowSummaries *table, const Iron_Node *call,
                           const Iron_Node *arg);

static bool value_scan_visit(Iron_Visitor *v, Iron_Node *n);

/* `e` is a `val` bound to a lambda, which the body calls or gives: what
 * that lambda changes in this way counts for the closure that names it, as
 * what it changes by itself does (the walk of lambda_givens follows it). */
static void value_scan_bound(Iron_Visitor *v, const Iron_Node *e) {
    ValueScan *s = (ValueScan *)v->ctx;
    const Iron_Node *l = e ? iron_borrow_bound_lambda(e) : NULL;
    if (!l || l->kind != IRON_NODE_LAMBDA || !((const Iron_LambdaExpr *)l)->body) return;
    for (int i = 0; i < (int)arrlen(s->seen); i++)
        if (s->seen[i] == l) return;
    arrput(s->seen, l);
    iron_ast_walk(((const Iron_LambdaExpr *)l)->body, v);
}

static bool value_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Structural *c = ((ValueScan *)v->ctx)->c;
    /* A lambda whose runs are read with their places (lambda_value_changes):
     * those readings scan its body. Scanned here as well, each lambda in a
     * lambda doubled the readings of the ones it holds. */
    if (n->kind == IRON_NODE_LAMBDA) {
        const ValueScan *s = (const ValueScan *)v->ctx;
        for (int i = 0; i < (int)arrlen(s->read); i++)
            if (s->read[i] == n) return false;
        return true;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(n, &receiver, &args, &arg_count);
    if (n->kind == IRON_NODE_CALL) value_scan_bound(v, ((const Iron_CallExpr *)n)->callee);
    for (int i = 0; i < arg_count; i++) value_scan_bound(v, args[i]);
    const Iron_Node *callee = target_of(c->summaries, n);
    if (!effect_decl(callee)) return true;
    bool given = false;
    for (int i = 0; !given && i < arg_count; i++) {
        const Iron_Type *at = args[i] ? expr_type(args[i]) : NULL;
        while (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
        /* (A lambda written as the argument has no type of its own here.) */
        given = (at && at->kind == IRON_TYPE_FUNC) || (args[i] && args[i]->kind == IRON_NODE_LAMBDA);
    }
    if (!given && !gives_by_value(callee)) return true;
    const Clash *theirs = clashes_of(callee);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *k = &theirs[i];
        if (k->changed) {
            Place place;
            bool table;
            if (effect_place(&k->change, n, callee, &place, &table))
                (void)value_change_met(c, n, NULL, NULL, true, &k->change, &place, table);
        } else if (k->calls && !k->held) {
            (void)calls_placed(c, n, callee, k);
        }
    }
    ValueScan *s = (ValueScan *)v->ctx;
    for (int i = 0; c->given_read && i < arg_count; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA) continue;
        bool runs = false;
        for (int k = s->pending_had; !runs && k < (int)arrlen(c->pending); k++)
            runs = c->pending[k].lambda == args[i] && c->pending[k].call == n;
        if (runs && given_not_kept(c->summaries, n, args[i])) arrput(s->read, args[i]);
    }
    return true;
}

/* What the body of `lambda` changes through functions it gives by name, or
 * through callees that do (Clash.changed): as effects of the function
 * walked, appended to `out` (stb_ds) beside those its body makes itself.
 * Behind the handle `beside`, as lambda_givens() lists them. */
static bool given_not_kept(const Iron_BorrowSummaries *table, const Iron_Node *call,
                           const Iron_Node *arg);

static void lambda_value_changes(Structural *c, const Iron_Node *lambda, const Place *beside,
                                 Effect **out, ParamCall **calls) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    SunkChange *sunk = NULL;
    SunkChange **was = c->change_sink;
    ParamCall **was_calls = c->param_sink;
    const Hold *own = c->call_own;
    int own_count = c->call_own_count;
    c->change_sink = &sunk;
    c->param_sink = calls;
    c->call_own = NULL;
    c->call_own_count = 0;
    ValueScan scan = { c, NULL, (int)arrlen(c->pending), NULL };
    Iron_Visitor v = { &scan, value_scan_visit, NULL };
    int pending_had = (int)arrlen(c->pending);
    bool cut_was = c->value_cut;
    c->value_cut = false;
    iron_ast_walk(le->body, &v);
    arrfree(scan.seen);
    arrfree(scan.read);
    c->change_sink = was;
    c->param_sink = was_calls;
    c->call_own = own;
    c->call_own_count = own_count;
    /* The lambdas the body gives to functions that call them with places
     * they say (Clash.calls, #2677): each is read with those places here,
     * for what it changes and for the functions the function walked was
     * given that it calls. Where the lambda is written its parameters stand
     * for nothing, so `ap1(func(k) { k.more() }, o)` changed nothing and
     * `ap1(func(h) { q(h) }, o)` called `q` with nothing a caller could
     * place (#2909, #2911). */
    GivenRead *rd = c->given_read;
    int pending_end = (int)arrlen(c->pending);
    if (rd && c->value_cut) rd->cut = true;
    c->value_cut = cut_was;
    for (int i = pending_had; rd && i < pending_end; i++) {
        PendingRun run = c->pending[i];
        if (!run.lambda || run.lambda->kind != IRON_NODE_LAMBDA ||
            !((const Iron_LambdaExpr *)run.lambda)->body)
            continue;
        if (rd->depth >= GIVEN_READ_DEPTH_MAX || rd->readings >= GIVEN_READINGS_MAX) {
            rd->cut = true;
            continue;
        }
        Iron_Node **rargs;
        int rarg_count;
        const Iron_Node *rrecv = NULL;
        call_args(run.call, &rrecv, &rargs, &rarg_count);
        Av *copy = (Av *)malloc(sizeof(Av) * (size_t)(run.n > 0 ? run.n : 1));
        if (!copy) {
            rd->cut = true;
            continue;
        }
        for (int k = 0; k < run.n; k++) copy[k] = run.av[k];
        int had = (int)arrlen(g_subst);
        char label[8];
        subst_restore(run.lambda, run.env);
        (void)subst_push(c, c->decl, run.lambda, copy, run.n, run.call, label, sizeof(label));
        for (int k = 0; k < rarg_count; k++)
            if (rargs[k] && local_lambda(rargs[k]) == run.lambda &&
                given_not_kept(c->summaries, run.call, rargs[k]))
                given_ref_handled(c, rargs[k]);
        rd->depth++;
        rd->readings++;
        Effect *more[2];
        lambda_body_effects(c, run.lambda, beside, more);
        effects_append(out, more[0]);
        effects_append(out, more[1]);
        lambda_value_changes(c, run.lambda, beside, out, calls);
        GivenScan gs = { c, run.lambda, false, NULL, NULL, NULL, 0 };
        Iron_Visitor gv = { &gs, given_scan_visit, NULL };
        iron_ast_walk(((const Iron_LambdaExpr *)run.lambda)->body, &gv);
        for (int k = 0; calls && k < (int)arrlen(gs.calls); k++)
            param_call_put(calls, gs.calls[k].param, gs.calls[k].rec);
        arrfree(gs.calls);
        arrfree(gs.params);
        arrfree(gs.bound);
        rd->depth--;
        arrsetlen(g_subst, had);
        free(copy);
    }
    for (int i = 0; i < (int)arrlen(sunk); i++) {
        Effect e;
        memset(&e, 0, sizeof(e));    /* (effect_root_named() sets what its root needs) */
        const Place *place = &sunk[i].place;
        if (beside && may_be_under(place, beside)) {
            e.root = ROOT_BESIDE;
            e.depth = place->depth;
            e.stored = place->stored;
            e.part = place->part;
            for (int k = 0; k < place->depth; k++) e.path[k] = place->path[k];
        } else if (!effect_root_named(place, c->decl, &e)) {
            continue;
        } else {
            e.depth = place->depth;
            e.stored = place->stored;
            e.part = place->part;
            for (int k = 0; k < place->depth; k++) e.path[k] = place->path[k];
        }
        e.replaced = sunk[i].how.replaced;
        e.shrinks = sunk[i].how.shrinks;
        e.owned = sunk[i].how.owned;
        e.filled = sunk[i].how.filled;
        e.inside = sunk[i].how.inside;
        e.text = sunk[i].how.text;
        e.builder = sunk[i].how.builder;
        e.reorders = sunk[i].how.reorders;
        e.plain = sunk[i].how.plain;
        e.counted = sunk[i].how.counted;
        e.handle = sunk[i].how.handle;
        e.is_table = sunk[i].table;
        e.cause = sunk[i].how.cause;
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(*out); k++) known = same_effect(&(*out)[k], &e);
        if (!known) arrput(*out, e);
    }
    arrfree(sunk);
}

/* A call of a function the function walked was given, with places: its
 * record. The second walk adds one for each view that an argument with no
 * one name may be. */
static void value_call_record(Structural *c, const Iron_Node *call) {
    if (!c->collect || call->kind != IRON_NODE_CALL) return;
    int param = fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee);
    if (param < 0) return;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    Av self;
    Av *av = av_of_call(c, call, &self);
    if (!c->view_pass) {
        call_record_put(c, param + 1, av, arg_count, call->span, c->decl);
    } else {
        for (int i = 0; i < arg_count; i++) {
            if (av[i].kind != CARG_NONE) continue;
            const Hold *may_be = views_given_for(c, args[i]);
            for (int g = 0; g < (int)arrlen(may_be); g++) {
                av_of_view(&may_be[g], &av[i]);
                call_record_put(c, param + 1, av, arg_count, call->span, c->decl);
                /* (And with a second one that has no name: calls_placed.) */
                for (int j = i + 1; j < arg_count; j++) {
                    if (av[j].kind != CARG_NONE) continue;
                    const Hold *other = views_given_for(c, args[j]);
                    for (int o = 0; o < (int)arrlen(other); o++) {
                        av_of_view(&other[o], &av[j]);
                        call_record_put(c, param + 1, av, arg_count, call->span, c->decl);
                    }
                    memset(&av[j], 0, sizeof(av[j]));
                }
            }
            memset(&av[i], 0, sizeof(av[i]));
        }
    }
    arrfree(av);
}

/* The record of the arguments of `call`, a call of a function the function
 * walked was given, for a view that is read after it (Clash.run_with). */
static const CallRec *value_call_rec(Structural *c, const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    Av self;
    Av *av = av_of_call(c, call, &self);
    const CallRec *rec = call_rec_from(c, av, arg_count);
    arrfree(av);
    return rec;
}

/* The record `rec` of the callee of `call`, as a record of the function
 * walked: its arguments placed through those of the call. */
static const CallRec *call_rec_through(Structural *c, const Iron_Node *call,
                                       const Iron_Node *callee, const CallRec *rec) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    Av self;
    Av *av = av_of_call(c, call, &self);
    Av *next = NULL;
    for (int i = 0; count - recv == (int)arrlen(av) && i < rec->count; i++) {
        Av one;
        av_through(&rec->args[i], recv, av, (int)arrlen(av), &self, &one);
        arrput(next, one);
    }
    const CallRec *mine = call_rec_from(c, next, (int)arrlen(next));
    arrfree(av);
    arrfree(next);
    return mine;
}

/* Does `fn` change anything under its parameter `root` (as its effects
 * count it), by itself or through a function it is given or gives? Asked
 * for a handle that has no name where the function is called: whatever is
 * changed behind it is changed where a function reaches by itself. */
static bool fn_changes_under(const Iron_Node *fn, int root) {
    const Effect *lists[2] = { effects_of(fn), routed_of(fn) };
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < (int)arrlen(lists[l]); i++)
            if (lists[l][i].root == root) return true;
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (kf->changed && kf->change.root == root) return true;
        const CallRec *recs[2] = { kf->changed ? NULL : kf->calls, kf->given_with };
        for (int w = 0; w < 2; w++)
            for (int a = 0; recs[w] && a < recs[w]->count; a++)
                if (recs[w]->args[a].kind == CARG_PLACE && recs[w]->args[a].named &&
                    recs[w]->args[a].at.root == root)
                    return true;
    }
    return false;
}

/* What `fn` changes under params[root], a handle to an `object`, when it is
 * called with one that nobody names: each change as one behind some object
 * of the type (ROOT_BEHIND), appended to `out` (stb_ds). False when that
 * does not say all of it: `fn` gives the handle to a function it is given,
 * or the handle is to no object with a type. */
static bool fn_changes_behind(const Iron_Node *fn, int root, const Iron_Type *object,
                              Effect **out) {
    if (!object) return false;
    int had = (int)arrlen(*out);
    bool all = true;
    Effect *through = changed_effects_of(fn);
    const Effect *lists[3] = { effects_of(fn), routed_of(fn), through };
    for (int l = 0; l < 3; l++) {
        for (int i = 0; all && i < (int)arrlen(lists[l]); i++) {
            Effect e = lists[l][i];
            if (e.root != root) continue;
            if (e.depth == 0 || e.whole || e.handle) { all = false; break; }
            e.root = ROOT_BEHIND;
            e.global = NULL;
            e.behind = object;
            arrput(*out, e);
        }
    }
    arrfree(through);
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; all && i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        const CallRec *recs[2] = { kf->changed ? NULL : kf->calls, kf->given_with };
        for (int w = 0; all && w < 2; w++)
            for (int a = 0; all && recs[w] && a < recs[w]->count; a++)
                all = !(recs[w]->args[a].kind == CARG_PLACE && recs[w]->args[a].named &&
                        recs[w]->args[a].at.root == root);
    }
    if (!all) arrsetlen(*out, had);
    return all;
}

/* The clash `k` of the callee of `call` gives a closure to a function
 * value, and the closure calls what the callee was given for
 * params[k->given_param - 1] with the arguments of `k->given_with` (#2697).
 * `arg` is what this call gives for that parameter:
 *
 *   - a function by name: what it changes when it is called with those
 *     arguments, as they are here, the closure changes. Each change is
 *     appended to `out` (stb_ds) as one a lambda makes (GIVEN_CHANGE), and is
 *     compared with what the function behind the value holds as a change
 *     written in the closure is. An argument that is a handle with no name
 *     here (read out of a field or an element): what the function changes
 *     behind it lies where a function reaches by itself;
 *   - a parameter of the function walked: the closure calls that with the
 *     arguments as this function says them, and its callers know;
 *   - a lambda: read where it is written, with its parameters as handles
 *     nobody names (#2677);
 *   - a function value read out of storage: the clash without the record
 *     says that the closure runs it.
 *
 * True when a report was made (a clash of the function named that the
 * arguments make one place, as calls_placed reports it). */
static bool givens_with(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                        const Clash *k, const Iron_Node *arg, Given **out) {
    const CallRec *rec = k->given_with;
    const Iron_Node *lam = lambda_given(arg);
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    Av self;
    Av *av = av_of_call(c, call, &self);
    int n = (int)arrlen(av);
    if (count - recv != n) {
        arrfree(av);
        return false;
    }
    Av *next = NULL;
    for (int i = 0; i < rec->count; i++) {
        Av one;
        av_through(&rec->args[i], recv, av, n, &self, &one);
        arrput(next, one);
    }
    bool reported = false;
    int mine = lam ? -1 : fn_param_index(c->decl, arg);
    const Iron_Node *fn = mine >= 0 || lam ? NULL : iron_borrow_function_value(arg);
    if (lam) {
        /* A lambda written here for the function the closure calls: read
         * with its parameters standing for the places the closure gives
         * (#2677), what it changes is a change the closure makes. Behind a
         * handle that has no name here it is some object of the type
         * (ROOT_BEHIND), which a view the holder has behind a handle may
         * be of. */
        int had = (int)arrlen(g_subst);
        int before = (int)arrlen(*out);
        char label[8];
        subst_restore(lam, lambda_env_of(arg));
        (void)subst_push(c, c->decl, lam, next, rec->count, call, label, sizeof(label));
        lambda_givens(c, lam, NULL, out);
        arrsetlen(g_subst, had);
        for (int i = before; i < (int)arrlen(*out); i++) {
            Given *g = &(*out)[i];
            g->via = callee;
            if (g->kind == GIVEN_CHANGE && g->change.root == ROOT_BEHIND && !g->has_place) {
                (void)effect_lands(&g->change, NULL, NULL, &g->place, &g->table);
                g->has_place = true;
            }
        }
    } else if (mine >= 0) {
        Given g;
        memset(&g, 0, sizeof(g));
        g.kind = GIVEN_PARAM;
        g.lambda = k->given_lambda;
        g.via = callee;
        g.param = mine;
        g.with = call_rec_from(c, next, rec->count);
        if (g.with) arrput(*out, g);
    } else if (fn && fn->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)fn)->body &&
               effect_decl(fn)) {
        Iron_Node **fparams, *fbody;
        int fcount, frecv;
        decl_params(fn, &fparams, &fcount, &frecv, &fbody);
        SunkChange *sunk = NULL;
        SunkChange **was = c->change_sink;
        ParamCall **was_calls = c->param_sink;
        ParamCall *calls = NULL;
        const Hold *own = c->call_own;
        int own_count = c->call_own_count;
        c->change_sink = &sunk;
        c->param_sink = &calls;
        c->call_own = NULL;
        c->call_own_count = 0;
        reported = value_fn_placed(c, call, fn, k->holder ? k->holder : callee, next, rec->count, 1);
        c->change_sink = was;
        c->param_sink = was_calls;
        c->call_own = own;
        c->call_own_count = own_count;
        for (int i = 0; !reported && i < (int)arrlen(sunk); i++) {
            Given g;
            memset(&g, 0, sizeof(g));
            g.kind = GIVEN_CHANGE;
            g.lambda = k->given_lambda;
            g.via = callee;
            g.through = fn;
            g.place = sunk[i].place;
            g.table = sunk[i].table;
            g.has_place = true;
            g.change = sunk[i].how;
            g.change.root = ROOT_GLOBAL;
            g.change.global = NULL;
            g.change.depth = 0;
            g.change.stored = 0;
            g.change.whole = false;
            g.change.is_table = g.table;
            Effect named;
            if (place_effect(&g.place, c->decl, &named)) {
                named.replaced = sunk[i].how.replaced;
                named.shrinks = sunk[i].how.shrinks;
                named.owned = sunk[i].how.owned;
                named.filled = sunk[i].how.filled;
                named.inside = sunk[i].how.inside;
                named.text = sunk[i].how.text;
                named.builder = sunk[i].how.builder;
                named.reorders = sunk[i].how.reorders;
                named.plain = sunk[i].how.plain;
                named.counted = sunk[i].how.counted;
                named.handle = sunk[i].how.handle;
                named.is_table = g.table;
                named.cause = sunk[i].how.cause;
                g.change = named;
                g.named = true;
            }
            arrput(*out, g);
        }
        /* A function it calls in turn because it was given it, which is a
         * parameter of the function walked. */
        for (int i = 0; !reported && i < (int)arrlen(calls); i++) {
            Given g;
            memset(&g, 0, sizeof(g));
            g.kind = GIVEN_PARAM;
            g.lambda = k->given_lambda;
            g.via = callee;
            g.param = calls[i].param;
            g.with = calls[i].rec;
            arrput(*out, g);
        }
        /* A handle with no name here. */
        bool far = false;
        for (int i = 0; !reported && !far && fcount - frecv == rec->count && i < rec->count; i++) {
            /* (No place in the closure either, or a place that has no name
             * here.) */
            bool unnamed = rec->args[i].kind == CARG_NONE ? is_handle(rec->args[i].type)
                         : rec->args[i].kind != CARG_PLACE || rec->args[i].view ? false
                         : next[i].kind == CARG_NONE ? is_handle(rec->args[i].type)
                                                     : next[i].kind == CARG_PLACE && next[i].far;
            if (!unnamed || !fn_changes_under(fn, frecv + i)) continue;
            Effect *behind = NULL;
            far = !fn_changes_behind(fn, frecv + i, rc_object(rec->args[i].type), &behind);
            for (int e = 0; e < (int)arrlen(behind); e++) {
                Given g;
                memset(&g, 0, sizeof(g));
                g.kind = GIVEN_CHANGE;
                g.lambda = k->given_lambda;
                g.via = callee;
                g.through = fn;
                g.change = behind[e];
                g.has_place = effect_lands(&g.change, NULL, NULL, &g.place, &g.table);
                g.named = true;
                arrput(*out, g);
            }
            arrfree(behind);
        }
        if (far) {
            Given g;
            memset(&g, 0, sizeof(g));
            g.kind = GIVEN_CHANGE;
            g.lambda = k->given_lambda;
            g.via = callee;
            g.through = fn;
            g.change.root = ROOT_GLOBAL;
            g.far = true;
            arrput(*out, g);
        }
        arrfree(sunk);
        arrfree(calls);
    }
    arrfree(av);
    arrfree(next);
    return reported;
}

/* `holder` reads the view `hold` after it ran `fn`, which this call names,
 * with arguments under which `fn` changes `place`: what the view is of. */
static void report_run_with(Structural *c, const Iron_Node *call, const Iron_Node *holder,
                            const Iron_Node *fn, const Effect *e, const Hold *hold,
                            const Place *place) {
    if (view_reported(c, call, hold) || already_e0370(c, call)) return;
    char who[200], to[200], does[240], of[200], msg[720], label[320], where[320], reads[320];
    callee_text(fn, who, sizeof(who));
    callee_text(holder, to, sizeof(to));
    if (hold->kind == HOLD_FOR) {
        char lead[420];
        snprintf(lead, sizeof(lead), "cannot give `%s` here: `%s` calls it", who, to);
        report_loop_change(c, call, fn, lead, e, hold, place, "its own `for` loop");
        return;
    }
    view_change_text(e, place, hold, true, does, sizeof(does), of, sizeof(of));
    where[0] = '\0';
    if (e->cause.line != 0) {
        const char *file = e->cause.filename ? e->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)e->cause.line);
    }
    snprintf(msg, sizeof(msg),
             "cannot give `%s` here: `%s` calls it so that it %s while `%s` holds a view of %s",
             who, to, does, to, of);
    snprintf(label, sizeof(label), "`%s` makes the change%s", who, where);
    snprintf(reads, sizeof(reads), "`%s` reads this view after it ran the function", to);
    view_door(c, hold, call)(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  call->span, msg, label, hold->span, reads,
                                  "give it a function that leaves this alone, or let the function "
                                  "that holds the view read what it needs before it runs the "
                                  "function it is given");
}

/* The callee of `call` reads the view `h` after it ran `fn`, which this
 * call names, with the arguments of the record `k->run_with`: what `fn`
 * changes under its own parameters lands on them. One root with the view:
 * E0377. Two roots the callers of the function walked name: its clash.
 * (What `fn` changes of a global: function_changes_held.) True when a
 * report was made. */
static Av *run_with_args(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                         const Clash *k) {
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    const CallRec *rec = k->run_with;
    Av self;
    Av *av = av_of_call(c, call, &self);
    Av *next = NULL;
    for (int i = 0; rec && count - recv == (int)arrlen(av) && i < rec->count; i++) {
        Av one;
        av_through(&rec->args[i], recv, av, (int)arrlen(av), &self, &one);
        arrput(next, one);
    }
    arrfree(av);
    return next;
}

static bool effect_hits_at(const Effect *e, const Place *place, bool table, const Hold *h);

static bool effect_hits(const Effect *e, const Place *place, bool table, const Hold *h) {
    if (h->kind == HOLD_VIEW) return !h->elements_only && view_hit(e, place, table, h);
    Place may;
    for (int n = 0; part_place(place, &h->place, &n, &may);)
        if (effect_hits_at(e, &may, table, h)) return true;
    return false;
}

/* The place of those `place` may be that the loop or the lent element `h`
 * is hit by, kept in `*may`; `place` itself when it is known, and for a
 * view, whose report says that the place is not. */
static const Place *part_hit(const Effect *e, const Place *place, bool table, const Hold *h,
                             Place *may) {
    if (!place || !place->part.from || h->kind == HOLD_VIEW) return place;
    for (int n = 0; part_place(place, &h->place, &n, may);)
        if (effect_hits_at(e, may, table, h)) return may;
    return place;
}

static bool effect_hits_at(const Effect *e, const Place *place, bool table, const Hold *h) {
    /* Held against the statements of the loop's own body alone. */
    if (h->elements_only || e->counted) return false;
    /* A loop over a list of a value the function was given pins it. */
    if (h->place.lent != 0) return false;
    if (element_change(place, e->replaced, e->owned, h)) return true;
    if (h->round) return false;
    if (e->handle || e->inside) return false;    /* no list changes */
    if (e->replaced) return may_be_prefix(place, &h->place);
    if (h->fixed)
        return (e->shrinks && !table && may_be_same(place, &h->place)) ||
               ((e->shrinks || table) && may_hold_element_to(place, &h->place));
    if ((e->shrinks || table) && may_hold_element_to(place, &h->place)) return true;
    return may_be_same(place, &h->place) && h->is_table == table;
}

/* What `callee` changes through a method called through an interface
 * (routed_of), as the call `call` makes it here, compared with the views
 * and the pointers to elements that are held and with those in `own`
 * (routed_held). A loop is not asked: a list that changes under one stops
 * the program at its pin,
 * and what an implementation does to a place the call gives it by address
 * the rule of the loop variable reads, one implementation at a time
 * (borrow_operands.c). That rule sees no change made through a view: one
 * that is routed (Effect.viewed: `w.wr(ys.view_mut())` with an
 * implementation that assigns through its `ViewMut` parameter, a method
 * that is given the list and makes the view itself) is compared here with
 * every hold, as the same change made by a function the code names is
 * (call_restructures, #2725). With
 * `only_far` the callee is a function given by name, which someone else
 * calls: only what it changes away from its parameters counts. True when a
 * report was made. */
static bool routed_changes(Structural *c, const Iron_Node *call, const Iron_Node *callee,
                           bool only_far, const Hold *own, int own_count) {
    int held = (int)arrlen(c->holds);
    bool view = false;
    for (int k = 0; !view && k < own_count; k++) view = own[k].kind == HOLD_VIEW || own[k].view_run;
    for (int k = held - 1; !view && k >= c->barrier; k--)
        view = c->holds[k].kind == HOLD_VIEW || c->holds[k].view_loop || c->holds[k].view_run;
    const Effect *routed = routed_of(callee);
    for (int i = 0; !view && i < (int)arrlen(routed); i++) view = routed[i].viewed;
    /* A pointer to an element (routed_held). */
    for (int k = 0; !view && k < own_count; k++) view = own[k].kind == HOLD_ELEMENT;
    for (int k = held - 1; !view && k >= c->barrier; k--) view = c->holds[k].kind == HOLD_ELEMENT;
    /* The element of a loop (round_element). */
    for (int k = 0; !view && k < own_count; k++) view = own[k].iterator != NULL;
    for (int k = held - 1; !view && k >= c->barrier; k--)
        view = c->holds[k].iterator || (c->collect && c->holds[k].over);
    if (!view) return false;
    bool met = false;
    for (int i = 0; i < (int)arrlen(routed); i++) {
        const Effect *e = &routed[i];
        Place place;
        bool table;
        if (only_far && !effect_is_far(e)) continue;
        /* Made through a view: every hold, when the function can name the
         * place. */
        if (e->viewed && e->root != ROOT_SHARED && e->root != ROOT_BEHIND &&
            effect_place(e, call, callee, &place, &table)) {
            if (c->collect && !e->handle) note_clashes(c, &place, e, table, e->cause, own, own_count);
            for (int k = held - 1 + own_count; k >= 0; k--) {
                bool mine = k >= held;
                if (!mine && k < c->barrier) break;
                const Hold *h = mine ? &own[k - held] : &c->holds[k];
                if (!effect_hits(e, &place, table, h)) continue;
                report_call(c, call, callee, e, h, &place);
                if (report_ends(c, call, true, &met)) return true;
            }
            continue;
        }
        if (e->root == ROOT_SHARED) {
            for (int k = held - 1 + own_count; k >= 0; k--) {
                bool mine = k >= held;
                if (!mine && k < c->barrier) break;
                const Hold *h = mine ? &own[k - held] : &c->holds[k];
                if (h->kind == HOLD_FOR || !h->elem || !shared_held(h) ||
                    !iron_type_equals(h->elem, e->elem))
                    continue;
                report_call(c, call, callee, e, h, NULL);
                if (report_ends(c, call, true, &met)) return true;
            }
            continue;
        }
        if (!effect_lands(e, call, callee, &place, &table)) continue;
        if (c->collect && !e->handle) {
            c->views_only = true;
            c->routed_at = call;
            note_clashes(c, &place, e, table, e->cause, own, own_count);
            c->routed_at = NULL;
            c->views_only = false;
        }
        for (int k = held - 1 + own_count; k >= 0; k--) {
            bool mine = k >= held;
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - held] : &c->holds[k];
            Hold element;
            if (h->iterator && round_element(c, h, true, call, &element)) {
                if (e->root == ROOT_BEHIND || !effect_hits(e, &place, table, &element)) continue;
                report_call(c, call, callee, e, h, &place);
                if (report_ends(c, call, true, &met)) return true;
                continue;
            }
            /* (Behind a handle that has no name: a view alone.) */
            if (h->kind == HOLD_VIEW ? !view_hit(e, &place, table, h)
                                     : e->root == ROOT_BEHIND || !routed_held(c, h, call) ||
                                           !effect_hits(e, &place, table, h))
                continue;
            report_call(c, call, callee, e, h, &place);
            if (report_ends(c, call, true, &met)) return true;
        }
    }
    return met;
}

/* What a called function does to a list it can reach: its body, and the
 * bodies of what it calls, are read for the lists they change (effects_of),
 * and each is placed in this function through the arguments of the call.
 * A callee without a body has its summary's `restructures` fact. Checked
 * against every hold in force and against the elements the call itself
 * borrows. True when a report was made. */
static bool call_restructures(Structural *c, const Iron_Node *call, const Hold *own,
                              int own_count) {
    /* `T(...)` calls the `init` of `T`. */
    const Iron_Node *callee = target_of(c->summaries, call);
    if (!callee) return false;
    /* (The second walk holds views alone: the callee's clashes were placed
     * by the first, but for a view argument with no one name.) */
    c->call_own = own;
    c->call_own_count = own_count;
    bool clashed = call_clashes(c, call, callee);
    c->call_own = NULL;
    c->call_own_count = 0;
    bool met = false;
    if (report_ends(c, call, clashed, &met)) return true;
    if ((int)arrlen(c->holds) <= c->barrier && own_count == 0) return met;
    if (report_ends(c, call, routed_changes(c, call, callee, false, own, own_count), &met))
        return true;
    const Effect *effects = effects_of(callee);
    for (int i = 0; c->collect && i < (int)arrlen(effects); i++) {
        Place place;
        bool table;
        if (effects[i].handle || !effect_place(&effects[i], call, callee, &place, &table)) continue;
        note_clashes(c, &place, &effects[i], table, effects[i].cause, own, own_count);
    }
    for (int i = 0; i < (int)arrlen(effects); i++) {
        Place place;
        bool table;
        if (!effect_place(&effects[i], call, callee, &place, &table)) continue;
        for (int k = 0; k < own_count; k++)
            if (effect_hits(&effects[i], &place, table, &own[k])) {
                report_call(c, call, callee, &effects[i], &own[k], &place);
                if (report_ends(c, call, true, &met)) return true;
            }
        for (int k = (int)arrlen(c->holds) - 1; k >= c->barrier; k--)
            if (effect_hits(&effects[i], &place, table, &c->holds[k])) {
                report_call(c, call, callee, &effects[i], &c->holds[k], &place);
                if (report_ends(c, call, true, &met)) return true;
            }
    }
    /* What it changes under a receiver or an argument that is behind a
     * handle without a name: the views that are held (#2646). */
    for (int i = 0; i < (int)arrlen(effects); i++) {
        Place place;
        bool table;
        if (!effect_behind(&effects[i], call, callee, &place, &table)) continue;
        if (c->collect) {
            c->views_only = true;
            note_clashes(c, &place, &effects[i], table, effects[i].cause, own, own_count);
            c->views_only = false;
        }
        for (int k = (int)arrlen(c->holds) - 1 + own_count; k >= 0; k--) {
            bool mine = k >= (int)arrlen(c->holds);
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - (int)arrlen(c->holds)] : &c->holds[k];
            if (h->kind != HOLD_VIEW || !view_hit(&effects[i], &place, table, h)) continue;
            report_call(c, call, callee, &effects[i], h, &place);
            if (report_ends(c, call, true, &met)) return true;
        }
    }
    /* A list behind an `rc` handle may be reached through another handle
     * too: the callee changes some shared list of the same element type. */
    for (int i = 0; i < (int)arrlen(effects); i++) {
        if (effects[i].root != ROOT_SHARED) continue;
        for (int k = (int)arrlen(c->holds) - 1 + own_count; k >= 0; k--) {
            bool mine = k >= (int)arrlen(c->holds);
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - (int)arrlen(c->holds)] : &c->holds[k];
            if (h->is_table || !h->elem || !shared_held(h) ||
                !iron_type_equals(h->elem, effects[i].elem))
                continue;
            report_call(c, call, callee, &effects[i], h, NULL);
            if (report_ends(c, call, true, &met)) return true;
        }
    }
    return met;
}

/* An expression under a hold: the `drop` and `copy` blocks its value may
 * run where it ends, is replaced or is copied are calls made here (#1725).
 * What they change away from the value is checked against the holds in
 * force. */
static void block_list_changes(Structural *c, const Iron_Node *n, const Iron_Node *const *blocks,
                               int block_count);

static void block_changes(Structural *c, const Iron_Node *n) {
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_at(n, c->read_in_place, &blocks);
    /* The value an assignment replaces ends at the statement: the flow of
     * the views has no event for the target (#2614). For a loop the walk
     * asks where it visits the target itself. */
    if (c->view_pass) iron_borrow_blocks_replaced(c->decl, n, &blocks);
    block_list_changes(c, n, blocks, (int)arrlen(blocks));
    arrfree(blocks);
}

/* What ends at `n` without an expression of its own (#3130): the views
 * that are read after it are held while its blocks run. */
static void end_changes(Structural *c, const Iron_Node *n) {
    ptrdiff_t at = hmgeti(c->views_ended, n);
    const EndHolds *ends = at >= 0 ? c->views_ended[at].value : NULL;
    for (int i = 0; i < (int)arrlen(ends); i++) {
        int before = (int)arrlen(c->holds);
        hold_live_views(c, ends[i].holds, &c->holds);
        c->ending = ends[i].end;
        if ((int)arrlen(c->holds) > c->barrier)
            block_list_changes(c, n, ends[i].end->blocks, ends[i].end->block_count);
        c->ending = NULL;
        arrsetlen(c->holds, before);
    }
}

static void block_list_changes(Structural *c, const Iron_Node *n, const Iron_Node *const *blocks,
                               int block_count) {
    bool met = false;
    for (int b = 0; b < block_count; b++) {
        if (blocks[b] == c->decl || !effect_decl(blocks[b])) continue;
        /* A block that runs a function value read out of storage. */
        if (iron_borrow_operand_function_runs_unknown(c->summaries, blocks[b])) {
            for (int k = (int)arrlen(c->holds) - 1; k >= c->barrier; k--)
                if (report_ends(c, n, unknown_held(c, n, blocks[b], &c->holds[k], c->holds[k].span,
                                                   c->decl, false), &met))
                    return;
        }
        /* What the block changes, and for a view that is held what it
         * changes through an interface (routed_of). */
        const Effect *effects = effects_of(blocks[b]), *routed = routed_of(blocks[b]);
        int direct = (int)arrlen(effects);
        for (int i = 0; i < direct + (int)arrlen(routed); i++) {
            bool views = i >= direct;
            const Effect *e = views ? &routed[i - direct] : &effects[i];
            if (!effect_is_far(e)) continue;
            if (c->collect && e->root == ROOT_GLOBAL) {
                Place place;
                memset(&place, 0, sizeof(place));
                place.root = e->global;
                place.written = e->global;
                place.root_name = e->global->name ? e->global->name : "?";
                place.object = global_object(e->global);
                place.at = stretch_of_block(e->global, e->late, e->maybe, n, blocks[b]);
                place.depth = e->depth;
                for (int d = 0; d < e->depth; d++) place.path[d] = e->path[d];
                place.stored = e->stored;
                place.part = e->part;
                c->views_only = views && !e->viewed;
                c->routed_at = n;
                note_clashes(c, &place, e, e->is_table, e->cause, NULL, 0);
                c->routed_at = NULL;
                c->views_only = false;
            }
            if (c->collect && e->root == ROOT_BEHIND) {
                /* Behind a handle that has no name: the view may be one the
                 * function holds of what it was given (a clash). */
                Place place;
                bool table;
                if (effect_lands(e, NULL, NULL, &place, &table)) {
                    c->views_only = true;
                    note_clashes(c, &place, e, table, e->cause, NULL, 0);
                    c->views_only = false;
                }
            }
            for (int k = (int)arrlen(c->holds) - 1; k >= c->barrier; k--) {
                const Hold *h = &c->holds[k];
                Hold element;
                if (views && !e->viewed && !routed_held(c, h, n)) {
                    /* (A lambda that the loop of a callee runs.) */
                    if (!h->iterator || !round_element(c, h, true, n, &element)) continue;
                    h = &element;
                }
                bool hit;
                if (e->root == ROOT_SHARED) {
                    hit = !h->is_table && h->elem && shared_held(h) &&
                          iron_type_equals(h->elem, e->elem);
                } else if (e->root == ROOT_BEHIND) {
                    /* Behind a handle that has no name: a view alone. */
                    Place place;
                    bool table;
                    hit = h->kind == HOLD_VIEW && effect_lands(e, NULL, NULL, &place, &table) &&
                          view_hit(e, &place, table, h);
                } else {
                    Place place;
                    memset(&place, 0, sizeof(place));
                    place.root = e->global;
                    place.written = e->global;
                    place.root_name = e->global->name ? e->global->name : "?";
                    place.object = global_object(e->global);
                    place.at = stretch_of_block(e->global, e->late, e->maybe, n, blocks[b]);
                    place.depth = e->depth;
                    place.stored = e->stored;
                    place.part = e->part;
                    for (int d = 0; d < e->depth; d++) place.path[d] = e->path[d];
                    hit = effect_hits(e, &place, e->is_table, h);
                }
                if (hit) {
                    report_block(c, n, blocks[b], e, h);
                    if (report_ends(c, n, true, &met)) return;
                }
            }
        }
    }
}

/* `apply(mutate)`: a named function given for a parameter the callee
 * calls runs during the call, so the globals it changes are changed while
 * the holds of the call are in force (its parameters are the callee's to
 * fill, and are not followed). */
/* A view given to `decl`, which iterates it while it runs a function it is
 * given: the hold on the list or the array the view is a view of. A list
 * lent to a view parameter is such an argument too. */
static bool view_arg_hold(Structural *c, const Iron_Node *arg, const Iron_Node *decl, Hold *it) {
    bool fixed;
    memset(it, 0, sizeof(*it));
    if (!view_list(arg, &fixed) || !place_of(arg, &it->place)) return false;
    /* A view of an array of fixed size or of a bounded vector: held when a
     * copy of an element refers to memory, as a loop over the array is. */
    if (fixed && !gives_back(expr_type(arg)->view.elem, 0)) return false;
    it->fixed = fixed;
    it->kind = HOLD_FOR;
    it->iterator = decl;
    it->span = arg->span;
    it->elem = expr_type(arg)->view.elem;
    it->lambda_depth = c->lambda_depth;
    it->view_run = true;
    return true;
}

/* The holds the callee of `call` gives to the function it is given for
 * its argument `arg` (the receiver not counted): the lists it runs a `for`
 * loop over while it calls it (loops_during), as this function names them.
 * `runner` is the declaration the call runs, or the signature of an
 * interface method, which stands for its implementations. Appended to
 * `held` (stb_ds). For a lambda (`body`), not a list whose handle the
 * lambda points elsewhere. */
static bool arg_loop_hold(Structural *c, const Iron_Node *arg, const Iron_Node *decl, Hold *it) {
    const Iron_Type *t = expr_type(arg);
    memset(it, 0, sizeof(*it));
    /* A `shared` list handle given by name is iterated as the list it
     * holds, and a map or a set is held too. */
    const Iron_Type *items = arg->kind == IRON_NODE_IDENT ? rc_list_items(t) : NULL;
    if (items && is_growable_list(items)) t = items;
    if (is_view(t)) return view_arg_hold(c, arg, decl, it);
    bool table = is_table(t);
    it->fixed = is_owning_fixed(t);
    if ((!table && !it->fixed && !is_growable_list(t)) || !loop_place(arg, &it->place) ||
        (it->place.depth > 0 && is_handle(t)))
        return false;
    if (t == items) {
        /* The list is changed as `xs.items`, as a local loop holds it. */
        place_push(&it->place, "items", false, PLACE_WRITTEN);
        it->place.root_is_list_handle = true;
    }
    it->kind = HOLD_FOR;
    it->iterator = decl;
    it->span = arg->span;
    it->is_table = table;
    it->elem = table ? NULL : reached(t)->array.elem;
    it->lambda_depth = c->lambda_depth;
    return true;
}

/* A lambda in the function assigns a local: by name, or by giving it to a
 * `var` parameter. */
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *local;
    int  lambdas;
    bool found;
} LambdaAssigns;

static bool lambda_assigns_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaAssigns *x = (LambdaAssigns *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) x->lambdas++;
    else if (x->lambdas > 0 && iron_borrow_operand_assigns_local(x->table, n, x->local))
        x->found = true;
    return !x->found;
}

static void lambda_assigns_leave(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) ((LambdaAssigns *)v->ctx)->lambdas--;
}

/* `call` runs a callee that loops over a list behind the handle `place`
 * starts at and runs what the call gives it. May the binding of the handle
 * be pointed elsewhere before the call returns? Then what is changed under
 * its name may be in another object than the one the loop is on (`h =
 * shared Bag()`, then `h.items.clear()`), which is no error. A `val` or a
 * parameter that is not `var` never is. Any other is by what the callee
 * does, by a function the call gives it, or by code nobody names
 * (iron_borrow_stretch_call_assigns, where an answer that errs is true);
 * and a local only when a lambda of the function assigns it: a `var`
 * parameter is a variable of the caller, which code of the caller assigns
 * too. The change that comes before the assignment is left to the pin of the loop (#2130). */
static bool handle_may_move(Structural *c, const Iron_Node *call, const Place *place) {
    const Iron_Symbol *sym = place->root;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || !sym->is_mutable) return false;
    if (!place_is_global(place) && d->kind != IRON_NODE_PARAM) {
        LambdaAssigns x = { c->summaries, d, 0, false };
        Iron_Visitor v = { &x, lambda_assigns_visit, lambda_assigns_leave };
        iron_ast_walk((Iron_Node *)c->decl, &v);
        if (!x.found) return false;
    }
    return iron_borrow_stretch_call_assigns(stretches_of(c->decl, d, false), call);
}

static void callee_loop_holds(Structural *c, const Iron_Node *call, const Iron_Node *runner,
                              int arg, Iron_Node *body, Hold **held) {
    if (c->view_pass || arg < 0) return;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    const Iron_Node **bodies = NULL;
    bodies_of(c->summaries, runner, &bodies);
    /* What it iterates of its arguments, then under its receiver, then of
     * the globals. */
    for (int pass = 0; pass < 3; pass++) {
        for (int b = 0; b < (int)arrlen(bodies); b++) {
            Iron_Node **params, *callee_body;
            int count, recv;
            decl_params(bodies[b], &params, &count, &recv, &callee_body);
            if (recv + arg >= count || !params[recv + arg]) continue;
            const Loops *l = loops_during(c->summaries, bodies[b], params[recv + arg]);
            if (!l) continue;
            Hold it;
            for (int k = 0; pass < 2 && k < (int)arrlen(l->under); k++) {
                const UnderLoop *own = &l->under[k];
                bool of_receiver = own->root == UNDER_SELF || own->root < recv;
                if (of_receiver != (pass == 1)) continue;
                const Iron_Node *base = loop_base(call, own, recv);
                if (!base) continue;
                if (own->depth == 0) {
                    if (!arg_loop_hold(c, base, bodies[b], &it)) continue;
                    /* A list given for a `var` parameter the callee makes
                     * a view of and loops over, or an array it loops over
                     * by the parameter's name. */
                    if (own->view || it.fixed) it.view_run = true;
                    it.unread = own->unread;
                } else {
                    memset(&it, 0, sizeof(it));
                    bool behind;
                    if (!under_place(base, own, c->decl && is_own_self(c->decl, base), &it.place,
                                     &behind) ||
                        (behind && handle_may_move(c, call, &it.place)))
                        continue;
                    it.behind = behind;
                    it.kind = HOLD_FOR;
                    it.iterator = bodies[b];
                    it.span = base->span;
                    it.is_table = own->is_table;
                    it.elem = own->elem;
                    it.fixed = own->fixed;
                    it.view_run = own->view || own->fixed;
                    it.unread = own->unread;
                    it.lambda_depth = c->lambda_depth;
                }
                if (body && !root_is_stable(&it.place, body)) continue;
                arrput(*held, it);
            }
            for (int k = 0; pass == 2 && k < (int)arrlen(l->globals); k++) {
                const Iron_Symbol *global = l->globals[k].place.root;
                bool numbered = false;
                if (l->globals[k].copy &&
                    iron_borrow_stretch_call_assigns(
                        stretches_of(c->decl, global->decl_node, false), call)) {
                    /* What comes first in the functions given here is for
                     * the reading that numbers it (copies_read). */
                    if (!l->globals[k].first) continue;
                    copy_left(global->decl_node);
                    if (!stretch_numbered(global) || g_stretching->mode != STRETCH_COMPARE)
                        continue;
                    numbered = true;
                }
                memset(&it, 0, sizeof(it));
                it.kind = HOLD_FOR;
                it.iterator = runner;
                it.far = true;
                it.place = l->globals[k].place;
                it.place.at = numbered ? stretch_at(global->decl_node, call)
                                       : stretch_of_call(global, false, l->globals[k].maybe, call,
                                                         NULL);
                if (numbered && l->globals[k].maybe)
                    it.place.at = iron_borrow_stretch_maybe(stretches_now(global->decl_node),
                                                            it.place.at);
                it.span = l->globals[k].span;
                it.is_table = l->globals[k].is_table;
                it.fixed = l->globals[k].fixed;
                it.view_run = l->globals[k].view || l->globals[k].fixed;
                it.unread = l->globals[k].unread;
                it.elem = l->globals[k].elem;
                it.lambda_depth = c->lambda_depth;
                if (l->globals[k].given && handle_may_move(c, call, &it.place)) continue;
                arrput(*held, it);
            }
        }
    }
    arrfree(bodies);
}

static void function_value_restructures(Structural *c, const Iron_Node *call, const Iron_Node *decl,
                                        int first, int i, const Hold *own, int own_count) {
    /* The function the argument names, or the one a `val` it names is
     * bound to. */
    Iron_Node **given_args;
    int given_count;
    const Iron_Node *given_receiver;
    call_args(call, &given_receiver, &given_args, &given_count);
    const Iron_Node *fn = function_value(given_args[i]);
    if (!fn || fn->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)fn)->body) return;
    bool met = false;
    if (!param_called(c->summaries, decl, first + i)) {
        /* The callee hands it to a function value, which may run it: the
         * views that are held are compared with what it changes (#2376). */
        if (!param_run_listed(decl, first + i)) return;
        int held_count = (int)arrlen(c->holds);
        for (int k = held_count - 1 + own_count; k >= 0; k--) {
            bool mine = k >= held_count;
            if (!mine && k < c->barrier) break;
            Hold h = mine ? own[k - held_count] : c->holds[k];
            if (h.kind == HOLD_VIEW &&
                report_ends(c, call, function_changes_held(c, call, fn, NULL, &h, h.span, c->decl,
                                                           NULL, 0), &met))
                return;
        }
        return;
    }
    /* The lists the callee iterates while it calls it, besides the
     * elements the call borrows. */
    Hold *held = NULL;
    for (int k = 0; k < own_count; k++) arrput(held, own[k]);
    callee_loop_holds(c, call, decl, i, NULL, &held);
    own = held;
    own_count = (int)arrlen(held);
    if ((int)arrlen(c->holds) <= c->barrier && own_count == 0) { arrfree(held); return; }
    if (report_ends(c, call, routed_changes(c, call, fn, true, own, own_count), &met)) {
        arrfree(held);
        return;
    }
    const Effect *effects = effects_of(fn);
    for (int e = 0; e < (int)arrlen(effects); e++) {
        Place place;
        bool table;
        if (effects[e].root != ROOT_GLOBAL || !effect_place(&effects[e], call, fn, &place, &table))
            continue;
        if (!effects[e].handle)
            note_clashes(c, &place, &effects[e], table, effects[e].cause, own, own_count);
        for (int k = 0; k < own_count; k++)
            if (effect_hits(&effects[e], &place, table, &own[k])) {
                report_call(c, call, fn, &effects[e], &own[k], &place);
                if (!report_ends(c, call, true, &met)) continue;
                arrfree(held);
                return;
            }
        for (int k = (int)arrlen(c->holds) - 1; k >= c->barrier; k--)
            if (effect_hits(&effects[e], &place, table, &c->holds[k])) {
                report_call(c, call, fn, &effects[e], &c->holds[k], &place);
                if (!report_ends(c, call, true, &met)) continue;
                arrfree(held);
                return;
            }
    }
    /* What it changes behind a `shared` handle parameter, which the callee
     * fills: some object of that type, for the views that are held (#2646). */
    for (int e = 0; e < (int)arrlen(effects); e++) {
        Effect behind;
        Place place;
        bool table;
        if (effects[e].root < 0 || !value_effect(fn, &effects[e], &behind) ||
            !effect_lands(&behind, call, fn, &place, &table))
            continue;
        if (c->collect) {
            c->views_only = true;
            note_clashes(c, &place, &behind, table, behind.cause, own, own_count);
            c->views_only = false;
        }
        for (int k = (int)arrlen(c->holds) - 1 + own_count; k >= 0; k--) {
            bool mine = k >= (int)arrlen(c->holds);
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - (int)arrlen(c->holds)] : &c->holds[k];
            if (h->kind != HOLD_VIEW || !view_hit(&behind, &place, table, h)) continue;
            report_call(c, call, fn, &behind, h, &place);
            if (!report_ends(c, call, true, &met)) continue;
            arrfree(held);
            return;
        }
    }
    /* A shared list of the element type of a held one, as for a call. */
    for (int e = 0; e < (int)arrlen(effects); e++) {
        if (effects[e].root != ROOT_SHARED) continue;
        for (int k = (int)arrlen(c->holds) - 1 + own_count; k >= 0; k--) {
            bool mine = k >= (int)arrlen(c->holds);
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - (int)arrlen(c->holds)] : &c->holds[k];
            if (h->is_table || !h->elem || !shared_held(h) ||
                !iron_type_equals(h->elem, effects[e].elem))
                continue;
            report_call(c, call, fn, &effects[e], h, NULL);
            if (!report_ends(c, call, true, &met)) continue;
            arrfree(held);
            return;
        }
    }
    arrfree(held);
}

/* The elements a call borrows, and the holds it gives to the lambdas
 * written as its arguments: every `for` hold in force and those elements. */
static void direct_change(Structural *c, Iron_Node *n);

/* A captured value has its own copy of the field path. Only a shared
 * capture (or a global, absent from captures) can change the held list;
 * a copy of a pointer or of a `shared` handle reaches the list itself. */
static bool shares_hold(const Iron_LambdaExpr *lambda, const Hold *hold) {
    for (int i = 0; i < lambda->capture_count; i++) {
        const Iron_CaptureEntry *capture = &lambda->captures[i];
        if (capture->sym == hold->place.root || capture->sym == hold->place.written)
            return capture->is_mutable || capture->is_borrowed || hold->place.root_is_handle;
    }
    return true;
}

static void check_kept_body(Structural *c, Iron_Node *call, const Iron_BorrowSummary *s,
                            Hold *elements) {
    int count = (int)arrlen(c->holds);
    bool field_call = !s && iron_borrow_field_call(c->summaries, call);
    if ((count == c->barrier && !arrlen(elements)) || (!field_call && (!s || !s->calls_field))) return;
    Iron_LambdaExpr *lambda = (Iron_LambdaExpr *)(field_call
        ? iron_borrow_field_call_lambda((Iron_Node *)c->decl, call, c->summaries)
        : iron_borrow_kept_lambda((Iron_Node *)c->decl, call, c->summaries, s));
    if (!lambda || !lambda->body) return;
    int barrier = c->barrier;
    for (int i = barrier; i < count; i++) {
        Hold h = c->holds[i];
        if (shares_hold(lambda, &h) && root_is_stable(&h.place, lambda->body)) arrput(c->holds, h);
    }
    for (int i = 0; i < (int)arrlen(elements); i++) {
        Hold h = elements[i];
        if (shares_hold(lambda, &h) && root_is_stable(&h.place, lambda->body)) arrput(c->holds, h);
    }
    c->barrier = count;
    c->lambda_depth++;
    /* Only replay straight-line statements. A conditional store or a
     * change in another closure need not run on this invocation. */
    const Iron_Block *body = (const Iron_Block *)lambda->body;
    for (int i = 0; body->kind == IRON_NODE_BLOCK && i < body->stmt_count; i++) {
        Iron_Node *st = body->stmts[i];
        if (st->kind == IRON_NODE_CALL || st->kind == IRON_NODE_METHOD_CALL)
            call_restructures(c, st, NULL, 0);
        else if (st->kind != IRON_NODE_ASSIGN) break;
        direct_change(c, st);
    }
    c->lambda_depth--;
    c->barrier = barrier;
    arrsetlen(c->holds, count);
}

/* The lambda given as an argument: written there, or bound to the `val`
 * the argument names. */
static const Iron_Node *lambda_given(const Iron_Node *arg) {
    if (!arg) return NULL;
    return arg->kind == IRON_NODE_LAMBDA ? arg : bound_lambda(arg);
}

/* Does `decl` give what it is given for params[index] (the receiver
 * counted) to a function value, itself or through a callee (Clash.given)? */
static bool gives_param_to_value(const Iron_Node *decl, int index) {
    if (!effect_decl(decl)) return false;
    const Clash *theirs = clashes_of(decl);
    for (int i = 0; i < (int)arrlen(theirs); i++)
        if (theirs[i].given == (int)GIVEN_PARAM && theirs[i].given_param == index + 1) return true;
    return false;
}

/* May the callee `runner` of `call` let a function value run what it is
 * given for params[index] before it returns? It gives it to a function
 * value (Clash.given): one read out of storage may run it, and so may a
 * parameter of `runner` that this call gives a lambda, a parameter of the
 * function walked or a function value for; a function this call names for
 * that parameter does when it calls what it is given there, hands it on to
 * a function value in turn or runs function values read out of storage. A
 * callee that runs function values read out of storage may have put it
 * there. One that only keeps it, or gives it to a function that does, runs
 * it after it returned. */
static bool value_may_run_given(Structural *c, const Iron_Node *call, const Iron_Node *runner,
                                int index) {
    if (!effect_decl(runner)) return true;
    if (iron_borrow_operand_function_runs_unknown(c->summaries, runner)) return true;
    Iron_Node **params, *body, **args;
    int count, recv, arg_count;
    const Iron_Node *receiver;
    decl_params(runner, &params, &count, &recv, &body);
    call_args(call, &receiver, &args, &arg_count);
    const Clash *theirs = clashes_of(runner);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *kf = &theirs[i];
        if (kf->given != (int)GIVEN_PARAM || kf->given_param != index + 1) continue;
        if (kf->runs == RUNS_UNKNOWN || kf->runs == RUNS_STAGE || count - recv != arg_count)
            return true;
        int at = kf->runs - 1 - recv;
        const Iron_Node *arg = at >= 0 && at < arg_count ? args[at] : NULL;
        if (!arg || lambda_given(arg) || fn_param_index(c->decl, arg) >= 0) return true;
        const Iron_Node *fn = iron_borrow_function_value(arg);
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)fn)->body ||
            !effect_decl(fn))
            return true;
        int given = kf->given_at - 1;
        if (given < 0 || given >= ((const Iron_FuncDecl *)fn)->param_count) return true;
        if (param_called(c->summaries, fn, given) || gives_param_to_value(fn, given) ||
            iron_borrow_operand_function_runs_unknown(c->summaries, fn))
            return true;
    }
    return false;
}

static bool walk_visit(Iron_Visitor *v, Iron_Node *n);
static void walk_leave(Iron_Visitor *v, Iron_Node *n);

static bool lambda_view_is(Structural *c, const Iron_Node *lambda, int gives, const Hold *h);

/* The parameter of `s` stands for nothing from here on: said when a
 * reading of the same lambda around this one has an entry for it. */
static void subst_hide(Subst *s) {
    for (int i = (int)arrlen(g_subst) - 1; i >= 0; i--) {
        if (g_subst[i].param != s->param) continue;
        if (!g_subst[i].none) {
            s->none = true;
            arrput(g_subst, *s);
        }
        return;
    }
}

/* The parameters of `lambda` that stand for the places of the arguments
 * `av` from here on (g_subst); how many. `label` is filled for a report. */
static int subst_push(Structural *c, const Iron_Node *decl, const Iron_Node *lambda,
                      const Av *av, int n, const Iron_Node *call, char *label,
                      size_t label_size) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    (void)c;
    if (!av || n != le->param_count) {
        /* (Run with arguments no one says: its parameters stand for
         * nothing, also where a reading around this one gave them some.) */
        for (int i = 0; i < le->param_count; i++) {
            Subst s;
            memset(&s, 0, sizeof(s));
            s.param = le->params[i];
            s.owner = lambda;
            if (s.param) subst_hide(&s);
        }
        return 0;
    }
    int pushed = 0;
    size_t at = 0;
    label[0] = '\0';
    for (int i = 0; i < n; i++) {
        const Iron_Param *p = le->params[i] && le->params[i]->kind == IRON_NODE_PARAM
                                  ? (const Iron_Param *)le->params[i] : NULL;
        if (!p) continue;
        const Iron_Type *pt = p->resolved_type;
        Subst s;
        memset(&s, 0, sizeof(s));
        s.param = le->params[i];
        s.owner = lambda;
        s.span = av[i].span.line != 0 ? av[i].span : call->span;
        if (is_function_type(pt)) {
            /* A function parameter stands for the function it is given. */
            char who[200];
            who[0] = '\0';
            if (av[i].kind == CARG_FN) {
                s.fn = av[i].fn;
                callee_text(s.fn, who, sizeof(who));
            } else if (av[i].kind == CARG_LAMBDA) {
                s.fn = av[i].fn;
                s.env = av[i].env;
                snprintf(who, sizeof(who), "the lambda of line %u", (unsigned)s.fn->span.line);
            } else if (av[i].kind == CARG_PARAM) {
                Iron_Node **params, *body;
                int count, recv;
                decl_params(decl, &params, &count, &recv, &body);
                if (av[i].param >= 0 && av[i].param < count && params[av[i].param] &&
                    params[av[i].param]->kind == IRON_NODE_PARAM) {
                    s.fn = params[av[i].param];
                    snprintf(who, sizeof(who), "%s",
                             ((const Iron_Param *)s.fn)->name ? ((const Iron_Param *)s.fn)->name
                                                              : "?");
                }
            }
            if (!s.fn) {
                subst_hide(&s);
                continue;
            }
            arrput(g_subst, s);
            if (pushed == 0) {
                const char *file = call->span.filename ? call->span.filename : "";
                const char *slash = strrchr(file, '/');
                at = (size_t)snprintf(label, label_size, "the lambda runs at %s:%u, where ",
                                      slash ? slash + 1 : file, (unsigned)call->span.line);
            }
            if (at < label_size)
                at += (size_t)snprintf(label + at, label_size - at, "%s`%s` is %s%s%s",
                                       pushed == 0 ? "" : ", ", p->name ? p->name : "?",
                                       av[i].kind == CARG_LAMBDA ? "" : "`", who,
                                       av[i].kind == CARG_LAMBDA ? "" : "`");
            pushed++;
            continue;
        }
        if (av[i].kind != CARG_PLACE || av[i].far ||
            (av[i].view ? !is_view(pt)
                        : !(p->is_var || is_handle(pt) || lends_builder(pt, 0) ||
                            lent_mode(pt)))) {
            if (is_handle(pt)) {
                /* A handle parameter that is run with a handle of no name
                 * (read out of a field or an element, the result of a
                 * call): in this reading it may be any handle of its type
                 * (handle_now, #2646), and the reading is made. */
                s.none = true;
                arrput(g_subst, s);
                pushed++;
            } else {
                subst_hide(&s);
            }
            continue;
        }
        s.place = av[i].place;
        if (!av[i].view && !p->is_var) place_lent(&s.place, s.place.depth, lent_mode(pt));
        s.view = av[i].view;
        s.view_of = av[i].view_of;
        s.owns = av[i].owns;
        s.elem = av[i].elem;
        arrput(g_subst, s);
        char name[160];
        place_text(&s.place, name, sizeof(name));
        if (pushed == 0) {
            const char *file = call->span.filename ? call->span.filename : "";
            const char *slash = strrchr(file, '/');
            at = (size_t)snprintf(label, label_size, "the lambda runs at %s:%u, where ",
                                  slash ? slash + 1 : file, (unsigned)call->span.line);
        }
        if (at < label_size)
            at += (size_t)snprintf(label + at, label_size - at, "%s`%s` is %s`%s`",
                                   pushed == 0 ? "" : ", ", p->name ? p->name : "?",
                                   s.view ? "a view of " : "", name);
        pushed++;
    }
    return pushed;
}

static int subst_args_push(const Iron_Node *decl, const Iron_Node *lambda, const Iron_Node *call,
                           int env) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    char label[8];
    call_args(call, &receiver, &args, &arg_count);
    Av few[8], *av = arg_count > 8 ? (Av *)malloc(sizeof(Av) * (size_t)arg_count) : few;
    if (!av) return 0;
    for (int i = 0; i < arg_count; i++) av_of_arg(decl, args[i], &av[i]);
    /* (The arguments are of this reading, the closure of the one it was
     * given in.) */
    subst_restore(lambda, env);
    int pushed = subst_push(NULL, decl, lambda, av, arg_count, call, label, sizeof(label));
    if (av != few) free(av);
    return pushed;
}

/* The body of a lambda bound to a `val`, read where it runs: under the
 * holds in force there and `given` (stb_ds). Every hold stays: a lambda
 * that is bound may not capture a list or what owns one (E0328), so what
 * it captured of a held place is a `var` it shares or a handle to the
 * same list. A reading under the holds of an earlier one says nothing
 * new. With `av`, what `call` runs it with: the parameters that take a
 * place stand for it (#2677), and such a reading is made whatever is held,
 * for each set of places once in each walk. */
static void run_bound_if(Structural *c, const Iron_Node *lambda, const Hold *given,
                         const Av *av, int n, const Iron_Node *call, bool places_only,
                         int env) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    int count = (int)arrlen(c->holds);
    for (int i = 0; i < (int)arrlen(given); i++) arrput(c->holds, given[i]);
    int all = (int)arrlen(c->holds);
    /* With nothing held, the reading where the lambda is written said all,
     * but for the clashes it hands on: that reading is of code that runs
     * later, and a function this function was given that the body hands
     * to a callee is run here (`val h = func() { apply(f) }`, `h()`:
     * Clash.runs, #2376). */
    bool hands_on = c->collect && c->later == 0;
    /* Called in a lambda that runs later: the reading where it is written
     * left the functions the function was given to this one
     * (lambda_called_only), and here no caller is asked. */
    bool unasked = c->later > c->asked_later && lambda_called_only(c->decl, lambda);
    /* A reading that hands clashes to the callers, or that asks no caller,
     * says what one under the same holds that did neither left unsaid: a
     * lambda called in a lambda bound to a `val` is read where that one is
     * written, in code that runs later, and again where that one runs
     * (#2547). So does the second walk: the views a lambda takes itself
     * are held there alone, and with nothing held at the call the first
     * walk made the same reading (a view of a part of `self` taken in a
     * lambda of a method, which the callers of the method place). */
    int asks = c->bound.asks;
    c->bound.asks = (hands_on ? 1 : unasked ? 2 : 0) | (c->view_pass ? 4 : 0);
    char label[400];
    int had = (int)arrlen(g_subst);
    subst_restore(lambda, env);
    int pushed = le->body ? subst_push(c, c->decl, lambda, av, n, call, label, sizeof(label))
                          : 0;
    bool enter;
    if (places_only && pushed == 0) {
        /* (Run by a callee with nothing that stands for a parameter: the
         * reading where the lambda is written, under what the callee holds
         * while it runs it, says all.) */
        enter = false;
    } else if (arrlen(g_subst) > 0) {
        /* A reading with parameters that stand for something, its own or
         * those of a lambda it is written in: one for each state of them,
         * in each walk, and for code that runs now apart from code that
         * runs later (which leaves no clash). What stands for the
         * parameters of a lambda written elsewhere it cannot name. */
        int state[3] = { c->view_pass ? 1 : 0, c->later, c->asked_later };
        Subst *mine = subst_seen_by(lambda);
        size_t stack_size = (size_t)arrlen(mine) * sizeof(Subst);
        size_t holds_size = (size_t)(all - c->barrier) * sizeof(Hold);
        size_t size = sizeof(state) + stack_size + holds_size;
        char *ctx = (char *)calloc(1, size);
        enter = false;
        if (ctx) {
            memcpy(ctx, state, sizeof(state));
            if (stack_size > 0) memcpy(ctx + sizeof(state), mine, stack_size);
            if (holds_size > 0)
                memcpy(ctx + sizeof(state) + stack_size, &c->holds[c->barrier], holds_size);
            /* Lambdas that run each other in more ways than this are not
             * read further, and the function is not accepted: a reading
             * that is not made could be the one that is wrong. */
            if (c->readings >= READINGS_MAX || arrlen(c->bound.active) >= BOUND_DEPTH_MAX) {
                if (!c->collect && !c->readings_told) {
                    c->readings_told = true;
                    iron_borrow_violation_labeled(
                        c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                        "cannot check this call: the lambdas of this function run each other "
                        "in more ways than the checker follows",
                        "the reading of what this lambda is run with stops here", lambda->span,
                        "the lambda",
                        "make some of the lambdas functions with a name, or call them in "
                        "fewer ways");
                }
            } else {
                enter = bound_enter_at(&c->bound, lambda, call, ctx, size, true);
                if (enter) c->readings++;
            }
            free(ctx);
        }
        arrfree(mine);
    } else {
        /* (Where globals are numbered the body is read where it runs, also
         * under no hold: where it is written its numbers match nothing.) */
        bool numbered = g_stretching && arrlen(g_stretching->globals) > 0;
        enter = (all > c->barrier || hands_on || unasked || numbered) &&
                bound_enter(&c->bound, lambda, call, all > c->barrier ? &c->holds[c->barrier] : NULL,
                            (size_t)(all - c->barrier) * sizeof(Hold));
    }
    c->bound.asks = asks;
    if (enter) {
        Iron_Span was_span = g_subst_span;
        const char *was_label = g_subst_label;
        if (pushed > 0) {
            g_subst_span = call->span;
            g_subst_label = label;
        }
        RunSite site = { c->lambda_depth, call, lambda };
        arrput(c->sites, site);
        c->lambda_depth++;
        /* The reading the first walk made too, now for the views the
         * lambda takes itself. (One that is given a view for a parameter
         * was read again by the second walk before, as it is.) */
        const Iron_Node *own = c->own_views;
        bool is_given = false;
        for (int k = 0; !is_given && k < le->param_count; k++)
            is_given = hmgeti(c->lambda_views, le->params[k]) >= 0;
        c->own_views = c->view_pass && all <= c->barrier && !is_given ? lambda : NULL;
        Iron_Visitor v = { c, walk_visit, walk_leave };
        const Iron_Node *at = c->site;
        stretch_run_enter(lambda, call);
        iron_ast_walk(le->body, &v);
        stretch_run_leave();
        c->site = at;
        if (g_stretching) g_stretching->site = at;
        c->own_views = own;
        c->lambda_depth--;
        (void)arrpop(c->sites);
        bound_leave(&c->bound);
        g_subst_span = was_span;
        g_subst_label = was_label;
    }
    arrsetlen(g_subst, had);
    arrsetlen(c->holds, count);
}

/* A call of a function value that is given a writable view
 * (given_view_elements): the elements of what it is a view of are taken to
 * be assigned, under every hold in force and those in `own`. True when a
 * report was made. */
static bool given_view_changes(Structural *c, const Iron_Node *call, const Hold *own,
                               int own_count) {
    int held = (int)arrlen(c->holds);
    if ((held <= c->barrier && own_count == 0 && !c->collect) ||
        !(value_call_in(c->summaries, call) || field_value_call(c->summaries, call)))
        return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    for (int i = 0; i < arg_count; i++) {
        Place el;
        const Iron_Type *elem = NULL;
        if (!given_view_elements(args[i], &el, &elem)) continue;
        /* As assign_effect() lists it for the callers. */
        Effect how;
        memset(&how, 0, sizeof(how));
        how.replaced = true;
        how.owned = gives_back(elem, 0);
        how.inside = !may_hold_list(elem);
        how.cause = call->span;
        if (how.inside && !how.owned) continue;
        note_clashes(c, &el, &how, false, call->span, own, own_count);
        for (int k = held - 1 + own_count; k >= 0; k--) {
            bool mine = k >= held;
            if (!mine && k < c->barrier) break;
            const Hold *h = mine ? &own[k - held] : &c->holds[k];
            if (!effect_hits(&how, &el, false, h)) continue;
            if (view_reported(c, call, h) || already_e0370(c, call)) return true;
            char of[160], name[160], during[320], msg[640];
            Place source = el;
            if (!place_is_cut(&source)) source.depth--;
            place_text(&source, of, sizeof(of));
            place_text(&h->place, name, sizeof(name));
            if (h->kind == HOLD_VIEW) {
                char does[240], viewed[200];
                view_change_text(&how, &el, h, false, does, sizeof(does), viewed, sizeof(viewed));
                snprintf(during, sizeof(during), "a view of %s is in use",
                         strcmp(viewed, "it") == 0 ? "one of its elements" : viewed);
            } else if (h->kind == HOLD_FOR && h->iterator) {
                char who[120];
                callee_text(h->iterator, who, sizeof(who));
                snprintf(during, sizeof(during), "`%s` iterates %s `%s`", who, held_thing(h), name);
            } else if (h->kind == HOLD_FOR) {
                snprintf(during, sizeof(during), "a `for` loop over %s `%s` is running",
                         held_thing(h), name);
            } else {
                snprintf(during, sizeof(during),
                         "a pointer to one of the elements of list `%s` is in use", name);
            }
            snprintf(msg, sizeof(msg),
                     "cannot give a writable view of `%s` to a function value while %s", of, during);
            view_door(c, h, call)(
                c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span, msg,
                "a function value may replace the elements it is given a writable view of",
                h->span,
                h->kind == HOLD_VIEW ? VIEW_LABEL
                    : h->kind == HOLD_FOR ? ELEMENT_LABEL
                                          : "this element is borrowed until the call returns",
                "give it a view of a `copy()`, call it before or after, or call a function that is "
                "named here, which is read for what it changes");
            return true;
        }
    }
    return false;
}

static void run_bound(Structural *c, const Iron_Node *lambda, const Hold *given, const Av *av,
                      int n, const Iron_Node *call, const Iron_Node *named) {
    run_bound_if(c, lambda, given, av, n, call, false, lambda_env_of(named));
}

/* The lambdas a callee of `call` runs with places it says (PendingRun),
 * read with them under `given`: `lambda` alone, or all that are left. */
static void run_pending(Structural *c, const Iron_Node *call, const Iron_Node *lambda,
                        const Hold *given) {
    for (int i = 0; i < (int)arrlen(c->pending); i++) {
        if (c->pending[i].call != call || c->pending[i].done ||
            (lambda && c->pending[i].lambda != lambda))
            continue;
        c->pending[i].done = true;
        PendingRun run = c->pending[i];
        Hold *held = NULL;
        for (int g = 0; g < (int)arrlen(given); g++)
            if (!given[g].behind) arrput(held, given[g]);
        for (int g = 0; g < (int)arrlen(run.loops); g++) arrput(held, run.loops[g]);
        run_bound_if(c, run.lambda, held, run.av, run.n, call, true, run.env);
        arrfree(held);
    }
}

/* The views that are held where a call of the second walk is written: those
 * the flow says are read after it (`elements`), and those held around the
 * lambda the call is written in, which the call that runs the lambda gave
 * it (the views the function reads after that call, and the views its
 * callee reads after it ran the lambda, runs_holds). The flow knows
 * nothing of the second kind, and of the first kind only for a lambda
 * given to a function whose body is read. stb_ds, appended. */
static void views_held_at(Structural *c, const Hold *elements, Hold **held) {
    for (int k = 0; k < (int)arrlen(elements); k++)
        if (elements[k].kind == HOLD_VIEW) arrput(*held, elements[k]);
    int own = (int)arrlen(*held);
    for (int k = c->barrier; c->lambda_depth > 0 && k < (int)arrlen(c->holds); k++) {
        if (c->holds[k].kind != HOLD_VIEW) continue;
        bool listed = false;
        for (int j = 0; !listed && j < own; j++)
            listed = equal_place(&(*held)[j].place, &c->holds[k].place) &&
                     (*held)[j].view_of == c->holds[k].view_of;
        if (!listed) arrput(*held, c->holds[k]);
    }
}

/* The place the argument `a`, the `i`th of a call of `decl` (NULL when the
 * call does not say what it runs), lends to the callee until the call
 * returns: one whose address is taken for a pointer parameter, and a part
 * of something given to a `var` parameter or to a parameter whose value is
 * lent and not copied. NULL: the argument is a value of its own. */
static const Iron_Node *borrowed_place(const Iron_Node *decl, Iron_Node **params,
                                       const Iron_Node *a, int i) {
    if (a->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)a)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        return ((const Iron_UnaryExpr *)a)->operand;
    if (decl && (a->kind == IRON_NODE_INDEX || a->kind == IRON_NODE_FIELD_ACCESS)) {
        const Iron_Param *p = params[i] && params[i]->kind == IRON_NODE_PARAM
                                  ? (const Iron_Param *)params[i] : NULL;
        const Iron_Type *pt = p ? p->resolved_type : NULL;
        if (p && (p->is_var || iron_type_lent_part(pt))) return a;
    }
    return NULL;
}

/* For the flow of the views (Iron_ViewLive.holds): the call `call` holds
 * its operand `operand` until it returns, as start_call() holds the lists
 * an element is read out of. */
static int view_call_holds(void *ctx, Iron_Node *call, Iron_Node *operand) {
    Structural *c = (Structural *)ctx;
    if (call->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)call)->desugared) return false;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    Iron_Node **params = NULL;
    int param_count = 0;
    const Iron_Node *decl = callee_decl(c, call, &params, &param_count);
    /* A receiver is read where it is by a method the code names, and by a
     * method of the library or of an interface as well: the rule of the
     * operands holds it for those with the list by its name (#1522). */
    if (receiver == operand) {
        /* By address for certain (2, #2821): a method the code names that
         * is not `readonly` (a `readonly` one may read a copy), and a
         * method of the library or of an interface, which reads its
         * receiver where it lies (a list, an array of fixed size, a
         * bounded vector, a map, a set, an interface value). A String and
         * a number are read out before the arguments run. */
        const Iron_Type *rt = reached(expr_type(operand));
        /* (A `nocopy` value is never read out of a copy.) */
        if (decl && decl->kind == IRON_NODE_METHOD_DECL)
            return ((const Iron_MethodDecl *)decl)->is_readonly && !iron_type_nocopy_part(rt) ? 1
                                                                                             : 2;
        if (rt && (rt->kind == IRON_TYPE_STRING || rt->kind == IRON_TYPE_BOOL ||
                   iron_type_is_numeric(rt)))
            return 1;
        return 2;
    }
    if (!decl && call->kind != IRON_NODE_METHOD_CALL) {
        /* `T(...)`: the parameters of the `init`. */
        const Iron_Node *init = iron_borrow_call_target(c->summaries, call);
        if (init && init->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)init;
            int first = iron_method_recv_count(md);
            if (md->param_count - first == arg_count) {
                decl = init;
                params = md->params + first;
            }
        }
    }
    if (!decl && call->kind == IRON_NODE_METHOD_CALL) {
        /* A method called through an interface: its signature says which
         * parameters are `var` (#2821). */
        const Iron_Node *sig = iron_borrow_callee_of(c->summaries, call);
        if (sig && sig->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)sig;
            int first = iron_method_recv_count(md);
            if (md->param_count - first == arg_count) {
                decl = sig;
                params = md->params + first;
            }
        } else if (sig && sig->kind == IRON_NODE_FUNC_DECL &&
                   ((const Iron_FuncDecl *)sig)->param_count == arg_count) {
            decl = sig;
            params = ((const Iron_FuncDecl *)sig)->params;
        }
    }
    for (int i = 0; i < arg_count; i++) {
        if (args[i] != operand) continue;
        if (!borrowed_place(decl, params, operand, i)) return 0;
        const Iron_Param *p = decl && params[i] && params[i]->kind == IRON_NODE_PARAM
                                  ? (const Iron_Param *)params[i] : NULL;
        return p && p->is_var ? 2 : 1;
    }
    return 0;
}

/* For the flow of the views (Iron_ViewLive.lends). An element reached
 * through a view is held as the view that names it is. */
static bool view_call_lends(void *ctx, Iron_Node *call, Iron_Node *operand, bool through) {
    Structural *c = (Structural *)ctx;
    if (!iron_borrow_operand_lends_source(c->summaries, call, operand)) return false;
    if (!through) hmput(c->lent_args, (const Iron_Node *)operand, 1);
    return true;
}

/* For the flow of the views (Iron_ViewLive.left): the place is held for a
 * view that is read after the call, against every change. */
static void view_call_left(void *ctx, const Iron_Node *origin) {
    Structural *c = (Structural *)ctx;
    if (hmlen(c->lent_args) > 0) (void)hmdel(c->lent_args, origin);
}

/* For the flow of the views (Iron_ViewLive.carries): may the result of
 * `call` hold a pointer to what its operand `operand` lends it? The
 * summary of the callee says so (`a>result`, and for an `init` what it
 * keeps in `self`). Yes where no summary speaks: a function value, a
 * method of the library, a construction field by field. */
/* A lambda in the function captures something that is not a number, a Bool
 * or a String: a pointer can leave the function through it by a way the
 * summary does not follow (`val f = func() -> *T { return p }` and then
 * `return f()`). */
static bool keeps_visit(Iron_Visitor *v, Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_LAMBDA) return true;
    const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)n;
    for (int i = 0; i < l->capture_count; i++) {
        const Iron_Type *t = l->captures[i].type;
        if (!t || !(iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                    t->kind == IRON_TYPE_STRING))
            *(bool *)v->ctx = true;
    }
    return true;
}

static bool lambda_keeps_value(const Iron_Node *decl) {
    bool found = false;
    Iron_Visitor v = { &found, keeps_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &v);
    return found;
}

static bool view_call_carries(void *ctx, Iron_Node *call, Iron_Node *operand) {
    Structural *c = (Structural *)ctx;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    call_args(call, &receiver, &args, &arg_count);
    const Iron_Node *decl = target_of(c->summaries, call);
    if (!decl || (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL)) {
        /* `x.copy()` of a place is a new value by definition. The copy of
         * a value that came out of a call or was written there holds the
         * pointers that value holds (`Keep(v[0]).copy()`, #2821). */
        if (!decl && call->kind == IRON_NODE_METHOD_CALL && arg_count == 0 &&
            ((const Iron_MethodCallExpr *)call)->method &&
            strcmp(((const Iron_MethodCallExpr *)call)->method, "copy") == 0) {
            const Iron_Node *root = receiver;
            while (root && (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX))
                root = root->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)root)->object
                                                     : ((const Iron_FieldAccess *)root)->object;
            return !root || root->kind != IRON_NODE_IDENT;
        }
        return true;
    }
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, decl);
    if (!s) return true;
    int self = iron_borrow_summary_self_slot(s);
    int first = 0, param_count = ((const Iron_FuncDecl *)decl)->param_count;
    bool init = false;
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        first = iron_method_recv_count(md);
        param_count = md->param_count;
        init = md->is_init;
    }
    int slot = -1;
    if (operand == receiver) {
        slot = self;
    } else {
        if (param_count - first != arg_count) return true;
        for (int i = 0; i < arg_count; i++)
            if (args[i] == operand) slot = iron_borrow_summary_slot(s, decl, first + i);
    }
    if (slot < 0) return true;
    const Iron_BorrowParamSummary *ps = iron_borrow_summary_param(s, slot);
    /* Kept in a global, a lambda or another parameter, it can come back in
     * the result by a way the summary does not follow (`g.p = p` and then
     * `return g.p`). */
    if (ps->to_result || ps->escapes || ps->to_param) return true;
    if (lambda_keeps_value(decl)) return true;
    /* What an `init` keeps in `self` is in the value it makes. */
    return init && self >= 0 && slot != self && iron_borrow_summary_flows(s, slot, self);
}

/* The holds a lambda written as an argument of `call` is read under
 * (stb_ds, taken over). Another reading of the same call (read_site) adds
 * its holds to those the lambda has. */
static void inline_put(Structural *c, const Iron_Node *lambda, Hold *given, const Iron_Node *call) {
    ptrdiff_t before = hmgeti(c->inline_lambdas, lambda);
    if (before >= 0 && c->again) {
        Hold *have = c->inline_lambdas[before].value;
        for (int i = 0; i < (int)arrlen(given); i++) {
            bool known = false;
            for (int k = 0; !known && k < (int)arrlen(have); k++)
                known = have[k].kind == given[i].kind && have[k].view_of == given[i].view_of &&
                        have[k].origin == given[i].origin && have[k].fixed == given[i].fixed &&
                        equal_place(&have[k].place, &given[i].place);
            if (!known) arrput(have, given[i]);
        }
        arrfree(given);
        given = have;
    } else if (before >= 0) {
        arrfree(c->inline_lambdas[before].value);
    }
    hmput(c->inline_lambdas, lambda, given);
    hmput(c->inline_sites, lambda, call);
}

static void start_call_read(Structural *c, Iron_Node *call);

static void start_call(Structural *c, Iron_Node *call) {
    start_call_read(c, call);
    if (!arrlen(c->pending)) return;
    /* A lambda the call did not run under holds of its own. */
    run_pending(c, call, NULL, NULL);
    for (int i = (int)arrlen(c->pending) - 1; i >= 0; i--) {
        if (c->pending[i].call != call) continue;
        pending_free(&c->pending[i]);
        arrdel(c->pending, i);
    }
}

/* A receiver that is a `shared` handle found in an element (`xs[i].h`,
 * `hs[i]`) is the object behind the handle, which lies in no list. The
 * handle is read before the call and kept until the method has returned
 * (#2580), so the element may move, be replaced or be removed under it
 * (#3285). Not of a method that may change its receiver, nor of an object
 * with a `nocopy` part or a lock in it (#2916): for those the generated
 * code pins the list the handle was read from, and a change of the list
 * stops the program. A part of the object (`xs[i].h.part`) is no handle.
 *
 * And only when no argument can lie in an element itself
 * (`xs[i].h.with(xs[i].part, f)`, `xs[i].h.with(xs.get(i).part, f)`): what
 * is lent by value is guarded where it lies and has no hold here, so that
 * the hold of the receiver is what finds a change of the list under it. So
 * every argument is a number, a `Bool`, a `String` or a function value
 * (copies), or a variable or fields of one that are not reached through a
 * pointer. A parameter is no variable here, nor is `self`: the caller may
 * have lent an element's part for it.
 *
 * Nor when the call has a view or a pointer for its result: it may be of
 * the object, which is kept no longer than the method runs. */
static bool handle_receiver_kept(const Iron_Node *call, const Iron_Node *receiver, const Iron_Node *decl,
                                 Iron_Node *const *args, int arg_count) {
    const Iron_Type *t = expr_type(receiver), *result = expr_type(call);
    if (!result || is_view(result) || result->kind == IRON_TYPE_PTR) return false;
    if (!t || t->kind != IRON_TYPE_RC || !t->rc.inner || t->rc.inner->kind != IRON_TYPE_OBJECT ||
        !decl || decl->kind != IRON_NODE_METHOD_DECL)
        return false;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    if (!(md->is_readonly || md->is_pure) || iron_type_held_nocopy_part(t->rc.inner)) return false;
    for (int i = 0; i < arg_count; i++) {
        if (!args[i]) return false;
        switch ((int)args[i]->kind) {
            case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
            case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT: case IRON_NODE_INTERP_STRING:
            case IRON_NODE_BINARY: case IRON_NODE_LAMBDA:
                continue;   /* a value of its own */
            default: break;
        }
        const Iron_Type *at = expr_type(args[i]);
        if (at && (((int)at->kind >= (int)IRON_TYPE_INT && (int)at->kind <= (int)IRON_TYPE_STRING) ||
                   at->kind == IRON_TYPE_FUNC))
            continue;
        const Iron_Node *place = args[i];
        if (place->kind == IRON_NODE_UNARY &&
            (int)((const Iron_UnaryExpr *)place)->op == IRON_OP_IMPLICIT_ADDRESS)
            place = ((const Iron_UnaryExpr *)place)->operand;
        while (place && place->kind == IRON_NODE_FIELD_ACCESS) {
            place = ((const Iron_FieldAccess *)place)->object;
            const Iron_Type *pt = place ? expr_type(place) : NULL;
            if (!pt || pt->kind == IRON_TYPE_PTR) return false;
        }
        if (!place || place->kind != IRON_NODE_IDENT) return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)place)->resolved_sym;
        if (!sym || sym->sym_kind != IRON_SYM_VARIABLE) return false;
    }
    return true;
}

static void start_call_read(Structural *c, Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    if (call->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)call)->desugared) return;
    call_args(call, &receiver, &args, &arg_count);

    Iron_Node **params = NULL;
    int param_count = 0;
    /* NULL: what it does with a lambda, and how it takes its arguments, is
     * not known here. */
    const Iron_Node *decl = callee_decl(c, call, &params, &param_count);

    Hold *elements = NULL;
    Hold h;
    memset(&h, 0, sizeof(h));
    h.kind = HOLD_ELEMENT;
    h.lambda_depth = c->lambda_depth;
    /* The second walk: the views that are read after the call, and nothing
     * else. */
    views_live_at(c, call, &elements);
    if (decl && receiver && !c->view_pass && !handle_receiver_kept(call, receiver, decl, args, arg_count)) {
        h.span = receiver->span;
        h.under = view_call_holds(c, (Iron_Node *)call, (Iron_Node *)receiver) == 2;
        element_lists(c, receiver, &h, &elements);
    }
    for (int i = 0; i < arg_count && !c->view_pass; i++) {
        const Iron_Node *a = args[i];
        if (!a) continue;
        const Iron_Node *place = borrowed_place(decl, params, a, i);
        if (place) {
            h.span = a->span;
            h.under = place != a || view_call_holds(c, (Iron_Node *)call, (Iron_Node *)a) == 2;
            element_lists(c, place, &h, &elements);
        }
    }
    h.under = false;
    /* A view of a local that a closure of this function captured, given to
     * a function value this function was given (`f(s.bytes())`): what that
     * function does while it reads the view no caller can compare with the
     * local, and it may run the closure (#2909). */
    if (!decl && !c->collect && call_names_given(c, call)) {
        for (int i = 0; i < arg_count; i++) {
            Hold given;
            if (!args[i] || !is_view(expr_type(args[i])) || !view_source_hold(args[i], &given) ||
                !shared_local_view(c, &given))
                continue;
            report_shared_local_run(c, call, &given);
            break;
        }
    }
    if (!call_restructures(c, call, elements, (int)arrlen(elements)) &&
        !unknown_run(c, call, elements, (int)arrlen(elements)))
        given_view_changes(c, call, elements, (int)arrlen(elements));
    if (call->kind == IRON_NODE_CONSTRUCT && !arrlen(elements) &&
        (int)arrlen(c->holds) <= c->barrier && !c->collect) {
        /* `T(...)` with nothing held: the lambdas it is given are met as
         * they were before it came through here. */
        bool lambdas = false;
        for (int i = 0; i < arg_count; i++) lambdas = lambdas || (args[i] && lambda_given(args[i]));
        if (!lambdas) { arrfree(elements); return; }
    }
    check_kept_body(c, call, iron_borrow_summary_of(c->summaries, decl), elements);

    /* The callee that says whether it calls a function it is given: the
     * one above, or the declaration the call's summary is read from (the
     * signature of an interface method, which joins its implementations; a
     * method the name alone does not single out). Its body is not read
     * then, only its summary. */
    const Iron_Node *runner = decl;
    int first = decl && decl->kind == IRON_NODE_METHOD_DECL
                    ? ((const Iron_MethodDecl *)decl)->param_count - param_count : 0;
    if (!runner) {
        runner = iron_borrow_callee_of(c->summaries, call);
        if (!runner) runner = iron_borrow_bound_callee(call);
        /* `T(...)`: the `init` of `T` runs what it is given as a function
         * does (#2228). */
        if (!runner && call->kind != IRON_NODE_METHOD_CALL) {
            const Iron_Node *init = iron_borrow_call_target(c->summaries, call);
            if (init && init->kind == IRON_NODE_METHOD_DECL) runner = init;
        }
        if (runner && runner->kind == IRON_NODE_FUNC_DECL) {
            first = 0;
            if (((const Iron_FuncDecl *)runner)->param_count != arg_count) runner = NULL;
        } else if (runner && runner->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)runner;
            first = iron_method_recv_count(md);
            if (md->param_count - first != arg_count) runner = NULL;
        } else {
            runner = NULL;
        }
    }
    for (int i = 0; runner && i < arg_count; i++)
        if (args[i] && args[i]->kind == IRON_NODE_IDENT)
            function_value_restructures(c, call, runner, first, i, elements,
                                        (int)arrlen(elements));
    /* The second walk of a function that is listed: the views that are
     * read after this call runs a function the function was given, by
     * itself (`f()`) or by a callee that calls its parameter (Clash.runs). */
    Hold *around = NULL;
    if (c->collect && c->later == 0 && !c->view_pass && call->kind == IRON_NODE_CALL &&
        (int)arrlen(c->holds) > c->barrier) {
        int mine = fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee);
        if (mine >= 0) loops_run(c, mine + 1, value_call_rec(c, call));
    }
    if (c->collect && c->later == 0) views_held_at(c, elements, &around);
    if (arrlen(around) > 0) {
        for (int i = -1; i < arg_count; i++) {
            const Iron_Node *given = i < 0
                ? (call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->callee : NULL)
                : args[i];
            int mine = given ? fn_param_index(c->decl, given) : -1;
            if (mine < 0) continue;
            if (i >= 0 && (!runner || (!param_called(c->summaries, runner, first + i) &&
                                       !param_run_listed(runner, first + i))))
                continue;
            /* The call itself runs it: with these arguments (#2666). */
            const CallRec *with = i < 0 ? value_call_rec(c, call) : NULL;
            for (int k = 0; k < (int)arrlen(around); k++) {
                Clash n;
                memset(&n, 0, sizeof(n));
                if (!held_effect_run(&around[k], c->decl, &n.hold)) {
                    /* A place of this function's own, which it gives. */
                    runs_clash_put(c, &around[k], around[k].span, c->decl, mine + 1, with);
                    continue;
                }
                n.hold.elem = around[k].elem;
                n.kind = HOLD_VIEW;
                n.span = around[k].span;
                n.holder = c->decl;
                n.view_of = around[k].view_of;
                n.owns = around[k].owns;
                n.turned = around[k].turned;
                n.runs = mine + 1;
                n.run_with = with;
                clash_put(c->collect, &n);
            }
        }
    }
    arrfree(around);

    /* The same walk: a view this call gives to a function the function was
     * given (`g(v)`). What `g` does with it its clashes say, to the caller
     * that knows `g` (Clash.gives). */
    /* (In a lambda that runs later no caller is asked: the view is given
     * to a function value of an origin the code does not show.) */
    if (c->view_pass && c->later > c->asked_later && call->kind == IRON_NODE_CALL &&
        fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee) >= 0) {
        bool told = false;
        for (int i = 0; !told && i < arg_count; i++) {
            const Hold *may_be = views_given_for(c, args[i]);
            for (int g = 0; !told && g < (int)arrlen(may_be); g++)
                told = unknown_given(c, call, &may_be[g]);
        }
    }
    int to_mine = c->view_pass && c->collect && c->later == 0 && call->kind == IRON_NODE_CALL
                      ? fn_param_index(c->decl, ((const Iron_CallExpr *)call)->callee) : -1;
    for (int i = 0; to_mine >= 0 && i < arg_count; i++) {
        const Hold *may_be = views_given_for(c, args[i]);
        for (int g = 0; g < (int)arrlen(may_be); g++) {
            Clash n;
            memset(&n, 0, sizeof(n));
            if (!held_effect_run(&may_be[g], c->decl, &n.hold)) continue;
            n.hold.elem = may_be[g].elem;
            n.kind = HOLD_VIEW;
            n.span = may_be[g].span;
            n.holder = c->decl;
            n.view_of = may_be[g].view_of;
            n.owns = may_be[g].owns;
            n.turned = may_be[g].turned;
            n.runs = to_mine + 1;
            n.gives = i + 1;
            clash_put(c->collect, &n);
        }
    }

    /* The first walk: what a call of a function value gives to the function
     * behind it, which may hold a view of its own meanwhile (#2570). Only a
     * call that is given a function gives one. */
    bool gives_fn = false;
    for (int i = 0; !gives_fn && !c->view_pass && i < arg_count; i++)
        gives_fn = args[i] && (args[i]->kind == IRON_NODE_LAMBDA ||
                               is_function_type(expr_type(args[i])));
    bool value_call = gives_fn && is_value_call(c, call);
    if (value_call) value_call_gives(c, call);
    /* And the places it gives it (#2666). */
    if (is_value_call(c, call)) value_call_record(c, call);
    /* And what a method of the runtime, or a callee with no body to read,
     * is given to run with functions out of a list. */
    bool takes = false;
    for (int i = 0; !takes && gives_fn && i < arg_count; i++)
        takes = args[i] && takes_function(expr_type(args[i]));
    if (takes && !value_call) {
        const Iron_Node *target = decl ? decl : iron_borrow_callee_of(c->summaries, call);
        if (target ? iron_borrow_decl_is_foreign(target) && !iron_borrow_operand_is_signature(target) &&
                         !iron_borrow_stub_states_calls(target)
                   : call->kind == IRON_NODE_METHOD_CALL && !iron_borrow_bound_callee(call))
            stage_gives(c, call);
    }
    /* A function this function was given, handed to such a method
     * (`l.all.forEach(q)`): it is run with the elements, handles nobody
     * names. The record says so to the callers, as a call of `q` with an
     * argument that is no place does (#2909). */
    if (gives_fn && !value_call && c->collect && call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Node *target = decl ? decl : iron_borrow_callee_of(c->summaries, call);
        if (target ? iron_borrow_decl_is_foreign(target) && !iron_borrow_operand_is_signature(target)
                   : !iron_borrow_bound_callee(call) && !iron_borrow_field_call(c->summaries, call)) {
            for (int i = 0; i < arg_count; i++) {
                int mine = args[i] ? fn_param_index(c->decl, args[i]) : -1;
                const Iron_Type *ft = mine >= 0 ? expr_type(args[i]) : NULL;
                while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
                if (!ft || ft->kind != IRON_TYPE_FUNC || ft->func.param_count <= 0 ||
                    ft->func.param_count > 8)
                    continue;
                Av none[8];
                memset(none, 0, sizeof(none));
                bool any = false;
                for (int k = 0; k < ft->func.param_count; k++) {
                    none[k].type = ft->func.param_types[k];
                    any = any || is_handle(none[k].type);
                }
                if (any) call_record_put(c, mine + 1, none, ft->func.param_count, call->span, c->decl);
            }
        }
    }

    /* The same walk: a call of a function value (one this function was
     * given, one read out of storage). It has no body to read, so the views
     * that are read after the call, and the views the call gives it, are
     * taken to be read after every function it is given beside them has
     * run, as an argument is read when a call returns after the closures
     * given beside it (#2376). */
    if ((c->view_pass || c->lambda_depth > 0) &&
        (is_value_call(c, call) || is_stage_given_view(c, call))) {
        Hold *held = NULL;
        views_held_at(c, elements, &held);
        int live = (int)arrlen(held);
        for (int i = 0; i < arg_count; i++) {
            const Hold *may_be = views_given_for(c, args[i]);
            for (int g = 0; g < (int)arrlen(may_be); g++) {
                Hold h = may_be[g];
                h.lambda_depth = c->lambda_depth;
                arrput(held, h);
            }
        }
        /* (What was reported above is not asked again, unless a view that
         * is held makes it an error of every build.) */
        bool met = hmgeti(c->reported, (const Iron_Node *)call) >= 0;
        bool reported = met && report_settled(c, call);
        /* A view given to a function value read out of storage, or beside
         * one: what it does before it reads the view is not known. (The
         * views live across the call were asked above, unknown_run.) */
        for (int k = live; !reported && k < (int)arrlen(held) && runs_unknown(c, call); k++)
            reported = report_ends(c, call, unknown_given(c, call, &held[k]), &met);
        for (int i = 0; arrlen(held) > 0 && i < arg_count; i++) {
            const Iron_Node *a = args[i];
            const Iron_Type *at = a ? expr_type(a) : NULL;
            const Iron_Node *lambda = a ? lambda_given(a) : NULL;
            if (lambda) {
                Hold *given = NULL;
                Iron_Node *body = ((Iron_LambdaExpr *)lambda)->body;
                for (int k = 0; k < (int)arrlen(held); k++)
                    if (body && root_is_stable(&held[k].place, body)) arrput(given, held[k]);
                if (lambda != a) {
                    run_bound(c, lambda, given, NULL, 0, call, a);
                    arrfree(given);
                    continue;
                }
                inline_put(c, lambda, given, call);
                continue;
            }
            if (!at || at->kind != IRON_TYPE_FUNC) continue;
            int mine = fn_param_index(c->decl, a);
            if (mine >= 0) {
                /* In a lambda that runs later no caller is asked. */
                for (int k = live; c->later > c->asked_later && !reported && k < (int)arrlen(held);
                     k++)
                    reported = report_ends(c, call, unknown_given(c, call, &held[k]), &met);
                /* What it changes the callers know (Clash.runs). */
                for (int k = 0; c->collect && c->later == 0 && k < (int)arrlen(held); k++) {
                    Clash n;
                    memset(&n, 0, sizeof(n));
                    if (!held_effect_run(&held[k], c->decl, &n.hold)) continue;
                    n.hold.elem = held[k].elem;
                    n.kind = HOLD_VIEW;
                    n.span = held[k].span;
                    n.holder = c->decl;
                    n.view_of = held[k].view_of;
                    n.owns = held[k].owns;
                    n.turned = held[k].turned;
                    n.runs = mine + 1;
                    clash_put(c->collect, &n);
                }
                continue;
            }
            const Iron_Node *fn = function_value(a);
            if (!fn || fn->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)fn)->body)
                continue;
            for (int k = 0; !reported && k < (int)arrlen(held); k++)
                reported = report_ends(c, call,
                                       function_changes_held(c, call, fn, NULL, &held[k],
                                                             held[k].span, c->decl, NULL, 0), &met);
            /* A list stage gives the function the view it was given: what
             * the function does while it holds its view parameter, it does
             * to that view (#2651). */
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)fn;
            for (int p = 0; is_stage_given_view(c, call) && p < fd->param_count; p++) {
                const Iron_Param *fp = (const Iron_Param *)fd->params[p];
                if (!fp || fp->kind != IRON_NODE_PARAM || !is_view(fp->resolved_type)) continue;
                Clash gives;
                memset(&gives, 0, sizeof(gives));
                gives.gives = p + 1;
                for (int k = live; !reported && k < (int)arrlen(held); k++)
                    reported = report_ends(c, call, clash_given(c, call, fn, &gives, &held[k]),
                                           &met);
            }
        }
        arrfree(held);
    }

    /* A method of a global interface variable, given a lambda it calls. */
    const Iron_Node *sig = call->kind == IRON_NODE_METHOD_CALL && receiver &&
                                   receiver->kind == IRON_NODE_IDENT
                               ? iron_borrow_callee_of(c->summaries, call) : NULL;
    for (int i = 0; sig && i < arg_count; i++) {
        const Iron_Node *lambda = lambda_given(args[i]);
        if (!lambda) continue;
        const Iron_BorrowSummary *summary = iron_borrow_summary_of(c->summaries, sig);
        int first = sig->kind == IRON_NODE_METHOD_DECL
                        ? ((const Iron_MethodDecl *)sig)->param_count - arg_count : 0;
        if (iron_borrow_summary_param(summary, iron_borrow_summary_slot(summary, sig, first + i))->calls)
            global_receiver_replaced(c, call, receiver, sig, lambda);
    }

    /* `f(...)` with `val f = func(...) { ... }`: the body runs here, with
     * the elements the call borrows held (#1763). */
    const Iron_Node *called = call->kind == IRON_NODE_CALL
                                  ? called_lambda(((const Iron_CallExpr *)call)->callee)
                                  : NULL;
    if (called && !c->view_pass) called_lambda_view_params(c, call, called);
    if (called) {
        /* (With its arguments in the place of its parameters, #2677.) */
        Av few[8], *av = arg_count > 8 ? (Av *)malloc(sizeof(Av) * (size_t)arg_count) : few;
        for (int i = 0; av && i < arg_count; i++) av_of_arg(c->decl, args[i], &av[i]);
        run_bound(c, called, elements, av, av ? arg_count : 0, call,
                  ((const Iron_CallExpr *)call)->callee);
        if (av != few) free(av);
    }
    /* A list stage that is given a view hands it to the lambda beside
     * it: a view parameter of the lambda is that view (#2651). */
    for (int i = 0; !c->view_pass && i < arg_count && is_stage_given_view(c, call); i++) {
        const Iron_Node *lambda = lambda_given(args[i]);
        if (lambda) stage_lambda_view_params(c, call, lambda);
    }

    for (int i = 0; runner && i < arg_count; i++) {
        const Iron_Node *lambda = lambda_given(args[i]);
        if (!lambda) continue;
        /* Only a call the callee can reach runs the function while the
         * hold is live. */
        if (!param_called(c->summaries, runner, first + i)) {
            /* The callee hands it to a function value, which may run it:
             * the views that are read after the call are held in its body
             * (the second walk, #2376). */
            if (!param_run_listed(runner, first + i) && !clash_waits_for(runner, first + i))
                continue;
            Hold *views = NULL;
            Iron_Node *lbody = ((Iron_LambdaExpr *)lambda)->body;
            for (int k = 0; c->view_pass && k < (int)arrlen(elements); k++)
                if (elements[k].kind == HOLD_VIEW && lbody &&
                    root_is_stable(&elements[k].place, lbody))
                    arrput(views, elements[k]);
            /* And the views the callee gave that function value beside it,
             * or read after it ran: a clash that waits for the lambda
             * (`func go(r, v, f) { r(v, f) }`, #2570). */
            if (effect_decl(runner)) runs_holds(c, call, runner, first + i, &views);
            /* And the views that are held around the lambda this call is
             * written in (the callee that runs that lambda reads them after
             * it ran it): the function value may run this one meanwhile,
             * as it may while a view of this function is read after the
             * call (`gs.h0(func() { t1(ap0, func() { gs.more() }) })` with
             * `func t1(r, q) { r(q) }`, #2697). A function given by name
             * is compared with them in function_value_restructures. A
             * callee that only keeps what it is given does not run it
             * while they are held (value_may_run_given). */
            bool may_run = value_may_run_given(c, call, runner, first + i);
            for (int k = c->barrier;
                 may_run && c->lambda_depth > 0 && k < (int)arrlen(c->holds); k++) {
                if (c->holds[k].kind != HOLD_VIEW || !lbody ||
                    !root_is_stable(&c->holds[k].place, lbody))
                    continue;
                bool listed = false;
                for (int j = 0; !listed && j < (int)arrlen(views); j++)
                    listed = views[j].view_of == c->holds[k].view_of &&
                             equal_place(&views[j].place, &c->holds[k].place);
                if (!listed) arrput(views, c->holds[k]);
            }
            /* And a view that function value is given by the function
             * behind another (`func w(f) { gos(show, f) }` with `show`
             * giving what it is given a view): the view parameter of the
             * lambda is that view. */
            if (!c->view_pass && effect_decl(runner))
                lambda_view_params(c, call, runner, first + i, lambda);
            if (!c->view_pass && arrlen(views) == 0) continue;
            if (lambda != args[i]) {
                run_bound(c, lambda, views, NULL, 0, call, args[i]);
                run_pending(c, call, lambda, views);
                arrfree(views);
                continue;
            }
            inline_put(c, lambda, views, call);
            run_pending(c, call, lambda, c->inline_lambdas[hmgeti(c->inline_lambdas, lambda)].value);
            continue;
        }
        Hold *given = NULL;
        Iron_Node *body = ((Iron_LambdaExpr *)lambda)->body;
        for (int k = 0; k < (int)arrlen(elements); k++)
            if (body && root_is_stable(&elements[k].place, body)) arrput(given, elements[k]);
        /* A list stage of the runtime hands the view it is given to the
         * lambda (#2651). */
        for (int j = 0; (c->view_pass || c->lambda_depth > 0) && j < arg_count &&
                        is_stage_given_view(c, call); j++) {
            const Hold *may_be = views_given_for(c, args[j]);
            for (int g = 0; g < (int)arrlen(may_be); g++) {
                if (!body || !root_is_stable(&may_be[g].place, body)) continue;
                Hold h = may_be[g];
                h.lambda_depth = c->lambda_depth;
                arrput(given, h);
            }
        }
        /* The lists the callee iterates while it runs the lambda: those it
         * is given, those under its receiver, and globals. */
        callee_loop_holds(c, call, runner, i, body, &given);
        /* A view the callee reads after it ran the lambda. */
        if (effect_decl(runner)) runs_holds(c, call, runner, first + i, &given);
        /* A view the callee gives the lambda. */
        if (!c->view_pass && effect_decl(runner))
            lambda_view_params(c, call, runner, first + i, lambda);
        if (lambda != args[i]) {
            /* Bound to a `val`: its body is read now, where it runs. */
            run_bound(c, lambda, given, NULL, 0, call, args[i]);
            run_pending(c, call, lambda, given);
            arrfree(given);
            continue;
        }
        /* Present even when empty: the lambda runs during the call, so the
         * loops around the call are still running in it. A lambda inside
         * one that is bound to a `val` is met once for each place that
         * lambda runs in. */
        inline_put(c, lambda, given, call);
        /* (And once more for each set of places the callee calls it with.) */
        run_pending(c, call, lambda, c->inline_lambdas[hmgeti(c->inline_lambdas, lambda)].value);
    }
    arrfree(elements);
}

static bool is_change(const char *m, bool table) {
    if (strcmp(m, "remove") == 0 || strcmp(m, "clear") == 0 || strcmp(m, "take") == 0) return true;
    /* `put` and `add` on a key that is present change no entry. */
    if (table) return false;
    /* `spare(n)` makes room for `n` more elements, which may move the
     * buffer, and `free()` gives it back (#2228: both stop at the pin of a
     * loop at run time, and nothing stops a view). */
    return strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 || strcmp(m, "insert") == 0 ||
           strcmp(m, "spare") == 0 || strcmp(m, "free") == 0;
}

/* Is `m` a change of the list, the map or the set of type `t`? A map that
 * lends its values pins the table while it does, and then a `put` stops the
 * program whether or not the key is there (#1627). */
static bool changes(const Iron_Type *t, const char *m) {
    bool table = is_table(t);
    return is_change(m, table) || (table && is_table_growth(m) && table_lends(t));
}

/* A change of a list that may end one of its elements. */
static bool is_shrink(const char *m) {
    return strcmp(m, "remove") == 0 || strcmp(m, "clear") == 0 || strcmp(m, "take") == 0 ||
           strcmp(m, "pop") == 0 || strcmp(m, "free") == 0;
}

/* The place `place`, of type `t`, is given another value by `n`. */
static void direct_assign(Structural *c, Iron_Node *n, const Place *place, const Iron_Type *t,
                          bool filled) {
    Effect how;
    memset(&how, 0, sizeof(how));
    how.replaced = true;
    how.filled = filled;
    how.owned = !t || gives_back(t, 0);
    changed(c, n, place, &how, "replace");
}

/* A statement that changes a place behind a handle that has no name
 * (`lib.b.items.push(x)`, `lib.b.items = []`): the views that are held are
 * asked, and nothing else (#2646). */
static void changed_behind(Structural *c, const Iron_Node *at, const Place *place,
                           const Effect *how) {
    bool table = how->is_table;
    if (c->probing) {
        for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier && !c->probe_hit; i--) {
            const Hold *h = &c->holds[i];
            Effect a, b;
            if (h->kind != HOLD_VIEW) continue;
            c->probe_hit = view_hit(how, place, table, h) ||
                           (c->collect && c->later == 0 && !one_root(place, h) &&
                            held_effect(h, c->decl, &a) &&
                            place_effect(place, c->decl, &b));
        }
        return;
    }
    c->views_only = true;
    note_clashes(c, place, how, table, at->span, NULL, 0);
    c->views_only = false;
    bool met = false;
    for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier; i--) {
        const Hold *h = &c->holds[i];
        if (h->kind != HOLD_VIEW || !view_hit(how, place, table, h)) continue;
        report_view_change(c, at, h, place, how);
        if (report_ends(c, at, true, &met)) return;
    }
}

static void direct_behind(Structural *c, Iron_Node *n) {
    Effect how;
    Place place;
    memset(&how, 0, sizeof(how));
    if ((int)arrlen(c->holds) <= c->barrier) return;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        const Iron_Type *t = as->target ? expr_type(as->target) : NULL;
        if (!as->target || is_handle(t) || is_view(t) || !behind_of(as->target, &place)) return;
        if (as->op != IRON_TOK_ASSIGN && !(t && t->kind == IRON_TYPE_STRING)) return;
        how.replaced = true;
        how.filled = as->op == IRON_TOK_ASSIGN && fills(as->target, NULL, as->value);
        how.owned = !t || gives_back(t, 0);
        how.inside = as->op != IRON_TOK_ASSIGN || !may_hold_list(t);
        changed_behind(c, n, &place, &how);
        return;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->object || !mc->method || mc->take_rejected || !behind_of(mc->object, &place)) return;
    const Iron_Type *t = expr_type(mc->object);
    bool table = is_table(t);
    const Iron_Type *set_elem = NULL;
    if (mc->moves_binding || mc->moves_place) {
        how.replaced = true;
        how.owned = true;
    } else if (is_element_set(mc, &set_elem)) {
        Place el;
        element_place(&place, t, &el);
        place = el;
        how.replaced = true;
        how.filled = fills(NULL, set_elem, mc->args[1]);
        how.owned = !set_elem || gives_back(set_elem, 0);
        how.inside = !may_hold_list(set_elem);
    } else if (is_builder(t) && is_builder_change(mc)) {
        how.inside = true;
        how.builder = true;
    } else if (is_reorder(t, mc->method)) {
        Place el;
        if (!behind_list(mc->object, t, &place)) return;
        element_place(&place, reached(t), &el);
        place = el;
        how.inside = true;
        how.replaced = true;
        how.reorders = true;
        how.plain = plain_elements(t);
    } else if ((table || is_growable_list(t) || loses_elements(t, mc->method)) &&
               changes(t, mc->method)) {
        /* `l.lines.push(x)` with `lines` a `shared [T]`: its `items`. */
        if (place.depth == 0) {
            if (!rc_list_items(t)) return;
            place.path[place.depth++] = "items";
            place.root_is_list_handle = true;
        }
        how.shrinks = !table && is_shrink(mc->method);
        how.counted = only_counted(t);
        how.is_table = table;
    } else {
        return;
    }
    changed_behind(c, n, &place, &how);
}

static void direct_change(Structural *c, Iron_Node *n) {
    Effect how;
    memset(&how, 0, sizeof(how));
    direct_behind(c, n);
    switch ((int)n->kind) {
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            if (!mc->object || !mc->method || (int)arrlen(c->holds) <= c->barrier) break;
            if (mc->take_rejected) break;
            if (mc->moves_binding || mc->moves_place) {
                /* The value is moved out of the place (#1473). */
                Place taken;
                how.replaced = true;
                how.owned = true;
                if (local_place(c, mc->object, &taken) || shared_place(mc->object, &taken))
                    changed(c, n, &taken, &how, "replace");
                break;
            }
            const Iron_Type *t = expr_type(mc->object);
            bool table = is_table(t);
            Place place;
            const Iron_Type *set_elem = NULL;
            if (is_element_set(mc, &set_elem)) {
                Place el;
                if (local_place(c, mc->object, &place) || shared_place(mc->object, &place)) {
                    element_place(&place, t, &el);
                    direct_assign(c, n, &el, set_elem, fills(NULL, set_elem, mc->args[1]));
                }
                break;
            }
            if (is_reorder(t, mc->method)) {
                Place el;
                how.inside = true;
                how.replaced = true;
                how.reorders = true;
                how.plain = plain_elements(t);
                if (local_place(c, mc->object, &place) || shared_place(mc->object, &place)) {
                    element_place(&place, reached(t), &el);
                    changed(c, n, &el, &how, "reorder");
                }
                break;
            }
            if (table && is_table_growth(mc->method) && !table_lends(t)) {
                how.inside = true;
                how.is_table = true;
                if ((local_place(c, mc->object, &place) || shared_place(mc->object, &place)) &&
                    !(place.depth > 0 && is_handle(t)))
                    changed(c, n, &place, &how, "add to");
                break;
            }
            if (is_builder(t) && is_builder_change(mc)) {
                /* The copy of its bytes in the variable of a loop, and a
                 * view of its bytes, keep the buffer it leaves (#2344). */
                how.inside = true;
                how.builder = true;
                if (local_place(c, mc->object, &place) || shared_place(mc->object, &place))
                    changed(c, n, &place, &how, "change");
                break;
            }
            if ((!table && !is_growable_list(t) && !loses_elements(t, mc->method)) ||
                !changes(t, mc->method))
                break;
            if (!local_place(c, mc->object, &place) && !shared_place(mc->object, &place)) break;
            how.shrinks = is_shrink(mc->method);
            how.counted = only_counted(t);
            how.is_table = table;
            changed(c, n, &place, &how,
                    strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0 ||
                            (table && is_table_growth(mc->method))
                        ? "add to" : "remove from");
            break;
        }
        case IRON_NODE_CALL: {
            /* `p.take()` on an optional place, which the type checker
             * writes as the call of the prelude's `__opt_take(p)`
             * (#1473): the statement itself replaces the place, as
             * `p = null` does, so an element of the list a `for` loop of
             * this function is over is an error of every build and not
             * what a callee does. */
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            if (ce->arg_count != 1 || !ce->args[0] || !ce->callee ||
                ce->callee->kind != IRON_NODE_IDENT ||
                !((const Iron_Ident *)ce->callee)->result_method ||
                strcmp(((const Iron_Ident *)ce->callee)->result_method, "take") != 0 ||
                (int)arrlen(c->holds) <= c->barrier)
                break;
            Place place;
            if (!local_place(c, ce->args[0], &place) && !shared_place(ce->args[0], &place)) break;
            direct_assign(c, n, &place, expr_type(ce->args[0]), false);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
            if (!as->target || (int)arrlen(c->holds) <= c->barrier) break;
            /* A view variable given another view: no list changes. (The
             * place of a view is the list it is a view of.) */
            if (is_view(expr_type(as->target))) break;
            Place place;
            if (!local_place(c, as->target, &place) && !shared_place(as->target, &place)) break;
            const Iron_Type *t = expr_type(as->target);
            if (as->op != IRON_TOK_ASSIGN) {
                /* `s += t` on a string frees the text that was there. */
                if (t && t->kind == IRON_TYPE_STRING) {
                    how.replaced = true;
                    how.owned = true;
                    how.inside = true;
                    changed(c, n, &place, &how, "replace");
                }
                break;
            }
            if (is_handle(t)) {
                /* Pointing a handle elsewhere replaces no list; a `shared`
                 * handle lets go of its object. */
                const Iron_Type *ht = t;
                while (ht && ht->kind == IRON_TYPE_NULLABLE) ht = ht->nullable.inner;
                if (ht && ht->kind == IRON_TYPE_RC) {
                    how.replaced = true;
                    how.owned = true;
                    how.inside = true;
                    changed(c, n, &place, &how, "replace");
                }
                break;
            }
            direct_assign(c, n, &place, t, fills(as->target, NULL, as->value));
            break;
        }
        default: break;
    }
}

/* direct_change(), with the views that are read after the statement held
 * (the second walk). */
static void direct_change_held(Structural *c, Iron_Node *n) {
    int before = (int)arrlen(c->holds);
    views_live_at(c, n, &c->holds);
    direct_change(c, n);
    arrsetlen(c->holds, before);
}

/* What a statement, a call or the head of a loop starts and changes: a
 * site (read_site). */
static void walk_site(void *ctx, Iron_Node *n) {
    Structural *c = (Structural *)ctx;
    switch ((int)n->kind) {
        case IRON_NODE_CONSTRUCT:
            /* `T(...)` runs the `init` of `T`. */
            start_call(c, n);
            break;
        case IRON_NODE_FOR:
            if (!c->view_pass) start_for(c, (Iron_ForStmt *)n);
            break;
        case IRON_NODE_CALL:
            /* (First: a take is reported as the statement's own change.) */
            direct_change_held(c, n);
            start_call(c, n);
            break;
        case IRON_NODE_METHOD_CALL:
            start_call(c, n);
            direct_change_held(c, n);
            break;
        case IRON_NODE_ASSIGN:
            direct_change_held(c, n);
            break;
        default:
            break;
    }
}

static bool walk_visit(Iron_Visitor *v, Iron_Node *n) {
    Structural *c = (Structural *)v->ctx;
    c->site = n;
    if (g_stretching) g_stretching->site = n;
    ptrdiff_t slot = c->view_pass ? -1 : hmgeti(c->for_bodies, (const Iron_Node *)n);
    if (slot >= 0) {
        Hold h = c->for_bodies[slot].value;
        h.lambda_depth = c->lambda_depth;
        arrput(c->holds, h);
        ptrdiff_t more = hmlen(c->for_more) ? hmgeti(c->for_more, (const Iron_Node *)n) : -1;
        for (int i = 0; more >= 0 && i < (int)arrlen(c->for_more[more].value); i++) {
            h = c->for_more[more].value[i];
            h.lambda_depth = c->lambda_depth;
            arrput(c->holds, h);
        }
    }
    if (!c->names_kept && !c->view_pass) {
        /* (The walk visits the callee of a call right after the call.) */
        if (n->kind == IRON_NODE_CALL) {
            c->callee_next = ((const Iron_CallExpr *)n)->callee;
        } else if (n->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (d && d != n &&
                ((d->kind == IRON_NODE_FUNC_DECL && n != c->callee_next) ||
                 (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)))
                c->names_kept = true;
        }
    }
    if (!c->saw_view && (n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_CALL ||
                         n->kind == IRON_NODE_METHOD_CALL) && is_view(expr_type(n)))
        c->saw_view = true;
    if (c->blocks) {
        if (!c->view_pass) iron_borrow_blocks_note(c->summaries, n, &c->read_in_place);
        /* The views read after this expression are held while its blocks
         * run. */
        int before = (int)arrlen(c->holds);
        views_live_at(c, n, &c->holds);
        if ((int)arrlen(c->holds) > c->barrier) block_changes(c, n);
        arrsetlen(c->holds, before);
        if (c->view_pass && hmlen(c->views_ended)) end_changes(c, n);
    }
    switch ((int)n->kind) {
        case IRON_NODE_CONSTRUCT:
        case IRON_NODE_FOR:
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_ASSIGN:
            read_site(c->decl, walk_site, c, n, &c->again);
            break;
        case IRON_NODE_LAMBDA: {
            arrput(c->saved, c->barrier);
            arrput(c->saved, (int)arrlen(c->holds));
            /* Read where it is written, its parameters stand for nothing:
             * also inside a reading of this same lambda with arguments, when
             * the lambda around it was entered again there (#2677). */
            arrput(c->saved, (int)arrlen(g_subst));
            for (int i = 0; g_subst && i < ((const Iron_LambdaExpr *)n)->param_count; i++) {
                Subst hidden;
                memset(&hidden, 0, sizeof(hidden));
                hidden.param = ((const Iron_LambdaExpr *)n)->params[i];
                hidden.owner = n;
                if (hidden.param) subst_hide(&hidden);
            }
            ptrdiff_t at = hmgeti(c->inline_lambdas, (const Iron_Node *)n);
            if (at >= 0) {
                Hold *given = c->inline_lambdas[at].value;
                for (int i = 0; i < (int)arrlen(given); i++) arrput(c->holds, given[i]);
                ptrdiff_t by = hmgeti(c->inline_sites, (const Iron_Node *)n);
                RunSite site = { c->lambda_depth, by >= 0 ? c->inline_sites[by].value : NULL, n };
                arrput(c->sites, site);
            } else {
                /* It runs at a time this pass does not follow. */
                c->barrier = (int)arrlen(c->holds);
                if (c->later == c->asked_later && lambda_called_only(c->decl, n)) c->asked_later++;
                c->later++;
            }
            c->lambda_depth++;
            break;
        }
        case IRON_NODE_SPAWN:
            /* The block of a task may run from here on, while everything
             * the function holds at the `spawn` is still held: its changes
             * are compared with those holds as the changes of a lambda
             * that a callee runs are, and a clash with a place the caller
             * names is the caller's (#2843). */
            arrput(c->saved, c->barrier);
            arrput(c->saved, (int)arrlen(c->holds));
            arrput(c->saved, (int)arrlen(g_subst));
            c->lambda_depth++;
            break;
        default:
            break;
    }
    return true;
}

static void walk_leave(Iron_Visitor *v, Iron_Node *n) {
    Structural *c = (Structural *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) {
        int stood = arrpop(c->saved);
        if (stood < (int)arrlen(g_subst)) arrsetlen(g_subst, stood);
        int count = arrpop(c->saved);
        c->barrier = arrpop(c->saved);
        arrsetlen(c->holds, count);
        c->lambda_depth--;
        if (n->kind == IRON_NODE_LAMBDA && arrlen(c->sites) > 0 &&
            c->sites[arrlen(c->sites) - 1].lambda == n)
            (void)arrpop(c->sites);
        if (n->kind == IRON_NODE_LAMBDA && hmgeti(c->inline_lambdas, (const Iron_Node *)n) < 0) {
            if (c->asked_later == c->later) c->asked_later--;
            c->later--;
        }
    }
    if (!c->view_pass && hmgeti(c->for_bodies, (const Iron_Node *)n) >= 0 && arrlen(c->holds) > 0) {
        ptrdiff_t more = hmlen(c->for_more) ? hmgeti(c->for_more, (const Iron_Node *)n) : -1;
        int count = 1 + (more >= 0 ? (int)arrlen(c->for_more[more].value) : 0);
        while (count-- > 0 && arrlen(c->holds) > 0) (void)arrpop(c->holds);
    }
}

static void views_ended_free(Structural *c) {
    for (int i = 0; i < (int)hmlen(c->views_ended); i++) {
        for (int k = 0; k < (int)arrlen(c->views_ended[i].value); k++)
            arrfree(c->views_ended[i].value[k].holds);
        arrfree(c->views_ended[i].value);
    }
    hmfree(c->views_ended);
}

/* The views of the function that are read after something that may change
 * what they are a view of (#2228). The first walk held the loops and the
 * elements; when it met a view, the flow of the view check says which views
 * are read after which calls, and the body is walked once more with those
 * views held at those calls and nothing else: the calls, the lambdas they
 * run and the blocks are compared as for any other hold. */
static void view_round(Structural *c, Iron_Node *root) {
    if (!c->saw_view || !c->program) return;
    Iron_Arena scratch = iron_arena_create(4096);
    Iron_ViewLive client = { c, view_may_change, view_is_live, view_is_given, view_element,
                             view_call_holds, view_call_carries, &g_view_memo, NULL, view_call_lends, view_call_left,
                             &c->in_element,
                             c->blocks ? view_may_end : NULL,
                             c->blocks ? view_end_is_live : NULL,
                             c->blocks ? view_kept : NULL };
    iron_view_live(c->program, root, &scratch, &client);
    arrfree(c->kept_operands);
    if (hmlen(c->views_live) == 0 && hmlen(c->views_given) == 0 && hmlen(c->views_ended) == 0) {
        iron_arena_free(&scratch);
        return;
    }
    /* A lambda that is called by this function with a view for a
     * parameter is read again where it runs: the first walk read it
     * before it knew what the parameter is a view of (#2696). Every
     * other lambda bound to a `val` keeps what the first walk read: what
     * a callee that is given it does while it holds a view is the
     * callee's to say. */
    for (int i = (int)arrlen(c->bound.seen) - 1; i >= 0; i--) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)c->bound.seen[i].lambda;
        bool given = false;
        for (int k = 0; le && !given && k < le->param_count; k++)
            given = hmgeti(c->lambda_views, le->params[k]) >= 0;
        if (!given) continue;
        free(c->bound.seen[i].ctx);
        arrdel(c->bound.seen, i);
    }
    c->view_pass = true;
    Iron_Visitor v = { c, walk_visit, walk_leave };
    iron_ast_walk(root, &v);
    c->view_pass = false;
    /* (The ends are in the arena of the flow.) */
    views_ended_free(c);
    iron_arena_free(&scratch);
}

/* An effect as a number that is the same in every run. */
static uint64_t effect_hash(uint64_t h, const Effect *e) {
    uint64_t x = (uint64_t)(uint32_t)e->root | ((uint64_t)e->depth << 32) |
                 (e->replaced ? 1ull << 40 : 0) | (e->is_table ? 1ull << 41 : 0) |
                 (e->shrinks ? 1ull << 44 : 0) | (e->inside ? 1ull << 45 : 0) |
                 (e->owned ? 1ull << 46 : 0) | (e->text ? 1ull << 47 : 0) |
                 ((uint64_t)e->stored << 48) | (e->builder ? 1ull << 56 : 0) |
                 (e->viewed ? 1ull << 57 : 0) | ((uint64_t)e->lent << 58);
    if (e->reorders) x ^= e->plain ? 0x5bd1e994u : 0x5bd1e995u;
    if (e->counted) x ^= 0x5bd1e996u;
    if (e->late) x ^= 0x5bd1e997u;
    if (e->maybe) x ^= 0x5bd1e998u;
    h = (h ^ x) * 0x100000001b3ull;
    if (e->within || e->filled)
        h = (h ^ ((uint64_t)e->within << 1 | (e->filled ? 1u : 0u))) * 0x100000001b3ull;
    h = global_place_hash(h, e->global);
    if (e->root == ROOT_BEHIND && e->behind && e->behind->kind == IRON_TYPE_OBJECT &&
        e->behind->object.decl && e->behind->object.decl->name)
        for (const char *s = e->behind->object.decl->name; *s; s++)
            h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    if (e->part.from)
        h = (h ^ (0x70ull | ((uint64_t)e->part.from << 8) | ((uint64_t)e->part.past << 16))) *
            0x100000001b3ull;
    if (e->part.from && e->part.elem) {
        const Iron_Type *pt = e->part.elem;
        h = (h ^ (0x71ull | ((uint64_t)pt->kind << 8))) * 0x100000001b3ull;
        if (pt->kind == IRON_TYPE_OBJECT && pt->object.decl && pt->object.decl->name)
            for (const char *s = pt->object.decl->name; *s; s++)
                h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    }
    for (int k = 0; k < e->depth; k++) {
        for (const char *s = e->path[k]; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = (h ^ 0x2e) * 0x100000001b3ull;
    }
    return h;
}

/* The lists a function holds while it changes them under another name: a
 * caller is reported by them, and quotes where. */
static uint64_t clashes_hash(const Iron_Node *decl) {
    const Clash *clashes = clashes_of(decl);
    uint64_t h = (uint64_t)arrlen(clashes);
    for (int i = 0; i < (int)arrlen(clashes); i++) {
        const Clash *k = &clashes[i];
        h = (h ^ 0x636c6173u ^ (uint64_t)k->kind ^ ((uint64_t)k->view_of << 8) ^
             (k->under ? 1ull << 18 : 0) ^ (k->turned ? 1ull << 62 : 0) ^ (k->fixed ? 1ull << 19 : 0) ^
             (k->owns ? 1ull << 16 : 0) ^ (k->later ? 1ull << 17 : 0) ^
             (k->hold.kept ? 1ull << 18 : 0) ^
             (k->copied ? 1ull << 61 : 0) ^
             ((uint64_t)k->runs << 20) ^
             ((uint64_t)k->gives << 28) ^ ((uint64_t)k->given << 36) ^
             ((uint64_t)k->given_at << 40) ^ ((uint64_t)k->given_param << 48) ^
             (k->given_lambda ? 1ull << 60 : 0)) * 0x100000001b3ull;
        if (k->beside) {
            h = (h ^ 0x62657369u ^ ((uint64_t)k->beside << 8) ^ (k->beside_named ? 1u : 0) ^ (k->beside_fresh ? 2u : 0)) *
                0x100000001b3ull;
            for (const char *s = k->beside_name ? k->beside_name : ""; *s; s++)
                h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        }
        if (k->calls) h = (h ^ 0x63616c6cu ^ k->calls->hash) * 0x100000001b3ull;
        if (k->run_with) h = (h ^ 0x77697468u ^ k->run_with->hash) * 0x100000001b3ull;
        if (k->held) h = (h ^ 0x68656c64u ^ k->held->hash) * 0x100000001b3ull;
        if (k->given_with) h = (h ^ 0x67776974u ^ k->given_with->hash) * 0x100000001b3ull;
        if (k->changed)
            h = (h ^ 0x6368616eu ^ (k->change.handle ? 2u : 0)) * 0x100000001b3ull;
        if (k->given_fn) {
            char given[200];
            callee_text(k->given_fn, given, sizeof(given));
            for (const char *s = given; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        }
        h = effect_hash(h, &k->hold);
        h = effect_hash(h, &k->change);
        const Iron_Span *spans[2] = { &k->span, &k->change.cause };
        for (int r = 0; r < 2; r++) {
            for (const char *s = spans[r]->filename ? spans[r]->filename : ""; *s; s++)
                h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
            h = (h ^ (((uint64_t)spans[r]->line << 32) | spans[r]->col)) * 0x100000001b3ull;
        }
        if (k->holder) {
            char who[200];
            callee_text(k->holder, who, sizeof(who));
            for (const char *s = who; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        }
    }
    return h;
}

static void structural_free(Structural *c) {
    hmfree(c->read_in_place);
    hmfree(c->block_reported);
    bound_free(&c->bound);
    for (int i = 0; i < (int)hmlen(c->inline_lambdas); i++) arrfree(c->inline_lambdas[i].value);
    hmfree(c->inline_lambdas);
    hmfree(c->inline_sites);
    arrfree(c->sites);
    hmfree(c->for_bodies);
    for (int i = 0; i < (int)hmlen(c->for_more); i++) arrfree(c->for_more[i].value);
    hmfree(c->for_more);
    hmfree(c->loop_reach);
    hmfree(c->loop_quiet);
    hmfree(c->lent_roots);
    hmfree(c->reported);
    arrfree(c->holds);
    arrfree(c->saved);
    for (int i = 0; i < (int)hmlen(c->views_live); i++) arrfree(c->views_live[i].value);
    hmfree(c->views_live);
    for (int i = 0; i < (int)hmlen(c->views_given); i++) arrfree(c->views_given[i].value);
    hmfree(c->views_given);
    hmfree(c->lent_args);
    for (int i = 0; i < (int)hmlen(c->lambda_views); i++) arrfree(c->lambda_views[i].value);
    hmfree(c->lambda_views);
    hmfree(c->view_holds);
    for (int i = 0; i < (int)hmlen(c->view_elements); i++) arrfree(c->view_elements[i].value);
    hmfree(c->view_elements);
    for (int i = 0; i < (int)hmlen(c->part_elements); i++) arrfree(c->part_elements[i].value);
    hmfree(c->part_elements);
    for (int i = 0; i < (int)hmlen(c->views_named); i++) arrfree(c->views_named[i].value);
    hmfree(c->views_named);
    for (int i = 0; i < (int)hmlen(c->views_read); i++) arrfree(c->views_read[i].value);
    hmfree(c->views_read);
    for (int i = 0; i < (int)hmlen(c->element_places); i++) places_free(&c->element_places[i].value);
    hmfree(c->element_places);
    for (int i = 0; i < (int)hmlen(c->element_parts); i++) arrfree(c->element_parts[i].value);
    hmfree(c->element_parts);
    c->elements_placed = false;
    hmfree(c->may_change);
    hmfree(c->told_live);
    hmfree(c->told_given);
    hmfree(c->unknown_runs);
    for (int i = 0; i < (int)arrlen(c->pending); i++) pending_free(&c->pending[i]);
    arrfree(c->pending);
    for (int i = 0; i < (int)arrlen(c->made_symbols); i++) free(c->made_symbols[i]);
    arrfree(c->made_symbols);
}

/* ── The clashes and the loops of a library function, in its stub (#1770) ── */

/* A library stub has no body to read, and what a function changes
 * (`//iron:changes`) does not say what it holds meanwhile. The library's
 * build knows both, and writes the two lists other functions are read for,
 * its clashes (Clash) and the loops it runs while it calls a function it is
 * given (Loops), above the declaration:
 *
 *     //iron:clashes for(owns)param(0).pages while=global(book).pages:rso;
 *     pub func fwalk(var o: Book) {
 *
 * Items, each ended by `;`:
 *
 *     KIND(ATTRS)PLACE while=PLACE EXTRA...     a clash
 *     loop(N,ATTRS)PLACE                        a loop around a call of the
 *                                               function given for params[N]
 *     does PLACE                                a change (effects_of)
 *     may PLACE                                 one held to views (routed_of)
 *     exact                                     every change is listed: without
 *                                               it `//iron:changes` answers
 *                                               for the others
 *     unlisted                                  there is a clash or a loop that
 *                                               cannot be written here
 *
 * KIND is `for`, `element` or `view`; ATTRS the flags of the hold and, for a
 * view, what it is a view of (k_view_of). PLACE is a root (`self`,
 * `param(N)`, `global(NAME)`, `extern(NAME)in(PACKAGE)` for a global of another
 * library, `handle{T}`, `shared{T}`, `beside`, `-` for none), the steps
 * (`.field`, `[]`, and `..` at the end for a path that was cut), then `:` and
 * the letters of k_marks, `@N`, `?N` and `^N` (Effect.stored, Effect.within,
 * Effect.lent), `~F~P` (Effect.part) and `%{T}` (Effect.elem). EXTRA are the other
 * fields of a clash, by name; ` to{T}` and ` new{T}` after `beside` are the
 * object of the handle given beside (Effect.behind of the hold), `new` where
 * the function made it (Clash.beside_fresh). Nothing here is a rule: what is read back is
 * the clash as the library's build had it, without the places in the source
 * (a consumer has no source to show), and a call places it as it places one
 * that was read from a body. */

static const char *const k_view_of[] = { "list", "text", "bounded", "fixed", "param",
                                         "builder", "part", "param_part" };
#define VIEW_OF_COUNT ((int)(sizeof(k_view_of) / sizeof(k_view_of[0])))

typedef struct {
    Iron_StrBuf         sb;
    Iron_Arena         *arena;
    const char       ***types;   /* the types of the whole stub */
    const char        **mine;    /* stb_ds: those of this item */
    const Iron_Node    *decl;
    const Iron_Symbol **locals;  /* stb_ds: the locals the list names, by number */
    bool                fails;
} StubText;

static void st_put(StubText *t, const char *s) { iron_strbuf_append(&t->sb, s, strlen(s)); }

static bool stub_word(const char *s) {
    if (!s || !*s) return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') ||
              *s == '_'))
            return false;
    return true;
}

static void st_word(StubText *t, const char *s) {
    if (stub_word(s)) st_put(t, s);
    else t->fails = true;
}

/* `{T}`. `needed`: the item says nothing without it; otherwise a type the
 * stub cannot name is `{}`, which every reader takes for one that owns
 * memory. */
static void st_type(StubText *t, const Iron_Type *ty, bool needed) {
    if (needed && !ty) { t->fails = true; return; }
    if (iron_borrow_stub_type_text(&t->sb, ty, t->arena, &t->mine)) return;
    if (needed) t->fails = true;
    else st_put(t, "{}");
}

static void st_path(StubText *t, const char *const *path, int depth) {
    for (int i = 0; i < depth; i++) {
        if (is_element_step(path[i])) { st_put(t, "[]"); continue; }
        if (is_cut_step(path[i])) { st_put(t, CUT_STEP); continue; }
        st_put(t, ".");
        st_word(t, path[i]);
    }
}

static void st_counts(StubText *t, int stored, int within, int lent) {
    if (stored) iron_strbuf_appendf(&t->sb, "@%d", stored);
    if (within) iron_strbuf_appendf(&t->sb, "?%d", within);
    if (lent) iron_strbuf_appendf(&t->sb, "^%d", lent);
}

static void st_part(StubText *t, PartPath part) {
    if (part.from) iron_strbuf_appendf(&t->sb, "~%d~%d", part.from, part.past);
}

/* The initializer names the archive even if the packed file was renamed.
 * Find its package word by file when writing, and its file by word when
 * reading. Two libraries may both have a private global of the same name. */
static const char *stub_archive(const char *file, const char *word, size_t len) {
    if (!g_effect_program) return NULL;
    for (int i = 0; i < g_effect_program->decl_count; i++) {
        const Iron_Node *d = g_effect_program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        const char *of = d->span.filename, *name = ((const Iron_FuncDecl *)d)->name;
        if (!iron_origin_is_stub_library_init(of, name)) continue;
        const char *pkg = name + sizeof(IRON_STUB_LIBRARY_INIT) - 1;
        if (file) {
            if (strcmp(of, file) == 0) return pkg;
        } else if (strlen(pkg) == len && memcmp(pkg, word, len) == 0) return of;
    }
    return NULL;
}

static const char *absent_archive(const Iron_Symbol *g);

/* A global: by its name in the stub it is declared in, with the type of the
 * object when it is a `shared` handle (the consumer has no declaration of a
 * private one to read it from). */
static void st_global(StubText *t, const Iron_Symbol *g) {
    const Iron_Node *d = g->decl_node;
    const char *pkg = absent_archive(g);
    bool other = d && d->span.filename && iron_origin_is_other_library(d->span.filename);
    if (other) pkg = stub_archive(d->span.filename, NULL, 0);
    st_put(t, other || pkg ? "extern(" : "global(");
    st_word(t, g->name);
    if (pkg) {
        st_put(t, ")in(");
        st_word(t, pkg);
    }
    st_put(t, ")");
    const Iron_Type *object = other || pkg ? NULL : global_object(g);
    if (object) st_type(t, object, false);
}

static const struct { char mark; size_t at; } k_marks[] = {
    { 'r', offsetof(Effect, replaced) }, { 's', offsetof(Effect, shrinks) },
    { 't', offsetof(Effect, is_table) }, { 'w', offsetof(Effect, whole) },
    { 'f', offsetof(Effect, filled) },
    { 'h', offsetof(Effect, handle) },   { 'k', offsetof(Effect, kept) },
    { 'o', offsetof(Effect, owned) },    { 'i', offsetof(Effect, inside) },
    { 'x', offsetof(Effect, text) },     { 'b', offsetof(Effect, builder) },
    { 'v', offsetof(Effect, viewed) },   { 'm', offsetof(Effect, reorders) },
    { 'n', offsetof(Effect, plain) },
    { 'c', offsetof(Effect, counted) },
};
#define MARK_COUNT ((int)(sizeof(k_marks) / sizeof(k_marks[0])))

static void st_effect(StubText *t, const Effect *e) {
    if (e->root == ROOT_SELF) st_put(t, "self");
    else if (e->root >= 0) iron_strbuf_appendf(&t->sb, "param(%d)", e->root);
    else if (e->root == ROOT_BESIDE) st_put(t, "beside");
    else if (e->root == ROOT_BEHIND) { st_put(t, "handle"); st_type(t, e->behind, true); }
    else if (e->root == ROOT_SHARED) { st_put(t, "shared"); st_type(t, e->elem, true); }
    else if (e->global) st_global(t, e->global);
    else { st_put(t, "-"); return; }
    st_path(t, e->path, e->depth);
    bool any = false;
    for (int i = 0; i < MARK_COUNT; i++) {
        if (!*(const bool *)((const char *)e + k_marks[i].at)) continue;
        if (!any) st_put(t, ":");
        any = true;
        iron_strbuf_append_char(&t->sb, k_marks[i].mark);
    }
    st_counts(t, e->stored, e->within, e->lent);
    st_part(t, e->part);
    if (e->elem && e->root != ROOT_SHARED) { st_put(t, "%"); st_type(t, e->elem, false); }
}

/* A local of the function (CallArg.own): no caller names it, and it is one
 * place with nothing but itself. `own(NAME#N)`: the name for a message. */
static void st_own(StubText *t, const Place *p) {
    if (!p->root) { t->fails = true; return; }
    int n = 0;
    while (n < (int)arrlen(t->locals) && t->locals[n] != p->root) n++;
    if (n == (int)arrlen(t->locals)) arrput(t->locals, p->root);
    iron_strbuf_appendf(&t->sb, "own(%s#%d)", stub_word(p->root_name) ? p->root_name : "_", n);
    if (p->object) st_type(t, p->object, true);
    st_path(t, p->path, p->depth);
    char marks[8];
    int m = 0;
    if (p->root_is_handle) marks[m++] = 'h';
    if (p->root_is_rc) marks[m++] = 'r';
    if (p->root_is_list_handle) marks[m++] = 'l';
    if (p->through_shared) marks[m++] = 's';
    if (p->object && handle_known(p->root, t->decl) != HANDLE_UNKNOWN) marks[m++] = 'n';
    marks[m] = '\0';
    if (m) { st_put(t, ":"); st_put(t, marks); }
    st_counts(t, p->stored, p->within, p->lent);
    st_part(t, p->part);
}

static void st_fn(StubText *t, const Iron_Node *fn) {
    if (!fn || fn->kind != IRON_NODE_FUNC_DECL) { t->fails = true; return; }
    st_put(t, "fn(");
    st_word(t, ((const Iron_FuncDecl *)fn)->name);
    st_put(t, ")");
}

static void st_rec(StubText *t, const char *name, const CallRec *rec) {
    if (!rec) return;
    iron_strbuf_appendf(&t->sb, " %s[", name);
    for (int i = 0; i < rec->count; i++) {
        const CallArg *a = &rec->args[i];
        if (i) st_put(t, ",");
        switch (a->kind) {
            case CARG_LAMBDA: case CARG_NONE: st_put(t, "_"); break;
            case CARG_FN: st_fn(t, a->fn); break;
            case CARG_PARAM: iron_strbuf_appendf(&t->sb, "given(%d)", a->param); break;
            case CARG_PLACE:
                st_put(t, "at(");
                if (a->far) st_put(t, "far,");
                if (a->owns) st_put(t, "owns,");
                if (a->view) st_put(t, k_view_of[a->view_of]);
                st_put(t, ")");
                if (a->named) st_effect(t, &a->at);
                else st_own(t, &a->own);
                if (a->elem) { st_put(t, "/"); st_type(t, a->elem, false); }
                break;
        }
        if (a->type && !is_function_type(a->type)) {
            st_put(t, "=");
            st_type(t, a->type, is_handle(a->type));
        }
    }
    st_put(t, "]");
}

static void st_clash(StubText *t, const Clash *k) {
    st_put(t, k->kind == HOLD_FOR ? "for(" : k->kind == HOLD_ELEMENT ? "element(" : "view(");
    if (k->fixed) st_put(t, "fixed,");
    if (k->held && k->hold.is_table) st_put(t, "table,");
    if (k->owns) st_put(t, "owns,");
    if (k->under) st_put(t, "under,");
    if (k->turned) st_put(t, k->turned == TURNED_ARGUMENT ? "turned," : "element,");
    if (k->later) st_put(t, "later,");
    if (k->round) st_put(t, "round,");
    if (k->changed) st_put(t, "changed,");
    if (k->kind == HOLD_VIEW) st_put(t, k_view_of[k->view_of]);
    st_put(t, ")");
    /* (Where nothing is held, or what is changed is what a function it runs
     * changes, that part of the clash is not filled in.) */
    if (k->given && !k->beside_named) st_put(t, "-");
    else st_effect(t, &k->hold);
    st_put(t, " while=");
    if (k->runs && !k->given) st_put(t, "-");
    else st_effect(t, &k->change);
    if (k->runs == RUNS_UNKNOWN) st_put(t, " runs(_)");
    else if (k->runs == RUNS_STAGE) st_put(t, " runs(stage)");
    else if (k->runs) iron_strbuf_appendf(&t->sb, " runs(%d)", k->runs - 1);
    if (k->gives) iron_strbuf_appendf(&t->sb, " gives(%d)", k->gives - 1);
    if (k->given) {
        static const char *const kinds[] = { "none", "fn", "param", "unknown", "change" };
        iron_strbuf_appendf(&t->sb, " given(%s%s:%d)", kinds[k->given],
                            k->given_lambda ? "+lambda" : "", k->given_at);
        if (k->given_param) iron_strbuf_appendf(&t->sb, " from(%d)", k->given_param - 1);
        if (k->given_fn) { st_put(t, " "); st_fn(t, k->given_fn); }
    }
    if (k->beside) {
        iron_strbuf_appendf(&t->sb, " beside(%s:%d)",
                            k->beside_named ? "-" : stub_word(k->beside_name) ? k->beside_name : "_",
                            k->beside);
        /* The object the handle is to, for a caller in which it has no name
         * (#2909). A named handle whose type the stub cannot say has the
         * type of its parameter. */
        if (k->hold.behind) {
            st_put(t, k->beside_fresh ? " new" : " to");
            st_type(t, k->hold.behind, true);
        }
    }
    st_rec(t, "calls", k->calls);
    st_rec(t, "run_with", k->run_with);
    st_rec(t, "given_with", k->given_with);
    st_rec(t, "held", k->held);
}

static void st_loop(StubText *t, int param, const UnderLoop *u, const GlobalLoop *g) {
    Effect e;
    memset(&e, 0, sizeof(e));
    bool fixed = u ? u->fixed : g->fixed, view = u ? u->view : g->view;
    bool unread = u ? u->unread : g->unread;
    if (u) {
        e.root = u->root == UNDER_SELF ? ROOT_SELF : u->root;
        e.depth = u->depth;
        e.stored = u->stored;
        for (int i = 0; i < u->depth; i++) e.path[i] = u->path[i];
        e.elem = u->elem;
        e.is_table = u->is_table;
    } else {
        e.root = ROOT_GLOBAL;
        e.global = g->place.root;
        e.depth = g->place.depth;
        e.stored = g->place.stored;
        for (int i = 0; i < g->place.depth; i++) e.path[i] = g->place.path[i];
        e.elem = g->elem;
        e.is_table = g->is_table;
    }
    iron_strbuf_appendf(&t->sb, "loop(%d%s%s%s%s)", param, fixed ? ",fixed" : "", view ? ",view" : "",
                        !u && g->given ? ",given" : "", unread ? ",unread" : "");
    st_effect(t, &e);
}

/* Is `item` one of the items of `out`, each with "; " after it? */
static bool st_said(Iron_StrBuf *out, const char *item) {
    const char *all = iron_strbuf_get(out);
    size_t n = strlen(item);
    for (const char *at = all; n > 0 && at && (at = strstr(at, item)) != NULL; at++)
        if ((at == all || (at - all >= 2 && at[-1] == ' ' && at[-2] == ';')) && at[n] == ';')
            return true;
    return false;
}

/* The item that was just written into `t`: kept, or dropped when a part of
 * it could not be written. Two effects of different causes may read the same,
 * and are said once. */
static void st_end(StubText *t, Iron_StrBuf *out, bool *unlisted) {
    if (t->fails) {
        *unlisted = true;
    } else if (!st_said(out, iron_strbuf_get(&t->sb))) {
        const char *got = iron_strbuf_get(&t->sb);
        iron_strbuf_append(out, got, strlen(got));
        iron_strbuf_append(out, "; ", 2);
        for (int i = 0; i < (int)arrlen(t->mine); i++) {
            bool seen = false;
            for (int k = 0; !seen && k < (int)arrlen(*t->types); k++)
                seen = strcmp((*t->types)[k], t->mine[i]) == 0;
            if (!seen) arrput(*t->types, t->mine[i]);
        }
    }
    iron_strbuf_reset(&t->sb);
    arrfree(t->mine);
    t->mine = NULL;
    t->fails = false;
}

const char *iron_borrow_structural_clashes_text(const Iron_Node *decl, Iron_Arena *arena,
                                                const char ***types) {
    if (!effect_decl(decl)) return NULL;
    Iron_StrBuf out = iron_strbuf_create(128);
    StubText t;
    memset(&t, 0, sizeof(t));
    t.sb = iron_strbuf_create(128);
    t.arena = arena;
    t.types = types;
    t.decl = decl;
    bool unlisted = false;
    const Clash *clashes = clashes_of(decl);
    for (int i = 0; i < (int)arrlen(clashes); i++) {
        st_clash(&t, &clashes[i]);
        st_end(&t, &out, &unlisted);
    }
    Iron_Node **params, *body;
    int count, recv;
    decl_params(decl, &params, &count, &recv, &body);
    const Iron_Node **bodies = NULL;
    bodies_of(g_effect_summaries, decl, &bodies);
    for (int p = recv; p < count; p++) {
        const Iron_Type *pt = params[p] && params[p]->kind == IRON_NODE_PARAM
                                  ? ((const Iron_Param *)params[p])->resolved_type : NULL;
        while (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
        if (!pt || pt->kind != IRON_TYPE_FUNC) continue;
        for (int b = 0; b < (int)arrlen(bodies); b++) {
            Iron_Node **bp, *bbody;
            int bcount, brecv;
            decl_params(bodies[b], &bp, &bcount, &brecv, &bbody);
            int at = p - recv + brecv;
            if (at >= bcount || !bp[at]) continue;
            const Loops *l = loops_during(g_effect_summaries, bodies[b], bp[at]);
            for (int i = 0; l && i < (int)arrlen(l->under); i++) {
                UnderLoop u = l->under[i];
                if (u.root != UNDER_SELF && u.root >= brecv) u.root += recv - brecv;
                st_loop(&t, p, &u, NULL);
                st_end(&t, &out, &unlisted);
            }
            for (int i = 0; l && i < (int)arrlen(l->globals); i++) {
                /* (The stub has no word for its condition: a gap.) */
                if (l->globals[i].copy) continue;
                st_loop(&t, p, NULL, &l->globals[i]);
                st_end(&t, &out, &unlisted);
            }
        }
    }
    arrfree(bodies);
    if (unlisted) iron_strbuf_append(&out, "unlisted; ", 10);
    const Effect *lists[2] = { effects_of(decl), routed_of(decl) };
    bool inexact = false;
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < (int)arrlen(lists[l]); i++) {
            st_put(&t, l == 0 ? "does " : "may ");
            st_effect(&t, &lists[l][i]);
            st_end(&t, &out, &inexact);
        }
    /* (Also where `//iron:changes` has entries and none is one of these: a
     * global handle that is pointed elsewhere is asked about by the operand
     * rule alone; and where the summary says that a global is written, which
     * is a number that is written into it.) */
    /* (In a slice of a program, analyzer/check_ifaces.h, what may change
     * anything changes globals that are not there to be listed.) */
    const Iron_OperandWrite *writes = iron_borrow_structural_writes_of(decl);
    for (int i = 0; iron_origin_in_slice() && i < (int)arrlen(writes); i++)
        if (writes[i].kind == IRON_OPW_ALL) inexact = true;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(g_effect_summaries, decl);
    if (!inexact && (arrlen(lists[0]) + arrlen(lists[1]) > 0 ||
                     arrlen(writes) > 0 ||
                     (s && (s->writes_globals || s->written_global_count > 0))))
        iron_strbuf_append(&out, "exact; ", 7);
    const char *got = iron_strbuf_get(&out);
    size_t len = got ? strlen(got) : 0;
    const char *text = len ? iron_arena_strdup(arena, got, len - 1) : NULL;
    arrfree(t.locals);
    iron_strbuf_free(&t.sb);
    iron_strbuf_free(&out);
    return text;
}

/* The globals of the library that are a `val` bound to a `shared T(...)`
 * written there: each is a handle to an object of its own (HANDLE_FRESH),
 * and a stub shows no initializer. One line for the library, above the
 * function whose parameters are the types its lists name:
 *
 *     //iron:clashes fresh(book); fresh(desk);
 */
const char *iron_borrow_structural_fresh_text(Iron_Arena *arena) {
    Iron_StrBuf out = iron_strbuf_create(64);
    for (int i = 0; g_effect_program && i < g_effect_program->decl_count; i++) {
        const Iron_Node *d = g_effect_program->decls[i];
        if (!d || d->kind != IRON_NODE_VAL_DECL || iron_borrow_decl_is_foreign(d)) continue;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (!vd->is_global || vd->binding_count != 0 || !vd->init ||
            vd->init->kind != IRON_NODE_RC || !stub_word(vd->name))
            continue;
        iron_strbuf_appendf(&out, "fresh(%s); ", vd->name);
    }
    const char *got = iron_strbuf_get(&out);
    size_t len = got ? strlen(got) : 0;
    const char *text = len ? iron_arena_strdup(arena, got, len - 1) : NULL;
    iron_strbuf_free(&out);
    return text;
}

/* Reading. What an item names is kept for the program: the names in the
 * arena of the stubs, a symbol for each global and local in g_stub_symbols. */
typedef struct {
    const char      *file;
    const Iron_Node *owner;    /* a local: the function; NULL: a private global */
    const char      *name;
    int              number;   /* of a local */
    Iron_Symbol     *sym;
} StubSymbol;
static _Thread_local StubSymbol *g_stub_symbols;   /* stb_ds */

/* A global of a stub -> does the stub say its handle is to an object of its
 * own (`fresh`)? By its declaration: the stub's, or the one stub_symbol()
 * makes for a private one. */
typedef struct { const Iron_Node *key; bool value; } StubFresh;
static _Thread_local StubFresh *g_stub_fresh;      /* stb_ds */

static void stub_symbols_forget(void) {
    arrfree(g_stub_symbols);
    g_stub_symbols = NULL;
    hmfree(g_stub_fresh);
    g_stub_fresh = NULL;
}

static bool stub_handle_fresh(const Iron_Node *d) {
    const char *name = NULL, *file = d->span.filename;
    if (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)
        name = ((const Iron_VarDecl *)d)->name;
    else if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global)
        name = ((const Iron_ValDecl *)d)->name;
    if (!name || !file || !iron_borrow_is_library_stub(file)) return false;
    ptrdiff_t at = hmgeti(g_stub_fresh, d);
    if (at >= 0) return g_stub_fresh[at].value;
    bool fresh = false;
    for (int i = 0; !fresh && g_effect_program && i < g_effect_program->decl_count; i++) {
        const Iron_Node *f = g_effect_program->decls[i];
        if (!f || f->kind != IRON_NODE_FUNC_DECL || !f->span.filename ||
            !iron_origin_is_stub_changes_types(f->span.filename, ((const Iron_FuncDecl *)f)->name) ||
            strcmp(f->span.filename, file) != 0)
            continue;
        const char *line = iron_borrow_stub_clashes_line(f);
        size_t len = strlen(name);
        while (!fresh && line && (line = strstr(line, "fresh("))) {
            line += 6;
            fresh = strncmp(line, name, len) == 0 && line[len] == ')';
        }
    }
    hmput(g_stub_fresh, d, fresh);
    return fresh;
}

/* The symbol of a private global of the stub `file`, or of a local of its
 * function `owner`. A consumer has no declaration of either, so one is
 * made: the rules ask it whether the place is a global, and whether a
 * handle is known to be to an object of its own (`fresh`, handle_known). */
static const Iron_Symbol *stub_symbol(const char *file, const Iron_Node *owner, const char *name,
                                      size_t len, int number, const Iron_Type *type, bool fresh) {
    for (int i = 0; i < (int)arrlen(g_stub_symbols); i++) {
        const StubSymbol *s = &g_stub_symbols[i];
        if (s->owner != owner || s->number != number || strcmp(s->file, file) != 0 ||
            strlen(s->name) != len || memcmp(s->name, name, len) != 0)
            continue;
        if (!s->sym->type) s->sym->type = (Iron_Type *)type;
        return s->sym;
    }
    Iron_Arena *a = iron_borrow_stub_arena();
    Iron_Symbol *sym = ARENA_ALLOC(a, Iron_Symbol);
    const char *kept = iron_arena_strdup(a, name, len);
    if (!sym || !kept) return NULL;
    memset(sym, 0, sizeof(*sym));
    sym->name = kept;
    sym->sym_kind = IRON_SYM_VARIABLE;
    sym->type = (Iron_Type *)type;
    sym->span = iron_span_make(file, 0, 0, 0, 0);
    if (!owner) {
        Iron_VarDecl *vd = ARENA_ALLOC(a, Iron_VarDecl);
        if (!vd) return NULL;
        memset(vd, 0, sizeof(*vd));
        vd->kind = IRON_NODE_VAR_DECL;
        vd->span = sym->span;
        vd->name = kept;
        vd->is_global = true;
        vd->declared_type = (Iron_Type *)type;
        sym->decl_node = (Iron_Node *)vd;
        sym->is_mutable = true;
    } else if (fresh) {
        Iron_RcExpr *rc = ARENA_ALLOC(a, Iron_RcExpr);
        if (!rc) return NULL;
        memset(rc, 0, sizeof(*rc));
        rc->kind = IRON_NODE_RC;
        rc->span = sym->span;
        sym->decl_node = (Iron_Node *)rc;
    } else {
        sym->decl_node = (Iron_Node *)owner;
    }
    StubSymbol s = { file, owner, kept, number, sym };
    arrput(g_stub_symbols, s);
    return sym;
}

/* A global a stub names, declared in it or not. */
static const Iron_Symbol *stub_global_symbol(const char *file, const char *name, size_t len,
                                             const Iron_Type *type) {
    const Iron_Node *g = iron_borrow_stub_global(file, name, len);
    if (!g) return stub_symbol(file, NULL, name, len, 0, type, false);
    const char *own = NULL;
    if (g->kind == IRON_NODE_VAR_DECL) own = ((const Iron_VarDecl *)g)->name;
    else if (g->kind == IRON_NODE_VAL_DECL) own = ((const Iron_ValDecl *)g)->name;
    return own ? library_global_symbol(g, own) : NULL;
}

/* A forwarding library may be built with just the intermediate stub.
 * Keep the archive word as the key then, including when writing the next
 * stub. The negative number keeps this distinct from a file name. */
static const char *absent_archive(const Iron_Symbol *g) {
    for (int i = 0; i < (int)arrlen(g_stub_symbols); i++) {
        const StubSymbol *s = &g_stub_symbols[i];
        if (s->sym == g && !s->owner && s->number == -1) return s->file;
    }
    return NULL;
}

static const Iron_Symbol *archive_global(const char *word, size_t len,
                                         const char *name, size_t n, const Iron_Type *type) {
    const char *file = stub_archive(NULL, word, len);
    if (file) return stub_global_symbol(file, name, n, type);
    const char *key = iron_arena_strdup(iron_borrow_stub_arena(), word, len);
    return key ? stub_symbol(key, NULL, name, n, -1, type, false) : NULL;
}

/* The global `name` of a library that the stub `file` uses: declared in the
 * stub of that library, when the program has it. */
static const Iron_Symbol *extern_global_symbol(const char *file, const char *name, size_t len) {
    int total = g_effect_program ? g_effect_program->decl_count + g_effect_program->prelude_decl_count
                                 : 0;
    const char *asked = file;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = g_effect_program->decls[i];
        const char *of = d ? d->span.filename : NULL;
        if (!of || of == asked || (d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_VAL_DECL) ||
            strcmp(of, file) == 0 || !iron_borrow_is_library_stub(of))
            continue;
        asked = of;
        if (iron_borrow_stub_global(of, name, len)) return stub_global_symbol(of, name, len, NULL);
    }
    return NULL;
}

typedef struct {
    const char      *s;
    const char      *file;
    const Iron_Node *decl;
    bool             ok;
} StubRead;

static bool sr_take(StubRead *r, const char *word) {
    size_t n = strlen(word);
    if (!r->ok || strncmp(r->s, word, n) != 0) return false;
    r->s += n;
    return true;
}

static void sr_need(StubRead *r, const char *word) {
    if (!sr_take(r, word)) r->ok = false;
}

static int sr_int(StubRead *r) {
    char *end = NULL;
    long v = r->ok ? strtol(r->s, &end, 10) : 0;
    if (!end || end == r->s || v < -1 || v > 100000) { r->ok = false; return 0; }
    r->s = end;
    return (int)v;
}

/* The index of a parameter of the function. */
static int sr_param(StubRead *r) {
    Iron_Node **params, *body;
    int count, recv, at = sr_int(r);
    decl_params(r->decl, &params, &count, &recv, &body);
    if (at < 0 || at >= count) r->ok = false;
    return at;
}

/* The word at the cursor: its length (0: none, an error). */
static size_t sr_word(StubRead *r, const char **at) {
    *at = r->s;
    size_t n = 0;
    while (r->ok && ((r->s[n] >= 'a' && r->s[n] <= 'z') || (r->s[n] >= 'A' && r->s[n] <= 'Z') ||
                     (r->s[n] >= '0' && r->s[n] <= '9') || r->s[n] == '_'))
        n++;
    if (n == 0) r->ok = false;
    r->s += n;
    return n;
}

static const Iron_Type *sr_type(StubRead *r) {
    const Iron_Type *t = NULL;
    if (!r->ok || !iron_borrow_stub_type_read(r->file, &r->s, &t)) r->ok = false;
    return t;
}

static int sr_path(StubRead *r, const char **path) {
    int depth = 0;
    while (r->ok && (*r->s == '.' || (r->s[0] == '[' && r->s[1] == ']'))) {
        if (depth == PLACE_MAX) { r->ok = false; break; }
        if (sr_take(r, "[]")) { path[depth++] = ELEMENT; continue; }
        if (sr_take(r, CUT_STEP)) { path[depth++] = CUT_STEP; break; }
        r->s++;
        const char *w;
        size_t n = sr_word(r, &w);
        path[depth++] = iron_arena_strdup(iron_borrow_stub_arena(), w, n);
    }
    return depth;
}

static void sr_counts(StubRead *r, int *stored, int *within, int *lent) {
    if (sr_take(r, "@")) *stored = sr_int(r);
    if (sr_take(r, "?")) *within = sr_int(r);
    if (sr_take(r, "^")) *lent = sr_int(r);
}

static void sr_part(StubRead *r, PartPath *part, int depth) {
    if (!sr_take(r, "~")) return;
    part->from = sr_int(r);
    sr_need(r, "~");
    part->past = sr_int(r);
    if (part->from < 1 || part->from - 1 > part->past || part->past > depth) r->ok = false;
}

static void sr_effect(StubRead *r, Effect *e) {
    memset(e, 0, sizeof(*e));
    e->root = ROOT_GLOBAL;
    if (sr_take(r, "-")) return;
    bool named = false, other = false;
    if (sr_take(r, "self")) {
        e->root = ROOT_SELF;
        if (r->decl->kind == IRON_NODE_FUNC_DECL && !iron_borrow_operand_is_signature(r->decl))
            r->ok = false;
    } else if (sr_take(r, "param(")) {
        e->root = sr_param(r);
        sr_need(r, ")");
    } else if (sr_take(r, "beside")) e->root = ROOT_BESIDE;
    else if (sr_take(r, "handle")) { e->root = ROOT_BEHIND; e->behind = sr_type(r); }
    else if (sr_take(r, "shared")) { e->root = ROOT_SHARED; e->elem = sr_type(r); }
    else if (sr_take(r, "global(")) named = true;
    else if (sr_take(r, "extern(")) named = other = true;
    else r->ok = false;
    if ((e->root == ROOT_BEHIND && !e->behind) || (e->root == ROOT_SHARED && !e->elem)) r->ok = false;
    if (named) {
        const char *w;
        size_t n = sr_word(r, &w);
        sr_need(r, ")");
        const char *pkg = NULL;
        size_t len = 0;
        if (other && sr_take(r, "in(")) {
            len = sr_word(r, &pkg);
            sr_need(r, ")");
        }
        const Iron_Type *object = r->ok && *r->s == '{' ? sr_type(r) : NULL;
        if (!r->ok) return;
        /* (The symbol of a handle has the type of the handle.) */
        Iron_Type *handle = object ? ARENA_ALLOC(iron_borrow_stub_arena(), Iron_Type) : NULL;
        if (handle) {
            memset(handle, 0, sizeof(*handle));
            handle->kind = IRON_TYPE_RC;
            handle->rc.inner = (Iron_Type *)object;
        }
        if (pkg) e->global = archive_global(pkg, len, w, n, handle);
        else if (!other) e->global = stub_global_symbol(r->file, w, n, handle);
        else {
            /* A stub without the package word can name a declaration only. */
            e->global = extern_global_symbol(r->file, w, n);
            if (!e->global) e->global = stub_symbol(r->file, NULL, w, n, 1, handle, false);
        }
        if (!e->global) r->ok = false;
    }
    e->depth = sr_path(r, e->path);
    if (sr_take(r, ":")) {
        while (r->ok && *r->s >= 'a' && *r->s <= 'z') {
            int i = 0;
            while (i < MARK_COUNT && k_marks[i].mark != *r->s) i++;
            if (i == MARK_COUNT) { r->ok = false; break; }
            *(bool *)((char *)e + k_marks[i].at) = true;
            r->s++;
        }
    }
    sr_counts(r, &e->stored, &e->within, &e->lent);
    sr_part(r, &e->part, e->depth);
    if (sr_take(r, "%")) e->elem = sr_type(r);
}

static void sr_own(StubRead *r, Place *p) {
    const char *w;
    size_t n = sr_word(r, &w);
    sr_need(r, "#");
    int number = sr_int(r);
    sr_need(r, ")");
    memset(p, 0, sizeof(*p));
    if (r->ok && *r->s == '{') p->object = sr_type(r);
    p->depth = sr_path(r, p->path);
    bool fresh = false;
    if (sr_take(r, ":")) {
        for (; r->ok && *r->s >= 'a' && *r->s <= 'z'; r->s++) {
            if (*r->s == 'h') p->root_is_handle = true;
            else if (*r->s == 'r') p->root_is_rc = true;
            else if (*r->s == 'l') p->root_is_list_handle = true;
            else if (*r->s == 's') p->through_shared = true;
            else if (*r->s == 'n') fresh = true;
            else r->ok = false;
        }
    }
    sr_counts(r, &p->stored, &p->within, &p->lent);
    sr_part(r, &p->part, p->depth);
    if (!r->ok) return;
    p->root = stub_symbol(r->file, r->decl, w, n, number, NULL, fresh);
    if (!p->root) { r->ok = false; return; }
    p->written = p->root;
    p->root_name = p->root->name;
}

/* The word before `,` or `)` among the attributes of a view. */
static bool sr_view_of(StubRead *r, ViewOf *out) {
    for (int i = VIEW_OF_COUNT - 1; i >= 0; i--) {
        size_t n = strlen(k_view_of[i]);
        if (strncmp(r->s, k_view_of[i], n) != 0 || r->s[n] != ')') continue;
        r->s += n;
        *out = (ViewOf)i;
        return true;
    }
    return false;
}

/* `NAME)`: a function of the stub, whose private ones a line names are
 * declared in it. */
static const Iron_Node *sr_fn(StubRead *r) {
    const char *w;
    size_t n = sr_word(r, &w);
    sr_need(r, ")");
    int total = g_effect_program ? g_effect_program->decl_count + g_effect_program->prelude_decl_count
                                 : 0;
    const Iron_Node *other = NULL;
    for (int i = 0; r->ok && i < total; i++) {
        const Iron_Node *d = g_effect_program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        const char *name = ((const Iron_FuncDecl *)d)->name;
        if (!name || strlen(name) != n || memcmp(name, w, n) != 0 || !d->span.filename) continue;
        if (strcmp(d->span.filename, r->file) == 0) return d;
        if (iron_borrow_is_library_stub(d->span.filename) || iron_origin_in_slice() ||
            iron_stdlib_origin_classify(d->span.filename) == 1)
            other = d;
    }
    if (!other) r->ok = false;
    return other;
}

static const CallRec *sr_rec(StubRead *r) {
    CallArg *args = NULL;   /* stb_ds */
    while (r->ok && !sr_take(r, "]")) {
        if (arrlen(args) > 0) sr_need(r, ",");
        CallArg a;
        memset(&a, 0, sizeof(a));
        if (sr_take(r, "_")) {
            a.kind = CARG_NONE;
        } else if (sr_take(r, "fn(")) {
            a.kind = CARG_FN;
            a.fn = sr_fn(r);
        } else if (sr_take(r, "given(")) {
            a.kind = CARG_PARAM;
            a.param = sr_param(r);
            sr_need(r, ")");
        } else {
            sr_need(r, "at(");
            a.kind = CARG_PLACE;
            a.far = sr_take(r, "far,");
            a.owns = sr_take(r, "owns,");
            a.view = r->ok && sr_view_of(r, &a.view_of);
            sr_need(r, ")");
            if (sr_take(r, "own(")) {
                sr_own(r, &a.own);
            } else {
                a.named = true;
                sr_effect(r, &a.at);
            }
            if (sr_take(r, "/")) a.elem = sr_type(r);
        }
        if (sr_take(r, "=")) a.type = sr_type(r);
        arrput(args, a);
        if (arrlen(args) > 1000) r->ok = false;
    }
    const CallRec *rec = r->ok ? call_rec_of(args, (int)arrlen(args)) : NULL;
    if (!rec) r->ok = false;
    arrfree(args);
    return rec;
}

static bool sr_clash(StubRead *r, Clash *k) {
    memset(k, 0, sizeof(*k));
    if (sr_take(r, "for(")) k->kind = HOLD_FOR;
    else if (sr_take(r, "element(")) k->kind = HOLD_ELEMENT;
    else if (sr_take(r, "view(")) k->kind = HOLD_VIEW;
    else return false;
    k->fixed = sr_take(r, "fixed,");
    bool table = sr_take(r, "table,");
    k->owns = sr_take(r, "owns,");
    k->under = sr_take(r, "under,");
    k->turned = sr_take(r, "turned,") ? TURNED_ARGUMENT
              : sr_take(r, "element,") ? TURNED_ELEMENT : TURNED_NOT;
    k->later = sr_take(r, "later,");
    k->round = sr_take(r, "round,");
    k->changed = sr_take(r, "changed,");
    if (k->kind == HOLD_VIEW && !sr_view_of(r, &k->view_of)) r->ok = false;
    sr_need(r, ")");
    sr_effect(r, &k->hold);
    sr_need(r, " while=");
    sr_effect(r, &k->change);
    if (sr_take(r, " runs(")) {
        if (sr_take(r, "_")) k->runs = RUNS_UNKNOWN;
        else if (sr_take(r, "stage")) k->runs = RUNS_STAGE;
        else k->runs = sr_param(r) + 1;
        sr_need(r, ")");
    }
    if (sr_take(r, " gives(")) {
        k->gives = sr_int(r) + 1;
        if (k->gives < 1) r->ok = false;
        sr_need(r, ")");
    }
    if (sr_take(r, " given(")) {
        if (sr_take(r, "fn")) k->given = GIVEN_FN;
        else if (sr_take(r, "param")) k->given = GIVEN_PARAM;
        else if (sr_take(r, "unknown")) k->given = GIVEN_UNKNOWN;
        else if (sr_take(r, "change")) k->given = GIVEN_CHANGE;
        else r->ok = false;
        k->given_lambda = sr_take(r, "+lambda");
        sr_need(r, ":");
        k->given_at = sr_int(r);
        sr_need(r, ")");
        if (sr_take(r, " from(")) {
            k->given_param = sr_param(r) + 1;
            sr_need(r, ")");
        }
        if (sr_take(r, " fn(")) k->given_fn = sr_fn(r);
        if (k->given == GIVEN_FN && !k->given_fn) r->ok = false;
    }
    if (sr_take(r, " beside(")) {
        if (sr_take(r, "-")) {
            k->beside_named = true;
        } else {
            const char *w;
            size_t n = sr_word(r, &w);
            k->beside_name = iron_arena_strdup(iron_borrow_stub_arena(), w, n);
        }
        sr_need(r, ":");
        k->beside = sr_int(r);
        sr_need(r, ")");
        k->beside_fresh = sr_take(r, " new");
        if (k->beside_fresh || sr_take(r, " to")) k->hold.behind = sr_type(r);
    }
    if (sr_take(r, " calls[")) k->calls = sr_rec(r);
    if (sr_take(r, " run_with[")) k->run_with = sr_rec(r);
    if (sr_take(r, " given_with[")) k->given_with = sr_rec(r);
    if (sr_take(r, " held[")) k->held = sr_rec(r);
    if (k->held && k->held->count != 1) r->ok = false;
    if (table) k->hold.is_table = true;
    k->holder = r->decl;
    return r->ok;
}

/* `loop(N,ATTRS)PLACE`, into `l` when it is about params[param]. */
static bool sr_loop(StubRead *r, int param, Loops *l) {
    if (!sr_take(r, "loop(")) return false;
    int at = sr_param(r);
    bool fixed = sr_take(r, ",fixed"), view = sr_take(r, ",view");
    bool given = sr_take(r, ",given");
    bool unread = sr_take(r, ",unread");
    sr_need(r, ")");
    Effect e;
    sr_effect(r, &e);
    if (!r->ok || !l || at != param) return r->ok;
    if (e.root == ROOT_GLOBAL && e.global) {
        GlobalLoop g;
        memset(&g, 0, sizeof(g));
        g.place.root = g.place.written = e.global;
        g.place.root_name = e.global->name;
        g.place.object = global_object(e.global);
        g.place.root_is_rc = g.place.root_is_handle = g.place.object != NULL;
        g.place.depth = e.depth;
        g.place.stored = e.stored;
        for (int i = 0; i < e.depth; i++) g.place.path[i] = e.path[i];
        g.is_table = e.is_table;
        g.fixed = fixed;
        g.view = view;
        g.given = given;
        g.unread = unread;
        g.elem = e.elem;
        loops_add_global(l, &g);
    } else if (e.root == ROOT_SELF || e.root >= 0) {
        UnderLoop u;
        memset(&u, 0, sizeof(u));
        u.root = e.root == ROOT_SELF ? UNDER_SELF : e.root;
        u.depth = e.depth;
        u.stored = e.stored;
        for (int i = 0; i < e.depth; i++) u.path[i] = e.path[i];
        u.is_table = e.is_table;
        u.fixed = fixed;
        u.view = view;
        u.unread = unread;
        u.elem = e.elem;
        loops_add_under(l, &u);
    } else {
        r->ok = false;
    }
    return r->ok;
}

/* The items above `decl`. False when the line cannot be read. */
static bool stub_clashes_read(const Iron_Node *decl, StubLine *into) {
    const char *line = iron_borrow_stub_clashes_line(decl);
    if (!line) return true;
    StubRead r = { line, decl->span.filename, decl, true };
    for (;;) {
        while (*r.s == ' ' || *r.s == '\t') r.s++;
        if (!*r.s) return true;
        bool does = false;
        if (sr_take(&r, "exact")) {
            into->exact = true;
        } else if ((does = sr_take(&r, "does ")) || sr_take(&r, "may ")) {
            Effect e;
            sr_effect(&r, &e);
            EffectSet *set = does ? into->does : into->may;
            if (r.ok && set) add_effect(set, &e);
        } else if (sr_take(&r, "fresh(")) {
            const char *w;
            if (decl->kind != IRON_NODE_FUNC_DECL ||
                !iron_origin_is_stub_changes_types(r.file, ((const Iron_FuncDecl *)decl)->name))
                r.ok = false;
            (void)sr_word(&r, &w);
            sr_need(&r, ")");
        } else if (!sr_take(&r, "unlisted")) {
            Clash k;
            if (strncmp(r.s, "loop(", 5) == 0) (void)sr_loop(&r, into->param, into->loops);
            else if (sr_clash(&r, &k)) { if (into->clashes) clash_put(into->clashes, &k); }
            else r.ok = false;
        }
        sr_need(&r, ";");
        if (!r.ok) return false;
    }
}

/* Every line of the program is read once where the check starts: one that
 * cannot be read is E0382, and not a function that holds nothing. */
void iron_borrow_structural_stub_check(Iron_Arena *arena, Iron_DiagList *diags) {
    for (int i = 0; g_effect_program && i < g_effect_program->decl_count; i++) {
        const Iron_Node *d = g_effect_program->decls[i];
        if (!d || !iron_borrow_is_library_stub(d->span.filename)) continue;
        int methods = d->kind == IRON_NODE_INTERFACE_DECL
                          ? ((const Iron_InterfaceDecl *)d)->method_count : 1;
        for (int m = 0; m < methods; m++) {
            const Iron_Node *fn = d->kind == IRON_NODE_INTERFACE_DECL
                                      ? ((const Iron_InterfaceDecl *)d)->method_sigs[m] : d;
            StubLine line = { NULL, -1, NULL, NULL, NULL, false };
            if (!effect_decl(fn) || stub_clashes_read(fn, &line)) continue;
            char who[200], msg[320];
            callee_text(fn, who, sizeof(who));
            snprintf(msg, sizeof(msg), "the `//iron:clashes` line of `%s` cannot be read", who);
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, fn->span,
                           iron_arena_strdup(arena, msg, strlen(msg)),
                           "the compiler writes it in the `.iron-stub` of a library: rebuild the "
                           "library");
        }
    }
}

/* The clashes of the signature of an interface method: those of every
 * method that implements it (#2473). A call through the interface runs one
 * of them, and which one is not known where the call is written, as for
 * what such a call changes (the operand rule) and reaches (the thread
 * rule). `xs[i].sweep()` on a list of interface values is then held to
 * what `sweep` does in each implementor, exactly as the same call on a
 * list of objects is held to the one method it runs: a loop over `xs`
 * under which the method changes its receiver is a loop over the list the
 * receiver lies in.
 *
 * A root that is a parameter is the same parameter of the signature: the
 * two lists differ only in what stands for the receiver. A clash about a
 * function the method is given (Clash.runs) is not handed on: the
 * parameter of the signature is not followed to what each implementor
 * does with it ("Not followed", B3). */
static Clash *signature_clashes(const Iron_Node *sig) {
    const Iron_Node **impls = NULL;
    ClashSet set = { NULL, NULL, NULL };
    Iron_Node **sparams, **iparams, *body;
    int scount, srecv, icount, irecv;
    decl_params(sig, &sparams, &scount, &srecv, &body);
    iron_borrow_operand_implementations(g_effect_summaries, sig, &impls);
    for (int i = 0; i < (int)arrlen(impls); i++) {
        if (impls[i] == sig || !effect_decl(impls[i])) continue;
        decl_params(impls[i], &iparams, &icount, &irecv, &body);
        const Clash *theirs = clashes_of(impls[i]);
        for (int k = 0; k < (int)arrlen(theirs); k++) {
            Clash m = theirs[k];
            bool named = true;
            if (m.runs && m.runs != RUNS_UNKNOWN && m.runs != RUNS_STAGE) {
                /* The parameter whose function it runs, or gives the view
                 * to, as the signature counts it (#2376). */
                int at = m.runs - 1 - irecv + srecv;
                if (m.runs - 1 < irecv || at >= scount) named = false;
                m.runs = at + 1;
            }
            if (m.given_param) {
                int at = m.given_param - 1 - irecv + srecv;
                if (m.given_param - 1 < irecv || at >= scount) named = false;
                m.given_param = at + 1;
            }
            const CallRec **recs[4] = { &m.calls, &m.run_with, &m.held, &m.given_with };
            for (int w = 0; w < 4; w++) {
                /* The arguments of the record name parameters too (#2666). */
                const CallRec *rec = *recs[w];
                if (!rec || !named || irecv == srecv) continue;
                CallArg *args = (CallArg *)malloc(sizeof(CallArg) * (size_t)(rec->count + 1));
                if (!args) { named = false; continue; }
                for (int a = 0; a < rec->count; a++) {
                    args[a] = rec->args[a];
                    int *index = args[a].kind == CARG_PARAM ? &args[a].param
                               : args[a].kind == CARG_PLACE && args[a].named && args[a].at.root >= 0
                                     ? &args[a].at.root : NULL;
                    if (!index) continue;
                    int at = *index - irecv + srecv;
                    if (*index < irecv || at >= scount) named = false;
                    *index = at;
                }
                *recs[w] = named ? call_rec_of(args, rec->count) : NULL;
                free(args);
                if (!*recs[w]) named = false;
            }
            int *roots[2] = { &m.hold.root, &m.change.root };
            /* (A clash that waits for a function names no change; one that
             * gives a lambda to a function value holds nothing, and names
             * what the lambda changes, #2570.) */
            /* (The handle it gives beside, #2645, is a place as a hold is.) */
            for (int r = m.given && !m.beside_named ? 1 : 0; r < (m.runs && !m.given ? 1 : 2);
                 r++) {
                if (*roots[r] < 0) continue;            /* the receiver, a global */
                int at = *roots[r] - irecv + srecv;
                if (*roots[r] < irecv || at >= scount) named = false;
                *roots[r] = at;
            }
            if (named) clash_put(&set, &m);
        }
    }
    arrfree(impls);
    /* (One of a library stub: its implementors in the library.) */
    StubLine line = { &set, -1, NULL, NULL, NULL, false };
    (void)stub_clashes_read(sig, &line);
    hmfree(set.heads);
    arrfree(set.next);
    return set.list;
}

/* The global handles that the body of `decl` names and may assign (stb_ds):
 * a clash says of each of its two places which side of that it is on. */
typedef struct { const Iron_OperandWrite *writes; const Iron_Node ***out; } MovedWalk;

static bool moved_visit(Iron_Visitor *v, Iron_Node *n) {
    MovedWalk *x = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym
                                                        : NULL;
    if (!is_handle_global(sym)) return true;
    for (int i = 0; i < (int)arrlen(*x->out); i++)
        if ((*x->out)[i] == sym->decl_node) return true;
    if (iron_borrow_operand_writes_assign_global(x->writes, sym->decl_node, false))
        arrput(*x->out, (const Iron_Node *)sym->decl_node);
    return true;
}

static void list_moved_globals(const Iron_Node *decl, const Iron_Node ***out) {
    (void)effects_of(decl);
    list_late_globals(decl, out);
    ptrdiff_t at = hmgeti(g_effects, decl);
    if (at < 0 || arrlen(g_effects[at].writes) == 0) return;
    MovedWalk x = { g_effects[at].writes, out };
    Iron_Visitor v = { &x, moved_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &v);
}

/* The function is read once more with the copies of the globals `left` (the
 * caller's array, freed here) named as the global for as long as they are
 * one object (#1826). The first reading, in which such a copy is a name of
 * its own, stays: what it reports of two uses of the copy, or of two uses
 * of the global on either side of an assignment, needs no numbers. Views
 * are not read again: one is held to every object of its type already. */
static void copies_read(Structural *first, Iron_Node *root, const Iron_Node **left) {
    if (arrlen(left) == 0) return;
    Structural c;
    memset(&c, 0, sizeof(c));
    c.fn = first->fn;
    c.decl = first->decl;
    c.bound.decl = first->decl;
    c.program = first->program;
    c.summaries = first->summaries;
    c.arena = first->arena;
    c.diags = first->diags;
    c.blocks = first->blocks;
    c.collect = first->collect;
    c.known = first->known;
    c.reported = first->reported;
    c.block_reported = first->block_reported;
    c.readings_told = first->readings_told;
    first->reported = NULL;
    first->block_reported = NULL;
    Stretching stretching = { c.decl, STRETCH_COMPARE, false, left, NULL };
    Stretching *was = g_stretching;
    g_stretching = &stretching;
    struct ViewsLive **given = g_lambda_given;
    g_lambda_given = &c.lambda_views;
    Iron_Visitor v = { &c, walk_visit, walk_leave };
    iron_ast_walk(root, &v);
    g_lambda_given = given;
    g_stretching = was;
    first->reported = c.reported;
    first->block_reported = c.block_reported;
    c.reported = NULL;
    c.block_reported = NULL;
    structural_free(&c);
    arrfree(left);
}

/* The clashes of one function, from those its callees have now (stb_ds,
 * the caller's). The body is walked as the rule walks it, with the same
 * holds, and nothing is reported. `known`, not NULL: the clashes found on
 * the last pass, which come first; those that are settled in a callee are
 * not placed again. */
static Clash *compute_clashes(const Iron_Node *decl, const Clash *known) {
    if (iron_borrow_operand_is_signature(decl)) return signature_clashes(decl);
    if (iron_borrow_decl_is_foreign(decl)) {
        /* A function of a library: as its stub states them. */
        ClashSet stated = { NULL, NULL, NULL };
        StubLine line = { &stated, -1, NULL, NULL, NULL, false };
        (void)stub_clashes_read(decl, &line);
        hmfree(stated.heads);
        arrfree(stated.next);
        return stated.list;
    }
    ptrdiff_t at = clash_scan(decl);
    bool walk = g_clash_scans[at].may_hold;
    const Iron_Node **edges = g_clash_scans[at].edges;
    /* Without a hold of its own it has the clashes its callees hand it. */
    for (int i = 0; i < (int)arrlen(edges); i++)
        if (arrlen(clashes_of(edges[i])) > 0) walk = true;
    if (!walk) return NULL;
    ClashSet set = { NULL, NULL, NULL };
    for (int i = 0; i < (int)arrlen(known); i++) clash_put(&set, &known[i]);
    Structural c;
    memset(&c, 0, sizeof(c));
    c.known = known != NULL;
    c.decl = decl;
    c.bound.decl = decl;
    c.program = (Iron_Program *)g_effect_program;
    c.summaries = g_effect_summaries;
    c.collect = &set;
    c.blocks = iron_borrow_operand_any_blocks();
    const Iron_Node *reading = g_reading;
    g_reading = decl;
    /* (Reached from the reading of a lambda with its arguments: they stand
     * for nothing in another function, nor in this one read from its start.) */
    Subst *subst = g_subst;
    Iron_Span subst_span = g_subst_span;
    const char *subst_label = g_subst_label;
    g_subst = NULL;
    g_subst_label = NULL;
    Iron_Visitor v = { &c, walk_visit, walk_leave };
    PickScope scope = picks_off();
    g_lambda_given = &c.lambda_views;
    Stretching stretching = { decl, STRETCH_LIST, false, NULL, NULL };
    list_moved_globals(decl, &stretching.globals);
    g_stretching = &stretching;
    const Iron_Node **left = NULL;
    const Iron_Node ***was_left = g_copies_left;
    g_copies_left = &left;
    iron_ast_walk((Iron_Node *)decl, &v);
    view_round(&c, (Iron_Node *)decl);
    g_copies_left = was_left;
    g_stretching = NULL;
    arrfree(stretching.globals);
    copies_read(&c, (Iron_Node *)decl, left);
    picks_on(scope);
    g_reading = reading;
    subst_back(subst);
    g_subst_span = subst_span;
    g_subst_label = subst_label;
    structural_free(&c);
    hmfree(set.heads);
    arrfree(set.next);
    return set.list;
}

/* The same clashes, in any order: a function that calls itself with two
 * parameters in each other's place finds its clashes in another order on
 * each pass (`rec(b, a)`), and a comparison in order never came to rest. */
static bool clashes_stable(const Clash *before, const Clash *now) {
    if (arrlen(before) != arrlen(now)) return false;
    bool in_order = true;
    for (int i = 0; in_order && i < (int)arrlen(now); i++)
        in_order = same_clash(&before[i], &now[i]);
    if (in_order) return true;
    /* Neither list holds a clash twice (clash_put). */
    ClashSet known = { NULL, NULL, NULL };
    for (int i = 0; i < (int)arrlen(before); i++) clash_put(&known, &before[i]);
    int count = (int)arrlen(known.list);
    for (int i = 0; i < (int)arrlen(now); i++) clash_put(&known, &now[i]);
    bool same = (int)arrlen(known.list) == count;
    hmfree(known.heads);
    arrfree(known.next);
    arrfree(known.list);
    return same;
}

static void clash_slot_open(const Iron_Node *decl) {
    ClashSlot slot = { decl, NULL, 0, true, false, 0, 0 };
    hmputs(g_clashes, slot);
}

/* Every function `root` reaches through the calls that can hand a clash on
 * whose clashes are not known yet, callees first (stb_ds). */
static const Iron_Node **clash_order(const Iron_Node *root) {
    typedef struct { const Iron_Node *decl; int next; } Frame;
    Frame *stack = NULL;
    const Iron_Node **order = NULL;
    clash_slot_open(root);
    Frame first = { root, 0 };
    arrput(stack, first);
    while (arrlen(stack) > 0) {
        Frame *top = &stack[arrlen(stack) - 1];
        ptrdiff_t scan = clash_scan(top->decl);   /* may move the table */
        const Iron_Node **targets = g_clash_scans[scan].edges;
        if (top->next < (int)arrlen(targets)) {
            const Iron_Node *w = targets[top->next++];
            ptrdiff_t at = hmgeti(g_clashes, w);
            if (at >= 0 && (g_clashes[at].final || g_clashes[at].open)) continue;
            clash_slot_open(w);
            Frame f = { w, 0 };
            arrput(stack, f);
            continue;
        }
        arrput(order, top->decl);
        (void)arrpop(stack);
    }
    arrfree(stack);
    return order;
}


/* The clashes of a function or method declaration (stb_ds, owned by the
 * table), computed as its effects are: callees first, and again until none
 * changes. */
static const Clash *clashes_of_apart(const Iron_Node *decl) {
    if (!effect_decl(decl)) return NULL;
    ptrdiff_t at = hmgeti(g_clashes, decl);
    if (at >= 0 && (g_clashes[at].final || g_clashes[at].open)) {
        if (!g_clashes[at].final && g_clashes[at].generation != g_clash_generation)
            g_clash_cycle = true;
        return g_clashes[at].clashes;
    }
    /* A function reached outside the order of the pass that is running:
     * that pass keeps what it knew. */
    bool outer_cycle = g_clash_cycle;
    const Iron_Node **order = clash_order(decl);
    /* Clashes only grow from one pass to the next, and there are only so
     * many: two roots and two paths of at most PLACE_MAX field names. From
     * the third pass on a function starts from what it found on the last
     * one, and places of a callee in the cycle only what was not there
     * then: two parameters of a type with k parts of its own type have so
     * many pairs of paths that placing them all on each pass was most of a
     * check. The last pass is a whole one: the order of a list, and with it
     * which clash a report names, is that of a pass from the start. */
    bool whole = false;
    for (int pass = 0;; pass++) {
        g_clash_generation++;
        g_clash_cycle = false;
        bool grew = false;
        bool from_known = pass >= 2 && !whole;
        for (int i = 0; i < (int)arrlen(order); i++) {
            ptrdiff_t at_slot = hmgeti(g_clashes, order[i]);
            ClashSlot *of = &g_clashes[at_slot];
            of->settled = pass >= 3 && from_known ? of->had : 0;
            of->had = (int)arrlen(of->clashes);
        }
        for (int i = 0; i < (int)arrlen(order); i++) {
            ptrdiff_t slot = hmgeti(g_clashes, order[i]);
            Clash *found = compute_clashes(order[i], from_known ? g_clashes[slot].clashes : NULL);
            slot = hmgeti(g_clashes, order[i]);   /* (the table may have grown) */
            if (!clashes_stable(g_clashes[slot].clashes, found)) grew = true;
            arrfree(g_clashes[slot].clashes);
            g_clashes[slot].clashes = found;
            g_clashes[slot].generation = g_clash_generation;
        }
        if (pass == 0 && !g_clash_cycle) break;
        if (pass == 0 || grew) continue;
        if (!from_known) break;
        whole = true;
    }
    for (int i = 0; i < (int)arrlen(order); i++) {
        ptrdiff_t slot = hmgeti(g_clashes, order[i]);
        g_clashes[slot].open = false;
        g_clashes[slot].final = true;
    }
    arrfree(order);
    g_clash_cycle = outer_cycle;
    at = hmgeti(g_clashes, decl);
    return at >= 0 ? g_clashes[at].clashes : NULL;
}

/* (Apart from the reading that asks: its numbers are of another function.) */
static const Clash *clashes_of(const Iron_Node *decl) {
    Stretching *was = g_stretching;
    Iron_StretchRun *runs = g_stretch_runs;
    g_stretching = NULL;
    g_stretch_runs = NULL;
    const Clash *clashes = clashes_of_apart(decl);
    arrfree(g_stretch_runs);
    g_stretching = was;
    g_stretch_runs = runs;
    return clashes;
}

/* ── A function whose clash waits for its handle arguments, kept (#2666) ──
 *
 * `func w2(x: shared Book, y: shared Book) { x.both(y) }` holds a view
 * behind `x` while it changes what is behind `y`: a call that names it
 * places that clash on its arguments (`w2(b, b)` is E0377), and so does a
 * call of a function parameter it is given to, through the record of what
 * that parameter is called with (calls_placed). A function value read out
 * of storage names no function and no record: `ws[0](b, b)` cannot be
 * compared with anything. So such a function is not kept: it may be called
 * by its name (or through a local `val` bound to it) and given to a
 * parameter of a function that does not keep it, and nothing else; stored
 * in a list, a map, a field or a global, bound to a `var`, returned, given
 * to a function value or to a method of the runtime, or given to a
 * parameter that is kept, it is E0377 (the decision on #2666, option A).
 *
 * The clashes that count are those a call places on its arguments with a
 * `shared` handle parameter among them: what is changed is behind a handle
 * parameter, or a view is held behind one while a global or another handle
 * parameter is changed. A view parameter beside a handle needs nothing
 * here: a view given to a function value read out of storage is already
 * taken to be read after whatever that value changes (#2376). */

static bool param_is_handle(Iron_Node **params, int count, int root) {
    if (root < 0 || root >= count || !params[root] || params[root]->kind != IRON_NODE_PARAM)
        return false;
    return rc_object(((const Iron_Param *)params[root])->resolved_type) != NULL;
}

/* The clash holds a view while the function runs a function it was given
 * with arguments it says (Clash.run_with), or reads a view of a place of
 * its own after such a call (Clash.held): what the function behind the
 * parameter changes under those arguments is compared with the view where a
 * call names both (run_changes). Called out of storage no call names the
 * function, so nothing is compared: it is not kept either (#2910). */
static bool runs_with_clash(const Clash *k) {
    if (k->held) return true;
    if (!k->runs || k->runs == RUNS_UNKNOWN || k->runs == RUNS_STAGE || k->given || k->calls ||
        k->changed || k->kind != HOLD_VIEW || !k->run_with)
        return false;
    /* A view the function was given itself (`func each(v: View[String], f)`):
     * where it is given to a function value read out of storage it is taken
     * to be read after whatever that value may change (#2376). */
    if (view_of_param(k->view_of)) return false;
    /* (A String or a number is given by value: no object is reached from
     * it, and the function changes what one without a parameter does.) */
    for (int i = 0; i < k->run_with->count; i++) {
        const CallArg *a = &k->run_with->args[i];
        if (a->kind == CARG_NONE) continue;
        if (a->kind == CARG_PLACE && !a->view && a->type &&
            (a->type->kind == IRON_TYPE_STRING || iron_type_is_numeric(a->type)))
            continue;
        return true;
    }
    return false;
}

static const Clash *handle_clash(const Iron_Node *fn) {
    if (!fn || fn->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)fn)->body) return NULL;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(fn, &params, &count, &recv, &body);
    const Clash *theirs = clashes_of(fn);
    for (int i = 0; i < (int)arrlen(theirs); i++) {
        const Clash *k = &theirs[i];
        if (runs_with_clash(k)) return k;
        if (k->given || k->calls || k->runs || k->changed || k->held) continue;
        bool hold_handle = k->hold.root >= recv && param_is_handle(params, count, k->hold.root);
        bool change_handle = k->change.root >= recv && param_is_handle(params, count, k->change.root);
        if (change_handle) return k;
        if (hold_handle && (k->change.root == ROOT_GLOBAL || k->change.root == ROOT_BEHIND))
            return k;
    }
    return NULL;
}

typedef struct {
    const Iron_Node *found;
} KeptScan;

static bool kept_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    KeptScan *s = (KeptScan *)v->ctx;
    if (s->found) return false;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *fn = iron_borrow_function_value(n);
        if (fn && handle_clash(fn)) s->found = fn;
    }
    return true;
}

/* The function with such a clash that the initializer of the global `d`
 * names, or NULL. Asked once per global (g_global_keeps). */
static const Iron_Node *global_keeps(const Iron_Node *d) {
    const Iron_Node *init = NULL;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global)
        init = ((const Iron_ValDecl *)d)->init;
    else if (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)
        init = ((const Iron_VarDecl *)d)->init;
    if (!init) return NULL;
    ptrdiff_t at = hmgeti(g_global_keeps, d);
    if (at >= 0) return g_global_keeps[at].value;
    KeptScan s = { NULL };
    Iron_Visitor v = { &s, kept_scan_visit, NULL };
    iron_ast_walk((Iron_Node *)init, &v);
    hmput(g_global_keeps, d, s.found);
    return s.found;
}

/* Does `call` give its argument `arg` to a parameter of a function with a
 * body that does not keep it (store it, return it)? */
/* ── What a function does with a function it is given ───────────────────
 *
 * The summary says whether a parameter is stored where it outlives the
 * call, returned or passed into another parameter. A function can also
 * keep it for the length of the call, in a local `var`, a list, a tuple,
 * an object or an enum value it makes, a map, the result of a generic
 * function, and call it from there: that call names no parameter, so it
 * has no record, and nothing compares the arguments it is run with. Such a
 * function keeps what it is given as far as the kept rule goes. Plain
 * uses: the parameter is called, given to a function with a body that
 * does not keep it either, or bound to a local `val` that is used the
 * same way. */
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node           **names;   /* the parameter and the `val`s bound to it (stb_ds) */
    const Iron_Node           **stack;   /* the nodes around the one visited (stb_ds) */
    bool                        plain;
} PlainUse;

static bool given_not_kept(const Iron_BorrowSummaries *table, const Iron_Node *call,
                           const Iron_Node *arg);

static _Thread_local int g_plain_depth;
#define PLAIN_DEPTH_MAX 8

static bool plain_use_visit(Iron_Visitor *v, Iron_Node *n) {
    PlainUse *u = (PlainUse *)v->ctx;
    if (u->plain && n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym) {
        const Iron_Node *d = ((const Iron_Ident *)n)->resolved_sym->decl_node;
        bool mine = false;
        for (int i = 0; !mine && i < (int)arrlen(u->names); i++) mine = u->names[i] == d;
        if (mine) {
            const Iron_Node *parent = arrlen(u->stack) > 0 ? u->stack[arrlen(u->stack) - 1] : NULL;
            if (parent && parent->kind == IRON_NODE_CALL &&
                ((const Iron_CallExpr *)parent)->callee == n) {
                /* Called. */
            } else if (parent && parent->kind == IRON_NODE_VAL_DECL &&
                       !((const Iron_ValDecl *)parent)->is_global &&
                       ((const Iron_ValDecl *)parent)->binding_count == 0 &&
                       ((const Iron_ValDecl *)parent)->init == n) {
                arrput(u->names, parent);
            } else if (parent && is_call_node(parent) && g_plain_depth < PLAIN_DEPTH_MAX) {
                g_plain_depth++;
                if (!given_not_kept(u->table, parent, n)) u->plain = false;
                g_plain_depth--;
            } else {
                u->plain = false;
            }
        }
    }
    arrput(u->stack, (const Iron_Node *)n);
    return true;
}

static void plain_use_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    PlainUse *u = (PlainUse *)v->ctx;
    if (arrlen(u->stack) > 0) (void)arrpop(u->stack);
}

static _Thread_local const Iron_Node *g_plain_asked[PLAIN_DEPTH_MAX + 1];

static bool param_plainly_used(const Iron_BorrowSummaries *table, const Iron_Node *param,
                               const Iron_Node *body) {
    if (!param || !body) return false;
    /* (A function that hands the parameter to itself: asked already, and
     * the answer is that of its other uses.) */
    for (int i = 0; i < g_plain_depth; i++)
        if (g_plain_asked[i] == param) return true;
    g_plain_asked[g_plain_depth] = param;
    PlainUse u = { table, NULL, NULL, true };
    arrput(u.names, param);
    Iron_Visitor v = { &u, plain_use_visit, plain_use_leave };
    iron_ast_walk((Iron_Node *)body, &v);
    arrfree(u.names);
    arrfree(u.stack);
    return u.plain;
}

static bool given_not_kept(const Iron_BorrowSummaries *table, const Iron_Node *call,
                           const Iron_Node *arg) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    int at = -1;
    for (int i = 0; i < arg_count; i++)
        if (args[i] == arg) at = i;
    if (at < 0) return false;
    const Iron_Node *callee = target_of(table, call);
    if (!callee || (callee->kind != IRON_NODE_FUNC_DECL && callee->kind != IRON_NODE_METHOD_DECL))
        return false;
    Iron_Node **params, *body;
    int count, recv;
    decl_params(callee, &params, &count, &recv, &body);
    if (!body || count - recv != arg_count) return false;
    /* A list stage of the runtime (`forEach`, `map`, `filter`, `reduce`) is
     * declared in list.iron with an empty body: it calls the function with
     * the elements, which nobody names. */
    if (call->kind == IRON_NODE_METHOD_CALL && callee->kind == IRON_NODE_METHOD_DECL &&
        (body->kind != IRON_NODE_BLOCK || ((const Iron_Block *)body)->stmt_count == 0)) {
        const Iron_Node *object = ((const Iron_MethodCallExpr *)call)->object;
        const Iron_Type *rt = object ? reached(expr_type(object)) : NULL;
        if (rt && rt->kind == IRON_TYPE_ARRAY) return false;
    }
    const Iron_BorrowSummary *summary = iron_borrow_summary_of(table, callee);
    if (!summary) return false;
    int slot = iron_borrow_summary_slot(summary, callee, recv + at);
    if (slot < 0) return false;
    const Iron_BorrowParamSummary *ps = iron_borrow_summary_param(summary, slot);
    if (ps->escapes || ps->to_result || ps->to_param != 0) return false;
    return param_plainly_used(table, params[recv + at], body);
}

/* ── The lambdas whose every run is seen (#2677) ──────────────────────────
 *
 * A lambda of the function whose runs are all read with the places it is
 * run with: written where it is called, or given or bound to a local `val`
 * and used only where it is called by that name with places for its
 * handles (run_bound), given to a parameter of a function with a body that
 * does not keep it (its records say what it calls it with, run_pending),
 * or bound to another local `val`. A parameter of such a lambda is what
 * those readings say it is, and nothing else (handle_now). Any other
 * lambda (stored, returned, given to a function value, to a method of the
 * runtime or to a parameter that keeps it) may run with handles no reading
 * sees: its parameter may be any handle of its type (#2646). */
typedef struct {
    const Iron_Node **stack;     /* the nodes around the one visited */
    NodeSet          *lambdas;   /* every lambda met */
    NodeSet          *unseen;    /* of those: one may run where no reading sees */
    NodeSet          *given;     /* of those: one is given to a function or a lambda */
} SeenScan;

/* Are the handle arguments of `call` places of the function? */
static bool handle_args_placed(const Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_args(call, &receiver, &args, &arg_count);
    for (int i = 0; i < arg_count; i++) {
        Place p;
        /* (A handle read out of a field or an element is no place with a
         * name: nothing stands for the parameter it is given for.) */
        if (args[i] && is_handle(expr_type(args[i])) && (!place_of(args[i], &p) || p.depth > 0))
            return false;
    }
    return true;
}

typedef struct {
    const Iron_Node  *param;
    const Iron_Node **stack;   /* the nodes around the one visited */
    bool              only;
} OnlyCalled;

static bool only_called_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyCalled *o = (OnlyCalled *)v->ctx;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym &&
        ((const Iron_Ident *)n)->resolved_sym->decl_node == o->param) {
        const Iron_Node *parent = arrlen(o->stack) > 0 ? o->stack[arrlen(o->stack) - 1] : NULL;
        if (!parent || parent->kind != IRON_NODE_CALL ||
            ((const Iron_CallExpr *)parent)->callee != n || !handle_args_placed(parent))
            o->only = false;
        /* (A lambda inside may run after this one returned.) */
        for (int i = 0; i < (int)arrlen(o->stack); i++)
            if (o->stack[i]->kind == IRON_NODE_LAMBDA) o->only = false;
    }
    arrput(o->stack, (const Iron_Node *)n);
    return true;
}

static void only_called_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    OnlyCalled *o = (OnlyCalled *)v->ctx;
    if (arrlen(o->stack) > 0) (void)arrpop(o->stack);
}

/* Does `call` give its argument `arg` to a lambda bound to a local `val`,
 * called here by that name with places for its handles, whose body does
 * nothing with the parameter but call it, with places for the handles, in
 * its own statements? The reading of that lambda with the arguments of
 * this call reads each of those calls with what is given (#2677), so the
 * runs of what is given are all seen. */
static bool given_to_calling_lambda(const Iron_Node *call, const Iron_Node *arg) {
    if (!call || call->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT || ce->callee == arg) return false;
    const Iron_Node *l = iron_borrow_function_value(ce->callee);
    if (!l || l->kind != IRON_NODE_LAMBDA) return false;
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)l;
    int at = -1;
    for (int i = 0; i < ce->arg_count; i++)
        if (ce->args[i] == arg) at = i;
    if (at < 0 || ce->arg_count != le->param_count || !le->params[at] || !le->body ||
        !handle_args_placed(call))
        return false;
    OnlyCalled o = { le->params[at], NULL, true };
    Iron_Visitor v = { &o, only_called_visit, only_called_leave };
    iron_ast_walk(le->body, &v);
    arrfree(o.stack);
    return o.only;
}

/* Is the lambda or the name `n` used, under `parent`, where its runs are
 * read? */
static bool run_seen_at(const Iron_Node *n, const Iron_Node *parent) {
    if (!parent) return false;
    if (parent->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)parent)->callee == n)
        return handle_args_placed(parent);
    if (parent->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)parent;
        return !vd->is_global && vd->binding_count == 0 && vd->init == n;
    }
    if (parent->kind == IRON_NODE_CALL || parent->kind == IRON_NODE_METHOD_CALL)
        return given_not_kept(g_effect_summaries, parent, n) ||
               given_to_calling_lambda(parent, n);
    return false;
}

static bool seen_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    SeenScan *s = (SeenScan *)v->ctx;
    const Iron_Node *parent = arrlen(s->stack) > 0 ? s->stack[arrlen(s->stack) - 1] : NULL;
    bool as_arg = parent && is_call_node(parent) &&
                  !(parent->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)parent)->callee == n);
    if (n->kind == IRON_NODE_LAMBDA) {
        hmput(s->lambdas, (const Iron_Node *)n, 1);
        if (!run_seen_at(n, parent)) hmput(s->unseen, (const Iron_Node *)n, 1);
        if (as_arg) hmput(s->given, (const Iron_Node *)n, 1);
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *l = iron_borrow_function_value(n);
        if (l && l->kind == IRON_NODE_LAMBDA && !run_seen_at(n, parent))
            hmput(s->unseen, l, 1);
        if (l && l->kind == IRON_NODE_LAMBDA && as_arg) hmput(s->given, l, 1);
    }
    arrput(s->stack, (const Iron_Node *)n);
    return true;
}

static void seen_scan_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    SeenScan *s = (SeenScan *)v->ctx;
    if (arrlen(s->stack) > 0) (void)arrpop(s->stack);
}

static bool lambda_param_seen(const Iron_Node *decl, const Iron_Node *param) {
    if (!decl || !param) return false;
    ptrdiff_t at = hmgeti(g_seen_params, decl);
    if (at < 0) {
        /* (What the function names, not what a reading puts in the place of
         * a parameter.) */
        Subst *subst = g_subst;
        g_subst = NULL;
        SeenScan scan = { NULL, NULL, NULL, NULL };
        Iron_Visitor v = { &scan, seen_scan_visit, seen_scan_leave };
        iron_ast_walk((Iron_Node *)decl, &v);
        subst_back(subst);
        NodeSet *params = NULL;
        for (int i = 0; i < (int)hmlen(scan.lambdas); i++) {
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)scan.lambdas[i].key;
            if (hmgeti(scan.unseen, (const Iron_Node *)le) >= 0) continue;
            /* (2: the lambda is given somewhere, lambda_param_given.) */
            char how = hmgeti(scan.given, (const Iron_Node *)le) >= 0 ? 2 : 1;
            for (int k = 0; k < le->param_count; k++)
                if (le->params[k]) hmput(params, (const Iron_Node *)le->params[k], how);
        }
        arrfree(scan.stack);
        hmfree(scan.lambdas);
        hmfree(scan.unseen);
        hmfree(scan.given);
        SeenSlot slot = { decl, params };
        hmputs(g_seen_params, slot);
        at = hmgeti(g_seen_params, decl);
    }
    NodeSet *set = g_seen_params[at].value;
    return set && hmgeti(set, param) >= 0;
}

/* Is `param` the parameter of a seen lambda that is given to a function or
 * to a lambda (and not only called by the name of its `val`)? */
static bool lambda_param_given(const Iron_Node *decl, const Iron_Node *param) {
    if (!lambda_param_seen(decl, param)) return false;
    ptrdiff_t slot = hmgeti(g_seen_params, decl);
    if (slot < 0) return false;
    NodeSet *set = g_seen_params[slot].value;
    ptrdiff_t at = hmgeti(set, param);
    return at >= 0 && set[at].value == 2;
}

typedef struct {
    Structural       *c;
    const Iron_Node **stack;   /* the nodes around the one visited (stb_ds) */
} KeptWalk;

static void report_kept(Structural *c, const Iron_Node *at, const Iron_Node *fn,
                        const Iron_Node *global) {
    if (hmgeti(c->reported, at) >= 0) return;
    hmput(c->reported, at, 1);
    const Clash *k = handle_clash(fn);
    char name[200], msg[900];
    callee_text(fn, name, sizeof(name));
    const char *why = "holds a list or a view behind one of its parameters while it changes what is "
                      "behind a `shared` handle it is given, or behind a global, and where a "
                      "function value read out of storage is called nothing says whether the two "
                      "are one object";
    if (k && runs_with_clash(k))
        why = "holds a view while it calls a function it is given, and where a function value "
              "read out of storage is called nothing says what that function changes under the "
              "arguments it is called with";
    if (global) {
        const char *g = ((const Iron_Ident *)at)->name;
        snprintf(msg, sizeof(msg), "cannot read the global `%s` here: it keeps `%s`, which %s",
                 g ? g : "?", name, why);
    } else {
        snprintf(msg, sizeof(msg), "cannot use `%s` as a value that is kept: it %s", name, why);
    }
    char hint[400];
    snprintf(hint, sizeof(hint),
             "call `%s` by its name, or give it to a function parameter that does not keep it: "
             "there the arguments it is called with are known",
             name);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span,
                                  msg, global ? "read here" : "kept here",
                                  k ? k->span : (Iron_Span){0},
                                  k ? "the view is held here" : "", hint);
}

static bool kept_visit(Iron_Visitor *v, Iron_Node *n) {
    KeptWalk *w = (KeptWalk *)v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *parent = arrlen(w->stack) > 0 ? w->stack[arrlen(w->stack) - 1] : NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        const Iron_Node *fn = iron_borrow_function_value(n);
        if (fn && fn->kind == IRON_NODE_FUNC_DECL && handle_clash(fn)) {
            bool allowed = false;
            if (parent && parent->kind == IRON_NODE_CALL &&
                ((const Iron_CallExpr *)parent)->callee == n)
                allowed = true;   /* called */
            else if (parent && (parent->kind == IRON_NODE_CALL ||
                                parent->kind == IRON_NODE_METHOD_CALL) &&
                     (given_not_kept(w->c->summaries, parent, n) ||
                      given_to_calling_lambda(parent, n)))
                allowed = true;   /* given to a parameter that does not keep it */
            else if (parent && parent->kind == IRON_NODE_VAL_DECL &&
                     !((const Iron_ValDecl *)parent)->is_global &&
                     ((const Iron_ValDecl *)parent)->binding_count == 0 &&
                     ((const Iron_ValDecl *)parent)->init == n)
                allowed = true;   /* a second name, whose uses are read the same way */
            if (!allowed) report_kept(w->c, n, fn, NULL);
        } else if (d && d != n) {
            const Iron_Node *held = global_keeps(d);
            if (held) report_kept(w->c, n, held, d);
        }
    }
    arrput(w->stack, n);
    return true;
}

static void kept_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    KeptWalk *w = (KeptWalk *)v->ctx;
    if (arrlen(w->stack) > 0) (void)arrpop(w->stack);
}

static void kept_functions(Structural *c, Iron_Node *root) {
    KeptWalk w = { c, NULL };
    Iron_Visitor v = { &w, kept_visit, kept_leave };
    iron_ast_walk(root, &v);
    arrfree(w.stack);
}

void iron_borrow_rule_structural(Iron_BorrowFunc *fn, Iron_Program *program,
                                 const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                                 Iron_DiagList *diags) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL &&
        root->kind != IRON_NODE_VAL_DECL && root->kind != IRON_NODE_VAR_DECL) return;

    Structural c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.decl = fn->decl;
    c.bound.decl = fn->decl;
    c.program = program;
    c.summaries = summaries;
    if (summaries != g_effect_summaries) {
        iron_borrow_structural_begin(summaries);
        iron_borrow_structural_set_program(program);
    }
    c.arena = arena;
    c.diags = diags;
    c.blocks = iron_borrow_operand_any_blocks();
    const Iron_Node *reading = g_reading;
    g_reading = fn->decl;
    Iron_Visitor v = { &c, walk_visit, walk_leave };
    PickScope scope = picks_off();
    g_lambda_given = &c.lambda_views;
    const Iron_Node **left = NULL;
    g_copies_left = &left;
    iron_ast_walk(root, &v);
    view_round(&c, root);
    g_copies_left = NULL;
    copies_read(&c, root, left);
    /* A function that is only called by its name is never kept, and a
     * `val` that stands for a function is bound to its name somewhere in
     * this body: without such a name and without a global there is nothing
     * to report, and the walk is not made (test_diagnostic_budget). */
    if (c.names_kept) kept_functions(&c, root);
    picks_on(scope);
    g_reading = reading;
    /* For the rule of the operands, which runs next. */
    kept_lambda_views_forget();
    if (hmlen(c.lambda_views)) {
        g_kept_lambda_views = c.lambda_views;
        g_kept_lambda_decl = fn->decl;
        c.lambda_views = NULL;
    }
    structural_free(&c);
}
