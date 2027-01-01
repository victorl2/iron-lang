/* borrow_turn_numbers.c: loops that only calculate with numbers, run at once
 * (#3901).
 *
 * `main` may calculate for a long time before it comes to a parallel `for`,
 * and what it sets then can be up to the result. borrow_turn_run.c looks at a
 * few thousand nodes of it. A loop that does nothing else than to calculate
 * with numbers is read once into a short list of operations (Op) and run from
 * that.
 *
 * Read are `for` over a range or a list, `while`, `if`, `break`, `continue`,
 * numbers in variables, those of globals too, in fields and in lists (#3937),
 * also those of an object that a number picks out of a list (#3996), their
 * assignment, the methods of a list of numbers, and calls of functions and
 * methods that are made of the same and return a number, a handle or nothing.
 * What is no whole number or `Bool` (a `Float`, a string) is not known, and
 * what is calculated from it is neither. What such a value is made of is run
 * all the same, for what it writes: `"{bump()}"`. A loop may also make objects,
 * lists and tuples, change maps and sets of numbers, and read a list through a
 * view (#4012), name values whose drop and copy blocks do the same, match enums
 * without a payload and call a function that a field or a parameter has (#4030).
 * When a condition asks something that is not known, or
 * the loop is longer than what may be looked at, nothing that it writes is
 * known after it (IRON_NUMBERS_LOST), as long as it surely ends. Anything
 * else, a write of a handle above all, and the loop is not read.
 *
 * So what leads to an object stays as it is while the loop runs. The objects
 * that it comes to are nodes here (Node), which the caller is asked for once
 * (Iron_NumberSource), and which handle leads where is seen when it runs. What
 * the loop may write is said when it is read, as a way there from a name
 * (Path), with `[]` for any element: that is what is not known when the loop
 * is not run to its end. */
#include "analyzer/borrow_turn_numbers.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/intrinsics.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NESTED_MAX = 64, CALLS_MAX = 32, FUNCTIONS_MAX = 64, LEVELS_MAX = 40, OPS_MAX = 20000 };

/* ── Numbers ─────────────────────────────────────────────────────────────── */

/* Is `n` a number of the type? One that is not is left unknown. */
bool iron_turn_fits(const Iron_Type *t, long long n) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT64:   return true;
        case IRON_TYPE_INT8:   return n >= INT8_MIN && n <= INT8_MAX;
        case IRON_TYPE_INT16:  return n >= INT16_MIN && n <= INT16_MAX;
        case IRON_TYPE_INT32:  return n >= INT32_MIN && n <= INT32_MAX;
        case IRON_TYPE_UINT8:  return n >= 0 && n <= UINT8_MAX;
        case IRON_TYPE_UINT16: return n >= 0 && n <= UINT16_MAX;
        case IRON_TYPE_UINT32: return n >= 0 && n <= UINT32_MAX;
        case IRON_TYPE_UINT: case IRON_TYPE_UINT64: return n >= 0;
        default: return false;
    }
}

/* The name of a string by its bytes. Another one has another name. */
uint64_t iron_turn_text_key(const char *s, size_t n) {
    uint64_t h = 0xcbf29ce484222325u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 0x100000001b3u;
    h ^= n + 0x9e3779b97f4a7c15u + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdu;
    return (h ^ (h >> 32)) | 1;
}

/* A number as it is written, in the base ten. */
bool iron_turn_literal(const char *s, long long *n) {
    char *end = NULL;
    if (!s || !*s || (s[0] == '0' && s[1])) return false;
    errno = 0;
    *n = strtoll(s, &end, 10);
    return end && !*end && errno == 0;
}

/* How many bits a whole number of the type has; 0 for one that is none. */
static int bits_of(const Iron_Type *t) {
    switch (t ? (int)t->kind : -1) {
        case IRON_TYPE_INT8: case IRON_TYPE_UINT8:   return 8;
        case IRON_TYPE_INT16: case IRON_TYPE_UINT16: return 16;
        case IRON_TYPE_INT32: case IRON_TYPE_UINT32: return 32;
        case IRON_TYPE_INT: case IRON_TYPE_INT64: case IRON_TYPE_UINT: case IRON_TYPE_UINT64: return 64;
        default: return 0;
    }
}

/* The number of the type with these last bits; false when it is none that
 * lies in a `long long`. */
static bool wrapped(const Iron_Type *t, unsigned long long v, long long *n) {
    const int bits = bits_of(t);
    const bool sign = iron_turn_fits(t, -1);
    if (!bits) return false;
    if (bits < 64) {
        v &= (1ull << bits) - 1;
        if (sign && (v >> (bits - 1))) v |= ~0ull << bits;
    }
    *n = (long long)v;
    return iron_turn_fits(t, *n);
}

/* `x op y` in the type; false for what is not calculated here. What does not
 * fit wraps at the width of the type, and a shift by the width or more gives 0,
 * or the sign (manual 3.2). */
bool iron_turn_calculated(int op, long long x, long long y, const Iron_Type *type, long long *n) {
    const unsigned long long a = (unsigned long long)x, b = (unsigned long long)y;
    switch (op) {
        case IRON_TOK_PLUS:  return wrapped(type, a + b, n);
        case IRON_TOK_MINUS: return wrapped(type, a - b, n);
        case IRON_TOK_STAR:  return wrapped(type, a * b, n);
        case IRON_TOK_AMP:   return wrapped(type, a & b, n);
        case IRON_TOK_PIPE:  return wrapped(type, a | b, n);
        case IRON_TOK_CARET: return wrapped(type, a ^ b, n);
        case IRON_TOK_SLASH: case IRON_TOK_PERCENT:
            if (y == 0) return false;
            if (y == -1) return wrapped(type, op == IRON_TOK_SLASH ? 0 - a : 0, n);
            return wrapped(type, (unsigned long long)(op == IRON_TOK_SLASH ? x / y : x % y), n);
        case IRON_TOK_SHR:
            if (y < 0) return false;
            return wrapped(type, y >= bits_of(type) ? (x < 0 ? ~0ull : 0) : x < 0 ? ~(~a >> b) : a >> b, n);
        case IRON_TOK_SHL:
            if (y < 0) return false;
            return wrapped(type, y >= bits_of(type) ? 0 : a << b, n);
        default: return false;
    }
}

bool iron_turn_changed_sign(long long x, const Iron_Type *type, long long *n) { return wrapped(type, 0 - (unsigned long long)x, n); }
bool iron_turn_complement(long long x, const Iron_Type *type, long long *n) { return wrapped(type, ~(unsigned long long)x, n); }

/* `Int8(x)`: a number with a point is none of these. */
bool iron_turn_converted(long long x, const Iron_Type *type, long long *n) { return wrapped(type, (unsigned long long)x, n); }

int iron_turn_plain_operator(int op) {
    switch (op) {
        case IRON_TOK_PLUS_ASSIGN:  return IRON_TOK_PLUS;
        case IRON_TOK_MINUS_ASSIGN: return IRON_TOK_MINUS;
        case IRON_TOK_STAR_ASSIGN:  return IRON_TOK_STAR;
        case IRON_TOK_SLASH_ASSIGN: return IRON_TOK_SLASH;
        case IRON_TOK_AMP_ASSIGN:   return IRON_TOK_AMP;
        case IRON_TOK_PIPE_ASSIGN:  return IRON_TOK_PIPE;
        case IRON_TOK_CARET_ASSIGN: return IRON_TOK_CARET;
        case IRON_TOK_SHL_ASSIGN:   return IRON_TOK_SHL;
        case IRON_TOK_SHR_ASSIGN:   return IRON_TOK_SHR;
        default: return IRON_TOK_EOF;
    }
}

/* ── Operations ──────────────────────────────────────────────────────────── */

typedef enum {
    OP_CONST,      /* n */
    OP_UNKNOWN,    /* b: the first of what is calculated for it, and may do something (Op.next) */
    OP_LOCAL,      /* a: the slot in the frame of the function */
    OP_TAKEN,      /* a: a slot, which has nothing then */
    OP_ROOT,       /* a: of Iron_TurnNumbers.roots; the cell */
    OP_FIELD,      /* a: the object, n: of Iron_TurnNumbers.names; the cell */
    OP_AT,         /* a: the list, b: the index; the cell */
    OP_LOAD,       /* a: a cell; what is in it */
    OP_LEND,       /* a: an object, a list or a cell, b: a copy is lent, or it is kept as it is (LENT_COPY), or it is `copy()` (OWN_COPY) */
    OP_BINARY,     /* a, b, n: the operator */
    OP_WRAPS,      /* `(a + b) % n`, one of many that come in any order */
    OP_MINUS, OP_NOT, OP_TILDE, OP_CAST,   /* a */
    OP_AND, OP_OR,           /* a, b */
    OP_LEAST, OP_MOST,       /* a, b */
    OP_MAKE,       /* a new object, map or set; b: what its fields get, in their order (Op.next) */
    OP_LISTED,     /* a new list or tuple; b: what is in it */
    OP_VIEW,       /* a: a list or a view, b, c: from, to (or all of it) */
    OP_SLICE,      /* a: a list of numbers, b, c: from, to; a new list */
    OP_TABLE,      /* a: a map or a set, b, c: what the method is given, n: which one (TableMethod) */
    OP_LIST,       /* a: a list of numbers, b, c: what the method is given, n: which one (ListMethod) */
    OP_PUSH,       /* a: a list of objects or of lists, b: what it gets */
    OP_STAGE,      /* `map`, `filter`, `reduce`, `forEach`. a: the slot of what the function is given, b: the list, c: `reduce`: what it begins with, n: the Stage */
    OP_INLINE,     /* a function that is written in the loop. a: the slot of its first parameter, b: the first argument (Op.next), n: the body */
    OP_CALL,       /* a: the function, b: the first argument (Op.next), n: it is an `init`, and gives that one */
    OP_CALL_VALUE, /* a: which function it is, b: the first argument (Op.next), c: how many. It may write nothing: it is read when it is known */
    OP_SET,        /* a: the slot, b */
    OP_STORE,      /* a: the cell, b */
    OP_ADD,        /* `a op= b`, where b may write something, or (c: 1) what leads to the place, which is asked once; n: the operator */
    OP_LINK,       /* the same for an object, a list or a handle, which an `init` puts into a field */
    OP_REPLACE,    /* a: an object or a list of nothing but numbers, b: the one whose numbers it gets */
    OP_DO,         /* a: its value is not used */
    OP_IF,         /* a, b, c: the first statement of each way */
    OP_SCOPE,      /* a: the first statement of a block, b: the first OP_ENDS of what ends with it */
    OP_ENDS,       /* a: the slot of the name, b: runs the `drop` block */
    OP_WHILE,      /* a, b */
    OP_FOR,        /* a: the slot of the variable, b: from, c: to, n: the body */
    OP_EACH,       /* a: the slot of the variable, b: the list, c: each round has a copy (1), n: the body */
    OP_ENTRIES,    /* a: the slot of the key, b: the map or the set, c: that of the value; n: the body, for which the order is all the same */
    OP_BREAK, OP_CONTINUE,
    OP_RETURN      /* a */
} OpKind;

/* An operation that is not there is -1. */
typedef struct { OpKind kind; int a, b, c, next; long long n; const Iron_Type *type; } Op;

enum { LENT_COPY = 1, OWN_COPY };

/* `body`: what is run for an element. */
typedef struct { enum { STAGE_EACH, STAGE_MAP, STAGE_FILTER, STAGE_REDUCE } is; int body; } Stage;

/* The way to a place from a name outside the loop: fields, and "[]" for an
 * element, whichever it is.
 *
 * Without `sym` it is in something that the loop makes, by the function
 * `level` calls deep. No step is kept then: nothing is left of it when the
 * loop is done. But a handle that lies in there may lead to what was there
 * before (`anywhere`). */
enum { PATH_MAX_STEPS = 8 };
typedef struct {
    const Iron_Symbol *sym;
    const Iron_Type   *of;
    int                steps;
    const char        *step[PATH_MAX_STEPS];
    const Iron_Type   *type[PATH_MAX_STEPS];
    int                level;
    bool               anywhere, picked, last_picked;   /* `picked`: an element was a step, `last_picked`: the last one */
} Path;
static const char ELEMENT[] = "[]";
enum { NO_LEVEL = -1 };   /* what the function that is read returns, which is not seen yet */

/* The parts of a tuple. */
static const char *const PARTS[] = { "[0]", "[1]", "[2]", "[3]", "[4]", "[5]", "[6]", "[7]" };
enum { TUPLE_MAX = sizeof(PARTS) / sizeof(*PARTS) };

/* `leads`: it is an object, a list, or a number that is lent to a `var`
 * parameter, and `at` the way there. Its slot has which one it is. */
typedef struct { const Iron_Node *decl; const char *name; bool leads, own, ends; Path at; } Local;   /* `own`: it was made for this name; `ends`: and its `drop` block runs with the name */
/* `given`: what its parameters lead to. `writes`: something from outside.
 * `outer`: other things than what it is given of those that the loop made.
 * `gives`: what the handle that it returns leads to, or what it made.
 * `taken_as_own`: it calls itself, for something that it is to make.
 * `taken`: or for the handle that another `return` gives (`took`). `same`: it
 * returns what the call of itself does. */
typedef struct { const Iron_Node *decl; int body, slots, params; bool read, writes, writes_list, outer, outer_list, gives_way, taken_as_own, taken, same; Path took; Local *given; Path gives; } Function;

/* A number, a node (`n`) or a cell: the part `n` of the node `of`. */
typedef enum { IS_UNKNOWN, IS_NUMBER, IS_NODE, IS_CELL } Is;
typedef struct { long long n; int of; Is is; } Number;

/* An object (or a tuple), a list, a map or a set, or a view of a list. One of
 * the caller's is asked for its parts when they are named. A node with a
 * negative number is made here, for a call, a round or a name: a copy, or what
 * the loop makes. It is gone when the round or the call is done, unless that
 * returns it. */
typedef struct { long long key; Number value; } Entry;
typedef struct { long long key; bool value; } Changed;
typedef struct { const char *name; int at; Number v; const Iron_Type *type; bool written, fixed; } Field;   /* `fixed`: it can be read, and not written */
typedef struct {
    int               obj;        /* of the caller */
    const Iron_Type  *type;       /* of a list */
    bool              list, copy, table, view;
    bool              known;      /* a list or a table: what is in it, or how much */
    bool              written;    /* a list of numbers, a table */
    bool              replaced;   /* and it is another one now */
    int               moved;      /* it lies in this one now, which lasts (settled) */
    int               kept;       /* a call may read it as it was: a write stops the program */
    int               looped;     /* a loop goes over it */
    int               pinned;     /* an element is lent: nor may it be made longer or shorter */
    Field            *fields;     /* stb_ds */
    Iron_ListNumber  *in;         /* stb_ds, a list of numbers */
    Number           *items;      /* stb_ds, any other list; IS_CELL: not asked for */
    int              *holds;      /* stb_ds, a copy: the nodes that are kept for as long as it is there */
    Entry            *entries;    /* stb_ds, a table; an item of a set has no value */
    Changed          *changed;    /* stb_ds, one of a fixed length that a loop goes over: the elements that were written since */
    int               of;         /* a view: of this list, */
    long long         first, count;   /* so many elements from there on */
} Node;
enum { VARIABLES };   /* the first node: variables that lie in no object */

typedef struct { const Iron_Symbol *sym; const Iron_Type *type; bool found; Number cell; } Root;

struct Iron_TurnNumbers {
    const Iron_BorrowSummaries *table;
    Op              *ops;         /* stb_ds, and the rest */
    Function        *functions;   /* the first one is the loop itself */
    Root            *roots;       /* the names from outside */
    Path            *written;     /* what it may write */
    const char     **names;       /* of fields */
    Stage           *stages;
    int              loop;        /* OP_FOR, OP_EACH or OP_WHILE */
    bool             from_start;  /* a loop over a list that can only be run from its first round on */
    bool             writes_lists;   /* one that writes lists, maybe that one */
    bool             untold;      /* it may write what no path leads to (Path.anywhere) */
    bool             failed;      /* an expression in it is none that is read */
    bool             endless;     /* it has a `while`, or a function that calls itself */
    /* While it is read. */
    Local           *locals;      /* of the function that is read */
    int              function;
    int              writes, list_writes;   /* how many there were of what the function did not make */
    int              outer, outer_lists;    /* those of what the loop did not make */
    int              level;                 /* calls around it */
    int              made_writes[LEVELS_MAX], made_lists[LEVELS_MAX];   /* those of what a function that deep made */
    int              any_order;             /* loops over a map around it */
    int              around;                /* loops around the statement, in this function */
    int              in_stage;              /* functions around it that are read where they stand */
    const Iron_Node *named;                 /* the value that a name gets, which ends with the name */
    int             *ends;                  /* stb_ds: the names that end with the block that is read */
    const Iron_Node *returned;              /* the value of the `return` that is read */
    int              own_names;             /* the first name of the innermost of them */
    /* While it runs. */
    const Iron_NumberSource *from;
    Node            *nodes, *copies;
    struct { int key, value; } *node_at;   /* stb_ds: of an object of the caller */
    Iron_Type      **made;
    Number          *slots;
    long long       *left;
    bool             lost, stops; /* a condition is not known; it stops the program, or may */
    int              calls;
    Number           result;
};

/* ── Reading ─────────────────────────────────────────────────────────────── */

static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind >= IRON_NODE_INT_LIT && e->kind <= IRON_NODE_AWAIT ? ((const Iron_ExprNode *)e)->resolved_type
         : e && e->kind == IRON_NODE_ENUM_CONSTRUCT ? ((const Iron_EnumConstruct *)e)->resolved_type : NULL;
}

/* (One that may be null is asked for that, which is not calculated.) */
static bool is_plain(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

/* An enum without a payload: its number is that of the variant. */
bool iron_turn_is_choice(const Iron_Type *t) { return t && t->kind == IRON_TYPE_ENUM && t->enu.decl && !t->enu.decl->has_payloads; }

int iron_turn_variant(const Iron_Type *t, const char *name) {
    for (int i = 0; name && i < t->enu.decl->variant_count; i++) {
        const Iron_EnumVariant *v = (const Iron_EnumVariant *)t->enu.decl->variants[i];
        if (v && v->name && strcmp(v->name, name) == 0) return i;
    }
    return -1;
}

static bool is_scalar(const Iron_Type *t) { return is_plain(t) || iron_turn_is_choice(t); }

static int add(Iron_TurnNumbers *t, Op op) {
    op.next = -1;
    arrput(t->ops, op);
    return (int)arrlen(t->ops) - 1;
}

static int op_of(Iron_TurnNumbers *t, OpKind kind, int a, int b, const Iron_Type *type) {
    return add(t, (Op){ .kind = kind, .a = a, .b = b, .c = -1, .type = type });
}

static int local_of(const Iron_TurnNumbers *t, const Iron_Symbol *sym) {
    for (ptrdiff_t i = arrlen(t->locals) - 1; i >= 0; i--)
        if (t->locals[i].decl == sym->decl_node && strcmp(t->locals[i].name, sym->name) == 0) return (int)i;
    return -1;
}

static int new_local(Iron_TurnNumbers *t, const Iron_Node *decl, const char *name) {
    arrput(t->locals, ((Local){ .decl = decl, .name = name }));
    if (arrlen(t->locals) > t->functions[t->function].slots) t->functions[t->function].slots = (int)arrlen(t->locals);
    return (int)arrlen(t->locals) - 1;
}

static Path made_here(int level) { return (Path){ .level = level }; }

/* (How deep the call is that made it does not matter.) */
static bool same_path(const Path *a, const Path *b) {
    if (!a->sym || !b->sym) return !a->sym && !b->sym && a->anywhere == b->anywhere && a->picked == b->picked && a->last_picked == b->last_picked;
    if (a->sym->decl_node != b->sym->decl_node || strcmp(a->sym->name, b->sym->name) != 0 || a->steps != b->steps) return false;
    for (int i = 0; i < a->steps; i++)
        if (strcmp(a->step[i], b->step[i]) != 0) return false;
    return true;
}

static int root_of(Iron_TurnNumbers *t, const Iron_Symbol *sym, const Iron_Type *type) {
    for (ptrdiff_t i = 0; i < arrlen(t->roots); i++)
        if (t->roots[i].sym->decl_node == sym->decl_node && strcmp(t->roots[i].sym->name, sym->name) == 0) return (int)i;
    arrput(t->roots, ((Root){ .sym = sym, .type = type }));
    return (int)arrlen(t->roots) - 1;
}

/* The field name, so that two of one name are one pointer. */
static int name_at(Iron_TurnNumbers *t, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(t->names); i++)
        if (strcmp(t->names[i], name) == 0) return (int)i;
    arrput(t->names, name);
    return (int)arrlen(t->names) - 1;
}

/* `at`: what is written, when that is a number; for a list of them (`list`)
 * the list. */
static void writes(Iron_TurnNumbers *t, const Path *at, bool list) {
    t->writes++;
    t->list_writes += list;
    if (!at->sym && !at->anywhere) {
        t->made_writes[at->level]++;
        t->made_lists[at->level] += list;
        return;
    }
    t->outer++;
    t->outer_lists += list;
    if (!at->sym) {
        t->untold = true;
        return;
    }
    ptrdiff_t i = 0;
    while (i < arrlen(t->written) && !same_path(&t->written[i], at)) i++;
    if (i == arrlen(t->written)) arrput(t->written, *at);
}

static const Iron_Symbol *name_of(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->decl_node && sym->name && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_FUNCTION ? sym : NULL;
}

