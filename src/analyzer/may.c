/* may.c: see may.h. */
#include "analyzer/may.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/caps.h"
#include "analyzer/intrinsics.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

static _Thread_local bool g_requested;

void iron_may_request(bool on) { g_requested = on; }
bool iron_may_requested(void) { return g_requested; }

/* What is known of a node, in the order it is solved: a fact that something
 * does is stronger than one that nobody knows. */
enum { F_ALLOC = 0, F_PANIC, F_ALLOC_UNKNOWN, F_PANIC_UNKNOWN, F_COUNT };

typedef struct {
    int       from, to;
    Iron_Span at;
    bool      implicit;
} MayEdge;

typedef struct {
    const Iron_Node *decl;
    const char      *label;
    bool             foreign;
    bool             reported;
    /* What the borrow checker found of its body; NULL for a global. */
    const Iron_BorrowFunc *borrow;
    const char     **calls;      /* stb_ds */
    /* The operation of its own that gives a fact (NULL: none), else the
     * edge a caller took it from. */
    const char      *what[F_COUNT];
    Iron_Span        at[F_COUNT];
    int              edge[F_COUNT];
    bool             has[F_COUNT];
} MayNode;

struct Iron_May {
    const Iron_BorrowSummaries *table;
    struct { const Iron_Node *key; const Iron_BorrowFunc *value; } *borrow;
    MayNode    *nodes;  /* stb_ds */
    MayEdge    *edges;  /* stb_ds */
    Iron_Arena *arena;
};

Iron_May *iron_may_new(const Iron_BorrowResult *borrow, Iron_Arena *arena) {
    Iron_May *m = calloc(1, sizeof(*m));
    if (!m) iron_oom_abort("may.c");
    m->arena = arena;
    m->table = borrow ? borrow->summaries : NULL;
    for (int i = 0; borrow && i < borrow->count; i++)
        if (borrow->funcs[i].decl) hmput(m->borrow, borrow->funcs[i].decl, &borrow->funcs[i]);
    return m;
}

void iron_may_free(Iron_May *m) {
    if (!m) return;
    for (int i = 0; i < (int)arrlen(m->nodes); i++) arrfree(m->nodes[i].calls);
    arrfree(m->nodes);
    arrfree(m->edges);
    hmfree(m->borrow);
    free(m);
}

/* ── What one operation does ────────────────────────────────────────────── */

/* A built-in or runtime operation. A method that is in no table is
 * unknown, so one added to the language is never taken to do nothing. */
typedef struct {
    const char *name;
    bool        allocates;
    const char *panics;  /* why, NULL: never */
    bool        stores;  /* keeps its arguments, by a copy where they are named */
} OpFact;

static const OpFact LIST_OPS[] = {
    { "len",           false, NULL, false },
    { "get",           false, "the index may be outside the list", false },
    { "get_unchecked", false, NULL, false },
    { "contains",      false, NULL, false },
    { "copy",          true,  NULL, false },
    { "view",          false, NULL, false },
    { "view_mut",      false, NULL, false },
    { "push",          true,  NULL, true },
    { "pop",           false, "the list may be empty", false },
    { "set",           false, "the index may be outside the list", true },
    { "set_unchecked", false, NULL, true },
    { "insert",        true,  "the index may be outside the list", true },
    { "remove",        false, "the index may be outside the list", false },
    { "clear",         false, NULL, false },
    { "reverse",       false, NULL, false },
    { "sort",          false, NULL, false },
    { "take",          false, NULL, false },
    { "spare",         true,  "the count may be negative", false },
    { "commit",        false, "the count may be outside the spare room", false },
    { "free",          false, NULL, false },
    { "sort_by",       true,  NULL, false },
    { "map",           true,  NULL, false },
    { "filter",        true,  NULL, false },
    { "reduce",        false, NULL, false },
    { "forEach",       false, NULL, false },
    { "sum",           false, NULL, false },
    { NULL, false, NULL, false },
};

/* Map and Set. */
static const OpFact TABLE_OPS[] = {
    { "len",    false, NULL, false }, { "has",    false, NULL, false },
    { "get",    false, NULL, false }, { "find",   false, NULL, false },
    { "get_or", false, NULL, false }, { "put",    true,  NULL, true },
    { "add",    true,  NULL, true },  { "remove", false, NULL, false },
    { "clear",  false, NULL, false },  { "take",   false, NULL, false },
    { "keys",   true,  NULL, false }, { "values", true,  NULL, false },
    { "copy",   true,  NULL, false }, { NULL,     false, NULL, false },
};

