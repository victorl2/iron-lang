/* Transitive effects: the purity tiers and checked capabilities. See
 * effects.h and caps.h. */
#include "analyzer/effects.h"
#include "analyzer/may.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/intrinsics.h"
#include "analyzer/generics.h"
#include "analyzer/method_index.h"
#include "analyzer/typecheck.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "analyzer/borrow_builtins.h"
#include "vendor/stb_ds.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* HARD-05: cooperative cancellation (same helper as the other passes). */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag && atomic_load_explicit(flag, memory_order_relaxed);
}

/* Writes a module global: not a capability, the purity tiers read it. It
 * travels in the same byte as the capabilities. */
#define EFF_GLOBAL_WRITE 0x80u
/* Reads a file while the program is compiled (`comptime read_file`). No
 * capability of the program, which does nothing; it counts as `io` for the
 * limit a program sets on a vendored library (#3275). */
#define EFF_BUILD_READ 0x100u
#define EFF_BUILD_READ_BIT 8
#define EFF_BITS 9
/* What the purity tiers count as I/O. */
#define EFF_IO_LIKE (IRON_CAP_IO | IRON_CAP_NET | IRON_CAP_FFI)
/* The first stub format whose functions state their capabilities. */
#define STUB_CAPS_FORMAT 5

typedef struct {
    int       to;
    Iron_Span at;
    bool      implicit;  /* a block the compiler runs for a value used here */
    bool      at_build;  /* a call the compiler makes, in a `comptime` */
    /* From a library to code of the program that came with a value or a
     * type the program gave it: not what the library does (is_given). */
    bool      given;
} EffEdge;

typedef struct {
    int from;
    int edge;  /* into nodes[from].callees */
} EffCaller;

/* One node of the effect graph: a function or method of the program, or a
 * global with an initializer, which runs before `main` (#3264). */
typedef struct {
    Iron_Node  *decl;
    Iron_Node  *body;      /* NULL: no Iron body, its capabilities are declared */
    const char *label;
    uint16_t    caps;      /* IRON_CAP_* | EFF_GLOBAL_WRITE | EFF_BUILD_READ */
    /* Where each capability comes from: a callee (via_to) or, at -1, the
     * function's own body (via_what: the call or `spawn`). */
    int         via_to[EFF_BITS];
    const char *via_what[EFF_BITS];
    Iron_Span   via_at[EFF_BITS];
    bool        via_implicit[EFF_BITS];
    EffEdge    *callees;   /* stb_ds */
    EffCaller  *callers;   /* stb_ds */
    bool        foreign;   /* no Iron body */
    bool        is_extern; /* a program's own `extern func` */
    bool        is_initializer; /* a global initializer or a library startup function */
    /* The bound it is checked against. */
    bool        has_bound;
    uint8_t     bound;
    const char *bound_from;
    /* The program's limit on the vendored library it belongs to, which
     * nothing in the library changes. */
    const char *library;   /* NULL: no limit */
    uint8_t     limit;
    bool        in_program; /* neither vendored, nor a library's stub, nor the standard library */
    bool        fits_types; /* an instance of a generic, or an interface's default body */
    bool        queued;
} EffNode;

/* An object (or patch block) with a `//iron:caps` line. */
typedef struct {
    const Iron_ObjectDecl *od;
    uint8_t                caps;
    const char            *text;   /* the list as written */
    bool                   std;    /* of the standard library */
} HintedObj;

/* What a value of a type may run without a call being written. */
typedef struct {
    int        *nodes;      /* stb_ds: drop, copy, hash and equals blocks */
    uint8_t     lib;        /* those of library types, as their stubs state */
    const char *lib_type;
    /* `lib_type` is no type of the library but a value that may come from
     * it, an interface or a function value, and hold anything. */
    bool        lib_unknown;
    /* A library type whose stub says its values run blocks, whatever their
     * capabilities. */
    const char *lib_blocks;
} TypeBlocks;

/* A closure of the program that owns values: it ends them (#1776). */
typedef struct {
    int                    param_count;
    const Iron_LambdaExpr *lam;
} Closure;

typedef struct {
    Iron_Program                *program;
    const Iron_BorrowSummaries  *table;
    EffNode                     *nodes;       /* stb_ds */
    struct { const Iron_Node *key; int value; }        *index;    /* decl -> node */
    struct { const Iron_Node *key; bool value; }       *globals;  /* top-level bindings */
    struct { const Iron_Node *key; int *value; }       *impls;    /* interface signature -> nodes */
    struct { const char *key; int *value; }            *blocks;   /* type name -> block nodes */
    struct { const Iron_Type *key; TypeBlocks value; } *of_type;
    struct { const char *key; const Iron_ObjectDecl **value; } *implementors; /* interface name -> objects */
    Closure                     *closures;    /* stb_ds, closures_of */
    bool                         closures_read;
    bool                         has_stub;    /* a library is linked by its stub */
    const Iron_Type            **walk_todo;   /* type_blocks: kept between walks */
    const Iron_Type            **walk_met;
    struct { int key; bool value; }                    *cur_edges;
    HintedObj                   *hinted;      /* stb_ds */
    Iron_Span                   *reported;    /* stb_ds: hint errors and E0384 sites already reported */
    bool                         any_blocks;
    int                          cur;
    Iron_Arena                  *arena;
    Iron_DiagList               *diags;
    bool                         in_pure;
    bool                         limits;      /* a vendored library has one */
    Iron_MethodIndex            *methods;     /* built when first asked */
    Iron_May                    *may;         /* NULL: no report asked (may.h) */
} EffCtx;

/* ── Labels and hints ────────────────────────────────────────────────────── */

static const char *decl_label(Iron_Arena *arena, const Iron_Node *d) {
    char buf[512];
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        if (fd->is_test) snprintf(buf, sizeof(buf), "test \"%s\"", fd->test_name ? fd->test_name : "");
        else snprintf(buf, sizeof(buf), "%s", fd->name ? fd->name : "?");
    } else if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count > 0) {
        /* `val (a, b) = f()` */
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        size_t at = 0;
        buf[0] = '\0';
        for (int i = 0; i < vd->binding_count && at < sizeof(buf); i++) {
            const char *name = vd->binding_names && vd->binding_names[i] ? vd->binding_names[i] : "_";
            int n = snprintf(buf + at, sizeof(buf) - at, "%s%s", i ? ", " : "", name);
            if (n < 0) break;
            at += (size_t)n;
        }
    } else if (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL) {
        const char *name = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->name
                                                         : ((const Iron_VarDecl *)d)->name;
        snprintf(buf, sizeof(buf), "%s", name ? name : "?");
    } else {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        const char *t = md->type_name ? md->type_name : "?";
        if (strcmp(t, "__Array") == 0) t = "[T]";
        snprintf(buf, sizeof(buf), "%s.%s", t, md->method_name ? md->method_name : "?");
    }
    return iron_arena_strdup(arena, buf, strlen(buf));
}

static const Iron_Directive *decl_dirs(const Iron_Node *d, int *count) {
    *count = 0;
    if (!d) return NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        *count = ((const Iron_FuncDecl *)d)->directive_count;
        return ((const Iron_FuncDecl *)d)->directives;
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        *count = ((const Iron_MethodDecl *)d)->directive_count;
        return ((const Iron_MethodDecl *)d)->directives;
    }
    if (d->kind == IRON_NODE_OBJECT_DECL) {
        *count = ((const Iron_ObjectDecl *)d)->directive_count;
        return ((const Iron_ObjectDecl *)d)->directives;
    }
    return NULL;
}

/* The text after `caps` of an `//iron:caps` line, else NULL. */
static const char *caps_text(const Iron_Directive *dir) {
    if (dir->trailing || !dir->key || strcmp(dir->key, "iron") != 0 || !dir->value) return NULL;
    const char *v = dir->value;
    if (strncmp(v, "caps", 4) != 0) return NULL;
    if (v[4] != '\0' && v[4] != ' ' && v[4] != '\t') return NULL;
    return v + 4;
}

static bool span_seen(EffCtx *c, Iron_Span sp) {
    for (int i = 0; i < (int)arrlen(c->reported); i++) {
        Iron_Span r = c->reported[i];
        if (r.line == sp.line && r.col == sp.col &&
            (r.filename == sp.filename ||
             (r.filename && sp.filename && strcmp(r.filename, sp.filename) == 0)))
            return true;
    }
    arrput(c->reported, sp);
    return false;
}