static int expression(Iron_TurnNumbers *t, const Iron_Node *e, int depth);
static int statements(Iron_TurnNumbers *t, const Iron_Node *body, int depth);
static bool statement(Iron_TurnNumbers *t, const Iron_Node *s, int *op, int depth);

static const Iron_Node *without_address(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    return e;
}

/* An object, or a handle that keeps one: what has the field. */
static bool is_object(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && !t->object.elem;
}

static bool is_view(const Iron_Type *t) { return t && t->kind == IRON_TYPE_VIEW; }

/* Of a list, or of a view of one. */
static const Iron_Type *elem_of(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (is_view(t)) return t->view.elem;
    return t && t->kind == IRON_TYPE_ARRAY && !t->array.is_unordered ? t->array.elem : NULL;
}

/* A list of numbers (or of strings, which are not known), or a handle to one. */
static bool is_list(const Iron_Type *t) { return is_plain(elem_of(t)); }

static bool is_table(const Iron_Type *t);

/* What an element is of: a list of numbers, of objects, of maps, or of such
 * lists. */
static bool is_rows(const Iron_Type *t, int depth) {
    const Iron_Type *of = elem_of(t);
    return of && depth < PATH_MAX_STEPS && (is_plain(of) || is_object(of) || is_table(of) || is_rows(of, depth + 1));
}

static bool is_handle(const Iron_Type *t) { return t && t->kind == IRON_TYPE_RC; }

/* A map or a set whose keys are numbers or strings. */
static bool is_table(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return t && t->kind == IRON_TYPE_OBJECT && is_plain(t->object.elem) && !iron_turn_is_choice(t->object.elem2) &&
           (iron_builtin_receiver_use(t, "put") != IRON_RECEIVER_UNKNOWN || iron_builtin_receiver_use(t, "add") != IRON_RECEIVER_UNKNOWN);
}

/* What a node can be of. */
static bool is_thing(const Iron_Type *t) { return is_object(t) || is_rows(t, 0) || is_table(t); }

/* A name for it leads to what is there, and is no other one. */
static bool refers(const Iron_Type *t) { return is_handle(t) || is_view(t); }

static bool named_type(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

static bool is_fixed(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (is_view(t)) return false;
    return !t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0;
}

static bool step_to(Path *p, const char *name, const Iron_Type *type) {
    p->last_picked = name == ELEMENT;
    p->picked |= p->last_picked;
    if (!p->sym) {
        p->anywhere |= is_handle(type);
        return true;
    }
    if (p->steps == PATH_MAX_STEPS) return false;
    p->type[p->steps] = type;
    p->step[p->steps++] = name;
    return true;
}

static int place_of(Iron_TurnNumbers *t, const Iron_Node *e, Path *p, int depth);

/* The cell that `a.b[k].c` names, when it lies outside: a variable, a field or
 * an element; -1. (A number of the loop itself lies in a slot.) */
static int cell_of(Iron_TurnNumbers *t, const Iron_Node *e, Path *p, int depth) {
    e = without_address(e);
    if (!e || depth > NESTED_MAX) return -1;
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *f = (const Iron_FieldAccess *)e;
        int of = f->field && is_object(type_of(f->object)) ? place_of(t, f->object, p, depth + 1) : -1;
        return of < 0 || !step_to(p, f->field, type_of(e)) ? -1
             : add(t, (Op){ .kind = OP_FIELD, .a = of, .b = -1, .c = -1, .n = name_at(t, f->field), .type = type_of(e) });
    }
    if (e->kind == IRON_NODE_INDEX) {
        const Iron_IndexExpr *x = (const Iron_IndexExpr *)e;
        int of = is_rows(type_of(without_address(x->object)), 0) && is_scalar(type_of(x->index)) ? place_of(t, x->object, p, depth + 1) : -1;
        int at = of < 0 || !step_to(p, ELEMENT, type_of(e)) ? -1 : expression(t, x->index, depth + 1);
        return at < 0 ? -1 : op_of(t, OP_AT, of, at, type_of(e));
    }
    const Iron_Symbol *sym = name_of(e);
    int at = sym ? local_of(t, sym) : -1;
    if (!sym || (at >= 0 && !t->locals[at].leads)) return -1;
    if (at >= 0) {
        *p = t->locals[at].at;
        return op_of(t, OP_LOCAL, at, -1, type_of(e));
    }
    *p = (Path){ .sym = sym, .of = type_of(e) };
    return op_of(t, OP_ROOT, root_of(t, sym, type_of(e)), -1, type_of(e));
}

static int call(Iron_TurnNumbers *t, const Iron_Node *e, int depth);
static int method(Iron_TurnNumbers *t, const Iron_Node *e, int depth);
static int made_of(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Type *want, Path *p, bool *own, int depth);

/* The object, the list or the table that `e` names, or that it makes; -1. */
static int place_of(Iron_TurnNumbers *t, const Iron_Node *e, Path *p, int depth) {
    bool own;
    return made_of(t, e, NULL, p, &own, depth);
}

/* The object goes to a name of its own, or a round has it (`for a in xs`), and
 * nothing is seen of that: no block runs, and it has no list, which a copy
 * would not have for itself. */
static bool plain_copy(const Iron_Type *t, int depth) {
    if (!t || depth > PATH_MAX_STEPS) return false;
    if (is_scalar(t) || (is_handle(t) && depth)) return true;
    if (t->kind == IRON_TYPE_ARRAY) return t->array.size >= 0 && !t->array.is_bounded && !t->array.is_unordered && plain_copy(t->array.elem, depth + 1);
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT && !t->object.elem ? t->object.decl : NULL;
    if (!od || od->extends_name || od->generic_param_count || od->is_nocopy || arrlen(iron_borrow_operand_blocks_of(t))) return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !plain_copy(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return false;
    }
    return true;
}

static bool is_function(const Iron_Type *t) { return t && t->kind == IRON_TYPE_FUNC; }

/* A field that is only carried along: that it is null is not told, and which
 * function it has only when that has a name. Nothing ends with it. */
static bool is_carried(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_FUNC) return true;
    return false;
}

static bool names_enum(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && (sym->sym_kind == IRON_SYM_ENUM || sym->sym_kind == IRON_SYM_TYPE);
}

/* The variant that `Kind.Red` names; -1. */
static int variant_of(const Iron_Node *e) {
    const Iron_Type *type = type_of(e);
    if (!iron_turn_is_choice(type)) return -1;
    if (e->kind == IRON_NODE_ENUM_CONSTRUCT) return ((const Iron_EnumConstruct *)e)->arg_count ? -1 : iron_turn_variant(type, ((const Iron_EnumConstruct *)e)->variant_name);
    const Iron_FieldAccess *f = e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
    return f && names_enum(f->object) ? iron_turn_variant(type, f->field) : -1;
}

/* What is put there: `null` or a function by its name. */
static bool is_plain_carried(const Iron_Node *e) {
    if (!e) return false;
    if (e->kind == IRON_NODE_NULL_LIT) return true;
    const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_FUNCTION;
}

/* A call of a function that is written in the loop and has a name there. Its
 * body is read where it is called: it finds what it captured, a `var` as it is
 * now and a `val` as it always was. */
static const Iron_LambdaExpr *written_here(const Iron_TurnNumbers *t, const Iron_Symbol *sym) {
    const Iron_ValDecl *v = sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)sym->decl_node : NULL;
    return v && !v->is_global && !v->binding_count && v->init && v->init->kind == IRON_NODE_LAMBDA && local_of(t, sym) >= 0 ? (const Iron_LambdaExpr *)v->init : NULL;
}


/* The function that is put there: by its name, or a parameter that has it. */
static int function_value(Iron_TurnNumbers *t, const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    if (!sym || !is_function(type_of(e))) return -1;
    if (sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL)
        return add(t, (Op){ .kind = OP_CONST, .n = (long long)(intptr_t)sym->decl_node });
    const int at = sym->decl_node && sym->name ? local_of(t, sym) : -1;
    const bool named = at >= 0 && (sym->decl_node->kind == IRON_NODE_PARAM || sym->decl_node->kind == IRON_NODE_VAL_DECL) && !written_here(t, sym);
    return !named ? -1 : op_of(t, OP_LOCAL, at, -1, NULL);
}

/* Can the loop make one? No block runs for it, and all that is in it can be
 * told. */
static bool can_hold(const Iron_Type *t, int depth) {
    if (!t || depth > PATH_MAX_STEPS) return false;
    if (is_scalar(t) || (is_handle(t) && depth)) return is_scalar(t) || is_thing(t);
    if (is_handle(t)) return can_hold(t->rc.inner, depth);
    if (is_table(t)) return !t->object.elem2 || can_hold(t->object.elem2, depth + 1);
    if (t->kind == IRON_TYPE_ARRAY) return !t->array.is_bounded && !t->array.is_unordered && can_hold(t->array.elem, depth + 1);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!can_hold(t->tuple.elem_types[i], depth + 1)) return false;
        return true;
    }
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT && !t->object.elem ? t->object.decl : NULL;
    if (!od || od->extends_name || od->generic_param_count || iron_borrow_decl_is_foreign((const Iron_Node *)od)) return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *is = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (!f || !f->name || !(is_carried(is) || can_hold(is, depth + 1))) return false;
    }
    return true;
}

/* Does one that is made here run a block? A function that it has got is one
 * with a name (function_value), which has captured nothing. */
static bool runs_block(const Iron_Type *t, int depth) {
    if (!arrlen(iron_borrow_operand_blocks_of(t)) || is_function(t)) return false;
    if (depth > PATH_MAX_STEPS) return true;
    if (is_handle(t)) return runs_block(t->rc.inner, depth + 1);
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT && !t->object.elem ? t->object.decl : NULL;
    if (!od || od->extends_name) return true;
    const Iron_Node **all = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)all[i];
        if (!m || m->kind != IRON_NODE_METHOD_DECL || !m->type_name || strcmp(m->type_name, od->name) == 0) return true;
    }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (runs_block(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return true;
    }
    return false;
}

static bool can_make(const Iron_Type *t) { return can_hold(t, 0) && !runs_block(t, 0); }

static bool has_blocks(const Iron_Type *t) { return arrlen(iron_borrow_operand_blocks_of(t)) != 0; }

/* An object with a `drop` or a `copy` block of its own, and with nothing in it
 * that has one. A name may have it: then it is said where it ends. `flat`: nor
 * is there a list in it, which a copy would have for itself. */
typedef struct { const Iron_MethodDecl *drop, *copy; bool flat; } Blocks;
static bool own_blocks(const Iron_Type *t, Blocks *b) {
    *b = (Blocks){ .flat = true };
    if (is_handle(t) || !is_object(t) || !can_hold(t, 0)) return false;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *is = f->resolved_type ? f->resolved_type : f->field_type_cached;
        if (has_blocks(is)) return false;
        b->flat &= is_handle(is) || plain_copy(is, 1);
    }
    const Iron_Node **all = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const Iron_MethodDecl *m = all[i] && all[i]->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)all[i] : NULL;
        if (!m || !m->type_name || strcmp(m->type_name, od->name) != 0 || !(m->is_drop || m->is_copy) || m->param_count != iron_method_recv_count(m)) return false;
        if (m->is_drop ? b->drop != NULL : b->copy != NULL) return false;
        if (m->is_drop) b->drop = m;
        else b->copy = m;
    }
    return b->drop || b->copy;
}

/* Operations that are run one after the other. An operation may be named once
 * only, so each is one of its own. */
typedef struct { int first, last; } Parts;
#define NO_PARTS ((Parts){ -1, -1 })

static void part(Iron_TurnNumbers *t, Parts *p, int op) {
    if (p->last >= 0) t->ops[p->last].next = op;
    else p->first = op;
    p->last = op;
}

/* `a.b[k].c`, from a name: read, and nothing else but what `k` does. */
static bool only_read(Iron_TurnNumbers *t, const Iron_Node *e, Parts *parts, int depth) {
    if (!e || depth > NESTED_MAX) return false;
    if (e->kind == IRON_NODE_IDENT) return name_of(e) != NULL;
    if (e->kind == IRON_NODE_FIELD_ACCESS) return only_read(t, ((const Iron_FieldAccess *)e)->object, parts, depth + 1);
    if (e->kind != IRON_NODE_INDEX || !only_read(t, ((const Iron_IndexExpr *)e)->object, parts, depth + 1)) return false;
    int at = expression(t, ((const Iron_IndexExpr *)e)->index, depth + 1);
    if (at >= 0) part(t, parts, at);
    return at >= 0;
}

static bool same_given(const Local *a, const Local *b) {
    if (arrlen(a) != arrlen(b)) return false;
    for (ptrdiff_t i = 0; i < arrlen(a); i++)
        if (a[i].leads != b[i].leads || (a[i].leads && !same_path(&a[i].at, &b[i].at))) return false;
    return true;
}

/* The number of the function, for what its parameters lead to (`given`, which
 * it takes over); -1 when it does something else. */
static int function_of(Iron_TurnNumbers *t, const Iron_Node *decl, const Iron_Node *body, Local *given, int depth) {
    for (ptrdiff_t i = 1; i < arrlen(t->functions); i++)
        if (t->functions[i].decl == decl && same_given(t->functions[i].given, given)) {
            const Function *f = &t->functions[i];
            if (f->read && f->body == -2) {   /* (it was not read, and is not now) */
                arrfree(given);
                return -1;
            }
            t->endless |= !f->read;   /* it calls itself, and may write what it does later */
            if (!f->read || f->outer) t->writes++, t->outer++;
            if (!f->read || f->outer_list) t->list_writes++, t->outer_lists++;
            for (ptrdiff_t k = 0; k < arrlen(given); k++) {
                if (!given[k].leads || given[k].at.sym || given[k].at.anywhere || given[k].at.level > t->level) continue;   /* (one of its own) */
                const bool any = !f->read || f->writes, list = !f->read || f->writes_list;
                t->writes += any, t->made_writes[given[k].at.level] += any;
                t->list_writes += list, t->made_lists[given[k].at.level] += list;
            }
            arrfree(given);
            return (int)i;
        }
    if (!body || depth > NESTED_MAX || arrlen(t->functions) > FUNCTIONS_MAX || t->level + 2 >= LEVELS_MAX) {
        arrfree(given);
        return -1;
    }
    int at = (int)arrlen(t->functions), around = t->function, in_stage = t->in_stage, before = t->writes, list_before = t->list_writes;
    int outer = t->outer, outer_lists = t->outer_lists, loops = t->around, level = ++t->level;
    t->around = t->in_stage = 0;
    arrput(t->functions, ((Function){ .decl = decl, .body = -1, .params = (int)arrlen(given), .given = given }));
    Local *locals = t->locals;
    t->locals = NULL;
    t->function = at;
    for (ptrdiff_t i = 0; i < arrlen(given); i++) {
        int slot = new_local(t, given[i].decl, given[i].name);
        t->locals[slot] = given[i];
    }
    int first = statements(t, body, depth + 1);
    /* What it made is gone, or its caller's now. */
    t->writes -= t->made_writes[level];
    t->list_writes -= t->made_lists[level];
    t->made_writes[level] = t->made_lists[level] = 0;
    t->level--;
    t->around = loops;
    t->in_stage = in_stage;
    arrfree(t->locals);
    t->locals = locals;
    t->function = around;
    t->functions[at].body = first;
    t->functions[at].read = true;
    t->functions[at].writes = t->writes > before;
    t->functions[at].writes_list = t->list_writes > list_before;
    t->functions[at].outer = t->outer > outer;
    t->functions[at].outer_list = t->outer_lists > outer_lists;
    const Function *f = &t->functions[at];
    if (f->taken_as_own && (!f->gives_way || f->gives.sym || f->gives.anywhere)) t->failed = true;
    if ((f->taken || f->same) && !f->gives_way) t->failed = true;
    if (f->taken && !same_path(&f->gives, &f->took)) t->failed = true;
    return first == -2 || t->failed ? -1 : at;
}

static int kept_value(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Type *type, int depth);

static bool picked_at_once(const Iron_Node *e, int depth);

/* A call of a function, or of a method of the object `on`. A number is given
 * by its value. An object is lent as it is to a `var` parameter, to a method
 * that may change it and behind a handle. Anything else reads it as it was at
 * the call, whatever is written meanwhile (manual 5.5, docs/dev/BORROW-CHECK.md
 * "The callee reads the value as it was at the call"). `makes`: it is the
 * `init` of a new object of this type. */
static int call_of(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Node *decl, const Iron_Node *on, const Iron_Type *makes, Iron_Node *const *args, int argc,
                   int depth) {
    if (!decl || iron_borrow_decl_is_foreign(decl)) return -1;
    const Iron_FuncDecl *f = decl->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)decl : NULL;
    const Iron_MethodDecl *m = decl->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)decl : NULL;
    if ((!f && !m) || (f && (on || makes)) || (m && (m->is_drop || m->is_copy || m->is_init != (makes != NULL) || m->is_static == (on || makes)))) return -1;
    Iron_Node **params = f ? f->params : m->params;
    int count = f ? f->param_count : m->param_count, first = m && !m->is_static ? iron_method_recv_count(m) : 0, before = t->writes;
    if (count - first != argc) return -1;
    Local *given = NULL;
    int *lent = NULL;   /* stb_ds: the operations that lend something as it is now */
    Parts values = NO_PARTS;
    bool reads = true, blocks = false;
    int late = 0;   /* how many writes there were when the first one that is read late was asked (picked_at_once) */
    bool any_late = on && !m->is_readonly && !m->is_pure && !is_handle(type_of(without_address(on))) && !picked_at_once(on, 0);
    if (makes) {
        Local self = { .decl = first ? params[0] : decl, .name = first ? ((const Iron_Param *)params[0])->name : "self", .leads = true, .at = made_here(t->level + 1) };
        reads = self.name != NULL;
        arrput(given, self);
        part(t, &values, op_of(t, OP_MAKE, -1, -1, makes));
    }
    if (on) {
        Local self = { .decl = first ? params[0] : decl, .name = first ? ((const Iron_Param *)params[0])->name : "self", .leads = true };
        const Iron_Type *type = type_of(without_address(on)), *object = is_handle(type) ? type->rc.inner : type;
        int of = self.name && is_object(type) ? place_of(t, on, &self.at, depth) : -1;
        reads = of >= 0;
        late = t->writes;
        arrput(given, self);
        if (reads) part(t, &values, of = op_of(t, OP_LEND, of, 0, object));
        if (reads && (m->is_readonly || m->is_pure) && !iron_type_nocopy_part(object)) {   /* (there is only the one) */
            blocks = iron_borrow_copy_block_in(object);
            arrput(lent, of);
        }
    }
    for (int i = 0; i < argc && reads; i++) {
        const Iron_Param *p = (const Iron_Param *)params[first + i];
        reads = p && p->kind == IRON_NODE_PARAM && p->name;
        if (!reads) break;
        const Iron_Type *type = p->resolved_type, *is = type_of(without_address(args[i]));
        Local in = { .decl = params[first + i], .name = p->name };
        int value = -1;
        if (is_scalar(type) && !p->is_var) {
            value = is_scalar(type_of(args[i])) ? expression(t, args[i], depth + 1) : -1;
        } else if (is_function(type) && !p->is_var) {
            value = function_value(t, without_address(args[i]));
        } else if (is_view(type) && is && is->kind == IRON_TYPE_ARRAY && is_rows(is, 0)) {   /* (`see(xs)`) */
            in.leads = true;
            int of = place_of(t, args[i], &in.at, depth);
            if (of >= 0) value = add(t, (Op){ .kind = OP_VIEW, .a = of, .b = -1, .c = -1, .type = type });
        } else if (type && is && type->kind == is->kind && (is_scalar(type) || is_thing(type))) {
            in.leads = true;
            bool own;
            int of = is_scalar(type) ? cell_of(t, args[i], &in.at, depth) : made_of(t, args[i], type, &in.at, &own, depth);
            if (of >= 0) value = op_of(t, OP_LEND, of, 0, type);
            if (value >= 0 && !p->is_var && !refers(type) && !iron_type_nocopy_part(type)) {
                arrput(lent, value);
                if (iron_borrow_copy_block_in(type)) value = -1;   /* (which may run) */
            }
        }
        if (p->is_var && !any_late && !picked_at_once(args[i], 0)) any_late = true, late = t->writes;
        reads = value >= 0;
        if (reads) part(t, &values, value);
        arrput(given, in);
    }
    if (!reads || (any_late && t->writes > late)) {
        arrfree(given);
        arrfree(lent);
        return -1;
    }
    /* (What is lent is read as it was when its own turn came, also when a later
     * argument writes it.) */
    const bool early = arrlen(lent) && t->writes > before;
    int within = t->writes, fn = function_of(t, decl, f ? f->body : m->body, given, depth + 1);
    if (blocks && (early || t->writes > within)) fn = -1;
    for (ptrdiff_t i = 0; fn >= 0 && (early || t->writes > within) && i < arrlen(lent); i++) t->ops[lent[i]].b = LENT_COPY;
    arrfree(lent);
    return fn < 0 ? -1 : add(t, (Op){ .kind = OP_CALL, .a = fn, .b = values.first, .c = -1, .n = makes != NULL, .type = type_of(e) });
}

static bool is_global_name(const Iron_Symbol *sym) {
    const Iron_Node *d = sym->decl_node;
    return (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) || (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global);
}


/* A function that is written there has a copy of a `val` that it captures, which
 * ends with it (docs/dev/BORROW-CHECK.md, "Where values end"). */