static const OpFact STRING_OPS[] = {
    { "len",         false, NULL, false }, { "byte_len",  false, NULL, false },
    { "contains",    false, NULL, false }, { "starts_with", false, NULL, false },
    { "ends_with",   false, NULL, false }, { "count",     false, NULL, false },
    { "_index_of",   false, NULL, false }, { "_rindex_of", false, NULL, false },
    { "to_int_or",   false, NULL, false }, { "to_float_or", false, NULL, false },
    { "_parse_int",  false, NULL, false }, { "_parse_float", false, NULL, false },
    { "_parse_status", false, NULL, false }, { "byte_at_or", false, NULL, false },
    { "release",     false, NULL, false },
    { "byte_at",     false, "the position may be outside the string", false },
    { "char_at",     false, "the position may be outside the string", false },
    { "from_byte",   false, "the value may not be a byte", false },
    { "upper",       true,  NULL, false }, { "lower",     true,  NULL, false },
    { "trim",        true,  NULL, false }, { "split",     true,  NULL, false },
    { "chars",       true,  NULL, false }, { "replace",   true,  NULL, false },
    { "join",        true,  NULL, false }, { "pad_left",  true,  NULL, false },
    { "pad_right",   true,  NULL, false },
    { "substring",   true,  "the range may be outside the string", false },
    { "byte_slice",  true,  "the range may be outside the string", false },
    { "repeat",      true,  "the count may be negative", false },
    { NULL, false, NULL, false },
};

/* The functions the compiler knows by name. */
static const OpFact BUILTINS[] = {
    { "len",      false, NULL, false }, { "min",   false, NULL, false },
    { "max",      false, NULL, false }, { "clamp", false, NULL, false },
    { "abs",      false, NULL, false }, { "range", false, NULL, false },
    { "print",    false, NULL, false }, { "println", false, NULL, false },
    { "readline", true,  NULL, false },
    { "fill",     true,  "the count may be negative", false },
    { "assert",   false, "the condition may be false", false },
    { NULL, false, NULL, false },
};

static const OpFact *op_find(const OpFact *ops, const char *name) {
    for (int i = 0; name && ops[i].name; i++)
        if (strcmp(ops[i].name, name) == 0) return &ops[i];
    return NULL;
}

static const char *text(Iron_May *m, const char *fmt, const char *a, const char *b) {
    char buf[320];
    snprintf(buf, sizeof(buf), fmt, a ? a : "?", b ? b : "");
    return iron_arena_strdup(m->arena, buf, strlen(buf));
}

static void site(Iron_May *m, int self, int fact, const char *what, Iron_Span at) {
    MayNode *n = &m->nodes[self];
    if (n->what[fact]) return;
    n->what[fact] = what;
    n->at[fact] = at;
    n->has[fact] = true;
}

static void unknown(Iron_May *m, int self, const char *what, Iron_Span at) {
    site(m, self, F_ALLOC_UNKNOWN, what, at);
    site(m, self, F_PANIC_UNKNOWN, what, at);
}

static void apply(Iron_May *m, int self, const OpFact *op, const char *on, Iron_Span at) {
    if (op->allocates) site(m, self, F_ALLOC, text(m, "`%s%s` allocates", on, op->name), at);
    if (op->panics) {
        char name[96];
        snprintf(name, sizeof(name), "%s%s", on, op->name);
        site(m, self, F_PANIC, text(m, "`%s`: %s", name, op->panics), at);
    }
}