static void hint_error(EffCtx *c, const Iron_Node *d, uint32_t line, const char *msg,
                       const char *help) {
    Iron_Span sp = iron_span_make(d->span.filename, line, 1, line, 1);
    /* An instance of a generic template carries the template's lines. */
    if (span_seen(c, sp)) return;
    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_CAPS_HINT, sp,
                   iron_arena_strdup(c->arena, msg, strlen(msg)), help);
}

#define CAPS_LIST_HELP \
    "the capabilities are io, net, spawn, time, random, ffi and panic; `none` and `all` stand alone"

/* Reads the `//iron:caps` line above `d`. 1 with the list in *caps (and
 * whether it is the `blocks` form of a library stub), 0 when there is
 * none, -1 when it is malformed (reported). */
static int read_hint(EffCtx *c, const Iron_Node *d, uint8_t *caps, const char **text,
                     bool *blocks) {
    int count = 0, found = 0;
    const Iron_Directive *dirs = decl_dirs(d, &count);
    if (blocks) *blocks = false;
    for (int i = 0; i < count; i++) {
        const char *t = caps_text(&dirs[i]);
        if (!t) continue;
        if (found) {
            hint_error(c, d, dirs[i].line, "`//iron:caps` is stated twice for one declaration",
                       "keep one line; it lists every capability allowed");
            return -1;
        }
        found = 1;
        while (*t == ' ' || *t == '\t') t++;
        bool is_blocks = strncmp(t, "blocks", 6) == 0 && (t[6] == ' ' || t[6] == '\t');
        if (is_blocks) {
            if (d->kind != IRON_NODE_OBJECT_DECL || !iron_origin_is_library_stub(d->span.filename)) {
                hint_error(c, d, dirs[i].line,
                           "`//iron:caps blocks` outside a library stub",
                           "the compiler writes it above an object of a `.iron-stub`; above an "
                           "object of a program, `//iron:caps` bounds its methods");
                return -1;
            }
            t += 6;
            if (blocks) *blocks = true;
        }
        const char *bad;
        size_t bad_len;
        if (!iron_caps_parse(t, caps, &bad, &bad_len)) {
            char msg[320];
            if (bad_len)
                snprintf(msg, sizeof(msg), "`//iron:caps`: `%.*s` is not a capability",
                         (int)(bad_len > 60 ? 60 : bad_len), bad);
            else
                snprintf(msg, sizeof(msg), "`//iron:caps` needs a list of capabilities, or `none`");
            hint_error(c, d, dirs[i].line, msg, CAPS_LIST_HELP);
            return -1;
        }
        if (text) *text = t;
    }
    return found;
}

/* A file of the standard library. When a stdlib file was prepended
 * without a `-- @file:` marker (a source path that cannot be quoted), its
 * declarations carry the user file's name and the two cannot be told
 * apart; then every function with no body is read as a runtime function,
 * as lowering does. */
static bool std_file(const char *file) {
    int k = iron_stdlib_origin_classify(file);
    return k == 1 || (k < 0 && file && iron_origin_may_declare_summary(file));
}

/* The object or patch block with a `//iron:caps` line that a method takes
 * its bound (or, without a body, its capabilities) from: the block it is
 * written in, else the object of its type declared in the same file (in
 * the standard library, in any of its files). */
static const HintedObj *block_hint(EffCtx *c, const Iron_MethodDecl *md) {
    const char *file = md->span.filename;
    if (!file || arrlen(c->hinted) == 0) return NULL;
    for (int i = 0; i < (int)arrlen(c->hinted); i++) {
        const Iron_ObjectDecl *od = c->hinted[i].od;
        if (!od->span.filename || strcmp(od->span.filename, file) != 0) continue;
        if (od->span.line <= md->span.line && md->span.line <= od->span.end_line)
            return &c->hinted[i];
    }
    bool file_std = std_file(file);
    for (int i = 0; i < (int)arrlen(c->hinted); i++) {
        const Iron_ObjectDecl *od = c->hinted[i].od;
        if (od->is_patch || !od->name || !md->type_name || strcmp(od->name, md->type_name) != 0)
            continue;
        if (od->span.filename && strcmp(od->span.filename, file) == 0) return &c->hinted[i];
        if (c->hinted[i].std && file_std) return &c->hinted[i];
    }
    return NULL;
}

static const char *quoted_bound(EffCtx *c, const char *fmt, const char *text, const char *name) {
    char buf[256], list[96];
    uint8_t caps = 0;
    if (iron_caps_parse(text, &caps, NULL, NULL)) iron_caps_text(caps, list, sizeof(list));
    else snprintf(list, sizeof(list), "%s", text ? text : "");
    snprintf(buf, sizeof(buf), fmt, list, name ? name : "");
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

static void package_bound(EffCtx *c, EffNode *e, uint8_t pkg) {
    e->has_bound = true;
    e->bound = pkg;
    char list[96];
    e->bound_from = quoted_bound(c, "the package's `caps = \"%s\"`",
                                 iron_caps_text(pkg, list, sizeof(list)), NULL);
}

/* Capabilities of a function with no Iron body, and the bound of one with
 * a body. */
static void settle_decl(EffCtx *c, EffNode *e) {
    const Iron_Node *d = e->decl;
    const char *file = d->span.filename;
    uint8_t own = 0;
    const char *own_text = NULL;
    int has_own = read_hint(c, d, &own, &own_text, NULL);
    const HintedObj *block =
        d->kind == IRON_NODE_METHOD_DECL ? block_hint(c, (const Iron_MethodDecl *)d) : NULL;
    if (e->foreign) {
        for (int i = 0; i < IRON_CAP_COUNT; i++) {
            e->via_to[i] = -1;
            e->via_what[i] = e->label;
            e->via_at[i] = d->span;
        }
        bool stdlib = std_file(file);
        bool stub = iron_origin_is_library_stub(file);
        if (!stdlib && !stub) {
            /* A program's own C code: it can do anything. */
            e->is_extern = true;
            if (has_own > 0) {
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "`//iron:caps` on the extern function `%s`: what C code does is not checked",
                         e->label);
                int count = 0;
                const Iron_Directive *dirs = decl_dirs(d, &count);
                uint32_t line = d->span.line;
                for (int i = 0; i < count; i++)
                    if (caps_text(&dirs[i])) { line = dirs[i].line; break; }
                hint_error(c, d, line, msg,
                           "remove it; a call to an `extern func` has every capability");
            }
            e->caps = IRON_CAP_ALL;
            return;
        }
        /* Unlike a public function, the library's initialization runs
         * unconditionally, under the consuming package's bound (#3305).
         * Read its capabilities like any other stub declaration below. */
        if (d->kind == IRON_NODE_FUNC_DECL &&
            iron_origin_is_stub_library_init(file, ((const Iron_FuncDecl *)d)->name)) {
            e->is_initializer = true;
            uint8_t pkg;
            if (iron_caps_default_bound(&pkg)) package_bound(c, e, pkg);
        }
        if (stub && (iron_borrow_stub_unreadable(file) ||
                     iron_stub_borrow_version(file) < STUB_CAPS_FORMAT)) {
            e->caps = IRON_CAP_ALL;
            return;
        }
        if (has_own > 0) e->caps = own;
        else if (has_own == 0 && block) e->caps = block->caps;
        else {
            e->caps = IRON_CAP_ALL;
            /* IRON_CAPS_AUDIT: every runtime function of the standard
             * library states its capabilities (tests/integration). */
            if (stdlib && has_own == 0 && getenv("IRON_CAPS_AUDIT")) {
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "the runtime function `%s` of the standard library states no capabilities",
                         e->label);
                hint_error(c, d, d->span.line, msg, "add `//iron:caps` above it or above its object");
            }
        }
        return;
    }
    if (has_own < 0) return;
    if (has_own > 0) {
        if (own == IRON_CAP_ALL) return;
        e->has_bound = true;
        e->bound = own;
        e->bound_from = quoted_bound(c, "its `//iron:caps %s`", own_text, NULL);
        return;
    }
    /* In the standard library the line above an object states what its
     * runtime functions do; its Iron code is inferred. */
    if (block && !block->std) {
        if (block->caps == IRON_CAP_ALL) return;
        e->has_bound = true;
        e->bound = block->caps;
        e->bound_from = quoted_bound(c, "the `//iron:caps %s` of `%s`", block->text, block->od->name);
        return;
    }
    if (d->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)d)->is_test) return;
    uint8_t pkg;
    if (iron_caps_bound_for_file(file, &pkg)) package_bound(c, e, pkg);
}