typedef struct { const Iron_Node **own, **named; } CapturedScan;
static bool captured_visit(Iron_Visitor *v, Iron_Node *n) {
    CapturedScan *s = v->ctx;
    const Iron_Symbol *sym = name_of(n);
    if (sym && !is_global_name(sym) && has_blocks(type_of(n))) arrput(s->named, sym->decl_node);
    else if (n->kind != IRON_NODE_IDENT) arrput(s->own, n);
    return true;
}
static bool captures_ending(const Iron_LambdaExpr *l) {
    CapturedScan s = { NULL, NULL };
    Iron_Visitor v = { &s, captured_visit, NULL };
    if (l->body) iron_ast_walk(l->body, &v);
    bool ends = false;
    for (ptrdiff_t i = 0; i < arrlen(s.named) && !ends; i++) {
        ptrdiff_t k = 0;
        while (k < arrlen(s.own) && s.own[k] != s.named[i]) k++;
        ends = k == arrlen(s.own);   /* (it is declared outside) */
    }
    arrfree(s.own);
    arrfree(s.named);
    return ends;
}

/* The body, read where the function stands; its parameters have the names from
 * `names` on. */
static int body_here(Iron_TurnNumbers *t, const Iron_LambdaExpr *l, int names, int depth) {
    const int own_names = t->own_names;
    t->own_names = names;
    t->around++, t->in_stage++;
    const int body = statements(t, l->body, depth + 1);
    t->around--, t->in_stage--;
    t->own_names = own_names;
    return body;
}

static int inlined(Iron_TurnNumbers *t, const Iron_LambdaExpr *l, const Iron_CallExpr *c, int depth) {
    if (!l->body || l->param_count != c->arg_count || arrlen(t->ops) > OPS_MAX) return -1;
    const int names = (int)arrlen(t->locals);
    Parts given = NO_PARTS;
    for (int i = 0; i < c->arg_count; i++) {
        int a = is_scalar(type_of(c->args[i])) ? expression(t, c->args[i], depth + 1) : -1;
        if (a < 0) return -1;
        part(t, &given, a);
    }
    for (int i = 0; i < l->param_count; i++) {
        const Iron_Param *q = (const Iron_Param *)l->params[i];
        if (!q || q->kind != IRON_NODE_PARAM || !q->name || q->is_var || !is_scalar(q->resolved_type)) return -1;
        (void)new_local(t, (const Iron_Node *)q, q->name);
    }
    const int body = body_here(t, l, names, depth);
    arrsetlen(t->locals, names);
    return body == -2 ? -1 : add(t, (Op){ .kind = OP_INLINE, .a = names, .b = given.first, .c = -1, .n = body });
}

/* A call of the function that `which` comes to. Every one of them is taken to
 * write nothing; one that does is not followed when it is come to. */
static int call_value(Iron_TurnNumbers *t, const Iron_Node *e, int which, Iron_Node *const *args, int argc, int depth) {
    Parts given = NO_PARTS;
    const int before = t->writes;
    if (which < 0 || !is_scalar(type_of(e))) return -1;
    for (int i = 0; i < argc; i++) {
        const int a = is_scalar(type_of(args[i])) ? expression(t, args[i], depth + 1) : -1;
        if (a < 0) return -1;
        part(t, &given, a);
    }
    if (t->ops[which].kind != OP_LOCAL && t->writes > before) return -1;   /* (which may have put another function there) */
    return add(t, (Op){ .kind = OP_CALL_VALUE, .a = which, .b = given.first, .c = argc, .type = type_of(e) });
}

static int call(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    const Iron_CallExpr *c = (const Iron_CallExpr *)e;
    if (c->desugared) return -1;
    if (c->is_primitive_cast) {
        int of = c->arg_count == 1 && is_plain(type_of(c->args[0])) ? expression(t, c->args[0], depth + 1) : -1;
        return of < 0 ? -1 : op_of(t, OP_CAST, of, -1, type_of(e));
    }
    if (named_type(c->callee)) return -1;   /* (made_of) */
    const Iron_Ident *id = c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (!id || !id->name || !id->resolved_sym) return -1;
    const Iron_LambdaExpr *l = written_here(t, id->resolved_sym);
    if (l) return inlined(t, l, c, depth);
    if (is_function(type_of(c->callee)) && id->resolved_sym->sym_kind != IRON_SYM_FUNCTION && id->resolved_sym->decl_node && local_of(t, id->resolved_sym) >= 0)
        return call_value(t, e, function_value(t, c->callee), c->args, c->arg_count, depth);
    if (id->resolved_sym->decl_node) {
        const Iron_Node *decl = iron_borrow_call_target(t->table, e);
        return call_of(t, e, decl ? decl : iron_borrow_bound_callee(e), NULL, NULL, c->args, c->arg_count, depth);
    }
    /* A function of the language. */
    int args[2] = { -1, -1 };
    Parts given = NO_PARTS;
    for (int i = 0; i < c->arg_count; i++) {
        int a = is_scalar(type_of(c->args[i])) ? expression(t, c->args[i], depth + 1) : -1;
        if (a < 0) return -1;
        if (i < 2) args[i] = a;
        part(t, &given, a);
    }
    if (strcmp(id->name, "print") == 0 || strcmp(id->name, "println") == 0) return op_of(t, OP_UNKNOWN, -1, given.first, NULL);
    bool least = strcmp(id->name, "min") == 0, most = strcmp(id->name, "max") == 0;
    return (least || most) && c->arg_count == 2 ? op_of(t, least ? OP_LEAST : OP_MOST, args[0], args[1], type_of(e)) : -1;
}

static const struct { const char *name; int args; Iron_ListMethod is; bool writes, longer; } LIST_METHODS[] = {
    { "len", 0, IRON_LIST_LEN, false, false },    { "sum", 0, IRON_LIST_SUM, false, false },    { "contains", 1, IRON_LIST_CONTAINS, false, false },
    { "push", 1, IRON_LIST_PUSH, true, true },    { "pop", 0, IRON_LIST_POP, true, true },      { "insert", 2, IRON_LIST_INSERT, true, true },
    { "remove", 1, IRON_LIST_REMOVE, true, true },{ "clear", 0, IRON_LIST_CLEAR, true, true },  { "sort", 0, IRON_LIST_SORT, true, false },
    { "reverse", 0, IRON_LIST_REVERSE, true, false },
};

Iron_ListMethod iron_turn_list_method(const char *name, int args) {
    for (size_t i = 0; name && i < sizeof(LIST_METHODS) / sizeof(*LIST_METHODS); i++)
        if (LIST_METHODS[i].args == args && strcmp(LIST_METHODS[i].name, name) == 0) return LIST_METHODS[i].is;
    return IRON_LIST_OTHER;
}

/* The methods of a map (`map`: 1), of a set (0) or of both (-1). */
typedef enum { TABLE_LEN, TABLE_HAS, TABLE_REMOVE, TABLE_CLEAR, TABLE_PUT, TABLE_GET, TABLE_GET_OR, TABLE_ADD, TABLE_SUM_KEYS, TABLE_SUM_VALUES, TABLE_OTHER } TableMethod;
static const struct { const char *name; int args, map; TableMethod is; bool writes; } TABLE_METHODS[] = {
    { "len", 0, -1, TABLE_LEN, false }, { "has", 1, -1, TABLE_HAS, false }, { "remove", 1, -1, TABLE_REMOVE, true }, { "clear", 0, -1, TABLE_CLEAR, true },
    { "put", 2, 1, TABLE_PUT, true },   { "get", 1, 1, TABLE_GET, false },  { "get_or", 2, 1, TABLE_GET_OR, false }, { "add", 1, 0, TABLE_ADD, true },
};

/* A key: a string is known when it is written there. */
static int key_of(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    const Iron_StringLit *s = e && e->kind == IRON_NODE_STRING_LIT ? (const Iron_StringLit *)e : NULL;
    if (s && s->value) return add(t, (Op){ .kind = OP_CONST, .n = (long long)iron_turn_text_key(s->value, s->len ? s->len : strlen(s->value)) });
    return is_scalar(type_of(e)) ? expression(t, e, depth) : -1;
}

/* May it go where it lasts longer than the round? (settled) */
static bool can_settle(const Iron_Type *t) { return is_handle(t) ? is_object(t) : is_object(t) && plain_copy(t, 0); }

static bool has_handle(const Iron_Type *t, int depth) {
    if (!t || is_scalar(t)) return false;
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || depth > PATH_MAX_STEPS) return true;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (has_handle(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return true;
    }
    return false;
}

/* What leads to the place comes before what the method is given (manual 7.5.1).
 * When that writes something, an index that is an element of a list is read
 * after it in the compiled program (#4083): then it is not told. */
static bool settled_index(const Iron_Node *e, int depth) {
    e = without_address(e);
    if (!e || depth > NESTED_MAX) return false;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_IDENT: return true;
        case IRON_NODE_FIELD_ACCESS: return settled_index(((const Iron_FieldAccess *)e)->object, depth + 1);
        case IRON_NODE_UNARY:        return settled_index(((const Iron_UnaryExpr *)e)->operand, depth + 1);
        case IRON_NODE_BINARY:       return settled_index(((const Iron_BinaryExpr *)e)->left, depth + 1) && settled_index(((const Iron_BinaryExpr *)e)->right, depth + 1);
        case IRON_NODE_CALL: {
            const Iron_CallExpr *c = (const Iron_CallExpr *)e;
            for (int i = 0; i < c->arg_count; i++)
                if (!settled_index(c->args[i], depth + 1)) return false;
            return true;
        }
        default: return false;
    }
}
static bool picked_at_once(const Iron_Node *e, int depth) {
    e = without_address(e);
    if (!e || depth > NESTED_MAX) return false;
    if (e->kind == IRON_NODE_IDENT) return true;
    if (e->kind == IRON_NODE_FIELD_ACCESS) return picked_at_once(((const Iron_FieldAccess *)e)->object, depth + 1);
    return e->kind == IRON_NODE_INDEX && settled_index(((const Iron_IndexExpr *)e)->index, depth + 1) && picked_at_once(((const Iron_IndexExpr *)e)->object, depth + 1);
}

/* A method of a map or a set. What it puts there is a number, a handle or an
 * object of its own. */
static int table_method(Iron_TurnNumbers *t, const Iron_MethodCallExpr *m, Path *p, int depth) {
    const Iron_Type *type = type_of(without_address(m->object));
    if (is_handle(type)) type = type->rc.inner;
    const Iron_Type *in = type->object.elem2;
    int is = 0, count = (int)(sizeof(TABLE_METHODS) / sizeof(*TABLE_METHODS)), given[2] = { -1, -1 };
    while (is < count && (strcmp(TABLE_METHODS[is].name, m->method) != 0 || TABLE_METHODS[is].args != m->arg_count || TABLE_METHODS[is].map == !in)) is++;
    if (is == count) return -1;
    const bool objects = in && !is_scalar(in);
    if (TABLE_METHODS[is].writes && has_blocks(in)) return -1;   /* (one may end) */
    if (objects && (TABLE_METHODS[is].is == TABLE_GET_OR || (TABLE_METHODS[is].is == TABLE_PUT && !can_settle(in)))) return -1;
    const int of = place_of(t, m->object, p, depth), before = t->writes;
    if (of < 0) return -1;
    for (int i = 0; i < m->arg_count; i++) {
        given[i] = i == 0 ? key_of(t, m->args[i], depth + 1) : objects ? kept_value(t, m->args[i], in, depth + 1) : is_scalar(type_of(m->args[i])) ? expression(t, m->args[i], depth + 1) : -1;
        if (given[i] < 0) return -1;
    }
    if (t->writes > before && !picked_at_once(m->object, 0)) return -1;
    if (TABLE_METHODS[is].writes) writes(t, p, true);
    if (TABLE_METHODS[is].is == TABLE_PUT && has_handle(in, 0)) t->untold = true;   /* a way through the map leads there from now on */
    return add(t, (Op){ .kind = OP_TABLE, .a = of, .b = given[0], .c = given[1], .n = TABLE_METHODS[is].is, .type = type });
}

/* A new object of the type. */
static int construct(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Type *type, Iron_Node *const *args, int argc, int depth) {
    Blocks blocks;
    if (is_handle(type) || !(can_make(type) || (e == t->named && own_blocks(type, &blocks)))) return -1;
    if (is_table(type)) return argc ? -1 : op_of(t, OP_MAKE, -1, -1, type);
    if (!is_object(type)) return -1;
    const Iron_Node *init = iron_borrow_call_target(t->table, e);
    const Iron_ObjectDecl *od = type->object.decl;
    if (init) return init->kind == IRON_NODE_METHOD_DECL ? call_of(t, e, init, NULL, type, args, argc, depth) : -1;
    if (od->field_count != argc) return -1;
    Parts parts = NO_PARTS;
    for (int i = 0; i < argc; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        int of = kept_value(t, args[i], f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1);
        if (of < 0) return -1;
        part(t, &parts, of);
    }
    return op_of(t, OP_MAKE, -1, parts.first, type);
}

/* What is put into an object, a list or a tuple: a number, a handle, or one
 * that is its own; -1. */
static int kept_value(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Type *type, int depth) {
    const Iron_Type *is = type_of(without_address(e));
    if (is_function(type)) return function_value(t, without_address(e));
    if (is_carried(type)) return is_plain_carried(without_address(e)) ? op_of(t, OP_UNKNOWN, -1, -1, NULL) : -1;
    if (!type || !is) return -1;
    if (is_scalar(type)) return is_scalar(is) ? expression(t, e, depth) : -1;
    if (type->kind != is->kind || !is_thing(type) || is_view(type) || (is_handle(type) && has_blocks(type))) return -1;   /* (it may be the last one) */
    Path p;
    bool own;
    int of = made_of(t, e, type, &p, &own, depth);
    if (of < 0 || own || is_handle(type)) return of;
    return plain_copy(type, 0) ? op_of(t, OP_LEND, of, LENT_COPY, type) : -1;
}

/* A view of a list, or a part of one. */
static int view_of(Iron_TurnNumbers *t, const Iron_MethodCallExpr *m, Path *p, int depth) {
    int from = -1, to = -1, before = t->writes;
    switch ((int)m->intrinsic) {
        case IRON_INTR_LIST_VIEW: case IRON_INTR_LIST_VIEW_MUT: case IRON_INTR_VIEW_AS_READ:
            if (m->arg_count) return -1;
            break;
        case IRON_INTR_VIEW_SLICE:
            from = m->arg_count == 2 ? expression(t, m->args[0], depth + 1) : -1;
            to = from < 0 ? -1 : expression(t, m->args[1], depth + 1);
            if (to < 0 || t->writes != before) return -1;
            break;
        default: return -1;
    }
    bool own;
    int of = is_rows(type_of(without_address(m->object)), 0) ? made_of(t, m->object, NULL, p, &own, depth + 1) : -1;
    return of < 0 || t->writes != before ? -1 : add(t, (Op){ .kind = OP_VIEW, .a = of, .b = from, .c = to, .type = type_of((const Iron_Node *)m) });
}

static bool is_stage(const Iron_MethodCallExpr *m) {
    const bool one = m->arg_count == 1 && (strcmp(m->method, "map") == 0 || strcmp(m->method, "filter") == 0 || strcmp(m->method, "forEach") == 0);
    return (one || (m->arg_count == 2 && strcmp(m->method, "reduce") == 0)) && is_list(type_of(without_address(m->object)));
}

/* `xs.map(f)`, with a function that is written there or named. The body of one
 * that is written there is read where it stands, so that it finds what it
 * captured. */
static int stage(Iron_TurnNumbers *t, const Iron_MethodCallExpr *m, int depth) {
    const bool reduce = m->arg_count == 2;
    const Iron_Node *fn = without_address(m->args[reduce]);
    const Iron_Symbol *sym = fn && fn->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)fn)->resolved_sym : NULL;
    if (sym && sym->sym_kind == IRON_SYM_FUNCTION) fn = sym->decl_node;
    const Iron_LambdaExpr *l = fn && fn->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)fn : NULL;
    const Iron_FuncDecl *f = fn && fn->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)fn : NULL;
    if ((!l && !f) || (l ? l->param_count : f->param_count) != 1 + reduce || (f && (!f->body || iron_borrow_decl_is_foreign(fn))) || (l && (!l->body || captures_ending(l)))) return -1;
    const Iron_Type *type = type_of(without_address(m->object));
    if (is_view(type)) return -1;
    Path p;
    bool own;
    int list = made_of(t, m->object, NULL, &p, &own, depth + 1), before = t->writes;
    int first = list < 0 || !reduce ? -1 : is_scalar(type_of(m->args[0])) ? expression(t, m->args[0], depth + 1) : -1;
    if (list < 0 || (reduce && (first < 0 || t->writes != before))) return -1;
    const int lists = t->list_writes, names = (int)arrlen(t->locals), slot = names;
    Local *given = NULL;
    for (int i = 0; i < 1 + reduce; i++) {
        const Iron_Param *q = (const Iron_Param *)(l ? l->params : f->params)[i];
        if (!q || q->kind != IRON_NODE_PARAM || !q->name || q->is_var || !is_scalar(q->resolved_type)) {
            arrfree(given);
            return -1;
        }
        arrput(given, ((Local){ .decl = (const Iron_Node *)q, .name = q->name }));
        (void)new_local(t, (const Iron_Node *)q, q->name);
    }
    int body = -2;
    if (l) {
        arrfree(given);
        body = body_here(t, l, names, depth);
    } else {
        int at = function_of(t, fn, f->body, given, depth + 1);
        Parts in = NO_PARTS;
        for (int i = 0; i < 1 + reduce; i++) part(t, &in, op_of(t, OP_LOCAL, slot + i, -1, NULL));
        if (at >= 0) body = op_of(t, OP_RETURN, add(t, (Op){ .kind = OP_CALL, .a = at, .b = in.first, .c = -1 }), -1, NULL);
    }
    if (body == -2) return -1;
    arrsetlen(t->locals, names);
    /* One of a fixed length is gone over as it was. */
    if (is_fixed(type) && t->list_writes != lists) list = op_of(t, OP_LEND, list, LENT_COPY, is_handle(type) ? type->rc.inner : type);
    Stage is = { .is = reduce ? STAGE_REDUCE : strcmp(m->method, "map") == 0 ? STAGE_MAP : strcmp(m->method, "filter") == 0 ? STAGE_FILTER : STAGE_EACH, .body = body };
    arrput(t->stages, is);
    return add(t, (Op){ .kind = OP_STAGE, .a = slot, .b = list, .c = first, .n = arrlen(t->stages) - 1, .type = type_of((const Iron_Node *)m) });
}

/* The object, the list or the table that `e` comes to, and the way there.
 * `own`: nothing else has it, so that a name may have it as it is. `want`: the
 * type of what it is given to, when that says more. */