static const Iron_Type *type_of(const Iron_Node *n) {
    return n && n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_MATCH_EXPR
               ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

static const Iron_Type *bare(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    return t;
}

static bool is_table(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    const char *name = t->object.decl->name;
    return iron_stdlib_origin_classify(t->object.decl->span.filename) == 1 &&
           (strncmp(name, "Map", 3) == 0 || strncmp(name, "Set", 3) == 0) &&
           (name[3] == '\0' || name[3] == '[' || name[3] == '_' || name[3] == '$');
}

/* Does a copy of a value of this type ask for memory by itself? A list, a
 * map or a set it holds is copied; a String, a `shared` handle and a
 * closure are counted. (A `copy` block is an edge of the graph.) A type
 * nested deeper than the limit is taken to. */
static bool copy_allocates(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 12) return true;
    if (is_table(t)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return copy_allocates(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 || copy_allocates(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (copy_allocates(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int i = 0; i < t->enu.decl->variant_count; i++) {
                const Iron_EnumVariant *v = (const Iron_EnumVariant *)t->enu.decl->variants[i];
                for (int k = 0; v && t->enu.variant_payload_types[i] && k < v->payload_count; k++) {
                    /* (a payload of the enum's own type is behind a box) */
                    if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[i] &&
                        t->enu.payload_is_boxed[i][k])
                        return true;
                    if (copy_allocates(t->enu.variant_payload_types[i][k], depth + 1)) return true;
                }
            }
            return false;
        case IRON_TYPE_OBJECT:
            for (int i = 0; t->object.decl && i < t->object.decl->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type
                                                            : f->field_type_cached) : NULL;
                if (copy_allocates(ft, depth + 1)) return true;
            }
            return false;
        /* An implementor may hold anything. */
        case IRON_TYPE_INTERFACE: return true;
        /* -Wswitch-enum opt-out: the other types are copied in place. */
        default: return false;
    }
}

/* `n` is written where its value is stored: naming a place there copies it. */
static void stored(Iron_May *m, int self, const Iron_Node *n) {
    if (!n || (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_FIELD_ACCESS &&
               n->kind != IRON_NODE_INDEX))
        return;
    if (copy_allocates(type_of(n), 0))
        site(m, self, F_ALLOC, "copies a value that holds a list or another allocated part",
             n->span);
}

static void stored_all(Iron_May *m, int self, Iron_Node **args, int count) {
    for (int i = 0; i < count; i++) stored(m, self, args[i]);
}

/* A call of a function value: of a parameter, which is listed, or of one
 * nothing here shows. */
static void value_called(Iron_May *m, int self, const Iron_Node *held, Iron_Span at) {
    if (held && (held->kind == IRON_NODE_LAMBDA || held->kind == IRON_NODE_FUNC_DECL))
        return;  /* counted where it is written or named: in this function */
    if (held && held->kind == IRON_NODE_PARAM) {
        const char *name = ((const Iron_Param *)held)->name;
        const char ***calls = &m->nodes[self].calls;
        for (int i = 0; i < (int)arrlen(*calls); i++)
            if (strcmp((*calls)[i], name ? name : "?") == 0) return;
        arrput(*calls, name ? name : "?");
        return;
    }
    unknown(m, self, "calls a function value that is not shown here", at);
}

/* `x / n`, `x % n`, `x << n` and their assignments. */
static void operand(Iron_May *m, int self, int proof, bool shift, Iron_Span at) {
    if (proof == IRON_OPERAND_MAY_STOP)
        site(m, self, F_PANIC, shift ? "shifts by a count that may be negative"
                                     : "divides by a value that may be zero", at);
}

static bool is_shift(int op) {
    return op == IRON_TOK_SHL || op == IRON_TOK_SHR || op == IRON_TOK_SHL_ASSIGN ||
           op == IRON_TOK_SHR_ASSIGN;
}

static void intrinsic(Iron_May *m, int self, const Iron_MethodCallExpr *mc) {
    const Iron_IntrinsicInfo *info = iron_intrinsic_info((Iron_Intrinsic)mc->intrinsic);
    const char *name = info ? info->name : mc->method;
    switch ((int)mc->intrinsic) {
        case IRON_INTR_LEADING_ZEROS: case IRON_INTR_TRAILING_ZEROS: case IRON_INTR_COUNT_ONES:
        case IRON_INTR_CLEAR_LOWEST_BIT: case IRON_INTR_LOWEST_BIT: case IRON_INTR_ROTATE_LEFT:
        case IRON_INTR_ROTATE_RIGHT: case IRON_INTR_BYTE_SWAP: case IRON_INTR_PREFIX_XOR:
        case IRON_INTR_MUL_WIDE: case IRON_INTR_MUL_HIGH: case IRON_INTR_ADD_OVERFLOW:
        case IRON_INTR_SUB_OVERFLOW: case IRON_INTR_MUL_OVERFLOW: case IRON_INTR_ADD_CARRY:
        case IRON_INTR_TO_BITS: case IRON_INTR_FROM_BITS:
        case IRON_INTR_HINT_LIKELY: case IRON_INTR_HINT_UNLIKELY:
        case IRON_INTR_STRING_BYTES: case IRON_INTR_LIST_VIEW: case IRON_INTR_LIST_VIEW_MUT:
        case IRON_INTR_VIEW_LEN: case IRON_INTR_VIEW_INDEX_OF: case IRON_INTR_VIEW_STARTS_WITH:
        case IRON_INTR_VIEW_ENDS_WITH: case IRON_INTR_VIEW_EQUALS: case IRON_INTR_VIEW_FILL:
        case IRON_INTR_VIEW_AS_READ: case IRON_INTR_SB_LEN: case IRON_INTR_SB_BYTES:
            return;
        case IRON_INTR_VIEW_SLICE:
            site(m, self, F_PANIC, "slices a view: the range may be outside it", mc->span);
            return;
        case IRON_INTR_VIEW_COPY_FROM:
            site(m, self, F_PANIC, "`copy_from`: the source may be longer than the view", mc->span);
            return;
        case IRON_INTR_VIEW_TO_LIST: case IRON_INTR_VIEW_TO_STRING: case IRON_INTR_STRING_FROM_UTF8:
        case IRON_INTR_SB_NEW:
            site(m, self, F_ALLOC, text(m, "`%s%s` allocates", name, NULL), mc->span);
            return;
        case IRON_INTR_LIST_SPARE:
            apply(m, self, op_find(LIST_OPS, "spare"), "", mc->span);
            return;
        case IRON_INTR_LIST_COMMIT:
            apply(m, self, op_find(LIST_OPS, "commit"), "", mc->span);
            return;
        case IRON_INTR_SB_PUSH_BYTE: case IRON_INTR_SB_PUSH_BYTES: case IRON_INTR_SB_PUSH_STR:
        case IRON_INTR_SB_PUSH_INT: case IRON_INTR_SB_PUSH_UINT: {
            OpFact grows = { name, true, NULL, false };
            apply(m, self, &grows, "StringBuilder.", mc->span);
            return;
        }
        /* -Wswitch-enum opt-out: an operation with no fact here is unknown. */
        default:
            unknown(m, self, text(m, "`%s%s`: this report has no fact about it", name, NULL),
                    mc->span);
    }
}

static void method_call(Iron_May *m, int self, const Iron_MethodCallExpr *mc,
                        const Iron_Node *target) {
    if (mc->intrinsic) {
        intrinsic(m, self, mc);
        return;
    }
    if (mc->is_builtin_to_string) {
        site(m, self, F_ALLOC, "`to_string` builds a String", mc->span);
        return;
    }
    const Iron_Type *t = bare(type_of(mc->object));
    if (t && t->kind == IRON_TYPE_PTR) t = bare(t->ptr.pointee);
    bool native = !target || iron_borrow_decl_is_foreign(target);
    if (native && mc->method && t &&
        (t->kind == IRON_TYPE_ARRAY || is_table(t))) {
        const OpFact *op = op_find(t->kind == IRON_TYPE_ARRAY ? LIST_OPS : TABLE_OPS, mc->method);
        if (op) {
            OpFact fact = *op;
            /* A bounded vector has its room in place and stops when it is full. */
            if (t->kind == IRON_TYPE_ARRAY && t->array.size >= 0) {
                if (strcmp(op->name, "push") == 0 || strcmp(op->name, "insert") == 0) {
                    fact.allocates = false;
                    fact.panics = "the vector may be full";
                } else if (strcmp(op->name, "copy") == 0) {
                    fact.allocates = copy_allocates(t, 0);
                }
            }
            apply(m, self, &fact, "", mc->span);
            for (int i = 0; i < mc->arg_count; i++) {
                const Iron_Type *at = type_of(mc->args[i]);
                if (at && at->kind == IRON_TYPE_FUNC)
                    value_called(m, self, iron_borrow_function_value(mc->args[i]), mc->span);
                else if (fact.stores)
                    stored(m, self, mc->args[i]);
            }
            return;
        }
    }
    if (target) return;  /* an edge of the graph */
    /* A value moved out of its place, a weak handle of an object. */
    if (mc->arg_count == 0 && mc->method &&
        (strcmp(mc->method, "take") == 0 || strcmp(mc->method, "weak") == 0))
        return;
    if (mc->is_builtin_copy || (mc->method && strcmp(mc->method, "copy") == 0)) {
        if (copy_allocates(type_of(mc->object), 0))
            site(m, self, F_ALLOC, "`copy` allocates", mc->span);
        return;
    }
    const Iron_Node *held = NULL;
    if (iron_borrow_value_call(m->table, (const Iron_Node *)mc, &held)) {
        value_called(m, self, held, mc->span);
        return;
    }
    unknown(m, self, text(m, "`%s%s`: this report has no fact about it", mc->method, NULL), mc->span);
}

static void call(Iron_May *m, int self, const Iron_CallExpr *ce, const Iron_Node *target) {
    if (ce->desugared) {
        /* `Channel[Int](4)`, `Box(v)`, `Arena(n)`: made by the runtime. */
        site(m, self, F_ALLOC, "makes a container of the runtime", ce->span);
        if (!target) site(m, self, F_PANIC_UNKNOWN, "makes a container of the runtime", ce->span);
        return;
    }
    if (ce->is_primitive_cast) {
        if (ce->resolved_type && ce->resolved_type->kind == IRON_TYPE_STRING)
            site(m, self, F_ALLOC, "builds a String", ce->span);
        return;
    }
    const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
    if (sym && sym->sym_kind == IRON_SYM_TYPE) {
        if (!target) stored_all(m, self, ce->args, ce->arg_count);
        return;
    }
    if (target) return;
    if (sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node) {
        const OpFact *op = op_find(BUILTINS, sym->name);
        if (op) {
            OpFact fact = *op;
            const Iron_Type *t = ce->resolved_type;
            if (strcmp(op->name, "fill") == 0 && t && t->kind == IRON_TYPE_ARRAY && t->array.size >= 0)
                fact.allocates = copy_allocates(t, 0);
            if (strcmp(op->name, "assert") == 0 && ce->arg_count > 0 &&
                ce->args[0]->kind == IRON_NODE_BOOL_LIT &&
                ((const Iron_BoolLit *)ce->args[0])->value)
                fact.panics = NULL;
            apply(m, self, &fact, "", ce->span);
        } else {
            unknown(m, self, text(m, "`%s%s`: this report has no fact about it", sym->name, NULL),
                    ce->span);
        }
        return;
    }
    const Iron_Node *held = NULL;
    if (iron_borrow_value_call(m->table, (const Iron_Node *)ce, &held))
        value_called(m, self, held, ce->span);
    else
        unknown(m, self, "calls something this report cannot name", ce->span);
}

void iron_may_node(Iron_May *m, int self, const Iron_Node *n, const Iron_Node *target) {
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: stored(m, self, ((const Iron_ValDecl *)n)->init); break;
        case IRON_NODE_VAR_DECL: stored(m, self, ((const Iron_VarDecl *)n)->init); break;
        case IRON_NODE_RETURN: {
            /* A local that is returned moves out. */
            const Iron_Node *v = ((const Iron_ReturnStmt *)n)->value;
            if (v && v->kind != IRON_NODE_IDENT) stored(m, self, v);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
            const Iron_Type *t = type_of(as->target);
            stored(m, self, as->value);
            operand(m, self, as->operand_proof, is_shift((int)as->op), n->span);
            if ((int)as->op == IRON_TOK_PLUS_ASSIGN && t && t->kind == IRON_TYPE_STRING)
                site(m, self, F_ALLOC, "joins strings", n->span);
            break;
        }
        case IRON_NODE_SPAWN:
            site(m, self, F_ALLOC, "`spawn` starts a task", n->span);
            break;
        case IRON_NODE_FOR:
            if (((const Iron_ForStmt *)n)->is_parallel)
                site(m, self, F_ALLOC, "a parallel `for` starts tasks", n->span);
            break;
        case IRON_NODE_INTERP_STRING:
            site(m, self, F_ALLOC, "builds a String", n->span);
            break;
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *be = (const Iron_BinaryExpr *)n;
            operand(m, self, be->operand_proof, is_shift((int)be->op), n->span);
            if (be->is_string_concat) site(m, self, F_ALLOC, "joins strings", n->span);
            break;
        }
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)n;
            if (ix->operand_proof != IRON_OPERAND_SAFE)
                site(m, self, F_PANIC, "the index may be outside", n->span);
            break;
        }
        case IRON_NODE_SLICE: {
            const Iron_SliceExpr *sl = (const Iron_SliceExpr *)n;
            const Iron_Type *t = bare(type_of(sl->object));
            if (!t || t->kind != IRON_TYPE_VIEW)
                site(m, self, F_ALLOC, "a slice copies its elements", n->span);
            if (sl->start || sl->end)
                site(m, self, F_PANIC, "the range of a slice may be outside", n->span);
            break;
        }
        case IRON_NODE_LAMBDA:
            if (((const Iron_LambdaExpr *)n)->capture_count > 0)
                site(m, self, F_ALLOC, "makes a closure that captures variables", n->span);
            break;
        case IRON_NODE_HEAP:
            site(m, self, F_ALLOC, "`heap` allocates", n->span);
            break;
        case IRON_NODE_RC:
            site(m, self, F_ALLOC, "`shared` allocates", n->span);
            break;
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *al = (const Iron_ArrayLit *)n;
            const Iron_Type *t = bare(type_of(n));
            if (al->element_count > 0 && (!t || t->kind != IRON_TYPE_ARRAY || t->array.size < 0))
                site(m, self, F_ALLOC, "builds a list", n->span);
            stored_all(m, self, al->elements, al->element_count);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)n;
            const Iron_Type *t = ec->resolved_type;
            if (t && t->kind == IRON_TYPE_ENUM && t->enu.payload_is_boxed && ec->arg_count > 0)
                site(m, self, F_ALLOC, "makes a value of a recursive enum", n->span);
            stored_all(m, self, ec->args, ec->arg_count);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
            if (ce->desugared) {
                site(m, self, F_ALLOC, "makes a container of the runtime", n->span);
                if (!target)
                    site(m, self, F_PANIC_UNKNOWN, "makes a container of the runtime", n->span);
            } else if (!target) {
                stored_all(m, self, ce->args, ce->arg_count);
            }
            break;
        }
        case IRON_NODE_CALL: call(m, self, (const Iron_CallExpr *)n, target); break;
        case IRON_NODE_METHOD_CALL:
            method_call(m, self, (const Iron_MethodCallExpr *)n, target);
            break;
        /* These do nothing of their own: what their parts do is found there. */
        case IRON_NODE_IF: case IRON_NODE_WHILE: case IRON_NODE_MATCH: case IRON_NODE_DEFER:
        case IRON_NODE_LEAK: case IRON_NODE_FREE: case IRON_NODE_BLOCK: case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
        case IRON_NODE_IN_ARENA: case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_STRING_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT: case IRON_NODE_UNARY: case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_WEAK_RC_NULL: case IRON_NODE_COMPTIME:
        case IRON_NODE_IS: case IRON_NODE_AWAIT: case IRON_NODE_PARAM: case IRON_NODE_FIELD:
        case IRON_NODE_MATCH_CASE: case IRON_NODE_ENUM_VARIANT: case IRON_NODE_TYPE_ANNOTATION:
        case IRON_NODE_PATTERN: case IRON_NODE_ERROR:
            break;
        /* -Wswitch-enum opt-out: a kind added later is unknown until it is
         * given a line above. */
        default:
            unknown(m, self, "a construct this report has no fact about", n->span);
            break;
    }
}