/* Whose code a node is, and the program's limit on it. */
static void settle_origin(EffNode *e) {
    const Iron_Node *d = e->decl;
    const char *file = d->span.filename;
    const char *library;
    e->in_program = !std_file(file) && !iron_origin_is_library_stub(file) &&
                    !iron_caps_file_is_vendored(file);
    if (iron_caps_limit_for_file(file, &e->limit, &library)) e->library = library;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        e->fits_types = iron_generics_instance_of(((const Iron_FuncDecl *)d)->name, NULL, NULL) != NULL;
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        e->fits_types = md->is_iface_default ||
                        iron_generics_instance_of(md->method_name, NULL, NULL) ||
                        iron_generics_instance_of(md->type_name, NULL, NULL);
    }
}

/* ── Direct effects and call edges ──────────────────────────────────────── */

static void add_direct(EffCtx *c, uint16_t caps, const char *what, Iron_Span at) {
    EffNode *self = &c->nodes[c->cur];
    for (int i = 0; i < EFF_BITS; i++) {
        uint16_t bit = (uint16_t)(1u << i);
        if (!(caps & bit) || (self->caps & bit)) continue;
        self->caps |= bit;
        self->via_to[i] = -1;
        self->via_what[i] = what;
        self->via_at[i] = at;
    }
}

typedef enum {
    EDGE_NAMED,     /* a call to the function it names */
    EDGE_CHOSEN,    /* a method call: which body runs may depend on a type it is given */
    EDGE_DISPATCH,  /* one of the implementations of an interface method */
    EDGE_IMPLICIT,  /* a block the compiler runs for a value */
    EDGE_BUILD,     /* in a `comptime` */
} EdgeKind;

/* Is `to`, reached from the node being read, code of the program that a
 * library runs only because the program gave it a value or a type: the
 * implementation of an interface, a method or a block of the program's own
 * type? It counts for the program, not for the library's limit, as a
 * function value the program gives it does. A function of the program that
 * the library calls by name is the library's doing, and so is anything of
 * another vendored library: it can reach that one without the program. */
static bool is_given(const EffCtx *c, int to, EdgeKind kind) {
    const EffNode *from = &c->nodes[c->cur];
    if (from->in_program || !c->nodes[to].in_program) return false;
    return kind == EDGE_DISPATCH || kind == EDGE_IMPLICIT ||
           (kind == EDGE_CHOSEN && from->fits_types);
}

static void add_edge(EffCtx *c, int to, Iron_Span at, EdgeKind kind) {
    if (to < 0 || to == c->cur) return;
    bool given = c->limits && is_given(c, to, kind);
    /* One edge for each callee and what it carries. */
    int key = to * 4 + (kind == EDGE_BUILD ? 2 : given ? 1 : 0);
    if (hmgeti(c->cur_edges, key) >= 0) return;
    hmput(c->cur_edges, key, true);
    EffEdge e = { to, at, kind == EDGE_IMPLICIT, kind == EDGE_BUILD, given };
    arrput(c->nodes[c->cur].callees, e);
    EffCaller k = { c->cur, (int)arrlen(c->nodes[c->cur].callees) - 1 };
    arrput(c->nodes[to].callers, k);
    /* (What a `comptime` calls runs in the compiler, not in the program.) */
    if (c->may && kind != EDGE_BUILD) iron_may_edge(c->may, c->cur, to, at, kind == EDGE_IMPLICIT);
}

/* A call to `decl`: the function itself, or every implementation of an
 * interface method. */
static void add_target(EffCtx *c, const Iron_Node *decl, Iron_Span at, EdgeKind kind) {
    ptrdiff_t k = hmgeti(c->index, decl);
    if (k >= 0) {
        add_edge(c, c->index[k].value, at, kind);
        return;
    }
    ptrdiff_t s = hmgeti(c->impls, decl);
    for (int i = 0; s >= 0 && i < (int)arrlen(c->impls[s].value); i++)
        add_edge(c, c->impls[s].value[i], at, kind == EDGE_BUILD ? kind : EDGE_DISPATCH);
}

static void builtin_call(EffCtx *c, const char *name, Iron_Span at) {
    static const char *const k_none[] = { "len", "min", "max", "clamp", "abs", "range",
                                          "fill", NULL };
    if (!name) return;
    if (!strcmp(name, "read_file")) {
        /* It exists only in the compiler: the function is called by a
         * `comptime`, or not at all. */
        add_direct(c, EFF_BUILD_READ, name, at);
        return;
    }
    if (!strcmp(name, "println") || !strcmp(name, "print") || !strcmp(name, "readline")) {
        add_direct(c, IRON_CAP_IO, name, at);
        return;
    }
    if (!strcmp(name, "assert")) {
        add_direct(c, IRON_CAP_PANIC, name, at);
        return;
    }
    for (int i = 0; k_none[i]; i++)
        if (!strcmp(name, k_none[i])) return;
    /* A built-in this pass does not know: anything. */
    add_direct(c, IRON_CAP_ALL, name, at);
}

static Iron_Ident *root_ident(Iron_Node *n) {
    while (n) {
        if (n->kind == IRON_NODE_FIELD_ACCESS) n = ((Iron_FieldAccess *)n)->object;
        else if (n->kind == IRON_NODE_INDEX) n = ((Iron_IndexExpr *)n)->object;
        else break;
    }
    return (n && n->kind == IRON_NODE_IDENT) ? (Iron_Ident *)n : NULL;
}

static bool is_global_ident(EffCtx *c, Iron_Ident *id) {
    return id && id->resolved_sym && id->resolved_sym->decl_node &&
           hmgeti(c->globals, id->resolved_sym->decl_node) >= 0;
}

/* The value a method call is made on: `x` in `x.m()`, and in `T.m(x)`,
 * where the type is named and the receiver is the first argument. */
static Iron_Node *call_receiver_of(Iron_MethodCallExpr *mc, const Iron_Node *target) {
    if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
        Iron_Symbol *sym = ((Iron_Ident *)mc->object)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) {
            if (!target || target->kind != IRON_NODE_METHOD_DECL ||
                ((const Iron_MethodDecl *)target)->is_static)
                return NULL;
            return mc->arg_count > 0 ? mc->args[0] : NULL;
        }
    }
    return mc->object;
}

/* May the call change the value `recv` it is made on? A method of the
 * program says so by its tier, an interface method with no tier by the
 * tiers of its implementations (as E0235 has it); a list, a map, a set
 * and a `StringBuilder` by the operation. */
static bool receiver_may_change(EffCtx *c, Iron_MethodCallExpr *mc, Iron_Node *recv,
                                const Iron_Node *target) {
    if (!recv || !mc->method) return false;
    const Iron_Type *t = ((Iron_ExprNode *)recv)->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    /* (before the intrinsics: `view_mut()`, `spare()` and `commit()` of a
     * list are intrinsics too, #2323) */
    if (t && t->kind == IRON_TYPE_ARRAY) return iron_list_method_changes(mc->method);
    if (mc->intrinsic) {
        const Iron_IntrinsicInfo *info = iron_intrinsic_info((Iron_Intrinsic)mc->intrinsic);
        return info && (info->recv & IRON_INTR_RECV_SB) && !(info->recv & IRON_INTR_RECV_STATIC) &&
               info->id != IRON_INTR_SB_LEN && info->id != IRON_INTR_SB_BYTES;
    }
    if (t && t->kind == IRON_TYPE_INTERFACE && t->interface.decl) {
        const Iron_InterfaceDecl *iface = t->interface.decl;
        const Iron_FuncDecl *sig = NULL;
        for (int i = 0; !sig && i < iface->method_count; i++) {
            const Iron_Node *m = iface->method_sigs[i];
            if (m && m->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)m)->name &&
                strcmp(((const Iron_FuncDecl *)m)->name, mc->method) == 0)
                sig = (const Iron_FuncDecl *)m;
        }
        if (!sig || !iface->name) return true;
        if (sig->is_readonly || sig->is_pure) return false;
        if (!c->methods)
            c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
        return iron_method_index_iface_may_mutate(c->methods, iface->name, sig->name);
    }
    const char *tn = t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
    if (tn && strcmp(tn, "Map") == 0)
        return strcmp(mc->method, "put") == 0 || strcmp(mc->method, "remove") == 0 ||
               strcmp(mc->method, "clear") == 0 || strcmp(mc->method, "take") == 0;
    if (tn && strcmp(tn, "Set") == 0)
        return strcmp(mc->method, "add") == 0 || strcmp(mc->method, "remove") == 0 ||
               strcmp(mc->method, "clear") == 0 || strcmp(mc->method, "take") == 0;
    if (target && target->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)target;
        return !md->is_static && !md->is_readonly && !md->is_pure;
    }
    return false;
}