static int made_of(Iron_TurnNumbers *t, const Iron_Node *e, const Iron_Type *want, Path *p, bool *own, int depth) {
    e = without_address(e);
    const Iron_Type *type = type_of(e);
    *own = false;
    if (depth > NESTED_MAX || !type || (!is_thing(type) && type->kind != IRON_TYPE_TUPLE)) return -1;
    if (want && want->kind != type->kind) return -1;
    switch ((int)e->kind) {
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *c = (const Iron_ConstructExpr *)e;
            *own = true;
            *p = made_here(t->level);
            return c->desugared ? made_of(t, c->desugared, want, p, own, depth + 1) : construct(t, e, type, c->args, c->arg_count, depth);
        }
        case IRON_NODE_RC: {
            const Iron_Node *inner = ((const Iron_RcExpr *)e)->inner;
            Blocks blocks;
            if (!can_make(type) && !(e == t->named && own_blocks(type->rc.inner, &blocks))) return -1;
            if (e == t->named) t->named = without_address(inner);
            int of = kept_value(t, inner, type->rc.inner, depth + 1);
            *own = true;
            *p = made_here(t->level);
            return of;
        }
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
            const Iron_Type *of = want ? want : type;
            if (a->size || is_view(of) || !can_make(of) || (of->kind == IRON_TYPE_TUPLE && (of->tuple.elem_count != a->element_count || a->element_count > TUPLE_MAX)) ||
                (of->kind == IRON_TYPE_ARRAY && of->array.size >= 0 && of->array.size != a->element_count))
                return -1;
            Parts parts = NO_PARTS;
            for (int i = 0; i < a->element_count; i++) {
                int in = kept_value(t, a->elements[i], of->kind == IRON_TYPE_TUPLE ? of->tuple.elem_types[i] : of->array.elem, depth + 1);
                if (in < 0) return -1;
                part(t, &parts, in);
            }
            *own = true;
            *p = made_here(t->level);
            return op_of(t, OP_LISTED, -1, parts.first, of);
        }
        case IRON_NODE_SLICE: {
            const Iron_SliceExpr *x = (const Iron_SliceExpr *)e;
            if (is_view(type) || !is_list(type) || !is_list(type_of(without_address(x->object)))) return -1;
            const int of = place_of(t, x->object, p, depth + 1), before = t->writes;
            if (of < 0) return -1;
            int from = x->start ? expression(t, x->start, depth + 1) : add(t, (Op){ .kind = OP_CONST, .n = 0 }), to = -1;
            if (x->end && from >= 0) to = expression(t, x->end, depth + 1);
            *own = true;
            *p = made_here(t->level);
            return from < 0 || (x->end && to < 0) || (t->writes != before && !picked_at_once(x->object, 0)) ? -1 : add(t, (Op){ .kind = OP_SLICE, .a = of, .b = from, .c = to, .type = type });
        }
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: {
            const Iron_CallExpr *c = e->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)e : NULL;
            const Iron_MethodCallExpr *m = c ? NULL : (const Iron_MethodCallExpr *)e;
            if (c && (named_type(c->callee) || c->desugared)) {
                *own = true;
                *p = made_here(t->level);
                return c->desugared ? made_of(t, c->desugared, want, p, own, depth + 1) : construct(t, e, type, c->args, c->arg_count, depth);
            }
            const Iron_Node *decl = m ? iron_borrow_call_target(t->table, e) : NULL;
            const Iron_MethodDecl *init = decl && decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)decl)->is_init ? (const Iron_MethodDecl *)decl : NULL;
            if (init) {   /* `T.of(k)`, an `init` with a name */
                Blocks blocks;
                if (!named_type(m->object) || is_handle(type) || !is_object(type) || !(can_make(type) || (e == t->named && own_blocks(type, &blocks)))) return -1;
                *own = true;
                *p = made_here(t->level);
                return call_of(t, e, decl, NULL, type, m->args, m->arg_count, depth);
            }
            if (m && (!decl || iron_borrow_decl_is_foreign(decl)) && is_stage(m)) {
                *own = true;
                *p = made_here(t->level);
                return is_list(type) && !is_view(type) && !is_handle(type) ? stage(t, m, depth) : -1;
            }
            if (m && (!decl || iron_borrow_decl_is_foreign(decl)) && m->method && !m->moves_binding && !m->moves_payload && !m->moves_match_result) {
                if (named_type(m->object)) {   /* (`Map()`, as it is written inside) */
                    *own = true;
                    *p = made_here(t->level);
                    return is_table(type) && !is_handle(type) && !m->arg_count && strcmp(m->method, "new") == 0 ? construct(t, e, type, NULL, 0, depth) : -1;
                }
                if (is_view(type)) return view_of(t, m, p, depth);
                const Iron_Type *on = type_of(without_address(m->object));
                if (strcmp(m->method, "copy") == 0 && !m->arg_count && on && on->kind == type->kind) {
                    int of = made_of(t, m->object, NULL, p, own, depth + 1);
                    if (of < 0 || is_handle(type) || *own) return of;
                    *own = true;
                    *p = made_here(t->level);
                    return can_make(type) ? op_of(t, OP_LEND, of, OWN_COPY, type) : -1;
                }
                if (!is_table(on) || strcmp(m->method, "get") != 0) return -1;
                int of = table_method(t, m, p, depth);
                return of >= 0 && step_to(p, ELEMENT, type) ? of : -1;
            }
            if (e != t->named && has_blocks(type) && !refers(type)) return -1;   /* (it ends here) */
            t->named = NULL;
            int of = c ? call(t, e, depth + 1) : method(t, e, depth + 1);
            if (of < 0 || t->ops[of].kind != OP_CALL) return -1;
            Function *f = &t->functions[t->ops[of].a];
            if (!f->read && !refers(type)) {   /* (function_of sees that it is so) */
                f->taken_as_own = *own = true;
                *p = made_here(t->level);
                return of;
            }
            if (!f->read) {   /* it returns a handle, and calls itself for one */
                if (!is_handle(type) || has_blocks(type) || (!f->gives_way && e != t->returned) || f->gives.anywhere) return -1;
                if (!f->gives_way) {
                    f->same = true;
                    *p = (Path){ .level = NO_LEVEL };
                    return of;
                }
                f->taken = true;
                f->took = *p = f->gives;
                p->level = t->level;
                return of;
            }
            if (!f->gives_way) return -1;
            *p = f->gives;
            if (!p->sym && refers(type) && has_blocks(type)) return -1;   /* (it may be the last handle) */
            p->level = t->level;
            *own = !refers(type);
            return of;
        }
        default: {
            if (type->kind == IRON_TYPE_TUPLE) return -1;
            int cell = cell_of(t, e, p, depth);
            return cell < 0 || t->ops[cell].kind == OP_LOCAL ? cell : op_of(t, OP_LOAD, cell, -1, type);
        }
    }
}

/* A call of a method. */
static int method(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)e;
    const Iron_Node *decl = iron_borrow_call_target(t->table, e);
    if (decl && !iron_borrow_decl_is_foreign(decl))
        return m->moves_binding || m->moves_payload || m->moves_match_result ? -1
               : call_of(t, e, decl, named_type(m->object) ? NULL : m->object, NULL, m->args, m->arg_count, depth);
    const Iron_Type *type = type_of(without_address(m->object));
    if (!decl && m->method && is_object(type) && !named_type(m->object)) {   /* `d.f(k)`, a function in a field */
        const Iron_ObjectDecl *od = (is_handle(type) ? type->rc.inner : type)->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *is = f->resolved_type ? f->resolved_type : f->field_type_cached;
            if (!f->name || strcmp(f->name, m->method) != 0 || !is_function(is)) continue;
            Path p;
            const int of = place_of(t, m->object, &p, depth);
            if (of < 0 || !step_to(&p, f->name, is)) return -1;
            const int cell = add(t, (Op){ .kind = OP_FIELD, .a = of, .b = -1, .c = -1, .n = name_at(t, f->name), .type = is });
            return call_value(t, e, op_of(t, OP_LOAD, cell, -1, NULL), m->args, m->arg_count, depth);
        }
    }
    if (m->method && is_stage(m)) {
        const bool each = strcmp(m->method, "forEach") == 0;
        return each || (m->arg_count == 2 && is_scalar(type_of(e))) ? stage(t, m, depth) : -1;
    }
    if (m->method && is_list(type) && !is_view(type)) {   /* `m.values().sum()`: all of them, in any order */
        const Iron_Node *in = without_address(m->object);
        const Iron_MethodCallExpr *of = in->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)in : NULL;
        const Iron_ListMethod is = iron_turn_list_method(m->method, m->arg_count);
        const bool keys = of && of->method && strcmp(of->method, "keys") == 0, values = of && of->method && strcmp(of->method, "values") == 0;
        const Iron_Type *on = of ? type_of(without_address(of->object)) : NULL;
        if ((keys || values) && !of->arg_count && is_table(on) && !named_type(of->object)) {
            Path p;
            if ((is != IRON_LIST_LEN && is != IRON_LIST_SUM) || (is == IRON_LIST_SUM && !is_scalar(type_of(e)))) return -1;
            int table = place_of(t, of->object, &p, depth);
            const TableMethod what = is == IRON_LIST_LEN ? TABLE_LEN : keys ? TABLE_SUM_KEYS : TABLE_SUM_VALUES;
            return table < 0 ? -1 : add(t, (Op){ .kind = OP_TABLE, .a = table, .b = -1, .c = -1, .n = what, .type = elem_of(type) });
        }
    }
    if (is_view(type) && m->intrinsic == IRON_INTR_VIEW_LEN && !m->arg_count && is_rows(type, 0)) {
        Path p;
        int of = place_of(t, m->object, &p, depth);
        return of < 0 ? -1 : add(t, (Op){ .kind = OP_LIST, .a = of, .b = -1, .c = -1, .n = IRON_LIST_LEN, .type = elem_of(type) });
    }
    if (m->method && is_table(type) && !named_type(m->object)) {
        Path p;
        const bool gives = strcmp(m->method, "get") == 0 || strcmp(m->method, "get_or") == 0;
        return gives && !is_scalar(type_of(e)) ? -1 : table_method(t, m, &p, depth);
    }
    if (!m->method || iron_builtin_receiver_use(type, m->method) == IRON_RECEIVER_UNKNOWN) return -1;
    Iron_ListMethod is = iron_turn_list_method(m->method, m->arg_count);
    if (is != IRON_LIST_OTHER && !is_view(type) && (is_list(type) || (is == IRON_LIST_LEN && is_rows(type, 0)))) {
        const bool write = LIST_METHODS[is].writes;
        int given[2] = { -1, -1 }, before;
        Path p;
        if ((is == IRON_LIST_POP || is == IRON_LIST_REMOVE || is == IRON_LIST_SUM) && !is_scalar(type_of(e))) return -1;
        if (LIST_METHODS[is].longer && is_fixed(type)) return -1;
        const int of = place_of(t, m->object, &p, depth);
        before = t->writes;
        for (int i = 0; of >= 0 && i < m->arg_count; i++) {
            given[i] = is_scalar(type_of(m->args[i])) ? expression(t, m->args[i], depth + 1) : -1;
            if (given[i] < 0) return -1;
        }
        if (of >= 0 && t->writes > before && !picked_at_once(m->object, 0)) return -1;
        if (of >= 0) {
            if (write) writes(t, &p, true);
            return add(t, (Op){ .kind = OP_LIST, .a = of, .b = given[0], .c = given[1], .n = is, .type = elem_of(type) });
        }
    }
    if (is == IRON_LIST_PUSH && !is_view(type) && !is_list(type) && is_rows(type, 0) && !is_fixed(type)) {   /* one that the loop made: what it left in another is not told */
        Path p;
        const int of = place_of(t, m->object, &p, depth), before = t->writes;
        if (of < 0 || p.sym || p.anywhere || p.level == NO_LEVEL) return -1;
        const int in = kept_value(t, m->args[0], elem_of(type), depth + 1);
        if (in < 0 || (t->writes > before && !picked_at_once(m->object, 0))) return -1;
        writes(t, &p, true);
        return op_of(t, OP_PUSH, of, in, elem_of(type));
    }
    Parts parts = NO_PARTS;
    return is == IRON_LIST_LEN && only_read(t, m->object, &parts, depth)
               ? op_of(t, OP_UNKNOWN, -1, parts.first, NULL) : -1;
}

static int operation(Iron_TurnNumbers *t, const Iron_Node *e, int depth);

/* The operation; -1 when it is none of these. The loop is not read then, so
 * nothing else in it is: an index is tried in two ways (only_read), and what
 * is in it would be in twice as many at each step in. */
static int expression(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    int of = t->failed || !e || depth > NESTED_MAX ? -1 : operation(t, e, depth);
    t->failed |= of < 0;
    return of;
}

static int operation(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    const Iron_Type *type = type_of(e);
    const int variant = variant_of(e);
    if (variant >= 0) return add(t, (Op){ .kind = OP_CONST, .n = variant });
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: {
            long long n;
            if (!iron_turn_literal(((const Iron_IntLit *)e)->value, &n) || !iron_turn_fits(type, n)) return op_of(t, OP_UNKNOWN, -1, -1, NULL);
            return add(t, (Op){ .kind = OP_CONST, .n = n });
        }
        case IRON_NODE_BOOL_LIT: return add(t, (Op){ .kind = OP_CONST, .n = ((const Iron_BoolLit *)e)->value });
        case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT: return op_of(t, OP_UNKNOWN, -1, -1, NULL);
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *s = (const Iron_InterpString *)e;
            Parts parts = NO_PARTS;
            for (int i = 0; i < s->part_count; i++) {
                int of = is_scalar(type_of(s->parts[i])) ? expression(t, s->parts[i], depth + 1) : -1;
                if (of < 0) return -1;
                part(t, &parts, of);
            }
            return op_of(t, OP_UNKNOWN, -1, parts.first, NULL);
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = name_of(e);
            if (!sym || !is_scalar(type)) return -1;
            int at = local_of(t, sym);
            Path p;
            if (at >= 0 && !t->locals[at].leads) return op_of(t, OP_LOCAL, at, -1, NULL);
            int cell = cell_of(t, e, &p, depth);
            return cell < 0 ? -1 : op_of(t, OP_LOAD, cell, -1, NULL);
        }
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: {
            Parts parts = NO_PARTS;
            Path p;
            if (!is_scalar(type)) return -1;
            int cell = cell_of(t, e, &p, depth);
            if (cell >= 0) return op_of(t, OP_LOAD, cell, -1, NULL);
            return only_read(t, e, &parts, depth) ? op_of(t, OP_UNKNOWN, -1, parts.first, NULL) : -1;
        }
        case IRON_NODE_METHOD_CALL: return is_handle(type) || has_blocks(type) ? -1 : method(t, e, depth);   /* (what it gives ends here) */
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            OpKind kind = u->op == (Iron_OpKind)IRON_TOK_MINUS ? OP_MINUS : u->op == (Iron_OpKind)IRON_TOK_NOT ? OP_NOT
                        : u->op == (Iron_OpKind)IRON_TOK_TILDE ? OP_TILDE : OP_UNKNOWN;
            int of = kind == OP_UNKNOWN || !is_scalar(type) ? -1 : expression(t, u->operand, depth + 1);
            return of < 0 ? -1 : op_of(t, kind, of, -1, type);
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (!is_scalar(type_of(b->left)) || !is_scalar(type_of(b->right))) return -1;
            int left = expression(t, b->left, depth + 1), right = left < 0 ? -1 : expression(t, b->right, depth + 1);
            if (right < 0) return -1;
            if (b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR)
                return op_of(t, b->op == (Iron_OpKind)IRON_TOK_AND ? OP_AND : OP_OR, left, right, type);
            return add(t, (Op){ .kind = OP_BINARY, .a = left, .b = right, .c = -1, .n = (long long)b->op, .type = type });
        }
        case IRON_NODE_CALL: return is_handle(type) || has_blocks(type) ? -1 : call(t, e, depth);
        default: return -1;
    }
}

/* The variable, the field or the element is given the value. The value comes
 * first and then what is in the place, once (manual 7.5.1). */
static int set(Iron_TurnNumbers *t, const Iron_Node *target, int value, int depth) {
    target = without_address(target);
    if (!target || !is_scalar(type_of(target))) return -1;
    const Iron_Symbol *sym = name_of(target);
    int at = sym ? local_of(t, sym) : -1;
    bool lent = sym && sym->decl_node->kind == IRON_NODE_PARAM && ((const Iron_Param *)sym->decl_node)->is_var;   /* to the function that has the loop */
    if (sym && sym->decl_node->kind != IRON_NODE_VAR_DECL && !lent && !(at >= 0 && t->locals[at].leads)) return -1;
    if (at >= 0 && !t->locals[at].leads) {
        if (t->in_stage && at < t->own_names) t->writes++, t->made_writes[t->level]++;   /* an expression does it: `xs[f()] += 1` */
        return op_of(t, OP_SET, at, value, NULL);
    }
    Path p;
    int cell = cell_of(t, target, &p, depth + 1);
    if (cell < 0) return -1;
    bool list = p.last_picked;
    if (list && p.sym) p.steps--;
    writes(t, &p, list || (lent && !p.steps));   /* (it may be an element of a list) */
    return op_of(t, OP_STORE, cell, value, type_of(target));
}

/* All that is in the object is a number (or a string). */
static bool is_numbers(const Iron_Type *t) {
    const Iron_ObjectDecl *od = is_object(t) && !is_handle(t) ? t->object.decl : NULL;
    if (!od || !plain_copy(t, 0)) return false;
    for (int i = 0; i < od->field_count; i++)
        if (!is_scalar(((const Iron_Field *)od->fields[i])->resolved_type)) return false;
    return true;
}

/* An object, a list or a handle is put where one was. In an `init` that is a
 * field of the new object, which nothing was in. Anywhere else it is one of
 * nothing but numbers, and these are what changes. */
static int set_thing(Iron_TurnNumbers *t, const Iron_AssignStmt *a, int depth) {
    const Iron_Node *target = without_address(a->target);
    const Iron_Type *type = type_of(target);
    if (a->op != (Iron_OpKind)IRON_TOK_ASSIGN || !target || !type || !is_thing(type) || is_view(type)) return -1;
    const Iron_MethodDecl *m = t->function && t->functions[t->function].decl->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)t->functions[t->function].decl : NULL;
    const Iron_Symbol *self = target->kind == IRON_NODE_FIELD_ACCESS ? name_of(((const Iron_FieldAccess *)target)->object) : NULL;
    Path p;
    if (m && m->is_init && self && local_of(t, self) == 0 && !t->around) {
        int of = kept_value(t, a->value, type, depth + 1), cell = of < 0 ? -1 : cell_of(t, target, &p, depth + 1);
        if (cell < 0) return -1;
        writes(t, &p, false);
        return op_of(t, OP_LINK, cell, of, type);
    }
    const bool list = type->kind == IRON_TYPE_ARRAY && is_list(type) && !type->array.is_bounded;
    if (!list && !is_numbers(type)) return -1;
    bool own;
    Path from;
    int of = made_of(t, a->value, type, &from, &own, depth + 1);
    if (of < 0 || (list && !own && !is_fixed(type))) return -1;
    if (!own) of = op_of(t, OP_LEND, of, LENT_COPY, type);
    int to = place_of(t, target, &p, depth + 1);
    if (to < 0) return -1;
    if (list || !p.sym) writes(t, &p, list);
    for (int i = 0; !list && p.sym && i < type->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)type->object.decl->fields[i];
        Path in = p;
        if (!step_to(&in, f->name, f->resolved_type)) return -1;
        writes(t, &in, false);
    }
    return op_of(t, OP_REPLACE, to, of, type);
}

/* `self.kind = Kind.Red` in an `init`: nothing is told of it. */
static bool carries(const Iron_TurnNumbers *t, const Iron_AssignStmt *a) {
    const Iron_Node *target = without_address(a->target);
    const Iron_Node *in = t->function ? t->functions[t->function].decl : NULL;
    if (a->op != (Iron_OpKind)IRON_TOK_ASSIGN || !in || in->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)in)->is_init) return false;
    const Iron_Symbol *self = target && target->kind == IRON_NODE_FIELD_ACCESS ? name_of(((const Iron_FieldAccess *)target)->object) : NULL;
    return self && local_of(t, self) == 0 && !t->around && is_carried(type_of(target)) && (is_function(type_of(target)) || is_plain_carried(without_address(a->value)));
}

/* `val (a, b) = two(k)` */
static bool taken_apart(Iron_TurnNumbers *t, const Iron_ValDecl *val, int *op, int depth) {
    const Iron_Type *type = type_of(val->init);
    Path p;
    bool own;
    if (!type || type->kind != IRON_TYPE_TUPLE || type->tuple.elem_count != val->binding_count || val->binding_count > TUPLE_MAX || !can_make(type)) return false;
    int of = made_of(t, val->init, NULL, &p, &own, depth + 1);
    if (of < 0 || !own) return false;
    Parts parts = NO_PARTS;
    int all = new_local(t, (const Iron_Node *)val, "");
    part(t, &parts, op_of(t, OP_SET, all, of, NULL));
    for (int i = 0; i < val->binding_count; i++) {
        const Iron_Type *is = type->tuple.elem_types[i];
        if (!val->binding_names || !val->binding_names[i]) continue;
        int from = add(t, (Op){ .kind = OP_FIELD, .a = op_of(t, OP_LOCAL, all, -1, type), .b = -1, .c = -1, .n = name_at(t, PARTS[i]), .type = is });
        int slot = new_local(t, (const Iron_Node *)val, val->binding_names[i]);
        if (!is_scalar(is)) {
            Path in = p;
            if (!step_to(&in, PARTS[i], is)) return false;
            t->locals[slot].leads = true;
            t->locals[slot].own = !is_handle(is);
            t->locals[slot].at = in;
        }
        part(t, &parts, op_of(t, OP_SET, slot, op_of(t, OP_LOAD, from, -1, is), NULL));
    }
    *op = add(t, (Op){ .kind = OP_IF, .a = add(t, (Op){ .kind = OP_CONST, .n = 1 }), .b = parts.first, .c = -1 });
    return true;
}

/* A list or a map that has nothing but numbers in it, however deep: only a
 * write of a list or a map changes it. */
static bool only_numbers(const Iron_Type *t, int depth) {
    if (is_handle(t) || depth > PATH_MAX_STEPS) return false;
    if (is_table(t)) return !t->object.elem2 || is_scalar(t->object.elem2) || only_numbers(t->object.elem2, depth + 1);
    const Iron_Type *elem = elem_of(t);
    return elem && (is_scalar(elem) || only_numbers(elem, depth + 1));
}

static bool range_of(Iron_TurnNumbers *t, const Iron_ForStmt *f, int *from, int *to, int depth) {
    const Iron_CallExpr *c = f->iterable && f->iterable->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)f->iterable : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (!id || !id->name || strcmp(id->name, "range") != 0 || !id->resolved_sym || id->resolved_sym->decl_node || c->arg_count < 1 || c->arg_count > 2 ||
        f->is_comptime || f->is_parallel || !f->var_name || f->var_name2)
        return false;
    *from = c->arg_count == 2 ? expression(t, c->args[0], depth + 1) : add(t, (Op){ .kind = OP_CONST, .n = 0 });
    *to = *from < 0 ? -1 : expression(t, c->args[c->arg_count - 1], depth + 1);
    return *to >= 0;
}

static bool is_lent_name(const Iron_Symbol *sym) {
    return !sym || !sym->decl_node || (sym->decl_node->kind == IRON_NODE_PARAM && ((const Iron_Param *)sym->decl_node)->is_var);
}

/* What a loop over a map adds up in one place. The result is the same in any
 * order when the place is always changed in the same way and nothing else asks
 * what it holds. `by`: `+` (and `-`), `*`, `|`, `&`, `^`, `<` for the least and
 * `>` for the most, `%` for `n = (n + e) % mod`. `at`: the name; NULL for a field
 * or a `var` parameter, which another name may lead to. */
typedef struct { const Iron_Symbol *at; int by; long long mod; bool global; } Sum;
typedef struct { Sum *sums; const Iron_Node *loop; bool calm, hidden, fields; } CalmScan;