/* ── The graph ──────────────────────────────────────────────────────────── */

void iron_may_library(Iron_May *m, int self, const char *what, Iron_Span at) {
    unknown(m, self, what, at);
}

void iron_may_add(Iron_May *m, const Iron_Node *decl, const char *label, bool foreign,
                  uint8_t caps, bool reported) {
    MayNode n;
    memset(&n, 0, sizeof(n));
    n.decl = decl;
    n.label = label;
    n.foreign = foreign;
    n.reported = reported;
    ptrdiff_t at = hmgeti(m->borrow, decl);
    n.borrow = at >= 0 ? m->borrow[at].value : NULL;
    arrput(m->nodes, n);
    if (!foreign) return;
    int self = (int)arrlen(m->nodes) - 1;
    const char *file = decl->span.filename;
    if (iron_origin_is_library_stub(file)) {
        unknown(m, self, "a function of a library whose stub does not state it", decl->span);
        return;
    }
    if (iron_stdlib_origin_classify(file) != 1) {
        unknown(m, self, "an `extern func`: what C code does is not known", decl->span);
        return;
    }
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        /* (`map`, `filter`: what a list method does depends on the kind of
         * list, so it is counted at the call, method_call.) */
        if (md->type_name && strcmp(md->type_name, "__Array") == 0 &&
            op_find(LIST_OPS, md->method_name))
            return;
        const OpFact *op = md->type_name && strcmp(md->type_name, "String") == 0
                               ? op_find(STRING_OPS, md->method_name) : NULL;
        if (op) {
            apply(m, self, op, "String.", decl->span);
            return;
        }
    }
    if (caps != IRON_CAP_ALL && (caps & IRON_CAP_PANIC))
        site(m, self, F_PANIC, "stops the program on purpose", decl->span);
    unknown(m, self, "a function of the runtime this report has no fact about", decl->span);
}