/* Is an argument of the call `n` to `target` that a `var` parameter takes
 * a global or a part of one? */
static bool var_arg_is_global(EffCtx *c, Iron_Node *n, const Iron_Node *target) {
    Iron_Node **args, **params;
    int argc, paramc;
    if (n->kind == IRON_NODE_CALL) {
        args = ((Iron_CallExpr *)n)->args;
        argc = ((Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        args = mc->args;
        argc = mc->arg_count;
        Iron_Node *recv = call_receiver_of(mc, target);
        if (recv && recv != mc->object) {
            args++;
            argc--;
        }
    } else {
        args = ((Iron_ConstructExpr *)n)->args;
        argc = ((Iron_ConstructExpr *)n)->arg_count;
    }
    if (target->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)target)->params;
        paramc = ((const Iron_FuncDecl *)target)->param_count;
    } else if (target->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)target;
        int recv = iron_method_recv_count(md);
        /* No parameter after the receiver: `params` may be null, and null
         * plus zero is undefined. The loop below would run zero times. */
        if (md->param_count <= recv) return false;
        params = md->params + recv;
        paramc = md->param_count - recv;
    } else {
        return false;
    }
    for (int i = 0; i < argc && i < paramc; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (p && p->kind == IRON_NODE_PARAM && p->is_var && args[i] &&
            is_global_ident(c, root_ident(args[i])))
            return true;
    }
    return false;
}

/* The capabilities a library type's blocks have, as its stub states. */
static uint8_t stub_block_caps(EffCtx *c, const Iron_ObjectDecl *od, bool *has_blocks) {
    const char *file = od->span.filename;
    if (has_blocks) *has_blocks = true;
    if (iron_borrow_stub_unreadable(file) || iron_stub_borrow_version(file) < STUB_CAPS_FORMAT)
        return IRON_CAP_ALL;
    /* (A slice has every block of the program, each with its own line.) */
    if (iron_origin_in_slice()) return 0;
    uint8_t caps = 0;
    bool blocks = false;
    if (read_hint(c, (const Iron_Node *)od, &caps, NULL, &blocks) > 0 && blocks) return caps;
    if (has_blocks) *has_blocks = false;
    return 0;
}

/* Does a closure own what it captured, and end it? Not a value it only
 * borrows; and an interface value is never more than borrowed (E0328). */
static bool owns_capture(const Iron_CaptureEntry *cap) {
    return cap->type && !cap->is_borrowed && cap->type->kind != IRON_TYPE_INTERFACE;
}

static bool visit_closures(Iron_Visitor *v, Iron_Node *n) {
    EffCtx *c = (EffCtx *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *lam = (const Iron_LambdaExpr *)n;
        for (int i = 0; lam->captures && i < lam->capture_count; i++) {
            if (!owns_capture(&lam->captures[i])) continue;
            Closure cl = { lam->param_count, lam };
            arrput(c->closures, cl);
            break;
        }
    }
    return true;
}

/* The closures written in the program that own what they captured. */
static const Closure *closures_of(EffCtx *c) {
    if (c->closures_read) return c->closures;
    c->closures_read = true;
    Iron_Visitor v = { c, visit_closures, NULL };
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++)
        if (c->program->decls[i]) iron_ast_walk(c->program->decls[i], &v);
    return c->closures;
}

/* May a value of `id` be of a type only a linked library knows? Not when
 * the program declares the interface: the library was built without it. */
static bool iface_from_library(const EffCtx *c, const Iron_InterfaceDecl *id) {
    const char *file = id->span.filename;
    return c->has_stub && (iron_origin_is_library_stub(file) || std_file(file));
}

/* The blocks a value of type `first` may run: its own and those of every
 * type it holds, through fields, elements, payloads and handles. An
 * interface value holds one of the objects that implement the interface,
 * and a function value may be any closure of the program with as many
 * parameters: it holds what that closure captured, and ends it with the
 * last copy of the closure (#1776). A type parameter is not followed: the
 * pass sees the instances of a generic declaration, never the declaration
 * itself, and those name the type. A list of
 * types still to look at and a set of those met, not recursion with a
 * limit: a long chain of types is followed to its end, since a block left
 * out is a capability nobody checked (#1617). The list is a stack whose
 * entries are taken in the order they are written, so blocks come out as
 * a walk by recursion would give them. */
static void type_blocks(EffCtx *c, const Iron_Type *first, TypeBlocks *out) {
    /* The set of types met: a short list, and past TYPES_LISTED of them a
     * table too, so that neither the usual small type nor a long chain
     * pays for the other. */
    enum { TYPES_LISTED = 24 };
    const Iron_Type **met = c->walk_met;
    struct { const Iron_Type *key; bool value; } *seen = NULL;
    const Iron_Type **todo = c->walk_todo;
    if (met) arrsetlen(met, 0);
    if (todo) arrsetlen(todo, 0);
    #define HELD(x) do { const Iron_Type *x_ = (x); if (x_) arrput(todo, x_); } while (0)
    /* A value of object `d`: its blocks, then ELEMS, then what its fields
     * hold. */
    #define OBJECT(d, ELEMS) do {                                                          \
        const Iron_ObjectDecl *od_ = (d);                                                  \
        if (iron_origin_is_library_stub(od_->span.filename)) {                             \
            bool runs_ = false;                                                            \
            uint8_t lib_ = stub_block_caps(c, od_, &runs_);                                \
            if (runs_ && !out->lib_blocks) out->lib_blocks = od_->name;                    \
            if (lib_ & ~out->lib) { out->lib_type = od_->name; out->lib_unknown = false; } \
            out->lib |= lib_;                                                              \
        }                                                                                  \
        ptrdiff_t at_ = shgeti(c->blocks, od_->name);                                      \
        for (int i_ = 0; at_ >= 0 && i_ < (int)arrlen(c->blocks[at_].value); i_++)         \
            arrput(out->nodes, c->blocks[at_].value[i_]);                                  \
        ELEMS;                                                                             \
        for (int i_ = 0; i_ < od_->field_count; i_++) {                                    \
            const Iron_Field *fd_ = (const Iron_Field *)od_->fields[i_];                   \
            if (fd_) HELD(fd_->resolved_type ? fd_->resolved_type : fd_->field_type_cached); \
        }                                                                                  \
    } while (0)
    #define FROM_LIBRARY(name) do {                                                        \
        if (IRON_CAP_ALL & ~out->lib) { out->lib_type = (name); out->lib_unknown = true; } \
        out->lib = IRON_CAP_ALL;                                                           \
        if (!out->lib_blocks) out->lib_blocks = (name);                                    \
    } while (0)
    HELD(first);
    while (arrlen(todo) > 0) {
        const Iron_Type *t = arrpop(todo);
        bool again = false;
        if (seen) {
            again = hmgeti(seen, t) >= 0;
        } else {
            for (int i = 0; !again && i < (int)arrlen(met); i++) again = met[i] == t;
        }
        if (again) continue;
        if (seen) {
            hmput(seen, t, true);
        } else {
            arrput(met, t);
            if (arrlen(met) > TYPES_LISTED)
                for (int i = 0; i < (int)arrlen(met); i++) hmput(seen, met[i], true);
        }
        ptrdiff_t base = arrlen(todo);
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: HELD(t->nullable.inner); break;
            case IRON_TYPE_RC:       HELD(t->rc.inner); break;
            case IRON_TYPE_WEAK_RC:  HELD(t->weak_rc.inner); break;
            case IRON_TYPE_ARRAY:    HELD(t->array.elem); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++) HELD(t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_ENUM:
                for (int i = 0; i < t->enu.type_arg_count; i++) HELD(t->enu.type_args[i]);
                if (t->enu.decl && t->enu.variant_payload_types) {
                    for (int i = 0; i < t->enu.decl->variant_count; i++) {
                        const Iron_EnumVariant *ev =
                            (const Iron_EnumVariant *)t->enu.decl->variants[i];
                        for (int k = 0;
                             ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                            HELD(t->enu.variant_payload_types[i][k]);
                    }
                }
                break;
            case IRON_TYPE_OBJECT:
                if (!t->object.decl || !t->object.decl->name) break;
                OBJECT(t->object.decl, HELD(t->object.elem); HELD(t->object.elem2));
                break;
            case IRON_TYPE_INTERFACE: {
                const Iron_InterfaceDecl *id = t->interface.decl;
                if (!id || !id->name) break;
                if (iface_from_library(c, id)) FROM_LIBRARY(id->name);
                ptrdiff_t at = shgeti(c->implementors, id->name);
                for (int k = 0; at >= 0 && k < (int)arrlen(c->implementors[at].value); k++)
                    OBJECT(c->implementors[at].value[k], (void)0);
                break;
            }
            case IRON_TYPE_FUNC: {
                if (c->has_stub) FROM_LIBRARY("func");
                const Closure *cl = closures_of(c);
                for (int k = 0; k < (int)arrlen(cl); k++) {
                    if (cl[k].param_count != t->func.param_count) continue;
                    for (int i = 0; i < cl[k].lam->capture_count; i++)
                        if (owns_capture(&cl[k].lam->captures[i])) HELD(cl[k].lam->captures[i].type);
                }
                break;
            }
            /* -Wswitch-enum opt-out: scalars, pointers and views end nothing. */
            default: break;
        }
        for (ptrdiff_t i = base, k = arrlen(todo) - 1; i < k; i++, k--) {
            const Iron_Type *swap = todo[i];
            todo[i] = todo[k];
            todo[k] = swap;
        }
    }
    #undef FROM_LIBRARY
    #undef OBJECT
    #undef HELD
    c->walk_todo = todo;
    c->walk_met = met;
    hmfree(seen);
}