static bool same_name(const Iron_Symbol *a, const Iron_Symbol *b) { return a && b && a->decl_node == b->decl_node && strcmp(a->name, b->name) == 0; }

/* Does it name one of these? Then it is up to the order. Or may it do more than
 * to calculate? */
static bool calm_visit(Iron_Visitor *v, Iron_Node *n) {
    CalmScan *s = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = name_of(n);
        for (ptrdiff_t i = 0; sym && i < arrlen(s->sums); i++) s->calm &= !same_name(s->sums[i].at, sym);
        s->calm &= sym && !is_lent_name(sym) && !(s->hidden && is_global_name(sym));   /* (which may be a sum under another name) */
    } else if (n->kind == IRON_NODE_FIELD_ACCESS) {   /* `a.n` of the value of the entry */
        const Iron_Node *of = n;
        while (of && of->kind == IRON_NODE_FIELD_ACCESS) of = without_address(((const Iron_FieldAccess *)of)->object);
        const Iron_Symbol *sym = name_of(of);
        s->fields = true;
        s->calm &= sym && sym->decl_node == s->loop && is_scalar(type_of(n)) && !s->hidden;
        return false;   /* (done with what is in it) */
    } else if (n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->is_primitive_cast && ((const Iron_CallExpr *)n)->arg_count == 1) {
        iron_ast_walk(((const Iron_CallExpr *)n)->args[0], v);
        return false;
    } else if (n->kind != IRON_NODE_INT_LIT && n->kind != IRON_NODE_BOOL_LIT && n->kind != IRON_NODE_BINARY && n->kind != IRON_NODE_UNARY) {
        s->calm = false;
    }
    return s->calm;
}

static bool is_calm(CalmScan *c, const Iron_Node *e) {
    Iron_Visitor v = { c, calm_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return e && c->calm;
}

static const Iron_BinaryExpr *binary_of(const Iron_Node *e, int op) {
    e = without_address(e);
    return e && e->kind == IRON_NODE_BINARY && ((const Iron_BinaryExpr *)e)->op == (Iron_OpKind)op ? (const Iron_BinaryExpr *)e : NULL;
}

/* `n + e` or `e + n`: which one is not `n`. */
static const Iron_Node *other_than(const Iron_Symbol *n, const Iron_Node *a, const Iron_Node *b) {
    return same_name(name_of(without_address(a)), n) ? b : same_name(name_of(without_address(b)), n) ? a : NULL;
}

/* `n = (n + e) % mod`: what is added. */
static const Iron_Node *wraps_at(const Iron_AssignStmt *a, long long *mod) {
    const Iron_Symbol *n = name_of(without_address(a->target));
    const Iron_BinaryExpr *all = n && a->op == (Iron_OpKind)IRON_TOK_ASSIGN ? binary_of(a->value, IRON_TOK_PERCENT) : NULL;
    const Iron_BinaryExpr *sum = all ? binary_of(all->left, IRON_TOK_PLUS) : NULL;
    if (!sum || !all->right || all->right->kind != IRON_NODE_INT_LIT || !iron_turn_literal(((const Iron_IntLit *)all->right)->value, mod) || *mod <= 0) return NULL;
    return other_than(n, sum->left, sum->right);
}

/* The one change that the statement makes, and what goes into it. */
static bool sum_of(const Iron_Node *s, Sum *sum, const Iron_Node **with) {
    if (s->kind == IRON_NODE_IF) {   /* `if v > n { n = v }` */
        const Iron_IfStmt *f = (const Iron_IfStmt *)s;
        const Iron_Node *in = f->body;
        while (in && in->kind == IRON_NODE_BLOCK && ((const Iron_Block *)in)->stmt_count == 1) in = ((const Iron_Block *)in)->stmts[0];
        const Iron_AssignStmt *a = in && in->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)in : NULL;
        const Iron_BinaryExpr *b = f->condition && f->condition->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)f->condition : NULL;
        const Iron_Symbol *n = a && a->op == (Iron_OpKind)IRON_TOK_ASSIGN ? name_of(without_address(a->target)) : NULL;
        const Iron_Symbol *v = a ? name_of(without_address(a->value)) : NULL;
        if (!n || !v || !b || f->elif_count || f->else_body || f->is_comptime) return false;
        const Iron_Symbol *left = name_of(without_address(b->left)), *right = name_of(without_address(b->right));
        const bool less = b->op == (Iron_OpKind)IRON_TOK_LESS || b->op == (Iron_OpKind)IRON_TOK_LESS_EQ;
        const bool more = b->op == (Iron_OpKind)IRON_TOK_GREATER || b->op == (Iron_OpKind)IRON_TOK_GREATER_EQ;
        const bool first = same_name(left, v) && same_name(right, n);
        if (!(less || more) || !(first || (same_name(left, n) && same_name(right, v)))) return false;
        *sum = (Sum){ .at = n, .by = first == less ? IRON_TOK_LESS : IRON_TOK_GREATER };
        *with = a->value;
        return true;
    }
    const Iron_AssignStmt *a = s->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)s : NULL;
    if (!a) return false;
    *sum = (Sum){ .at = name_of(without_address(a->target)) };
    *with = a->value;
    if (a->op != (Iron_OpKind)IRON_TOK_ASSIGN) {
        sum->by = iron_turn_plain_operator(a->op);
        if (sum->by == IRON_TOK_MINUS) sum->by = IRON_TOK_PLUS;
        return sum->by == IRON_TOK_PLUS || sum->by == IRON_TOK_STAR || sum->by == IRON_TOK_PIPE || sum->by == IRON_TOK_AMP || sum->by == IRON_TOK_CARET;
    }
    if (!sum->at) return false;
    const Iron_BinaryExpr *b = binary_of(a->value, IRON_TOK_PLUS);
    const Iron_CallExpr *c = a->value && a->value->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)a->value : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT && c->arg_count == 2 && !c->desugared ? (const Iron_Ident *)c->callee : NULL;
    if (b) {
        sum->by = IRON_TOK_PLUS;
        *with = other_than(sum->at, b->left, b->right);
    } else if (id && id->name && id->resolved_sym && !id->resolved_sym->decl_node && (strcmp(id->name, "min") == 0 || strcmp(id->name, "max") == 0)) {
        sum->by = strcmp(id->name, "min") == 0 ? IRON_TOK_LESS : IRON_TOK_GREATER;
        *with = other_than(sum->at, c->args[0], c->args[1]);
    } else {
        sum->by = IRON_TOK_PERCENT;
        *with = wraps_at(a, &sum->mod);
    }
    return *with != NULL;
}

/* `n += e` and `if` around such: the places that are added to (`sums`), and then
 * (`check`) whether nothing else asks what they hold. */
static bool any_order(const Iron_Node *s, CalmScan *c, bool check, int depth) {
    if (!s) return true;
    if (depth > NESTED_MAX) return false;
    if (s->kind == IRON_NODE_BLOCK) {
        const Iron_Block *b = (const Iron_Block *)s;
        for (int i = 0; i < b->stmt_count; i++)
            if (!any_order(b->stmts[i], c, check, depth + 1)) return false;
        return true;
    }
    Sum sum;
    const Iron_Node *with;
    if (sum_of(s, &sum, &with)) {
        if (check) return is_calm(c, with);
        const Iron_Node *to = without_address(s->kind == IRON_NODE_IF ? with : ((const Iron_AssignStmt *)s)->target);
        if (!iron_type_is_integer(type_of(to))) return false;
        if (sum.at && is_lent_name(sum.at)) {
            sum.at = NULL;
        } else if (sum.at) {
            sum.global = is_global_name(sum.at);
        } else {
            while (to && to->kind == IRON_NODE_FIELD_ACCESS) to = without_address(((const Iron_FieldAccess *)to)->object);
            if (!name_of(to)) return false;
        }
        c->hidden |= !sum.at;
        arrput(c->sums, sum);
        return true;
    }
    if (s->kind != IRON_NODE_IF) return false;
    const Iron_IfStmt *f = (const Iron_IfStmt *)s;
    if (f->is_comptime || (check && !is_calm(c, f->condition))) return false;
    for (int i = 0; i < f->elif_count; i++)
        if ((check && !is_calm(c, f->elif_conds[i])) || !any_order(f->elif_bodies[i], c, check, depth + 1)) return false;
    return any_order(f->body, c, check, depth + 1) && any_order(f->else_body, c, check, depth + 1);
}

/* Is each place changed in one way? Two of them may be one place when neither
 * is a name of this function. */
static bool one_way(const CalmScan *c) {
    for (ptrdiff_t i = 0; i < arrlen(c->sums); i++)
        for (ptrdiff_t k = 0; k < i; k++) {
            const Sum *a = &c->sums[i], *b = &c->sums[k];
            const bool may_be_one = a->at && b->at ? same_name(a->at, b->at) : (!a->at || a->global) && (!b->at || b->global);
            if (may_be_one && (a->by != b->by || a->mod != b->mod)) return false;
        }
    return true;
}

/* `for (k, v) in m`, `for k in m.keys()` or `for v in m.values()`, when it is all
 * the same in which order they come: the language does not say it. */
static bool over_entries(Iron_TurnNumbers *t, const Iron_ForStmt *f, int *op, int depth) {
    const Iron_Node *it = without_address(f->iterable);
    const Iron_MethodCallExpr *m = it && it->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)it : NULL;
    const bool keys = m && m->method && !m->arg_count && strcmp(m->method, "keys") == 0, values = m && m->method && !m->arg_count && strcmp(m->method, "values") == 0;
    if (keys || values) it = without_address(m->object);
    const Iron_Type *type = type_of(it), *table = is_handle(type) ? type->rc.inner : type;
    if (!is_table(type) || named_type(it) || f->is_comptime || f->is_parallel || !f->var_name || (f->var_name2 && (keys || values)) ||
        ((values || f->var_name2) && !is_scalar(table->object.elem2) && !(is_object(table->object.elem2) && (is_handle(table->object.elem2) || plain_copy(table->object.elem2, 0)))))
        return false;
    CalmScan c = { .sums = NULL, .calm = true, .loop = (const Iron_Node *)f };
    const bool calm = any_order(f->body, &c, false, 0) && one_way(&c) && any_order(f->body, &c, true, 0);
    arrfree(c.sums);
    Path p;
    int of = calm ? place_of(t, it, &p, depth) : -1;
    if (of < 0) return false;
    const int one = new_local(t, (const Iron_Node *)f, f->var_name), two = f->var_name2 ? new_local(t, (const Iron_Node *)f, f->var_name2) : -1;
    const int entry = values ? one : two;
    if (entry >= 0 && !is_scalar(table->object.elem2)) {
        if (!step_to(&p, ELEMENT, table->object.elem2)) return false;
        t->locals[entry].leads = true;
        t->locals[entry].at = p;
    }
    t->around++, t->any_order++;
    const int body = statements(t, f->body, depth + 1);
    t->around--, t->any_order--;
    if (body == -2) return false;
    *op = add(t, (Op){ .kind = OP_ENTRIES, .a = values ? -1 : one, .b = of, .c = values ? one : two, .n = body, .type = table });
    return true;
}

/* Runs the block of the object that the name has. */
static int block_of(Iron_TurnNumbers *t, const Iron_MethodDecl *m, int slot, const Iron_Type *type, int depth) {
    const bool first = iron_method_recv_count(m) > 0;
    const char *name = first ? ((const Iron_Param *)m->params[0])->name : "self";
    if (!name) return -1;
    Local *given = NULL;
    arrput(given, ((Local){ .decl = first ? m->params[0] : (const Iron_Node *)m, .name = name, .leads = true, .at = t->locals[slot].at }));
    const int fn = function_of(t, (const Iron_Node *)m, m->body, given, depth + 1);
    return fn < 0 ? -1 : op_of(t, OP_DO, add(t, (Op){ .kind = OP_CALL, .a = fn, .b = op_of(t, OP_LOCAL, slot, -1, type), .c = -1 }), -1, NULL);
}

static bool init_makes(const Iron_Node *init) { return without_address(init)->kind == IRON_NODE_RC; }

/* `val d = D(k)`, `val d = shared D(k)`, or `val e = d`, which is a copy: of a type with a `drop` or a
 * `copy` block. */
static bool names_ending(Iron_TurnNumbers *t, const Iron_Node *s, const char *name, const Iron_Node *init, const Iron_Type *type, const Blocks *b, int *op, int depth) {
    init = without_address(init);
    const bool copies = init->kind == IRON_NODE_IDENT;
    if (copies && (type->object.decl->is_nocopy || !b->flat)) return false;
    Local in = { .leads = true };
    t->named = init;
    int of = made_of(t, init, type, &in.at, &in.own, depth + 1);
    t->named = NULL;
    if (of < 0 || in.own == copies) return false;
    if (copies) in.at = made_here(t->level);
    const int slot = new_local(t, s, name);
    t->locals[slot].leads = true;
    t->locals[slot].at = in.at;
    t->locals[slot].ends = b->drop && !b->copy && !is_handle(type);
    Parts parts = NO_PARTS;
    part(t, &parts, op_of(t, OP_SET, slot, op_of(t, OP_LEND, of, copies ? LENT_COPY : 0, type), NULL));
    if (copies && b->copy) {
        const int block = block_of(t, b->copy, slot, type, depth);
        if (block < 0) return false;
        part(t, &parts, block);
    }
    if (b->drop) {
        const int block = block_of(t, b->drop, slot, type, depth);
        if (block < 0) return false;
        arrput(t->ends, op_of(t, OP_ENDS, slot, block, NULL));
    }
    *op = parts.first == parts.last ? parts.first : add(t, (Op){ .kind = OP_IF, .a = add(t, (Op){ .kind = OP_CONST, .n = 1 }), .b = parts.first, .c = -1 });
    return true;
}

/* `match k { 1 -> .., Kind.Red -> .., else -> .. }` of a number or of an enum
 * without a payload. */
static bool match(Iron_TurnNumbers *t, const Iron_MatchStmt *m, int *op, int depth) {
    const Iron_Type *type = type_of(without_address(m->subject));
    if (m->is_comptime || !(iron_turn_is_choice(type) || iron_type_is_integer(type))) return false;
    const int is = expression(t, m->subject, depth + 1);
    if (is < 0) return false;
    const int slot = new_local(t, (const Iron_Node *)m, "");
    Parts parts = NO_PARTS;
    part(t, &parts, op_of(t, OP_SET, slot, is, NULL));
    int last = -1;
    for (int i = 0; i < m->case_count; i++) {
        const Iron_MatchCase *c = m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE ? (const Iron_MatchCase *)m->cases[i] : NULL;
        const Iron_Node *p = c ? c->pattern : NULL;
        const Iron_Pattern *variant = p && p->kind == IRON_NODE_PATTERN ? (const Iron_Pattern *)p : NULL;
        int one = -1;
        if (variant && iron_turn_is_choice(type) && !variant->binding_count) {
            const int at = iron_turn_variant(type, variant->variant_name);
            one = at < 0 ? -1 : add(t, (Op){ .kind = OP_CONST, .n = at });
        } else if (p && !variant) {
            const Iron_Node *in = p->kind == IRON_NODE_UNARY ? ((const Iron_UnaryExpr *)p)->operand : p;
            one = variant_of(p) >= 0 || (in && in->kind == IRON_NODE_INT_LIT) ? expression(t, p, depth + 1) : -1;
        }
        const int body = one < 0 ? -2 : statements(t, c->body, depth + 1);
        if (body == -2) return false;
        const int cond = add(t, (Op){ .kind = OP_BINARY, .a = op_of(t, OP_LOCAL, slot, -1, NULL), .b = one, .c = -1, .n = IRON_TOK_EQUALS });
        const int next = op_of(t, OP_IF, cond, body, NULL);
        if (last < 0) part(t, &parts, next);
        else t->ops[last].c = next;
        last = next;
    }
    const int other = statements(t, m->else_body, depth + 1);
    if (other == -2) return false;
    if (last < 0) part(t, &parts, op_of(t, OP_IF, add(t, (Op){ .kind = OP_CONST, .n = 1 }), other, NULL));
    else t->ops[last].c = other;
    *op = add(t, (Op){ .kind = OP_IF, .a = add(t, (Op){ .kind = OP_CONST, .n = 1 }), .b = parts.first, .c = -1 });
    return true;
}

/* Reads the statement; false when it is none of these. `op`: -1 when there
 * is nothing to do. */