void iron_may_edge(Iron_May *m, int from, int to, Iron_Span at, bool implicit) {
    MayEdge e = { from, to, at, implicit };
    arrput(m->edges, e);
}

/* The checks that a pointer is live and that a value is not changed while it
 * is held cannot fire in a body the borrow checker verified, called by
 * bodies it verified. In any other body they can, at what it found first.
 * A finding that is not of such a check (raw memory, a call of C code, a
 * race), and a body that is vouched for, leave the answer open. */
static void held_checks(Iron_May *m) {
    for (int i = 0; i < (int)arrlen(m->nodes); i++) {
        const MayNode *n = &m->nodes[i];
        const Iron_BorrowFunc *b = n->borrow;
        if (n->foreign || !b || b->stamp == IRON_BORROW_STAMP_VERIFIED ||
            b->stamp == IRON_BORROW_STAMP_FOREIGN)
            continue;
        if (b->stamp == IRON_BORROW_STAMP_VOUCHED) {
            site(m, i, F_PANIC_UNKNOWN, "`//iron:noborrow`: the borrow checker does not verify it",
                 n->decl->span);
            continue;
        }
        bool stops = b->reason_code == IRON_ERR_BORROW_CONSUMED ||
                     b->reason_code == IRON_ERR_BORROW_OUTLIVES ||
                     b->reason_code == IRON_ERR_BORROW_STRUCTURAL ||
                     b->reason_code == IRON_ERR_BORROW_LONG_LIVED;
        site(m, i, stops ? F_PANIC : F_PANIC_UNKNOWN,
             text(m, "the borrow checker does not verify it: %s%s",
                  b->reason_message ? b->reason_message : "a rule could not finish", NULL),
             b->reason_message && b->reason_span.line ? b->reason_span : n->decl->span);
    }
}