static const TypeBlocks *blocks_of(EffCtx *c, const Iron_Type *t) {
    ptrdiff_t at = hmgeti(c->of_type, t);
    if (at < 0) {
        TypeBlocks b = { NULL, 0, NULL, false, NULL };
        type_blocks(c, t, &b);
        hmput(c->of_type, t, b);
        at = hmgeti(c->of_type, t);
    }
    return &c->of_type[at].value;
}

/* Does `n`, of interface or function type, name a parameter? The value is
 * lent for the call: the caller owns it, so the function does not end it,
 * and naming it copies neither kind (an interface value takes a `.copy()`,
 * a function value is counted). Not a `var` parameter, which the function
 * may assign. */
static bool names_lent_param(const Iron_Node *n, const Iron_Type *t) {
    const Iron_Node *d = NULL;
    if (t->kind == IRON_TYPE_FUNC) {
        d = iron_borrow_function_value(n);
    } else if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym) {
        d = ((const Iron_Ident *)n)->resolved_sym->decl_node;
    }
    return d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var;
}

static void add_blocks(EffCtx *c, const Iron_Type *t, Iron_Span at) {
    const TypeBlocks *b = blocks_of(c, t);
    for (int i = 0; i < (int)arrlen(b->nodes); i++) add_edge(c, b->nodes[i], at, EDGE_IMPLICIT);
    if (c->may && b->lib_blocks) {
        char what[256];
        snprintf(what, sizeof(what), "uses a `%s`, which may run blocks of a library",
                 b->lib_blocks);
        iron_may_library(c->may, c->cur, iron_arena_strdup(c->arena, what, strlen(what)), at);
    }
    if (b->lib) {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s%s", b->lib_unknown ? "library value " : "library type ",
                 b->lib_type);
        add_direct(c, b->lib, iron_arena_strdup(c->arena, buf, strlen(buf)), at);
    }
}

/* An expression: the blocks its value may run. */
static void implicit_calls(EffCtx *c, const Iron_Node *n) {
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (!t) return;
    if (n->kind == IRON_NODE_LAMBDA) {
        /* It copies what it captures and ends the copies. A function value
         * it captures is counted where that one was made. */
        const Iron_LambdaExpr *lam = (const Iron_LambdaExpr *)n;
        for (int i = 0; lam->captures && i < lam->capture_count; i++) {
            const Iron_CaptureEntry *cap = &lam->captures[i];
            if (owns_capture(cap) && cap->type->kind != IRON_TYPE_FUNC)
                add_blocks(c, cap->type, n->span);
        }
        return;
    }
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE:
            if (names_lent_param(n, t)) return;
            break;
        case IRON_TYPE_FUNC: {
            if (names_lent_param(n, t)) return;
            /* What a closure known by where it is written holds is counted
             * there, and a function named as a value holds nothing. Nor does
             * a built-in one (`range`), which has no declaration. */
            const Iron_Symbol *sym =
                n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
            if (sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node) return;
            const Iron_Node *f = iron_borrow_function_value(n);
            if (f && (f->kind == IRON_NODE_LAMBDA || f->kind == IRON_NODE_FUNC_DECL)) return;
            break;
        }
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: case IRON_TYPE_PTR: case IRON_TYPE_ARRAY: case IRON_TYPE_TUPLE:
            break;
        default: return;
    }
    add_blocks(c, t, n->span);
}

/* The name of the built-in function that `n` calls, or NULL. */
static const char *called_builtin(const Iron_Node *n) {
    if (n->kind != IRON_NODE_CALL) return NULL;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    if (ce->desugared || ce->is_primitive_cast || !ce->callee ||
        ce->callee->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
    return sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node ? sym->name : NULL;
}

/* What the compiler does for a `comptime`: the files it reads. */
static bool visit_build(Iron_Visitor *v, Iron_Node *n) {
    EffCtx *c = (EffCtx *)v->ctx;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT) return true;
    const Iron_Node *target = iron_borrow_call_target(c->table, n);
    const char *builtin = target ? NULL : called_builtin(n);
    if (target) add_target(c, target, n->span, EDGE_BUILD);
    else if (builtin && strcmp(builtin, "read_file") == 0) builtin_call(c, builtin, n->span);
    return true;
}

static bool visit_direct(Iron_Visitor *v, Iron_Node *n) {
    EffCtx *c = (EffCtx *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_COMPTIME:
            /* Runs in the compiler. */
            if (c->limits) {
                Iron_Visitor build = { c, visit_build, NULL };
                iron_ast_walk(((Iron_ComptimeExpr *)n)->inner, &build);
            }
            return false;
        case IRON_NODE_SPAWN:
            add_direct(c, IRON_CAP_SPAWN, "spawn", n->span);
            break;
        case IRON_NODE_FOR:
            if (((Iron_ForStmt *)n)->is_parallel)
                add_direct(c, IRON_CAP_SPAWN, "parallel for", n->span);
            break;
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT: {
            const Iron_Node *target = iron_borrow_call_target(c->table, n);
            if (target) {
                add_target(c, target, n->span,
                           n->kind == IRON_NODE_METHOD_CALL ? EDGE_CHOSEN : EDGE_NAMED);
            } else {
                builtin_call(c, called_builtin(n), n->span);
            }
            if (n->kind == IRON_NODE_METHOD_CALL) {
                /* A call that may change the value it is called on, made
                 * on a global, writes global state. */
                Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
                Iron_Node *recv = call_receiver_of(mc, target);
                if (is_global_ident(c, root_ident(recv)) && receiver_may_change(c, mc, recv, target))
                    add_direct(c, EFF_GLOBAL_WRITE, NULL, n->span);
            }
            /* So does giving a global, or a part of one, to a `var`
             * parameter: the callee may write it. */
            if (target && var_arg_is_global(c, n, target))
                add_direct(c, EFF_GLOBAL_WRITE, NULL, n->span);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (is_global_ident(c, root_ident(as->target)))
                add_direct(c, EFF_GLOBAL_WRITE, NULL, n->span);
            break;
        }
        case IRON_NODE_IDENT: {
            /* A function named as a value: whoever does so has what it
             * does (as the callee of a call, the edge is there already). */
            Iron_Symbol *sym = ((Iron_Ident *)n)->resolved_sym;
            if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node)
                add_target(c, sym->decl_node, n->span, EDGE_NAMED);
            break;
        }
        /* -Wswitch-enum opt-out: other nodes carry no effect themselves. */
        default:
            break;
    }
    if (c->may)
        iron_may_node(c->may, c->cur, n,
                      n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
                              n->kind == IRON_NODE_CONSTRUCT
                          ? iron_borrow_call_target(c->table, n) : NULL);
    if (c->any_blocks && n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT)
        implicit_calls(c, n);
    return true;
}

/* ── Purity tiers ───────────────────────────────────────────────────────── */

static EffNode *node_of(EffCtx *c, const Iron_Node *decl) {
    ptrdiff_t k = hmgeti(c->index, decl);
    return k >= 0 ? &c->nodes[c->index[k].value] : NULL;
}