static bool statement(Iron_TurnNumbers *t, const Iron_Node *s, int *op, int depth) {
    *op = -1;
    if (!s) return true;
    if (depth > NESTED_MAX) return false;
    switch ((int)s->kind) {
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: {
            const Iron_ValDecl *val = s->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)s : NULL;
            const Iron_VarDecl *var = val ? NULL : (const Iron_VarDecl *)s;
            const Iron_Node *init = val ? val->init : var->init;
            const char *name = val ? val->name : var->name;
            const Iron_Type *type = val ? val->declared_type : var->declared_type;
            if (val && val->binding_count) return init && taken_apart(t, val, op, depth);
            if (!name || !init) return false;
            if (val && init->kind == IRON_NODE_LAMBDA) {   /* (written_here) */
                if (captures_ending((const Iron_LambdaExpr *)init)) return false;
                (void)new_local(t, s, name);
                return true;
            }
            const Iron_Type *is = type_of(without_address(init));
            if (val && is_function(is)) {   /* `val g = twice` */
                const int which = function_value(t, without_address(init));
                if (which < 0) return false;
                *op = op_of(t, OP_SET, new_local(t, s, name), which, NULL);
                return true;
            }
            Blocks blocks;
            if (is_object(is) && (!type || type->kind == is->kind) && (!is_handle(is) || init_makes(init)) && own_blocks(is_handle(is) ? is->rc.inner : is, &blocks)) return names_ending(t, s, name, init, is, &blocks, op, depth);
            if (is_thing(is) && (!type || type->kind == is->kind)) {
                /* A handle to it, a view, a copy, or what was made for it. */
                Local in = { .leads = true };
                int of = made_of(t, init, type, &in.at, &in.own, depth + 1);
                if (of < 0 || (!refers(is) && !in.own && !plain_copy(is, 0))) return false;
                int slot = new_local(t, s, name);
                t->locals[slot].leads = true;
                t->locals[slot].own = in.own;
                t->locals[slot].at = in.at;
                *op = op_of(t, OP_SET, slot, op_of(t, OP_LEND, of, refers(is) || in.own ? 0 : LENT_COPY, is), NULL);
                return true;
            }
            if (!is_scalar(type_of(init)) || (type && !is_scalar(type))) return false;
            int value = expression(t, init, depth + 1);
            if (value < 0) return false;
            *op = op_of(t, OP_SET, new_local(t, s, name), value, NULL);
            return true;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)s;
            const int before = t->writes;
            if (is_thing(type_of(without_address(a->value)))) {
                *op = set_thing(t, a, depth);
                return *op >= 0;
            }
            if (carries(t, a)) {
                if (!is_function(type_of(without_address(a->target)))) return true;
                Path p;
                const int is = function_value(t, without_address(a->value)), cell = is < 0 ? -1 : cell_of(t, a->target, &p, depth + 1);
                if (cell < 0) return false;
                *op = op_of(t, OP_STORE, cell, is, NULL);
                return true;
            }
            long long mod;
            const Iron_Node *with = t->any_order ? wraps_at(a, &mod) : NULL;
            int value = !is_scalar(type_of(a->value)) ? -1 : expression(t, with ? with : a->value, depth + 1);
            if (value < 0) return false;
            if (with) {
                const int old = expression(t, a->target, depth + 1);
                if (old < 0) return false;
                value = add(t, (Op){ .kind = OP_WRAPS, .a = old, .b = value, .c = -1, .n = mod, .type = type_of(((const Iron_BinaryExpr *)without_address(a->value))->left) });
            }
            if (a->op != (Iron_OpKind)IRON_TOK_ASSIGN) {
                const int by = iron_turn_plain_operator(a->op), within = t->writes;
                const bool place = !name_of(without_address(a->target));
                if (place && by != IRON_TOK_EOF) {
                    /* What is there is read before the value, and the place is
                     * asked before both. When the value writes something, it
                     * must be the same place after it: #4035. */
                    Path p;
                    const int cell = cell_of(t, a->target, &p, depth + 1);
                    const bool finds = t->writes != within;   /* (`xs[f()] += 1`) */
                    if (cell < 0 || (finds && within != before)) return false;
                    if (finds || within != before) {
                        *op = set(t, a->target, value, depth);
                        if (*op < 0 || t->ops[*op].kind != OP_STORE) return false;
                        t->ops[*op].kind = OP_ADD;
                        t->ops[*op].c = finds;
                        t->ops[*op].n = by;
                        return true;
                    }
                }
                int old = expression(t, a->target, depth + 1);
                if (old < 0 || t->writes != within) return false;
                value = by == IRON_TOK_EOF ? op_of(t, OP_UNKNOWN, -1, value, NULL)
                                           : add(t, (Op){ .kind = OP_BINARY, .a = old, .b = value, .c = -1, .n = by, .type = type_of(a->target) });
            }
            *op = set(t, a->target, value, depth);
            return *op >= 0;
        }
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            if (f->is_comptime) return false;
            int cond = expression(t, f->condition, depth + 1), then = cond < 0 ? -2 : statements(t, f->body, depth + 1);
            if (then == -2) return false;
            *op = op_of(t, OP_IF, cond, then, NULL);
            int last = *op;
            for (int i = 0; i < f->elif_count; i++) {
                cond = expression(t, f->elif_conds[i], depth + 1);
                then = cond < 0 ? -2 : statements(t, f->elif_bodies[i], depth + 1);
                if (then == -2) return false;
                int next = op_of(t, OP_IF, cond, then, NULL);
                t->ops[last].c = next;
                last = next;
            }
            int other = statements(t, f->else_body, depth + 1);
            t->ops[last].c = other;
            return other != -2;
        }
        case IRON_NODE_WHILE: {
            const Iron_WhileStmt *w = (const Iron_WhileStmt *)s;
            int cond = expression(t, w->condition, depth + 1);
            t->around++;
            int body = cond < 0 ? -2 : statements(t, w->body, depth + 1);
            t->around--;
            if (body == -2) return false;
            t->endless = true;
            *op = op_of(t, OP_WHILE, cond, body, NULL);
            return true;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)s;
            int from, to;
            const Iron_Type *type = type_of(without_address(f->iterable)), *elem = elem_of(type);
            Path p;
            const int first = t->writes;
            if (over_entries(t, f, op, depth)) return true;
            int list = f->is_comptime || f->is_parallel || !f->var_name || f->var_name2 || !is_rows(type, 0) ? -1
                     : place_of(t, f->iterable, &p, depth);
            /* (what the first loop goes over was asked before) */
            if (list >= 0 && depth == 0 && (!p.sym || t->writes != first)) return false;
            if (list >= 0) {   /* (what it goes over when the list changes is not asked) */
                int item = new_local(t, s, f->var_name), before = t->writes, list_before = t->list_writes;
                bool leads = !is_scalar(elem), row = leads && !is_object(elem) && !is_handle(elem), copy = leads && !row && !is_handle(elem);
                if (leads) {
                    if (!step_to(&p, ELEMENT, elem) || (copy && !plain_copy(elem, 0))) return false;
                    t->locals[item].leads = true;
                    t->locals[item].at = p;
                }
                t->around++;
                int in = statements(t, f->body, depth + 1);
                t->around--;
                if (in == -2 || (row && (t->list_writes != list_before || (!only_numbers(elem, 0) && t->writes != before)))) return false;   /* (a list of a list is as it is, or as it was) */
                /* It goes over one of a fixed length as it was. What it goes
                 * over when another one changes is not asked (Node.looped),
                 * nor what the rounds before the first one here did. */
                bool as_it_was = is_fixed(type) && (copy ? t->writes != before : t->list_writes != list_before);
                if (as_it_was) list = op_of(t, OP_LEND, list, LENT_COPY, is_handle(type) ? type->rc.inner : type);
                if (depth == 0) {
                    t->from_start = as_it_was;
                    t->writes_lists = t->list_writes != list_before;
                }
                *op = add(t, (Op){ .kind = OP_EACH, .a = item, .b = list, .c = copy && t->writes != before, .n = in, .type = elem });
                return true;
            }
            if (!range_of(t, f, &from, &to, depth)) return false;
            int slot = new_local(t, s, f->var_name);
            t->around++;
            int body = statements(t, f->body, depth + 1);
            t->around--;
            if (body == -2) return false;
            *op = add(t, (Op){ .kind = OP_FOR, .a = slot, .b = from, .c = to, .n = body });
            return true;
        }
        case IRON_NODE_MATCH: return match(t, (const Iron_MatchStmt *)s, op, depth);
        case IRON_NODE_BLOCK: {
            /* (its statements in the place of one) */
            int first = statements(t, s, depth + 1);
            if (first == -2) return false;
            *op = add(t, (Op){ .kind = OP_IF, .a = add(t, (Op){ .kind = OP_CONST, .n = 1 }), .b = first, .c = -1 });
            return true;
        }
        case IRON_NODE_BREAK:    *op = op_of(t, OP_BREAK, -1, -1, NULL); return true;
        case IRON_NODE_CONTINUE: *op = op_of(t, OP_CONTINUE, -1, -1, NULL); return true;
        case IRON_NODE_RETURN: {
            const Iron_Node *value = ((const Iron_ReturnStmt *)s)->value;
            const Iron_Type *is = value ? type_of(without_address(value)) : NULL;
            if (t->function && !t->in_stage && is && !is_view(is) && (is_thing(is) || is->kind == IRON_TYPE_TUPLE)) {
                Path p;
                bool own;
                int to;
                const Iron_Symbol *sym = name_of(without_address(value));
                const int name = sym ? local_of(t, sym) : -1;
                if (is_handle(is) && has_blocks(is) && name >= 0) return false;   /* (it may be the last one) */
                if (name >= 0 && t->locals[name].ends) {   /* it is the caller's now, and does not end here */
                    p = (Path){ .level = t->level };
                    own = true;
                    if (t->locals[name].at.sym || t->locals[name].at.anywhere) return false;
                    to = op_of(t, OP_TAKEN, name, -1, is);
                } else {
                    t->returned = t->named = without_address(value);
                    to = made_of(t, value, NULL, &p, &own, depth + 1);
                    t->returned = t->named = NULL;
                }
                if (to < 0) return false;
                if (!is_handle(is) && !own && !(sym && local_of(t, sym) >= 0 && t->locals[local_of(t, sym)].own)) {
                    if (!plain_copy(is, 0)) return false;
                    to = op_of(t, OP_LEND, to, LENT_COPY, is);
                }
                if (!is_handle(is)) p = (Path){ .level = t->level, .anywhere = !p.sym && p.anywhere };   /* (a copy, or its own) */
                Function *f = &t->functions[t->function];
                if (p.level == NO_LEVEL) {
                    *op = op_of(t, OP_RETURN, to, -1, NULL);
                    return true;
                }
                if (f->gives_way && !p.sym && !f->gives.sym) p.anywhere |= f->gives.anywhere;
                else if (f->gives_way && !same_path(&f->gives, &p)) return false;
                f->gives_way = true;
                f->gives = p;
                *op = op_of(t, OP_RETURN, to, -1, NULL);
                return true;
            }
            if ((!t->function && !t->in_stage) || (value && !is_scalar(type_of(value)))) return false;   /* (of the function that has the loop) */
            int of = value ? expression(t, value, depth + 1) : op_of(t, OP_UNKNOWN, -1, -1, NULL);
            if (of < 0) return false;
            *op = op_of(t, OP_RETURN, of, -1, NULL);
            return true;
        }
        default: {
            int of = s->kind == IRON_NODE_CALL || s->kind == IRON_NODE_METHOD_CALL ? expression(t, s, depth + 1) : -1;
            if (of < 0) return false;
            *op = op_of(t, OP_DO, of, -1, NULL);
            return true;
        }
    }
}

/* The first statement of the block, -1 when it has none, -2 when one is not
 * read. */
static int statements(Iron_TurnNumbers *t, const Iron_Node *body, int depth) {
    const Iron_Block *b = body && body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)body : NULL;
    Parts all = NO_PARTS;
    int *around = t->ends;
    bool read = true;
    t->ends = NULL;
    for (int i = 0; i < (b ? b->stmt_count : body ? 1 : 0) && read; i++) {
        int op;
        read = statement(t, b ? b->stmts[i] : body, &op, depth);
        if (read && op >= 0) part(t, &all, op);
    }
    if (read && arrlen(t->ends)) {   /* the last one ends first, however the block is left (manual 7.5.1) */
        Parts ends = NO_PARTS;
        while (arrlen(t->ends)) part(t, &ends, arrpop(t->ends));
        all.first = op_of(t, OP_SCOPE, all.first, ends.first, NULL);
    }
    arrfree(t->ends);
    t->ends = around;
    return read ? all.first : -2;
}

Iron_TurnNumbers *iron_turn_numbers(const Iron_BorrowSummaries *table, const Iron_Node *loop) {
    if (!loop || (loop->kind != IRON_NODE_FOR && loop->kind != IRON_NODE_WHILE)) return NULL;
    Iron_TurnNumbers *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->table = table;
    arrput(t->functions, ((Function){ .decl = loop, .body = -1 }));
    if (statement(t, loop, &t->loop, 0) && t->loop >= 0) return t;
    iron_turn_numbers_free(t);
    return NULL;
}

static void free_node(Node *n) {
    hmfree(n->entries);
    hmfree(n->changed);
    arrfree(n->fields);
    arrfree(n->in);
    arrfree(n->items);
    arrfree(n->holds);
}

void iron_turn_numbers_free(Iron_TurnNumbers *t) {
    if (!t) return;
    arrfree(t->ops);
    for (ptrdiff_t i = 0; i < arrlen(t->functions); i++) arrfree(t->functions[i].given);
    arrfree(t->functions);
    arrfree(t->roots);
    arrfree(t->written);
    arrfree(t->names);
    arrfree(t->stages);
    arrfree(t->locals);
    for (ptrdiff_t i = 0; i < arrlen(t->nodes); i++) free_node(&t->nodes[i]);
    for (ptrdiff_t i = 0; i < arrlen(t->copies); i++) free_node(&t->copies[i]);
    arrfree(t->nodes);
    arrfree(t->copies);
    hmfree(t->node_at);
    for (ptrdiff_t i = 0; i < arrlen(t->made); i++) free(t->made[i]);
    arrfree(t->made);
    arrfree(t->slots);
    free(t);
}

/* A function that a method of a list runs for each number (`xs.map(f)`). */
Iron_TurnNumbers *iron_turn_numbers_stage(const Iron_BorrowSummaries *table, const Iron_Node *fn, int params) {
    const Iron_LambdaExpr *l = fn && fn->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)fn : NULL;
    const Iron_FuncDecl *f = fn && fn->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)fn : NULL;
    if ((!l && !f) || (l ? l->param_count : f->param_count) != params) return NULL;
    Local *given = NULL;
    for (int i = 0; i < params; i++) {
        const Iron_Param *p = (const Iron_Param *)(l ? l->params : f->params)[i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->name || p->is_var || !is_scalar(p->resolved_type)) {
            arrfree(given);
            return NULL;
        }
        arrput(given, ((Local){ .decl = (const Iron_Node *)p, .name = p->name }));
    }
    Iron_TurnNumbers *t = calloc(1, sizeof(*t));
    if (!t) {
        arrfree(given);
        return NULL;
    }
    t->table = table;
    arrput(t->functions, ((Function){ .decl = NULL, .body = -1 }));
    if (function_of(t, fn, l ? l->body : f->body, given, 0) == 1) return t;
    iron_turn_numbers_free(t);
    return NULL;
}

/* ── Objects and lists ───────────────────────────────────────────────────── */

static const Number NOTHING = { 0, 0, IS_UNKNOWN };

static Number known(long long n) { return (Number){ .n = n, .is = IS_NUMBER }; }
static Number of_list(Iron_ListNumber v) { return v.known ? known(v.n) : NOTHING; }
static Iron_ListNumber to_list(Number v) { return (Iron_ListNumber){ v.is == IS_NUMBER ? v.n : 0, v.is == IS_NUMBER }; }

/* (It may lie elsewhere when another one is made.) */
static Node *node(const Iron_TurnNumbers *t, long long n) {
    if (n >= 0) return &t->nodes[n];
    Node *at = &t->copies[-n - 1];
    return at->moved ? &t->nodes[at->moved] : at;
}

/* What is in the table of the caller; false: that is not known. */
static bool ask_entries(Iron_TurnNumbers *t, Node *n);

static Number node_of(Iron_TurnNumbers *t, int obj, const Iron_Type *type) {
    ptrdiff_t i = hmgeti(t->node_at, obj);
    if (i >= 0) {
        /* (what a `var` number or a view led to first did not say how long it is) */
        Node *was = &t->nodes[t->node_at[i].value];
        if (type && was->list && elem_of(type) && is_fixed(type)) was->type = is_handle(type) ? type->rc.inner : type;
        return (Number){ .n = t->node_at[i].value, .is = IS_NODE };
    }
    Node n = { .obj = obj, .list = elem_of(type) != NULL, .table = is_table(type), .type = is_handle(type) ? type->rc.inner : type };
    if (n.table) {
        n.known = ask_entries(t, &n);
    } else if (n.list && is_list(type)) {
        n.known = t->from->numbers(t->from->run, obj, n.type, &n.in);
    } else if (n.list) {
        int len = t->from->length(t->from->run, obj);
        n.known = len >= 0;
        for (int k = 0; k < len; k++) arrput(n.items, ((Number){ .is = IS_CELL }));
    }
    *t->left -= arrlen(n.items);
    arrput(t->nodes, n);
    int at = (int)arrlen(t->nodes) - 1;
    hmput(t->node_at, obj, at);
    return (Number){ .n = at, .is = IS_NODE };
}

/* The type of a list of these. (All that is asked of it is what they are.) */
static const Iron_Type *list_of(Iron_TurnNumbers *t, const Iron_Type *elem) {
    Iron_Type *list = calloc(1, sizeof(*list));
    if (!list) {
        t->stops = true;
        return NULL;
    }
    list->kind = IRON_TYPE_ARRAY;
    list->array.elem = (Iron_Type *)elem;
    list->array.size = -1;
    arrput(t->made, list);
    return list;
}

/* What the caller found, as it is held here. The list that a view is of may
 * not be made longer or shorter. */
static Number found(Iron_TurnNumbers *t, bool there, Iron_NumberValue v, const Iron_Type *type) {
    if (v.kind == IRON_NUMBER_OBJECT && is_view(type)) {
        const Iron_Type *list = there ? list_of(t, type->view.elem) : NULL;
        if (!list) return NOTHING;
        const int of = (int)node_of(t, v.obj, list).n;
        t->nodes[of].pinned++;
        arrput(t->nodes, ((Node){ .obj = -1, .type = type, .view = true, .of = of, .first = v.first, .count = v.count }));
        return (Number){ .n = arrlen(t->nodes) - 1, .is = IS_NODE };
    }
    if (v.kind == IRON_NUMBER_OBJECT) return there && is_thing(type) && v.count < 0 ? node_of(t, v.obj, type) : NOTHING;
    return v.kind == IRON_NUMBER_KNOWN && (is_scalar(type) || is_function(type)) ? known(v.n) : NOTHING;
}

/* The field of the object, as a cell. */
static Number field_of(Iron_TurnNumbers *t, long long of, const char *name, int at, const Iron_Type *type) {
    const Field *all = node(t, of)->fields;
    for (ptrdiff_t i = 0; i < arrlen(all); i++)
        if (all[i].at == at && (all[i].name == name || (name && all[i].name && strcmp(all[i].name, name) == 0))) return (Number){ .n = i, .of = (int)of, .is = IS_CELL };
    Iron_NumberValue v = { .kind = IRON_NUMBER_UNKNOWN };
    Field f = { .name = name, .at = at, .type = type, .v = NOTHING };
    if (!node(t, of)->copy) {   /* (what is not in a copy is not known there) */
        bool there = t->from->field(t->from->run, node(t, of)->obj, name, type, &v);
        f.v = found(t, there, v, type);
        f.fixed = !there;
    }
    arrput(node(t, of)->fields, f);
    return (Number){ .n = arrlen(node(t, of)->fields) - 1, .of = (int)of, .is = IS_CELL };
}

/* A variable from outside. */
static Number root(Iron_TurnNumbers *t, int at) {
    if (t->roots[at].found) return t->roots[at].cell;
    const Root r = t->roots[at];
    Iron_NumberPlace p = { .local = true, .at = -1 };
    Iron_NumberValue v = { .kind = IRON_NUMBER_UNKNOWN };
    bool there = t->from->variable(t->from->run, r.sym, r.type, &p, &v);
    Number cell;
    if (there && !p.local && *p.name == '[') {   /* an element that a `var` parameter was given */
        char *end;
        long long k = strtoll(p.name + 1, &end, 10);
        cell = NOTHING;
        if (is_scalar(r.type) && end != p.name + 1 && *end == ']') {
            const Iron_Type *list = list_of(t, r.type);
            if (!list) return NOTHING;
            Number of = node_of(t, p.at, list);
            if (t->nodes[of.n].known && k >= 0 && k < arrlen(t->nodes[of.n].in)) cell = (Number){ .n = k, .of = (int)of.n, .is = IS_CELL };
        }
        if (cell.is != IS_CELL) t->stops = true;
    } else if (there && !p.local) {
        (void)node_of(t, p.at, NULL);
        cell = field_of(t, node_of(t, p.at, NULL).n, p.name, 0, r.type);
    } else {
        Number is = found(t, there, v, r.type);
        const Field *all = t->nodes[VARIABLES].fields;
        ptrdiff_t i = there ? 0 : arrlen(all);
        while (i < arrlen(all) && (all[i].fixed || all[i].at != p.at)) i++;   /* (two names of one variable) */
        if (i == arrlen(all)) arrput(t->nodes[VARIABLES].fields, ((Field){ .at = p.at, .type = r.type, .v = is, .fixed = !there }));
        cell = (Number){ .n = i, .of = VARIABLES, .is = IS_CELL };
    }
    t->roots[at].found = true;
    t->roots[at].cell = cell;
    return cell;
}

/* The element with this number, which is there, of a list that is none of
 * numbers. */
static Number item(Iron_TurnNumbers *t, long long of, long long k) {
    Number v = node(t, of)->items[k];
    if (v.is != IS_CELL) return v;
    const Iron_Type *elem = elem_of(node(t, of)->type);
    Iron_NumberValue is = { .kind = IRON_NUMBER_UNKNOWN };
    bool there = t->from->element(t->from->run, node(t, of)->obj, (int)k, elem, &is);
    v = found(t, there, is, elem);
    node(t, of)->items[k] = v;
    return v;
}

static bool ask_entries(Iron_TurnNumbers *t, Node *n) {
    Iron_TableEntry *in = NULL;
    const Iron_Type *type = n->type->object.elem2;
    bool there = t->from->entries(t->from->run, n->obj, n->type, &in);
    *t->left -= arrlen(in);
    for (ptrdiff_t i = 0; i < arrlen(in); i++) {
        Number v = type ? found(t, true, in[i].v, type) : NOTHING;
        hmput(n->entries, in[i].key, v);
    }
    arrfree(in);
    return there;
}

/* What is in the cell. (The part `n` of a table is that of `entries`.) */
static Number in_cell(Iron_TurnNumbers *t, Number cell) {
    if (cell.is != IS_CELL) return NOTHING;
    const Node *n = node(t, cell.of);
    if (n->table) return n->entries[cell.n].value;
    if (!n->list) return n->fields[cell.n].v;
    return is_list(n->type) ? of_list(n->in[cell.n]) : item(t, cell.of, cell.n);
}

static void store(Iron_TurnNumbers *t, Number cell, Number v) {
    if (cell.is != IS_CELL) {
        t->lost = true;   /* (it is not known which) */
        return;
    }
    Node *n = node(t, cell.of);
    if (n->table || n->kept || (n->looped && !(n->list && is_list(n->type))) || (!n->list && n->fields[cell.n].fixed)) {
        t->stops = true;
    } else if (n->list) {
        if (n->looped && is_fixed(n->type)) hmput(n->changed, cell.n, true);
        n->in[cell.n] = to_list(v);
        n->written = true;
    } else {
        n->fields[cell.n].v = v;
        n->fields[cell.n].written = true;
    }
}

/* What a call has as it was is not copied where it is a list that can grow:
 * nothing may be written there until the call is done. `by`: the copy that
 * this lasts for. */
static void hold(Iron_TurnNumbers *t, long long of, const Iron_Type *type, ptrdiff_t by, int depth) {
    if (refers(type) || is_scalar(type) || depth > PATH_MAX_STEPS) return;
    node(t, of)->kept++;
    arrput(t->copies[by].holds, (int)of);
    (*t->left)--;
    const Iron_Type *elem = elem_of(type);
    for (ptrdiff_t k = 0; elem && !is_scalar(elem) && !is_handle(elem) && k < arrlen(node(t, of)->items) && *t->left > 0; k++) {
        Number in = item(t, of, k);
        if (in.is == IS_NODE) hold(t, in.n, elem, by, depth + 1);
    }
    const Iron_Type *value = is_table(type) ? type->object.elem2 : NULL;
    for (ptrdiff_t k = 0; value && !is_scalar(value) && !is_handle(value) && k < hmlen(node(t, of)->entries) && *t->left > 0; k++) {
        Number in = node(t, of)->entries[k].value;
        if (in.is == IS_NODE) hold(t, in.n, value, by, depth + 1);
    }
    const Iron_ObjectDecl *od = !elem && is_object(type) ? type->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *is = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (!f || !f->name || !is || is_scalar(is) || is_handle(is) || !is_thing(is)) continue;
        Number in = in_cell(t, field_of(t, of, f->name, 0, is));
        if (in.is == IS_NODE) hold(t, in.n, is, by, depth + 1);
    }
}

/* A node that the loop makes. */
static ptrdiff_t new_node(Iron_TurnNumbers *t, const Iron_Type *type) {
    if (is_handle(type)) type = type->rc.inner;
    const bool list = elem_of(type) != NULL && !is_view(type), table = is_table(type);
    *t->left -= 3;
    arrput(t->copies, ((Node){ .obj = -1, .type = type, .copy = true, .list = list, .table = table, .view = is_view(type), .known = list || table }));
    return arrlen(t->copies) - 1;
}

/* What the call has for it: its numbers as they are now. `own`: what `copy()`
 * gives, which has the lists in it for itself too. */