/* Breadth first from the operations, so every path is a shortest one. */
static void solve(Iron_May *m, int fact, const int *first, const int *next) {
    int *queue = NULL;
    for (int i = 0; i < (int)arrlen(m->nodes); i++)
        if (m->nodes[i].has[fact]) arrput(queue, i);
    for (ptrdiff_t at = 0; at < arrlen(queue); at++) {
        for (int e = first[queue[at]]; e >= 0; e = next[e]) {
            MayNode *caller = &m->nodes[m->edges[e].from];
            if (caller->has[fact]) continue;
            caller->has[fact] = true;
            caller->edge[fact] = e;
            arrput(queue, m->edges[e].from);
        }
    }
    arrfree(queue);
}

static void read_path(Iron_May *m, int self, int fact, Iron_MayStep **out, int *len) {
    int count = 1;
    for (int n = self; !m->nodes[n].what[fact]; n = m->edges[m->nodes[n].edge[fact]].to) count++;
    Iron_MayStep *steps = iron_arena_alloc(m->arena, sizeof(*steps) * (size_t)count,
                                           _Alignof(Iron_MayStep));
    if (!steps) iron_oom_abort("may.c");
    int k = 0;
    for (int n = self;; k++) {
        const MayNode *node = &m->nodes[n];
        bool last = node->what[fact] != NULL;
        const MayEdge *e = last ? NULL : &m->edges[node->edge[fact]];
        Iron_Span at = last ? node->at[fact] : e->at;
        /* A foreign function has no body to point into. */
        steps[k].func = node->label;
        steps[k].file = at.filename ? at.filename : "";
        steps[k].line = at.line;
        steps[k].what = last ? node->what[fact]
                             : text(m, e->implicit ? "a value used here runs `%s`%s" : "calls `%s`%s",
                                    m->nodes[e->to].label, NULL);
        if (last) break;
        n = e->to;
    }
    *out = steps;
    *len = k + 1;
}