static bool visit_report(Iron_Visitor *v, Iron_Node *n) {
    EffCtx *c = (EffCtx *)v->ctx;
    if (n->kind == IRON_NODE_COMPTIME) return false;
    const Iron_Node *d;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) return true;
        Iron_Ident *id = (Iron_Ident *)ce->callee;
        d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_FUNC_DECL) return true;
    } else if (c->in_pure && n->kind == IRON_NODE_METHOD_CALL) {
        /* Use the same target as the edge that propagated its effects. */
        d = iron_borrow_call_target(c->table, n);
        if (!d || d->kind != IRON_NODE_METHOD_DECL ||
            !iron_call_without_receiver((Iron_MethodCallExpr *)n, (const Iron_MethodDecl *)d))
            return true;
    } else return true;
    EffNode *e = node_of(c, d);
    if (!e) return true;
    bool io = (e->caps & EFF_IO_LIKE) != 0, gw = (e->caps & EFF_GLOBAL_WRITE) != 0;
    char msg[320];
    if (c->in_pure && (io || gw)) {
        snprintf(msg, sizeof(msg),
                 "cannot call '%s' from a pure method: it %s",
                 e->label ? e->label : "?",
                 io && gw ? "performs I/O and writes global state"
                 : io ? "performs I/O" : "writes global state");
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                       IRON_ERR_PURE_NON_PURE_CALL, n->span,
                       iron_arena_strdup(c->arena, msg, strlen(msg)),
                       "pure methods may only call functions without I/O "
                       "or global writes");
    } else if (!c->in_pure && io) {
        snprintf(msg, sizeof(msg),
                 "cannot call '%s' from a readonly method: it performs I/O",
                 e->label ? e->label : "?");
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                       IRON_ERR_READONLY_IO, n->span,
                       iron_arena_strdup(c->arena, msg, strlen(msg)),
                       "readonly methods may not perform I/O, directly or "
                       "through the functions they call");
    }
    return true;
}

/* ── Capability bounds ──────────────────────────────────────────────────── */

static void append(char *buf, size_t size, const char *fmt, const char *arg) {
    size_t at = strlen(buf);
    if (at + 1 >= size) return;
    snprintf(buf + at, size - at, fmt, arg);
}

/* What a body does itself to have a capability. */
static void direct_phrase(char *buf, size_t size, const char *what, bool first) {
    const char *lead = first ? "it " : ", which ";
    append(buf, size, "%s", lead);
    if (what && strcmp(what, "spawn") == 0) append(buf, size, "%s", "starts a task with `spawn`");
    else if (what && strcmp(what, "parallel for") == 0) append(buf, size, "%s", "runs a parallel `for`");
    else if (what && strncmp(what, "library type ", 13) == 0)
        append(buf, size, "uses a value of the library type `%s`, for which the compiler runs "
               "blocks its stub states", what + 13);
    else if (what && strncmp(what, "library value ", 14) == 0)
        append(buf, size, "uses a `%s` value that may come from the library, whose stub does not "
               "say what it holds", what + 14);
    else append(buf, size, "calls `%s`", what ? what : "?");
}

/* `it calls a, which calls b, which calls IO.read_file`: how capability
 * `cap` reaches node `from`. */
static void chain_text(EffCtx *c, int from, int cap, char *buf, size_t size) {
    buf[0] = '\0';
    const EffNode *n = &c->nodes[from];
    bool first = true;
    for (int hops = 0; hops < 8; hops++) {
        int to = n->via_to[cap];
        if (to < 0) {
            if (!n->foreign) direct_phrase(buf, size, n->via_what[cap], first);
            return;
        }
        const EffNode *t = &c->nodes[to];
        if (n->via_implicit[cap])
            append(buf, size, "%s", first ? "it uses a value for which the compiler runs "
                                           : ", which uses a value for which the compiler runs ");
        else
            append(buf, size, "%s", first ? "it calls " : ", which calls ");
        append(buf, size, "`%s`", t->label);
        if (t->is_extern) {
            append(buf, size, "%s", ", an `extern func`");
            return;
        }
        first = false;
        n = t;
    }
    append(buf, size, "%s", ", ...");
}

static void caps_words(char *buf, size_t size, uint8_t caps) {
    buf[0] = '\0';
    int total = 0, done = 0;
    for (int i = 0; i < IRON_CAP_COUNT; i++) if (caps & (1u << i)) total++;
    for (int i = 0; i < IRON_CAP_COUNT; i++) {
        if (!(caps & (1u << i))) continue;
        done++;
        const char *sep = done == 1 ? "" : done == total ? " and " : ", ";
        size_t at = strlen(buf);
        snprintf(buf + at, size - at, "%s`%s`", sep, iron_cap_name(i));
    }
}

static void check_bound(EffCtx *c, int i) {
    EffNode *e = &c->nodes[i];
    uint8_t excess = (uint8_t)(e->caps & ~e->bound & IRON_CAP_ALL);
    if (!excess) return;
    /* One error for each call that brings in capabilities the bound does
     * not allow, naming them all. */
    while (excess) {
        int first = 0;
        while (!(excess & (1u << first))) first++;
        int to = e->via_to[first];
        Iron_Span at = e->via_at[first];
        uint8_t group = 0;
        for (int k = 0; k < IRON_CAP_COUNT; k++) {
            if (!(excess & (1u << k))) continue;
            if (e->via_to[k] == to && e->via_at[k].line == at.line && e->via_at[k].col == at.col)
                group |= (uint8_t)(1u << k);
        }
        excess &= (uint8_t)~group;
        /* A callee whose own bound excludes them reports them itself. */
        if (to >= 0 && c->nodes[to].has_bound && !(group & c->nodes[to].bound)) continue;
        if (span_seen(c, at)) continue;
        char words[160], chain[640], msg[1024], help[640], list[96];
        caps_words(words, sizeof(words), group);
        if (e->foreign)
            snprintf(chain, sizeof(chain), "the program runs the library's initialization before `main`");
        else
            chain_text(c, i, first, chain, sizeof(chain));
        snprintf(msg, sizeof(msg), "%s`%s` may use %s, which %s does not allow: %s",
                 e->is_initializer ? "the initializer of " : "", e->label, words,
                 e->bound_from ? e->bound_from : "its bound", chain);
        const char *them = (group & (group - 1)) ? "them" : "it";
        iron_caps_text((uint8_t)(e->bound | group), list, sizeof(list));
        /* A global takes no hint: it runs whenever the program starts, so
         * the package is what allows it. */
        if (e->is_initializer)
            snprintf(help, sizeof(help),
                     "do this in a function that `main` calls, or allow %s: `caps = \"%s\"` in the "
                     "package's `iron.toml`", them, list);
        else
            snprintf(help, sizeof(help), "remove the call, or allow %s: `//iron:caps %s` above `%s`",
                     them, list, e->label);
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_CAPS_EXCEEDED, at,
                       iron_arena_strdup(c->arena, msg, strlen(msg)),
                       iron_arena_strdup(c->arena, help, strlen(help)));
    }
}

/* The functions of a vendored library that go past the program's limit,
 * each at the call that does (#3275): on the capabilities propagate_all
 * gives for a library, before the program's code counts. */