static Number copy_of(Iron_TurnNumbers *t, Number of, const Iron_Type *type, bool own, int depth) {
    if (of.is != IS_NODE || refers(type)) return of;
    if (depth > PATH_MAX_STEPS) return NOTHING;
    ptrdiff_t by = new_node(t, type);
    const Iron_Type *elem = elem_of(type);
    if (!own && ((elem && !is_fixed(type)) || is_table(type))) {
        hold(t, of.n, type, by, 0);
        return of;
    }
    if (is_table(type)) {
        *t->left -= hmlen(node(t, of.n)->entries);
        t->copies[by].known = node(t, of.n)->known;
        for (ptrdiff_t k = 0; k < hmlen(node(t, of.n)->entries); k++) {
            const Entry e = node(t, of.n)->entries[k];
            Number in = type->object.elem2 ? copy_of(t, e.value, type->object.elem2, own, depth + 1) : e.value;
            hmput(t->copies[by].entries, e.key, in);
        }
    }
    *t->left -= elem ? (long long)arrlen(node(t, of.n)->in) / 8 + arrlen(node(t, of.n)->items) : 0;
    if (elem) {
        t->copies[by].known = node(t, of.n)->known;
        for (ptrdiff_t k = 0; k < arrlen(node(t, of.n)->in); k++) {
            Iron_ListNumber in = node(t, of.n)->in[k];
            arrput(t->copies[by].in, in);
        }
        for (ptrdiff_t k = 0; k < arrlen(node(t, of.n)->items); k++) {
            Number in = copy_of(t, item(t, of.n, k), elem, own, depth + 1);
            arrput(t->copies[by].items, in);
        }
    }
    const Iron_ObjectDecl *od = !elem && is_object(type) ? type->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *is = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        (*t->left)--;
        if (!f || !f->name || !is || !(is_scalar(is) || is_thing(is) || is_function(is))) continue;
        Number in = copy_of(t, in_cell(t, field_of(t, of.n, f->name, 0, is)), is, own, depth + 1);
        arrput(t->copies[by].fields, ((Field){ .name = f->name, .type = is, .v = in }));
    }
    return (Number){ .n = -by - 1, .is = IS_NODE };
}

/* It does not keep the others from changing any more. */
static void let_go(Iron_TurnNumbers *t, ptrdiff_t at) {
    for (ptrdiff_t i = 0; i < arrlen(t->copies[at].holds); i++) node(t, t->copies[at].holds[i])->kept--;
    arrsetlen(t->copies[at].holds, 0);
    if (t->copies[at].view && t->copies[at].known) node(t, t->copies[at].of)->pinned--;
    if (t->copies[at].view) t->copies[at].known = false;
}

/* What was made since there were `count` is gone. When one of it is what the
 * function returns, that is kept for now, and all that may lie in it. */
static void drop_copies(Iron_TurnNumbers *t, ptrdiff_t count) {
    const bool returned = t->result.is == IS_NODE && t->result.n < 0 && -t->result.n > count;
    for (ptrdiff_t i = arrlen(t->copies) - 1; i >= count; i--) {
        let_go(t, i);
        if (returned) continue;
        Node n = arrpop(t->copies);
        free_node(&n);
    }
}

/* The list that a view is of, and which part. */
static Number viewed(const Iron_TurnNumbers *t, Number of, long long *first, long long *count) {
    *first = 0;
    *count = -1;
    while (of.is == IS_NODE && node(t, of.n)->view) {
        const Node *n = node(t, of.n);
        *first = n->first;
        *count = n->count;
        of.n = n->of;
    }
    return of;
}

static int by_number(const void *a, const void *b) {
    long long x = ((const Iron_ListNumber *)a)->n, y = ((const Iron_ListNumber *)b)->n;
    return (x > y) - (x < y);
}

/* What the method does to the list. False when it stops the program. */
bool iron_turn_list_run(Iron_ListMethod is, Iron_ListNumber **in, const Iron_Type *elem, const Iron_ListNumber *args, Iron_ListNumber *gives, long long *left) {
    long long len = (long long)arrlen(*in);
    *gives = (Iron_ListNumber){ 0, false };
    switch (is) {
        case IRON_LIST_LEN: *gives = (Iron_ListNumber){ len, true }; return true;
        case IRON_LIST_SUM: {
            Iron_ListNumber sum = { 0, iron_turn_fits(elem, 0) };
            *left -= len / 2;
            for (long long k = 0; k < len && sum.known; k++) sum.known = (*in)[k].known && iron_turn_calculated(IRON_TOK_PLUS, sum.n, (*in)[k].n, elem, &sum.n);
            if (sum.known) *gives = sum;
            return true;
        }
        case IRON_LIST_CONTAINS: {
            bool sure = args[0].known;
            *left -= len / 2;
            for (long long k = 0; k < len && args[0].known; k++) {
                sure &= (*in)[k].known;
                if ((*in)[k].known && (*in)[k].n == args[0].n) {
                    *gives = (Iron_ListNumber){ 1, true };
                    return true;
                }
            }
            *gives = (Iron_ListNumber){ 0, sure };
            return true;
        }
        case IRON_LIST_PUSH: arrput(*in, args[0]); return true;
        case IRON_LIST_POP:
            if (!len) return false;
            *gives = arrpop(*in);
            return true;
        case IRON_LIST_INSERT: case IRON_LIST_REMOVE: {
            bool insert = is == IRON_LIST_INSERT;
            if (!args[0].known) {   /* how many there are is known, and not which */
                if (!insert && !len) return false;
                *left -= len / 2;
                if (insert) arrput(*in, args[1]);
                else (void)arrpop(*in);
                for (ptrdiff_t k = 0; k < arrlen(*in); k++) (*in)[k].known = false;
                return true;
            }
            if (args[0].n < 0 || args[0].n > (insert ? len : len - 1)) return false;
            *left -= (len - args[0].n) / 16;
            if (insert) {
                arrins(*in, args[0].n, args[1]);
            } else {
                *gives = (*in)[args[0].n];
                arrdel(*in, args[0].n);
            }
            return true;
        }
        case IRON_LIST_CLEAR: arrsetlen(*in, 0); return true;
        case IRON_LIST_REVERSE:
            *left -= len / 2;
            for (long long i = 0; i < len / 2; i++) {
                Iron_ListNumber x = (*in)[i];
                (*in)[i] = (*in)[len - 1 - i];
                (*in)[len - 1 - i] = x;
            }
            return true;
        case IRON_LIST_SORT: {
            bool sure = true;
            for (long long k = 0; k < len; k++) sure &= (*in)[k].known;
            *left -= len * 4;
            for (long long k = 0; k < len && !sure; k++) (*in)[k].known = false;
            if (sure && len > 1) qsort(*in, (size_t)len, sizeof(**in), by_number);
            return true;
        }
        case IRON_LIST_OTHER: break;
    }
    return false;
}

/* ── Running ─────────────────────────────────────────────────────────────── */

typedef enum { ON, BROKE, CONTINUED, RETURNED } Way;

static bool over(Iron_TurnNumbers *t) {
    if (--*t->left < 0) t->lost = true;
    return t->lost || t->stops;
}

static Way run(Iron_TurnNumbers *t, int op, int frame);
static Number value(Iron_TurnNumbers *t, int at, int frame);
static long long length_of(const Iron_TurnNumbers *t, Number of);
static Number element(Iron_TurnNumbers *t, long long of, long long k);
static void round_over(Iron_TurnNumbers *t, long long of);

/* The node or the cell that the operation comes to. (What leads to a number is
 * not counted: the number is.) */
static Number way_to(Iron_TurnNumbers *t, int at, int frame) {
    const Op op = t->ops[at];
    switch ((int)op.kind) {
        case OP_LOCAL: return t->slots[frame + op.a];
        case OP_ROOT:  return root(t, op.a);
        case OP_LOAD:  return in_cell(t, way_to(t, op.a, frame));
        case OP_FIELD: {
            Number of = way_to(t, op.a, frame);
            return of.is == IS_NODE ? field_of(t, of.n, t->names[op.n], 0, op.type) : NOTHING;
        }
        case OP_AT: {
            Number of = way_to(t, op.a, frame), k = value(t, op.b, frame);
            long long first, count;
            of = viewed(t, of, &first, &count);
            if (of.is != IS_NODE || k.is != IS_NUMBER || !node(t, of.n)->known) return NOTHING;
            const Node *n = node(t, of.n);
            if (k.n < 0 || (count >= 0 && k.n >= count) || first + k.n >= (long long)(is_list(n->type) ? arrlen(n->in) : arrlen(n->items))) {
                t->stops = true;
                return NOTHING;
            }
            k.n += first;
            return (Number){ .n = k.n, .of = (int)of.n, .is = IS_CELL };
        }
        default: return value(t, at, frame);
    }
}

/* How many elements the list has; -1. */
static long long length_of(const Iron_TurnNumbers *t, Number of) {
    long long first, count;
    of = viewed(t, of, &first, &count);
    const Node *n = of.is == IS_NODE ? node(t, of.n) : NULL;
    return !n || !n->list || !n->known ? -1 : count >= 0 ? count : is_list(n->type) ? (long long)arrlen(n->in) : (long long)arrlen(n->items);
}

/* What the loop made lasts from now on: it was put where the round does not end
 * it. All that has it already still has the same one. */
static Number settled(Iron_TurnNumbers *t, Number of, const Iron_Type *type, int depth) {
    if (of.is != IS_NODE || of.n >= 0) return of;
    if (t->copies[-of.n - 1].moved) return (Number){ .n = t->copies[-of.n - 1].moved, .is = IS_NODE };
    const Node was = *node(t, of.n);
    if (depth > PATH_MAX_STEPS || was.view || arrlen(was.holds)) {
        t->stops = true;
        return NOTHING;
    }
    *t->left -= 16 + arrlen(was.items);   /* (they stay until the loop is done) */
    arrput(t->nodes, was);
    const long long at = arrlen(t->nodes) - 1;
    t->copies[-of.n - 1] = (Node){ .obj = -1, .type = was.type, .copy = true, .moved = (int)at };
    for (ptrdiff_t i = 0; i < arrlen(was.fields); i++) {
        const Number in = settled(t, was.fields[i].v, was.fields[i].type, depth + 1);
        t->nodes[at].fields[i].v = in;
    }
    for (ptrdiff_t i = 0; i < arrlen(was.items); i++) {
        const Number in = settled(t, was.items[i], elem_of(type), depth + 1);
        t->nodes[at].items[i] = in;
    }
    return (Number){ .n = at, .is = IS_NODE };   /* (what is in a map lasts already) */
}

/* What the method of a map or a set does. */
static Number on_table(Iron_TurnNumbers *t, const Op op, int frame) {
    const TableMethod is = (TableMethod)op.n;
    const Number of = way_to(t, op.a, frame), key = op.b >= 0 ? value(t, op.b, frame) : NOTHING;
    Number with = op.c >= 0 ? value(t, op.c, frame) : NOTHING;
    if (over(t)) return NOTHING;
    const bool writes = is == TABLE_PUT || is == TABLE_ADD || is == TABLE_REMOVE || is == TABLE_CLEAR;
    Node *n = of.is == IS_NODE ? node(t, of.n) : NULL;
    if (!n || (writes && (n->kept || n->looped))) {
        t->stops |= writes;
        return NOTHING;
    }
    n->written |= writes;
    if (is == TABLE_CLEAR) {
        hmfree(n->entries);
        n->known = true;
        return NOTHING;
    }
    if (is == TABLE_LEN) return n->known ? known(hmlen(n->entries)) : NOTHING;
    if (is == TABLE_SUM_KEYS || is == TABLE_SUM_VALUES) {
        long long sum = 0;
        bool sure = n->known && iron_turn_fits(op.type, 0);
        *t->left -= hmlen(n->entries) / 2;
        for (ptrdiff_t k = 0; sure && k < hmlen(n->entries); k++) {
            const Number v = is == TABLE_SUM_KEYS ? known(n->entries[k].key) : n->entries[k].value;
            sure = v.is == IS_NUMBER && iron_turn_calculated(IRON_TOK_PLUS, sum, v.n, op.type, &sum);
        }
        return sure ? known(sum) : NOTHING;
    }
    if (key.is != IS_NUMBER) n->known &= !writes;   /* (it is not known which) */
    if (key.is != IS_NUMBER || !n->known) return NOTHING;
    const ptrdiff_t at = hmgeti(n->entries, key.n);
    switch (is) {
        case TABLE_HAS: return known(at >= 0);
        case TABLE_GET:
            if (at < 0) t->stops = true;
            return at < 0 ? NOTHING : n->entries[at].value;
        case TABLE_GET_OR: return at < 0 ? with : n->entries[at].value;
        case TABLE_REMOVE:
            if (at >= 0) (void)hmdel(n->entries, key.n);
            return known(at >= 0);
        case TABLE_PUT:
            if (op.type->object.elem2 && !is_scalar(op.type->object.elem2)) with = settled(t, with, op.type->object.elem2, 0);
            n = node(t, of.n);
            hmput(n->entries, key.n, with);
            return NOTHING;
        case TABLE_ADD:
            if (at < 0) hmput(n->entries, key.n, NOTHING);
            return known(at < 0);
        case TABLE_LEN: case TABLE_CLEAR: case TABLE_SUM_KEYS: case TABLE_SUM_VALUES: case TABLE_OTHER: break;
    }
    return NOTHING;
}

/* A round reads the element that the list has then, and `filter` keeps the one
 * that it has after the call. */
static Number on_stage(Iron_TurnNumbers *t, const Op op, int frame) {
    const Stage s = t->stages[op.n];
    const Number of = way_to(t, op.b, frame);
    Number so_far = op.c >= 0 ? value(t, op.c, frame) : NOTHING;
    const long long len = length_of(t, of);
    if (len < 0) t->lost = true;
    if (over(t)) return NOTHING;
    const ptrdiff_t made = s.is == STAGE_MAP || s.is == STAGE_FILTER ? new_node(t, op.type) : -1;
    node(t, of.n)->looped++;
    for (long long k = 0; k < len && !over(t); k++) {
        const ptrdiff_t copies = arrlen(t->copies);
        int slot = frame + op.a;
        if (s.is == STAGE_REDUCE) t->slots[slot++] = so_far;
        t->slots[slot] = element(t, of.n, k);
        t->result = NOTHING;
        (void)run(t, s.body, frame);
        const Number gave = t->result;
        t->result = NOTHING;
        drop_copies(t, copies);
        if (t->lost || t->stops) break;
        if (s.is == STAGE_REDUCE) so_far = gave;
        else if (s.is == STAGE_MAP) arrput(t->copies[made].in, to_list(gave));
        else if (s.is == STAGE_FILTER && gave.is != IS_NUMBER) t->copies[made].known = false;   /* (nor how many there are) */
        else if (s.is == STAGE_FILTER && gave.n) arrput(t->copies[made].in, to_list(element(t, of.n, k)));
    }
    round_over(t, of.n);
    return made >= 0 ? (Number){ .n = -made - 1, .is = IS_NODE } : s.is == STAGE_REDUCE ? so_far : NOTHING;
}

/* The function of `op` is run: a: which, b: the first argument (Op.next). */
static Number run_call(Iron_TurnNumbers *t, const Op op, int frame) {
    const Function f = t->functions[op.a];
    int first = (int)arrlen(t->slots), slot = first;
    if (t->calls >= CALLS_MAX) {
        t->lost = t->endless = true;   /* (it may not come back) */
        return NOTHING;
    }
    ptrdiff_t copies = arrlen(t->copies);
    for (int i = 0; i < f.slots; i++) arrput(t->slots, NOTHING);
    for (int a = op.b; a >= 0; a = t->ops[a].next) {
        Number in = value(t, a, frame);
        t->slots[slot++] = in;
    }
    for (int i = 0; i < f.params; i++)
        if (t->slots[first + i].is == IS_CELL) node(t, t->slots[first + i].of)->pinned++;
    t->calls++;
    t->result = NOTHING;
    if (!over(t)) (void)run(t, f.body, first);
    t->calls--;
    for (int i = 0; i < f.params; i++)
        if (t->slots[first + i].is == IS_CELL) node(t, t->slots[first + i].of)->pinned--;
    if (op.n) t->result = t->slots[first];
    drop_copies(t, copies);
    arrsetlen(t->slots, first);
    Number result = t->result;
    t->result = NOTHING;
    return result;
}

/* The function is read now that it is known. It is given nothing but numbers,
 * and is one that writes nothing outside, so what was read before it holds. */
static Number called(Iron_TurnNumbers *t, const Op op, int frame) {
    const Number which = value(t, op.a, frame);
    const Iron_FuncDecl *f = which.is == IS_NUMBER ? (const Iron_FuncDecl *)(intptr_t)which.n : NULL;
    if (!f) t->lost = t->endless = true;   /* (it may do anything) */
    if (over(t)) return NOTHING;
    Local *given = NULL;
    bool plain = f->kind == IRON_NODE_FUNC_DECL && f->param_count == op.c && !iron_borrow_decl_is_foreign((const Iron_Node *)f) && is_scalar(op.type);
    for (int i = 0; i < f->param_count && plain; i++) {
        const Iron_Param *p = (const Iron_Param *)f->params[i];
        plain = p && p->kind == IRON_NODE_PARAM && p->name && !p->is_var && is_scalar(p->resolved_type);
        if (plain) arrput(given, ((Local){ .decl = f->params[i], .name = p->name }));
    }
    int fn = -1;
    if (plain) fn = function_of(t, (const Iron_Node *)f, f->body, given, 0);
    else arrfree(given);
    if (fn < 0 || t->failed || t->functions[fn].writes) {
        t->stops = true;
        return NOTHING;
    }
    return run_call(t, (Op){ .kind = OP_CALL, .a = fn, .b = op.b, .c = -1, .next = -1, .type = op.type }, frame);
}