static int cmp_funcs(const void *a, const void *b) {
    const Iron_MayFunc *x = a, *y = b;
    int f = strcmp(x->file, y->file);
    if (f) return f;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    return strcmp(x->name, y->name);
}

Iron_MayResult *iron_may_solve(Iron_May *m) {
    int nodes = (int)arrlen(m->nodes), edges = (int)arrlen(m->edges);
    int *first = malloc(sizeof(int) * (size_t)(nodes + 1));
    int *next = malloc(sizeof(int) * (size_t)(edges + 1));
    if (!first || !next) iron_oom_abort("may.c");
    for (int i = 0; i < nodes; i++) first[i] = -1;
    /* The callers of a function, in the order they were added. */
    for (int e = edges - 1; e >= 0; e--) {
        next[e] = first[m->edges[e].to];
        first[m->edges[e].to] = e;
    }
    held_checks(m);
    for (int f = 0; f < F_COUNT; f++) solve(m, f, first, next);
    free(first);
    free(next);

    Iron_MayResult *r = ARENA_ALLOC(m->arena, Iron_MayResult);
    if (!r) iron_oom_abort("may.c");
    int count = 0;
    for (int i = 0; i < nodes; i++) count += m->nodes[i].reported;
    r->funcs = iron_arena_alloc(m->arena, sizeof(Iron_MayFunc) * (size_t)(count + 1),
                                _Alignof(Iron_MayFunc));
    if (!r->funcs) iron_oom_abort("may.c");
    for (int i = 0; i < nodes; i++) {
        const MayNode *n = &m->nodes[i];
        if (!n->reported) continue;
        Iron_MayFunc *f = &r->funcs[r->count];
        memset(f, 0, sizeof(*f));
        f->name = n->label;
        f->file = n->decl->span.filename ? n->decl->span.filename : "";
        f->line = n->decl->span.line;
        f->is_initializer = n->decl->kind == IRON_NODE_VAL_DECL ||
                            n->decl->kind == IRON_NODE_VAR_DECL;
        for (int q = 0; q < IRON_MAY_QUESTIONS; q++) {
            int fact = n->has[q] ? q : n->has[q + IRON_MAY_QUESTIONS] ? q + IRON_MAY_QUESTIONS : -1;
            if (fact < 0) continue;
            f->answer[q] = fact == q ? IRON_MAY_YES : IRON_MAY_UNKNOWN;
            read_path(m, i, fact, &f->path[q], &f->path_len[q]);
        }
        f->call_count = (int)arrlen(n->calls);
        if (f->call_count > 0) {
            f->calls = iron_arena_alloc(m->arena, sizeof(char *) * (size_t)f->call_count,
                                        _Alignof(char *));
            if (!f->calls) iron_oom_abort("may.c");
            memcpy(f->calls, n->calls, sizeof(char *) * (size_t)f->call_count);
        }
        r->count++;
    }
    if (r->count > 1) qsort(r->funcs, (size_t)r->count, sizeof(Iron_MayFunc), cmp_funcs);
    return r;
}