static void check_limit(EffCtx *c, int i) {
    EffNode *e = &c->nodes[i];
    if (!e->library || !e->body) return;
    uint8_t allowed = e->limit;
    /* A test stops its own process with `assert`, under `iron test` only. */
    if (e->decl->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)e->decl)->is_test)
        allowed |= IRON_CAP_PANIC;
    uint16_t excess = (uint16_t)(e->caps & IRON_CAP_ALL & ~allowed);
    if ((e->caps & EFF_BUILD_READ) && !(allowed & IRON_CAP_IO)) excess |= EFF_BUILD_READ;
    while (excess) {
        int first = 0;
        while (!(excess & (1u << first))) first++;
        int to = e->via_to[first];
        Iron_Span at = e->via_at[first];
        uint16_t group = 0;
        for (int k = 0; k < EFF_BITS; k++) {
            if (!(excess & (1u << k)) || (k == EFF_BUILD_READ_BIT) != (first == EFF_BUILD_READ_BIT))
                continue;
            if (e->via_to[k] == to && e->via_at[k].line == at.line && e->via_at[k].col == at.col)
                group |= (uint16_t)(1u << k);
        }
        excess &= (uint16_t)~group;
        uint8_t needs = first == EFF_BUILD_READ_BIT ? IRON_CAP_IO : (uint8_t)group;
        /* A callee that is limited too, and may not either, is reported
         * where it does it. */
        if (to >= 0 && c->nodes[to].library && c->nodes[to].body && !(needs & c->nodes[to].limit))
            continue;
        if (span_seen(c, at)) continue;
        char words[160], chain[640], msg[1400], help[480], list[96];
        caps_words(words, sizeof(words), needs);
        chain_text(c, i, first, chain, sizeof(chain));
        bool bare = strspn(e->library, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                       "0123456789_-") == strlen(e->library);
        const char *q = bare ? "" : "\"";
        snprintf(msg, sizeof(msg),
                 "%s`%s` of the vendored library `%s` %s %s, which the program's `[vendor.%s%s%s] "
                 "caps = \"%s\"` does not allow: %s",
                 e->is_initializer ? "the initializer of " : "", e->label, e->library,
                 first == EFF_BUILD_READ_BIT ? "reads a file while the program is built, and so uses"
                                             : "may use",
                 words, q, e->library, q, iron_caps_text(e->limit, list, sizeof(list)), chain);
        snprintf(help, sizeof(help),
                 "the library cannot lift this limit; the program allows %s with `caps = \"%s\"` "
                 "under `[vendor.%s%s%s]` in its `iron.toml`",
                 (needs & (needs - 1)) ? "them" : "it",
                 iron_caps_text((uint8_t)(e->limit | needs), list, sizeof(list)), q, e->library, q);
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_CAPS_EXCEEDED, at,
                       iron_arena_strdup(c->arena, msg, strlen(msg)),
                       iron_arena_strdup(c->arena, help, strlen(help)));
    }
}

/* What a node may do reaches its callers until nothing changes. A
 * capability is set once, so each node's way to it leads, call by call, to
 * a body that has it itself. `for_limits`: only what counts for the limit
 * of a library, so not what the program gave it, but with the files the
 * compiler reads. Run first, it leaves a part of the whole result: the
 * second run adds the rest. */
static void propagate_all(EffCtx *c, bool for_limits) {
    int *work = NULL;
    for (int i = 0; i < (int)arrlen(c->nodes); i++)
        if (c->nodes[i].caps) { c->nodes[i].queued = true; arrput(work, i); }
    while (arrlen(work) > 0) {
        int n = arrpop(work);
        c->nodes[n].queued = false;
        for (int k = 0; k < (int)arrlen(c->nodes[n].callers); k++) {
            EffCaller from = c->nodes[n].callers[k];
            EffNode *e = &c->nodes[from.from];
            const EffEdge *edge = &e->callees[from.edge];
            if (edge->given && for_limits) continue;
            uint16_t carried = edge->at_build ? EFF_BUILD_READ : 0xffffu;
            uint16_t add = (uint16_t)(c->nodes[n].caps & carried & ~e->caps);
            if (!add) continue;
            for (int b = 0; b < EFF_BITS; b++) {
                if (!(add & (1u << b))) continue;
                e->via_to[b] = n;
                e->via_at[b] = edge->at;
                e->via_implicit[b] = edge->implicit;
            }
            e->caps |= add;
            if (!e->queued) { e->queued = true; arrput(work, from.from); }
        }
    }
    arrfree(work);
}

/* ── The pass ───────────────────────────────────────────────────────────── */

static void collect_impls(EffCtx *c, int total) {
    Iron_Program *program = c->program;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        for (int k = 0; od->name && k < od->implements_count; k++) {
            const char *iface = od->implements_names ? od->implements_names[k] : NULL;
            if (iface) {
                ptrdiff_t at = shgeti(c->implementors, iface);
                const Iron_ObjectDecl **list = at >= 0 ? c->implementors[at].value : NULL;
                arrput(list, od);
                shput(c->implementors, iface, list);
            }
            for (int j = 0; iface && j < total; j++) {
                const Iron_Node *cand = program->decls[j];
                if (!cand || cand->kind != IRON_NODE_INTERFACE_DECL) continue;
                const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)cand;
                if (!id->name || strcmp(id->name, iface) != 0) continue;
                for (int m = 0; m < id->method_count; m++) {
                    const Iron_Node *sig = id->method_sigs[m];
                    const char *name = (sig && sig->kind == IRON_NODE_FUNC_DECL)
                                           ? ((const Iron_FuncDecl *)sig)->name : NULL;
                    const Iron_Node *impl = name ? iron_borrow_method_decl(c->table, od->name, name)
                                                 : NULL;
                    ptrdiff_t at = impl ? hmgeti(c->index, impl) : -1;
                    if (at < 0) continue;
                    ptrdiff_t s = hmgeti(c->impls, sig);
                    int *list = s >= 0 ? c->impls[s].value : NULL;
                    arrput(list, c->index[at].value);
                    hmput(c->impls, sig, list);
                }
            }
        }
    }
}

/* The capabilities of the blocks a value of `od` runs, its own and those of
 * what its fields hold: for the stub and for the label of a borrow fix
 * (borrow_fix.c). Of a library type, what its stub states too. */
static uint8_t object_block_caps(EffCtx *c, const Iron_ObjectDecl *od) {
    uint8_t caps = 0;
    if (iron_origin_is_library_stub(od->span.filename)) caps |= stub_block_caps(c, od, NULL);
    ptrdiff_t at = od->name ? shgeti(c->blocks, od->name) : -1;
    for (int i = 0; at >= 0 && i < (int)arrlen(c->blocks[at].value); i++)
        caps |= c->nodes[c->blocks[at].value[i]].caps;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        const Iron_Type *t = fd ? (fd->resolved_type ? fd->resolved_type : fd->field_type_cached)
                                : NULL;
        if (!t) continue;
        const TypeBlocks *b = blocks_of(c, t);
        caps |= b->lib;
        for (int k = 0; k < (int)arrlen(b->nodes); k++) caps |= c->nodes[b->nodes[k]].caps;
    }
    return (uint8_t)(caps & IRON_CAP_ALL);
}

static bool reported_group(const char *file) {
    if (!file) return true;
    return iron_stdlib_origin_classify(file) != 1 && !iron_origin_is_library_stub(file);
}

/* The report lists every function, and the initializers that can do
 * something: most globals are constants. */
static bool in_report(const EffNode *e) {
    if (e->foreign && e->is_initializer) return (e->caps & IRON_CAP_ALL) != 0;
    if (!e->body || !reported_group(e->decl->span.filename)) return false;
    return !e->is_initializer || (e->caps & IRON_CAP_ALL);
}

static int cmp_funcs(const void *a, const void *b) {
    const Iron_CapsFunc *x = a, *y = b;
    int f = strcmp(x->file ? x->file : "", y->file ? y->file : "");
    if (f) return f;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    return strcmp(x->name ? x->name : "", y->name ? y->name : "");
}

static _Thread_local bool         g_note_closures;
static _Thread_local const char **g_closure_files;   /* stb_ds */

void iron_effects_note_closures(bool on) {
    g_note_closures = on;
    arrfree(g_closure_files);
    g_closure_files = NULL;
}

const char *const *iron_effects_closure_files(int *count) {
    *count = (int)arrlen(g_closure_files);
    return g_closure_files;
}