/* What the operation comes to. */
static Number value(Iron_TurnNumbers *t, int at, int frame) {
    const Op op = t->ops[at];
    if (over(t)) return NOTHING;
    switch (op.kind) {
        case OP_CONST: return known(op.n);
        case OP_LOCAL: return t->slots[frame + op.a];
        case OP_TAKEN: {
            const Number is = t->slots[frame + op.a];
            t->slots[frame + op.a] = NOTHING;
            return is;
        }
        case OP_LOAD: return in_cell(t, way_to(t, op.a, frame));
        case OP_ROOT: case OP_FIELD: case OP_AT: return way_to(t, at, frame);
        case OP_LEND: {
            Number of = way_to(t, op.a, frame);
            return op.b ? copy_of(t, of, op.type, op.b == OWN_COPY, 0) : of;
        }
        case OP_MAKE: {
            const ptrdiff_t at = new_node(t, op.type);
            const Iron_ObjectDecl *od = op.b >= 0 ? op.type->object.decl : NULL;
            for (int i = 0, a = op.b; a >= 0; a = t->ops[a].next, i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                Number in = value(t, a, frame);
                arrput(t->copies[at].fields, ((Field){ .name = f->name, .type = f->resolved_type ? f->resolved_type : f->field_type_cached, .v = in }));
            }
            return (Number){ .n = -at - 1, .is = IS_NODE };
        }
        case OP_LISTED: {
            const ptrdiff_t at = new_node(t, op.type);
            const bool tuple = op.type->kind == IRON_TYPE_TUPLE, numbers = is_list(op.type);
            for (int i = 0, a = op.b; a >= 0; a = t->ops[a].next, i++) {
                Number in = value(t, a, frame);
                if (tuple) arrput(t->copies[at].fields, ((Field){ .name = PARTS[i], .type = op.type->tuple.elem_types[i], .v = in }));
                else if (numbers) arrput(t->copies[at].in, to_list(in));
                else arrput(t->copies[at].items, in);
            }
            return (Number){ .n = -at - 1, .is = IS_NODE };
        }
        case OP_VIEW: case OP_SLICE: {
            Number of = way_to(t, op.a, frame), a = op.b >= 0 ? value(t, op.b, frame) : known(0), b = op.c >= 0 ? value(t, op.c, frame) : NOTHING;
            if (over(t)) return NOTHING;
            const long long len = length_of(t, of);
            long long first, count;
            of = viewed(t, of, &first, &count);
            if (op.c < 0 && len >= 0) b = known(len);
            if (of.is != IS_NODE || len < 0 || a.is != IS_NUMBER || b.is != IS_NUMBER) return NOTHING;
            if (a.n < 0 || b.n < a.n || b.n > len) {
                t->stops = true;
                return NOTHING;
            }
            const ptrdiff_t at = new_node(t, op.type);
            if (op.kind == OP_VIEW) {
                Node *v = &t->copies[at];
                v->of = (int)of.n;
                v->first = first + a.n;
                v->count = b.n - a.n;
                v->known = true;   /* (it holds the list: let_go) */
                node(t, of.n)->pinned++;
            }
            *t->left -= op.kind == OP_SLICE ? (b.n - a.n) / 8 : 0;
            for (long long k = a.n; op.kind == OP_SLICE && k < b.n; k++) {
                const Iron_ListNumber in = node(t, of.n)->in[first + k];
                arrput(t->copies[at].in, in);
            }
            return (Number){ .n = -at - 1, .is = IS_NODE };
        }
        case OP_TABLE: return on_table(t, op, frame);
        case OP_AND: case OP_OR: {
            Number a = value(t, op.a, frame);
            if (a.is != IS_NUMBER) t->lost = true;   /* (what comes after it may stop the program) */
            if (over(t) || (a.n != 0) == (op.kind == OP_OR)) return a;
            return value(t, op.b, frame);
        }
        case OP_BINARY: {
            Number a = value(t, op.a, frame), b = value(t, op.b, frame);
            if ((op.n == IRON_TOK_SLASH || op.n == IRON_TOK_PERCENT) && b.is == IS_NUMBER && b.n == 0) t->stops = true;
            if (a.is != IS_NUMBER || b.is != IS_NUMBER) return NOTHING;
            switch ((int)op.n) {
                case IRON_TOK_EQUALS:     return known(a.n == b.n);
                case IRON_TOK_NOT_EQUALS: return known(a.n != b.n);
                case IRON_TOK_LESS:       return known(a.n < b.n);
                case IRON_TOK_LESS_EQ:    return known(a.n <= b.n);
                case IRON_TOK_GREATER:    return known(a.n > b.n);
                case IRON_TOK_GREATER_EQ: return known(a.n >= b.n);
                default: break;
            }
            long long n;
            return iron_turn_calculated((int)op.n, a.n, b.n, op.type, &n) ? known(n) : NOTHING;
        }
        case OP_WRAPS: {   /* (it is up to the order when one of the two is less than 0) */
            const Number a = value(t, op.a, frame), b = value(t, op.b, frame);
            if (a.is != IS_NUMBER || b.is != IS_NUMBER) return NOTHING;
            if (a.n < 0 || b.n < 0 || a.n > LLONG_MAX - b.n || !iron_turn_fits(op.type, a.n + b.n)) t->lost = true;
            return t->lost ? NOTHING : known((a.n + b.n) % op.n);
        }
        case OP_MINUS: {
            Number a = value(t, op.a, frame);
            long long n;
            return a.is == IS_NUMBER && iron_turn_changed_sign(a.n, op.type, &n) ? known(n) : NOTHING;
        }
        case OP_NOT: {
            Number a = value(t, op.a, frame);
            return a.is == IS_NUMBER ? known(!a.n) : NOTHING;
        }
        case OP_TILDE: {
            Number a = value(t, op.a, frame);
            long long n;
            return a.is == IS_NUMBER && iron_turn_complement(a.n, op.type, &n) ? known(n) : NOTHING;
        }
        case OP_CAST: {
            Number a = value(t, op.a, frame);
            long long n;
            return a.is == IS_NUMBER && iron_turn_converted(a.n, op.type, &n) ? known(n) : NOTHING;
        }
        case OP_LEAST: case OP_MOST: {
            Number a = value(t, op.a, frame), b = value(t, op.b, frame);
            if (a.is != IS_NUMBER || b.is != IS_NUMBER) return NOTHING;
            return (a.n < b.n) == (op.kind == OP_LEAST) ? a : b;
        }
        case OP_LIST: {
            const Iron_ListMethod is = (Iron_ListMethod)op.n;
            Iron_ListNumber args[2] = { { 0, false }, { 0, false } }, gives;
            const Number of = way_to(t, op.a, frame);
            if (op.b >= 0) args[0] = to_list(value(t, op.b, frame));
            if (op.c >= 0) args[1] = to_list(value(t, op.c, frame));
            if (over(t)) return NOTHING;
            if (is == IRON_LIST_LEN) {
                const long long len = length_of(t, of);
                return len < 0 ? NOTHING : known(len);
            }
            Node *n = of.is == IS_NODE ? node(t, of.n) : NULL;
            if (!n || !n->known) {
                t->stops |= LIST_METHODS[is].writes;
                return NOTHING;
            }
            if (LIST_METHODS[is].writes && (n->kept || n->looped || (n->pinned && LIST_METHODS[is].longer))) {
                t->stops = true;
                return NOTHING;
            }
            n->written |= LIST_METHODS[is].writes;
            if (!iron_turn_list_run(is, &n->in, op.type, args, &gives, t->left)) t->stops = true;
            return of_list(gives);
        }
        case OP_PUSH: {
            const Number of = way_to(t, op.a, frame), in = settled(t, value(t, op.b, frame), op.type, 0);
            if (over(t)) return NOTHING;
            Node *n = of.is == IS_NODE ? node(t, of.n) : NULL;
            if (!n || !n->copy || !n->known || n->kept || n->looped || n->pinned) {
                t->stops = true;
                return NOTHING;
            }
            arrput(n->items, in);
            n->written = true;
            return NOTHING;
        }
        case OP_STAGE: return on_stage(t, op, frame);
        case OP_INLINE: {
            const ptrdiff_t copies = arrlen(t->copies);
            Number in[8] = { NOTHING };
            int count = 0;
            for (int a = op.b; a >= 0; a = t->ops[a].next) {
                const Number v = value(t, a, frame);
                if (count == 8) t->stops = true;
                else in[count++] = v;
            }
            for (int i = 0; i < count; i++) t->slots[frame + op.a + i] = in[i];
            t->result = NOTHING;
            if (!over(t)) (void)run(t, (int)op.n, frame);
            const Number gave = t->result;
            t->result = NOTHING;
            drop_copies(t, copies);
            return gave;
        }
        case OP_CALL_VALUE: return called(t, op, frame);
        case OP_CALL: return run_call(t, op, frame);
        case OP_UNKNOWN:
            for (int a = op.b; a >= 0; a = t->ops[a].next) (void)value(t, a, frame);
            return NOTHING;
        case OP_SET: case OP_STORE: case OP_ADD: case OP_LINK: case OP_REPLACE: case OP_DO: case OP_IF: case OP_SCOPE: case OP_ENDS: case OP_WHILE: case OP_FOR: case OP_EACH: case OP_ENTRIES: case OP_BREAK: case OP_CONTINUE: case OP_RETURN:
            return NOTHING;
    }
    return NOTHING;
}

/* A condition that is not known: neither is what is done then. */
static bool holds(Iron_TurnNumbers *t, int op, int frame) {
    Number v = value(t, op, frame);
    if (v.is != IS_NUMBER) t->lost = true;
    return v.n != 0;
}

/* The element for a round of a loop over the list, as it is now. One of a fixed
 * length is gone over as it was, so what was written since is not known: a
 * `for` has a copy of it (as_it_was). */
static Number element(Iron_TurnNumbers *t, long long of, long long k) {
    return hmgeti(node(t, of)->changed, k) >= 0 ? NOTHING : in_cell(t, (Number){ .n = k, .of = (int)of, .is = IS_CELL });
}

/* A loop over the list is done. */
static void round_over(Iron_TurnNumbers *t, long long of) {
    if (--node(t, of)->looped == 0) hmfree(node(t, of)->changed);
}

/* The rounds from `from` on; `in`: the list that it goes over. */
static Way rounds(Iron_TurnNumbers *t, const Op op, Number in, long long from, long long to, int frame) {
    Way ended = ON;
    long long first, count;
    const bool view = op.kind == OP_EACH && in.is == IS_NODE && node(t, in.n)->view;   /* (which has what is there now) */
    in = viewed(t, in, &first, &count);
    if (op.kind == OP_EACH) node(t, in.n)->looped++;
    for (long long k = from; k < to && !over(t); k++) {
        ptrdiff_t copies = arrlen(t->copies);
        Number is = known(k);
        if (op.kind == OP_EACH) is = view ? in_cell(t, (Number){ .n = first + k, .of = (int)in.n, .is = IS_CELL }) : element(t, in.n, first + k);
        if (op.kind == OP_EACH && op.c) is = copy_of(t, is, op.type, false, 0);
        t->slots[frame + op.a] = is;
        Way way = run(t, (int)op.n, frame);
        drop_copies(t, copies);
        if (way == BROKE) break;
        if (way == RETURNED) {
            ended = way;
            break;
        }
    }
    if (op.kind == OP_EACH) round_over(t, in.n);
    return ended;
}

/* The object or the list gets the numbers of the other one. */
static void replace(Iron_TurnNumbers *t, Number to, Number from, const Iron_Type *type) {
    if (to.is != IS_NODE) {
        t->stops = true;
        return;
    }
    if (!elem_of(type)) {
        for (int i = 0; i < type->object.decl->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)type->object.decl->fields[i];
            Number v = from.is == IS_NODE ? in_cell(t, field_of(t, from.n, f->name, 0, f->resolved_type)) : NOTHING;
            store(t, field_of(t, to.n, f->name, 0, f->resolved_type), v);
        }
        return;
    }
    Node *n = node(t, to.n);
    if (n->kept || n->looped || n->pinned) {
        t->stops = true;
        return;
    }
    Iron_ListNumber *in = NULL;
    const Node *by = from.is == IS_NODE ? node(t, from.n) : NULL;
    *t->left -= by ? arrlen(by->in) / 8 : 0;
    for (ptrdiff_t k = 0; by && k < arrlen(by->in); k++) arrput(in, by->in[k]);
    arrfree(n->in);
    n->in = in;
    n->known = by && by->known;
    n->written = n->replaced = true;
}

/* Runs the statements from `at` on. */
static Way run(Iron_TurnNumbers *t, int at, int frame) {
    for (; at >= 0; at = t->ops[at].next) {
        const Op op = t->ops[at];
        if (over(t)) return ON;
        Way way = ON;
        switch (op.kind) {
            case OP_SET: {
                Number v = value(t, op.b, frame);
                t->slots[frame + op.a] = v;
                break;
            }
            case OP_STORE: {
                Number v = value(t, op.b, frame);
                Number cell = way_to(t, op.a, frame);
                if (over(t)) return ON;
                store(t, cell, v);
                break;
            }
            case OP_ADD: {
                const Number cell = way_to(t, op.a, frame), old = in_cell(t, cell), v = value(t, op.b, frame), again = op.c > 0 ? cell : way_to(t, op.a, frame);
                if (over(t)) return ON;
                if (cell.is != IS_CELL || again.is != IS_CELL || cell.n != again.n || cell.of != again.of) {
                    t->stops = true;   /* (or it is not told: #4035) */
                    return ON;
                }
                long long n;
                const bool sure = old.is == IS_NUMBER && v.is == IS_NUMBER && iron_turn_calculated((int)op.n, old.n, v.n, op.type, &n);
                if ((op.n == IRON_TOK_SLASH || op.n == IRON_TOK_PERCENT) && v.is == IS_NUMBER && v.n == 0) t->stops = true;
                store(t, cell, sure ? known(n) : NOTHING);
                break;
            }
            case OP_ENTRIES: {
                const Number of = way_to(t, op.b, frame);
                if (of.is != IS_NODE || !node(t, of.n)->known) t->lost = true;
                if (over(t)) return ON;
                node(t, of.n)->looped++;
                for (ptrdiff_t k = 0; k < hmlen(node(t, of.n)->entries) && !over(t); k++) {
                    const Entry e = node(t, of.n)->entries[k];
                    if (op.a >= 0) t->slots[frame + op.a] = op.type->object.elem->kind == IRON_TYPE_STRING ? NOTHING : known(e.key);
                    if (op.c >= 0) t->slots[frame + op.c] = e.value;
                    (void)run(t, (int)op.n, frame);
                }
                node(t, of.n)->looped--;
                break;
            }
            case OP_LINK: {
                Number v = value(t, op.b, frame);
                Number cell = way_to(t, op.a, frame);
                if (over(t)) return ON;
                if (cell.is != IS_CELL || node(t, cell.of)->list || in_cell(t, cell).is == IS_NODE) {
                    t->stops = true;
                    return ON;
                }
                node(t, cell.of)->fields[cell.n].v = v;
                break;
            }
            case OP_REPLACE: {
                Number v = value(t, op.b, frame);
                Number to = way_to(t, op.a, frame);
                if (over(t)) return ON;
                replace(t, to, v, op.type);
                break;
            }
            case OP_IF: {
                bool yes = holds(t, op.a, frame);
                if (over(t)) return ON;
                way = run(t, yes ? op.b : op.c, frame);
                break;
            }
            case OP_SCOPE: {
                for (int k = op.b; k >= 0; k = t->ops[k].next) t->slots[frame + t->ops[k].a] = NOTHING;   /* (the block may be left before) */
                way = run(t, op.a, frame);
                const Number result = t->result;
                for (int k = op.b; k >= 0 && !over(t); k = t->ops[k].next)
                    if (t->slots[frame + t->ops[k].a].is == IS_NODE) (void)run(t, t->ops[k].b, frame);
                t->result = result;
                break;
            }
            case OP_WHILE:
                while (holds(t, op.a, frame) && !over(t)) {
                    ptrdiff_t copies = arrlen(t->copies);
                    way = run(t, op.b, frame);
                    drop_copies(t, copies);
                    if (way == BROKE || way == RETURNED) break;
                }
                if (way != RETURNED) way = ON;
                break;
            case OP_FOR: {
                Number from = value(t, op.b, frame), to = value(t, op.c, frame);
                if (from.is != IS_NUMBER || to.is != IS_NUMBER) t->lost = true;
                if (over(t)) return ON;
                way = rounds(t, op, NOTHING, from.n, to.n, frame);
                break;
            }
            case OP_EACH: {
                ptrdiff_t copies = arrlen(t->copies);
                Number of = way_to(t, op.b, frame);
                long long len = length_of(t, of);
                if (len < 0) t->lost = true;
                if (over(t)) return ON;
                way = rounds(t, op, of, 0, len, frame);
                drop_copies(t, copies);
                break;
            }
            case OP_BREAK:    return BROKE;
            case OP_CONTINUE: return CONTINUED;
            case OP_RETURN:
                t->result = way_to(t, op.a, frame);
                return RETURNED;
            case OP_DO: (void)value(t, op.a, frame); break;
            case OP_CONST: case OP_UNKNOWN: case OP_LOCAL: case OP_ROOT: case OP_FIELD: case OP_AT: case OP_LOAD: case OP_LEND: case OP_BINARY: case OP_WRAPS: case OP_PUSH: case OP_ENDS: case OP_TAKEN: case OP_MINUS:
            case OP_NOT: case OP_TILDE: case OP_CAST: case OP_AND: case OP_OR: case OP_LEAST: case OP_MOST: case OP_LIST: case OP_CALL: case OP_CALL_VALUE: case OP_STAGE: case OP_INLINE:
            case OP_MAKE: case OP_LISTED: case OP_VIEW: case OP_SLICE: case OP_TABLE:
                break;
        }
        if (way != ON) return way;
    }
    return ON;
}

/* Every place that `p` may lead to from the step `i` on is not known; false
 * when one is not followed. */
static bool lose(Iron_TurnNumbers *t, const Path *p, int i, Number cell) {
    for (;; i++) {
        if (cell.is != IS_CELL) return false;
        if (i == p->steps && !node(t, cell.of)->list && node(t, cell.of)->fields[cell.n].fixed) return false;
        Number of = i == p->steps && is_scalar(node(t, cell.of)->list ? elem_of(node(t, cell.of)->type) : node(t, cell.of)->fields[cell.n].type) ? NOTHING : in_cell(t, cell);
        if (i == p->steps && of.is != IS_NODE) {
            store(t, cell, NOTHING);   /* a number */
            return true;
        }
        long long first, count;
        of = viewed(t, of, &first, &count);
        if (of.is != IS_NODE) return false;
        if (i == p->steps) {   /* a list of numbers, or a table */
            Node *n = node(t, of.n);
            if ((!n->list && !n->table) || (!n->known && !n->written)) return false;
            n->written = true;
            n->known = false;
            return true;
        }
        if (p->step[i] != ELEMENT) {
            cell = field_of(t, of.n, p->step[i], 0, p->type[i]);
            continue;
        }
        const Node *in = node(t, of.n);
        long long len = !in->table ? length_of(t, of) : in->known ? hmlen(in->entries) : -1;
        if (len < 0) return false;
        bool all = true;
        for (long long k = 0; k < len && all; k++) all = lose(t, p, i + 1, (Number){ .n = k, .of = (int)of.n, .is = IS_CELL });
        return all;
    }
}

static void begin(Iron_TurnNumbers *t, const Iron_NumberSource *from, long long *left) {
    t->from = from;
    t->left = left;
    t->lost = t->stops = false;
    t->calls = 0;
    t->result = NOTHING;
    arrput(t->nodes, ((Node){ .obj = -1 }));
    arrsetlen(t->slots, 0);
    for (int i = 0; i < t->functions[0].slots; i++) arrput(t->slots, NOTHING);
}

static Iron_NumbersEnd ended(Iron_TurnNumbers *t) {
    t->result = NOTHING;
    drop_copies(t, 0);
    if (t->stops || (t->lost && (t->endless || t->untold))) return IRON_NUMBERS_NO;
    if (!t->lost) return IRON_NUMBERS_DONE;
    for (ptrdiff_t i = 0; i < arrlen(t->written); i++) {
        const Path p = t->written[i];
        if (!lose(t, &p, 0, root(t, root_of(t, p.sym, p.of)))) return IRON_NUMBERS_NO;
    }
    for (ptrdiff_t i = 0; i < arrlen(t->nodes); i++)
        for (ptrdiff_t k = 0; k < arrlen(t->nodes[i].fields); k++)
            if (t->nodes[i].fields[k].written) t->nodes[i].fields[k].v = NOTHING;
    return t->stops ? IRON_NUMBERS_NO : IRON_NUMBERS_LOST;
}

Iron_NumbersEnd iron_turn_numbers_run(Iron_TurnNumbers *t, const Iron_NumberSource *from_, long long from, long long to, long long *left) {
    begin(t, from_, left);
    const Op op = t->ops[t->loop];
    Number in = op.kind == OP_EACH ? way_to(t, op.b, 0) : NOTHING;
    if (op.kind == OP_EACH && ((t->from_start && from) || to > length_of(t, in))) return IRON_NUMBERS_NO;
    if (op.kind == OP_EACH && from && t->writes_lists && is_scalar(op.type)) {
        /* The rounds before this one may have written it. */
        long long first, count;
        const long long of = viewed(t, in, &first, &count).n;
        for (long long k = from; k < to; k++)
            if (t->from->changed(t->from->run, node(t, of)->obj, first + k)) hmput(t->nodes[of].changed, first + k, true);
    }
    if (op.kind == OP_FOR || op.kind == OP_EACH) (void)rounds(t, op, in, from, to, 0);
    else (void)run(t, t->loop, 0);
    return ended(t);
}

Iron_NumbersEnd iron_turn_numbers_each(Iron_TurnNumbers *t, const Iron_NumberSource *from, int obj, const Iron_Type *list, Iron_ListNumber *so_far,
                                       Iron_ListNumber **in, Iron_ListNumber **gives, long long *left) {
    begin(t, from, left);
    const long long of = node_of(t, obj, list).n;
    if (!node(t, of)->known) return IRON_NUMBERS_NO;
    node(t, of)->looped++;   /* (a call that writes it is seen by the next one, which is not asked) */
    const Function f = t->functions[1];
    for (ptrdiff_t k = 0; k < arrlen(node(t, of)->in) && !over(t); k++) {
        int slot = 0;
        const Iron_ListNumber at = to_list(element(t, of, k));
        arrsetlen(t->slots, 0);
        for (int i = 0; i < f.slots; i++) arrput(t->slots, NOTHING);
        if (so_far) t->slots[slot++] = of_list(*so_far);
        t->slots[slot] = of_list(at);
        t->result = NOTHING;
        (void)run(t, f.body, 0);
        const Number gave = t->result;
        t->result = NOTHING;
        drop_copies(t, 0);
        arrput(*in, to_list(element(t, of, k)));   /* (`filter` keeps what is there now) */
        if (so_far) *so_far = to_list(gave);
        else arrput(*gives, to_list(gave));
    }
    round_over(t, of);
    return ended(t);
}

static Iron_NumberValue left_value(const Iron_TurnNumbers *t, Number v) {
    if (v.is == IS_NUMBER) return (Iron_NumberValue){ .kind = IRON_NUMBER_KNOWN, .n = v.n, .count = -1 };
    if (v.is != IS_NODE || v.n < 0 || t->nodes[v.n].view) return (Iron_NumberValue){ .kind = IRON_NUMBER_UNKNOWN };
    if (t->nodes[v.n].copy) return (Iron_NumberValue){ .kind = IRON_NUMBER_MADE, .n = v.n };
    return (Iron_NumberValue){ .kind = IRON_NUMBER_OBJECT, .obj = t->nodes[v.n].obj, .count = -1 };
}

bool iron_turn_numbers_made(const Iron_TurnNumbers *t, long long made, int field, const char **name, const Iron_Type **type, Iron_NumberValue *v) {
    const Node *n = &t->nodes[made];
    if (field >= arrlen(n->fields)) return false;
    *name = n->fields[field].name;
    *type = n->fields[field].type;
    *v = left_value(t, n->fields[field].v);
    return true;
}

void iron_turn_numbers_left(const Iron_TurnNumbers *t, Iron_NumberLeft **numbers, Iron_ListLeft **lists) {
    for (ptrdiff_t i = 0; i < arrlen(t->nodes); i++) {
        const Node *n = &t->nodes[i];
        if (n->view || n->copy) continue;   /* (settled: iron_turn_numbers_made) */
        for (ptrdiff_t k = 0; k < arrlen(n->fields); k++) {
            const Field f = n->fields[k];
            if (f.fixed) continue;
            Iron_NumberPlace at = { .local = i == VARIABLES, .at = i == VARIABLES ? f.at : n->obj, .name = f.name };
            arrput(*numbers, ((Iron_NumberLeft){ .at = at, .type = f.type, .written = f.written,
                                                 .known = f.v.is == IS_NUMBER, .n = f.v.n }));
        }
        if (!n->list && !n->table) continue;
        Iron_ListLeft left = { .obj = n->obj, .type = n->type, .table = n->table, .written = n->written, .replaced = n->replaced, .known = n->known, .in = n->in };
        for (ptrdiff_t k = 0; n->table && n->written && k < hmlen(n->entries); k++) {
            const Number v = n->entries[k].value;
            arrput(left.entries, ((Iron_TableEntry){ .key = n->entries[k].key, .v = left_value(t, v) }));
        }
        arrput(*lists, left);
    }
}