/* ── The reports ────────────────────────────────────────────────────────── */

static const char *const ANSWERS[] = { "no", "unknown", "may" };

static void json_str(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p < 0x20) fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

/* The initializer of a global is listed when it does something, as in the
 * report of the capabilities. */
static bool listed(const Iron_MayFunc *f, Iron_MayQuestion q) {
    return !f->is_initializer || f->answer[q] != IRON_MAY_NO;
}

void iron_may_report(const Iron_MayResult *result, Iron_MayQuestion q, FILE *out, bool json) {
    int per[3] = { 0, 0, 0 }, total = 0;
    int count = result ? result->count : 0;
    if (json)
        fprintf(out, "{\n  \"report\": \"%s\",\n  \"functions\": [",
                q == IRON_MAY_ALLOCATE ? "allocates" : "panics");
    for (int i = 0; i < count; i++) {
        const Iron_MayFunc *f = &result->funcs[i];
        if (!listed(f, q)) continue;
        per[f->answer[q]]++;
        if (json) {
            fputs(total ? ",\n    {\"name\": " : "\n    {\"name\": ", out);
            json_str(out, f->name);
            fprintf(out, ", \"kind\": \"%s\", \"file\": ", f->is_initializer ? "initializer" : "function");
            json_str(out, f->file);
            fprintf(out, ", \"line\": %u, \"answer\": \"%s\", \"calls\": [", f->line,
                    ANSWERS[f->answer[q]]);
            for (int k = 0; k < f->call_count; k++) {
                if (k) fputs(", ", out);
                json_str(out, f->calls[k]);
            }
            fputs("], \"path\": [", out);
            for (int k = 0; k < f->path_len[q]; k++) {
                const Iron_MayStep *s = &f->path[q][k];
                fputs(k ? ", {\"function\": " : "{\"function\": ", out);
                json_str(out, s->func);
                fputs(", \"file\": ", out);
                json_str(out, s->file);
                fprintf(out, ", \"line\": %u, \"what\": ", s->line);
                json_str(out, s->what);
                fputc('}', out);
            }
            fputs("]}", out);
        } else {
            fprintf(out, "%-7s  %s%s  %s:%u", ANSWERS[f->answer[q]], f->name,
                    f->is_initializer ? " (initializer)" : "", f->file, f->line);
            for (int k = 0; k < f->call_count; k++)
                fprintf(out, "%s%s", k ? ", " : "  [and what it is given: ", f->calls[k]);
            fputs(f->call_count ? "]\n" : "\n", out);
            for (int k = 0; k < f->path_len[q]; k++) {
                const Iron_MayStep *s = &f->path[q][k];
                fprintf(out, "           %s:%u  %s: %s\n", s->file, s->line, s->func, s->what);
            }
        }
        total++;
    }
    if (json)
        fprintf(out, "%s],\n  \"totals\": {\"listed\": %d, \"may\": %d, \"unknown\": %d, "
                "\"no\": %d}\n}\n", total ? "\n  " : "", total, per[IRON_MAY_YES],
                per[IRON_MAY_UNKNOWN], per[IRON_MAY_NO]);
    else
        fprintf(out, "%s: may %d, unknown %d, no %d\n",
                q == IRON_MAY_ALLOCATE ? "allocates" : "panics", per[IRON_MAY_YES],
                per[IRON_MAY_UNKNOWN], per[IRON_MAY_NO]);
}