Iron_CapsResult *iron_effects_check(Iron_Program *program,
                                    Iron_Scope *global_scope,
                                    const struct Iron_BorrowResult *borrow,
                                    Iron_Arena *arena,
                                    Iron_DiagList *diags,
                                    const _Atomic bool *cancel_flag,
                                    struct Iron_MayResult **may) {
    (void)global_scope;
    const Iron_BorrowSummaries *calls = borrow ? borrow->summaries : NULL;
    if (may) *may = NULL;
    if (!program || !calls) return NULL;
    EffCtx c;
    memset(&c, 0, sizeof(c));
    c.program = program;
    c.table = calls;
    c.arena = arena;
    c.diags = diags;
    Iron_CapsResult *result = NULL;
    int total = program->decl_count + program->prelude_decl_count;

    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_VAR_DECL || d->kind == IRON_NODE_VAL_DECL) {
            hmput(c.globals, d, true);
            Iron_Node *init = d->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)d)->init
                                                            : ((Iron_ValDecl *)d)->init;
            if (init) {
                EffNode e;
                memset(&e, 0, sizeof(e));
                e.decl = d;
                e.body = init;
                e.is_initializer = true;
                e.label = decl_label(arena, d);
                for (int k = 0; k < EFF_BITS; k++) e.via_to[k] = -1;
                arrput(c.nodes, e);
            }
        } else if (d->kind == IRON_NODE_OBJECT_DECL) {
            HintedObj h = { (const Iron_ObjectDecl *)d, 0, NULL,
                            std_file(d->span.filename) };
            bool blocks = false;
            if (read_hint(&c, d, &h.caps, &h.text, &blocks) > 0 && !blocks) arrput(c.hinted, h);
        } else if (d->kind == IRON_NODE_INTERFACE_DECL) {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int m = 0; m < id->method_count; m++) {
                int count = 0;
                const Iron_Directive *dirs = decl_dirs(id->method_sigs[m], &count);
                for (int k = 0; k < count; k++)
                    if (caps_text(&dirs[k]))
                        hint_error(&c, id->method_sigs[m], dirs[k].line,
                                   "`//iron:caps` on a method of an interface",
                                   "a call through the interface has the capabilities of the "
                                   "methods that implement it: bound those");
            }
        } else if (iron_borrow_decl_is_library_block(d)) {
            /* A block of a library type: `//iron:caps blocks` above its
             * object states what it uses (type_blocks). */
        } else if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) {
            EffNode e;
            memset(&e, 0, sizeof(e));
            e.decl = d;
            e.foreign = iron_borrow_decl_is_foreign(d);
            if (!e.foreign)
                e.body = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->body
                                                       : ((Iron_MethodDecl *)d)->body;
            e.label = decl_label(arena, d);
            for (int k = 0; k < EFF_BITS; k++) e.via_to[k] = -1;
            hmput(c.index, d, (int)arrlen(c.nodes));
            arrput(c.nodes, e);
            if (d->kind == IRON_NODE_METHOD_DECL) {
                Iron_MethodDecl *md = (Iron_MethodDecl *)d;
                bool block = md->is_drop || md->is_copy ||
                             (md->method_name && !md->is_static &&
                              (!strcmp(md->method_name, "hash") || !strcmp(md->method_name, "equals")));
                if (block && md->type_name) {
                    ptrdiff_t at = shgeti(c.blocks, md->type_name);
                    int *list = at >= 0 ? c.blocks[at].value : NULL;
                    arrput(list, (int)arrlen(c.nodes) - 1);
                    shput(c.blocks, md->type_name, list);
                }
            }
        }
        if (iron_origin_is_other_library(d->span.filename)) c.has_stub = c.any_blocks = true;
    }
    if (shlen(c.blocks) > 0) c.any_blocks = true;

    c.limits = iron_caps_has_limits();
    for (int i = 0; i < (int)arrlen(c.nodes); i++) {
        settle_decl(&c, &c.nodes[i]);
        if (c.limits) settle_origin(&c.nodes[i]);
    }
    collect_impls(&c, total);
    if (may && iron_may_requested()) {
        c.may = iron_may_new(borrow, arena);
        for (int i = 0; i < (int)arrlen(c.nodes); i++) {
            const EffNode *e = &c.nodes[i];
            iron_may_add(c.may, e->decl, e->label, e->foreign, e->caps,
                         e->body && reported_group(e->decl->span.filename));
        }
    }

    /* Direct effects and edges. */
    Iron_Visitor direct = { &c, visit_direct, NULL };
    for (int i = 0; i < (int)arrlen(c.nodes); i++) {
        if (iron_cancel_requested(cancel_flag)) goto done;
        if (!c.nodes[i].body) continue;
        c.cur = i;
        hmfree(c.cur_edges);
        iron_ast_walk(c.nodes[i].body, &direct);
    }
    hmfree(c.cur_edges);
    if (c.may) *may = iron_may_solve(c.may);

    if (c.limits) {
        propagate_all(&c, true);
        for (int i = 0; i < (int)arrlen(c.nodes); i++) check_limit(&c, i);
    }
    propagate_all(&c, false);

    /* Report calls from pure / readonly methods. */
    Iron_Visitor report = { &c, visit_report, NULL };
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->is_pure && !md->is_readonly) continue;
        c.in_pure = md->is_pure;
        iron_ast_walk(md->body, &report);
    }

    /* Bounds, the decls' annotations and the report. */
    int reported = 0;
    uint8_t initializer_caps = 0;
    for (int i = 0; i < (int)arrlen(c.nodes); i++) {
        EffNode *e = &c.nodes[i];
        uint8_t caps = (uint8_t)(e->caps & IRON_CAP_ALL);
        if (e->decl->kind == IRON_NODE_FUNC_DECL) {
            ((Iron_FuncDecl *)e->decl)->caps = caps;
            ((Iron_FuncDecl *)e->decl)->caps_known = true;
        } else if (e->decl->kind == IRON_NODE_METHOD_DECL) {
            ((Iron_MethodDecl *)e->decl)->caps = caps;
            ((Iron_MethodDecl *)e->decl)->caps_known = true;
        }
        if (e->has_bound) check_bound(&c, i);
        /* The archive calls its dependencies' initializers itself. */
        if (e->is_initializer && (e->foreign || reported_group(e->decl->span.filename)))
            initializer_caps |= caps;
        if (in_report(e)) reported++;
    }
    program->initializer_caps = initializer_caps;
    program->initializer_caps_known = true;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        /* Every object, those of the standard library and of a library's
         * stub too: a value of the program may hold one (#1622). */
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        od->block_caps = c.any_blocks ? object_block_caps(&c, od) : 0;
        od->block_caps_known = true;
    }
    if (g_note_closures && c.any_blocks) {
        const Closure *all = closures_of(&c);
        for (int k = 0; k < (int)arrlen(all); k++) {
            bool runs = false;
            for (int i = 0; !runs && i < all[k].lam->capture_count; i++) {
                if (!owns_capture(&all[k].lam->captures[i])) continue;
                const TypeBlocks *b = blocks_of(&c, all[k].lam->captures[i].type);
                runs = arrlen(b->nodes) > 0 || b->lib != 0;
            }
            if (runs && all[k].lam->span.filename)
                arrput(g_closure_files, all[k].lam->span.filename);
        }
    }
    result = (Iron_CapsResult *)iron_arena_alloc(arena, sizeof(Iron_CapsResult),
                                                 _Alignof(Iron_CapsResult));
    if (!result) goto done;
    memset(result, 0, sizeof(*result));
    if (reported > 0) {
        result->funcs = (Iron_CapsFunc *)iron_arena_alloc(
            arena, sizeof(Iron_CapsFunc) * (size_t)reported, _Alignof(Iron_CapsFunc));
        if (!result->funcs) goto done;
    }
    for (int i = 0; i < (int)arrlen(c.nodes); i++) {
        EffNode *e = &c.nodes[i];
        if (!in_report(e)) continue;
        Iron_CapsFunc *f = &result->funcs[result->count++];
        memset(f, 0, sizeof(*f));
        f->decl = e->decl;
        f->name = e->label;
        f->is_initializer = e->is_initializer;
        f->file = e->decl->span.filename ? e->decl->span.filename : "";
        f->line = e->decl->span.line;
        f->caps = (uint8_t)(e->caps & IRON_CAP_ALL);
        f->has_bound = e->has_bound;
        f->bound = e->bound;
        f->has_limit = e->library != NULL;
        f->limit = e->limit;
        for (int k = 0; k < IRON_CAP_COUNT; k++) {
            if (!(f->caps & (1u << k))) continue;
            int to = e->via_to[k];
            f->via[k].what = to >= 0 ? c.nodes[to].label : e->via_what[k];
            f->via[k].line = e->via_at[k].line;
        }
    }
    if (result->count > 1)
        qsort(result->funcs, (size_t)result->count, sizeof(Iron_CapsFunc), cmp_funcs);

done:
    for (int i = 0; i < (int)arrlen(c.nodes); i++) {
        arrfree(c.nodes[i].callees);
        arrfree(c.nodes[i].callers);
    }
    arrfree(c.nodes);
    hmfree(c.index);
    hmfree(c.globals);
    for (int i = 0; i < (int)hmlen(c.impls); i++) arrfree(c.impls[i].value);
    hmfree(c.impls);
    for (int i = 0; i < (int)shlen(c.blocks); i++) arrfree(c.blocks[i].value);
    shfree(c.blocks);
    for (int i = 0; i < (int)shlen(c.implementors); i++) arrfree(c.implementors[i].value);
    shfree(c.implementors);
    arrfree(c.closures);
    for (int i = 0; i < (int)hmlen(c.of_type); i++) arrfree(c.of_type[i].value.nodes);
    hmfree(c.of_type);
    arrfree(c.walk_todo);
    arrfree(c.walk_met);
    arrfree(c.hinted);
    arrfree(c.reported);
    if (c.methods) iron_method_index_free(c.methods);
    iron_may_free(c.may);
    return result;
}
