/* Phase 4 Plan 04-02 Task 02 (EDIT-01, EDIT-02, D-01, D-03) -- 6-bucket
 * completion candidate builder.
 *
 * Takes the classified context + query prefix + sealed Iron_Program and
 * emits a stb_ds dynamic array of IronLsp_CompletionCandidate structs
 * backed by the caller's arena. The facade orchestrator in complete.c
 * then qsort's and 128-caps the result.
 *
 * Implementation notes:
 *   - "Local scope" (Bucket 1) walks the function or method holding the
 *     cursor for the names in scope there: parameters, and the bindings,
 *     `for` variables, lambda parameters and match bindings whose scope
 *     holds the cursor and that are declared before it.
 *   - The stdlib prelude's types and functions and the compiler's
 *     builtin functions (`println`, `len`...) join bucket 4.
 *   - "Imported" (Bucket 3) surfaces each import alias as a module
 *     candidate (Module kind=9). Full same-module symbol traversal is
 *     deferred to Plan 04-03 when auto-import wiring makes the
 *     distinction between imported-and-in-scope vs imported-by-path
 *     meaningful.
 *   - "Stdlib" (Bucket 4) iterates the flattened workspace-index stdlib
 *     cache. Cold-start fallback: if the cache is NULL we simply emit no
 *     candidates for that bucket. Bucket 5 is unused: Iron has no package
 *     manager, so vendored modules surface as ordinary workspace symbols.
 */

#include "lsp/facade/edit/complete/buckets.h"
#include "lsp/facade/edit/complete/context_classify.h"
#include "lsp/facade/edit/complete/keyword_filter.h"
#include "lsp/facade/builtin_members.h"
#include "lsp/facade/nav/fuzzy.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/facade/nav/patch_lookup.h"
#include "lsp/facade/nav/visibility.h"
#include "lsp/facade/compile.h"
#include "lsp/server/server.h"
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"
#include "lsp/store/workspace_index.h"
#include "lsp/store/stdlib_cache.h"
#include "analyzer/analyzer.h"
#include "analyzer/list_ownership.h"
#include "analyzer/ml_prune.h"
#include "analyzer/resolve.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include "keyword_mirror.h"

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ── LSP CompletionItemKind constants (per 04-02 interfaces block) ─── */

#define LSP_CK_TEXT         1
#define LSP_CK_METHOD       2
#define LSP_CK_FUNCTION     3
#define LSP_CK_CONSTRUCTOR  4
#define LSP_CK_FIELD        5
#define LSP_CK_VARIABLE     6
#define LSP_CK_CLASS        7
#define LSP_CK_INTERFACE    8
#define LSP_CK_MODULE       9
#define LSP_CK_PROPERTY     10
#define LSP_CK_UNIT         11
#define LSP_CK_VALUE        12
#define LSP_CK_ENUM         13
#define LSP_CK_KEYWORD      14
#define LSP_CK_ENUMMEMBER   20
#define LSP_CK_CONSTANT     21
#define LSP_CK_STRUCT       22

/* ── Helpers ──────────────────────────────────────────────────────── */

static bool maybe_push(IronLsp_CompletionCandidate **out_arr,
                       Iron_Arena *arena, const char *label, int kind,
                       int bucket, const char *detail,
                       const char *canonical_path, const char *name_path,
                       bool is_extern, bool needs_auto_import,
                       const char *query_prefix);

static bool canceled(_Atomic bool *cancel) {
    return cancel != NULL && atomic_load(cancel);
}

static bool reflection_loop_contains(const char *text, size_t len,
                                     size_t cursor, const char *receiver,
                                     size_t receiver_len) {
    if (!text || !receiver || receiver_len == 0 || cursor > len) return false;
    const char *needle = "comptime";
    size_t best_open = len;
    for (size_t at = 0; at + 8 <= cursor; at++) {
        if (memcmp(text + at, needle, 8) != 0) continue;
        size_t p = at + 8;
#define SKIP_SPACE() while (p < cursor && (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n')) p++
        SKIP_SPACE();
        if (p + 3 > cursor || memcmp(text + p, "for", 3) != 0) continue;
        p += 3; SKIP_SPACE();
        if (p + receiver_len > cursor ||
            memcmp(text + p, receiver, receiver_len) != 0) continue;
        p += receiver_len; SKIP_SPACE();
        if (p + 2 > cursor || memcmp(text + p, "in", 2) != 0) continue;
        p += 2; SKIP_SPACE();
        if (p + 6 > cursor || memcmp(text + p, "fields", 6) != 0) continue;
        p += 6; SKIP_SPACE();
        if (p >= cursor || text[p] != '(') continue;
        while (p < cursor && text[p] != '{') p++;
        if (p < cursor) best_open = p;
#undef SKIP_SPACE
    }
    if (best_open == len) return false;
    int depth = 0;
    for (size_t p = best_open; p < cursor; p++) {
        if (text[p] == '{') depth++;
        else if (text[p] == '}') depth--;
    }
    return depth > 0;
}

static bool emit_reflection_members(IronLsp_CompletionCandidate **out,
                                    Iron_Arena *arena,
                                    const IronLsp_Document *doc,
                                    size_t cursor, const char *prefix) {
    if (!doc || !doc->text || cursor > doc->text_len) return false;
    size_t query_start = cursor;
    while (query_start > 0) {
        unsigned char c = (unsigned char)doc->text[query_start - 1];
        if (isalnum(c) || c == '_') query_start--;
        else break;
    }
    if (query_start == 0 || doc->text[query_start - 1] != '.') return false;
    size_t end = query_start - 1;
    size_t start = end;
    while (start > 0) {
        unsigned char c = (unsigned char)doc->text[start - 1];
        if (isalnum(c) || c == '_') start--;
        else break;
    }
    if (!reflection_loop_contains(doc->text, doc->text_len, cursor,
                                  doc->text + start, end - start)) return false;

    static const struct { const char *name; const char *detail; int kind; } members[] = {
        { "name", "compile-time field name: String", LSP_CK_PROPERTY },
        { "index", "compile-time declaration index: Int", LSP_CK_PROPERTY },
        { "type", "compile-time declared field type", LSP_CK_PROPERTY },
        { "is_var", "compile-time field mutability: Bool", LSP_CK_PROPERTY },
        { "is_nullable", "compile-time nullability: Bool", LSP_CK_PROPERTY },
        { "is_pub", "compile-time visibility flag: Bool", LSP_CK_PROPERTY },
        { "visibility", "compile-time visibility: String", LSP_CK_PROPERTY },
        { "doc", "compile-time documentation comment: String?", LSP_CK_PROPERTY },
        { "tag", "func tag(name: String) -> String?  (//name:value directive)", LSP_CK_METHOD },
    };
    for (size_t i = 0; i < sizeof(members) / sizeof(members[0]); i++)
        maybe_push(out, arena, members[i].name, members[i].kind,
                   ILSP_COMPLETION_BUCKET_LOCAL, members[i].detail,
                   "", members[i].name, false, false, prefix);
    return true;
}

static const char *arena_dup(const char *s, Iron_Arena *arena) {
    if (!s) return "";
    return iron_arena_strdup(arena, s, strlen(s));
}

static int lsp_kind_from_decl(const Iron_Node *d) {
    if (!d) return LSP_CK_VARIABLE;
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:      return LSP_CK_FUNCTION;
        case IRON_NODE_METHOD_DECL:    return LSP_CK_METHOD;
        case IRON_NODE_OBJECT_DECL:    return LSP_CK_CLASS;
        case IRON_NODE_INTERFACE_DECL: return LSP_CK_INTERFACE;
        case IRON_NODE_ENUM_DECL:      return LSP_CK_ENUM;
        case IRON_NODE_ENUM_VARIANT:   return LSP_CK_ENUMMEMBER;
        case IRON_NODE_FIELD:          return LSP_CK_FIELD;
        case IRON_NODE_VAL_DECL:       return LSP_CK_CONSTANT;
        case IRON_NODE_VAR_DECL:       return LSP_CK_VARIABLE;
        case IRON_NODE_PARAM:          return LSP_CK_VARIABLE;
        case IRON_NODE_IMPORT_DECL:    return LSP_CK_MODULE;
        default:                        return LSP_CK_VARIABLE;
    }
}

static const char *decl_name(const Iron_Node *d) {
    if (!d) return NULL;
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:      return ((const Iron_FuncDecl *)d)->name;
        case IRON_NODE_METHOD_DECL:    return ((const Iron_MethodDecl *)d)->method_name;
        case IRON_NODE_OBJECT_DECL:    return ((const Iron_ObjectDecl *)d)->name;
        case IRON_NODE_INTERFACE_DECL: return ((const Iron_InterfaceDecl *)d)->name;
        case IRON_NODE_ENUM_DECL:      return ((const Iron_EnumDecl *)d)->name;
        case IRON_NODE_ENUM_VARIANT:   return ((const Iron_EnumVariant *)d)->name;
        case IRON_NODE_FIELD:          return ((const Iron_Field *)d)->name;
        case IRON_NODE_VAL_DECL:       return ((const Iron_ValDecl *)d)->name;
        case IRON_NODE_VAR_DECL:       return ((const Iron_VarDecl *)d)->name;
        case IRON_NODE_PARAM:          return ((const Iron_Param *)d)->name;
        default:                        return NULL;
    }
}

static bool decl_is_extern(const Iron_Node *d) {
    if (!d) return false;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->is_extern;
    return false;
}

/* Push a candidate if it fuzzy-matches the query prefix. Returns true
 * if pushed, false if dropped (no match / empty name / private). The
 * candidate struct is arena-copied. */
static bool maybe_push(IronLsp_CompletionCandidate **out_arr,
                        Iron_Arena             *arena,
                        const char                    *label,
                        int                            kind,
                        int                            bucket,
                        const char                    *detail,
                        const char                    *canonical_path,
                        const char                    *name_path,
                        bool                           is_extern,
                        bool                           needs_auto_import,
                        const char                    *query_prefix) {
    if (!label || !*label) return false;
    if (!ilsp_fuzzy_has_match(query_prefix, label)) return false;
    double score = ilsp_fuzzy_match(query_prefix, label, NULL, NULL);
    if (!isfinite(score)) return false;

    IronLsp_CompletionCandidate c;
    memset(&c, 0, sizeof(c));
    c.label             = arena_dup(label, arena);
    c.insert_text       = c.label;       /* plain-text; snippets = 04-03 */
    c.kind              = kind;
    c.bucket            = bucket;
    c.fuzzy_score       = score;
    c.canonical_path    = arena_dup(canonical_path ? canonical_path : "", arena);
    c.name_path         = arena_dup(name_path ? name_path : label, arena);
    c.is_extern         = is_extern;
    c.needs_auto_import = needs_auto_import;
    c.content_hash      = 0;

    /* Build the `detail` string. Extern marker appended per D-04. */
    if (detail && *detail) {
        if (is_extern) {
            size_t dl = strlen(detail) + sizeof(" (C interop)") + 1;
            char *buf = (char *)iron_arena_alloc(arena, dl, 1);
            if (buf) {
                snprintf(buf, dl, "%s (C interop)", detail);
                c.detail = buf;
            } else {
                c.detail = arena_dup(detail, arena);
            }
        } else {
            c.detail = arena_dup(detail, arena);
        }
    } else {
        c.detail = is_extern ? "(C interop)" : "";
    }

    arrput(*out_arr, c);
    return true;
}

/* ── Bucket 2: top-level same-file ────────────────────────────────── */

/* A `patch object` of a type the program cannot name (E0254: http under
 * `import websocket` alone): its name is not one the document can write. */
static bool patches_hidden_type(const Iron_Program *program, const Iron_Node *d) {
    if (d->kind != IRON_NODE_OBJECT_DECL || !((const Iron_ObjectDecl *)d)->is_patch) return false;
    const Iron_Node *target = ilsp_nav_find_type_decl(program, ((const Iron_ObjectDecl *)d)->name);
    return target && ilsp_nav_unimported(program, target);
}

/* A document that is itself a library file uses the library's private
 * names freely, as the library's own files do. */
static bool doc_is_library(const struct IronLsp_Document *doc) {
    return doc && doc->uri && ilsp_facade_is_stdlib_path(doc->uri);
}

static void emit_top_level(IronLsp_CompletionCandidate **out_arr,
                             Iron_Arena              *arena,
                             Iron_Program            *program,
                             const char                     *canonical_path,
                             const char                     *query_prefix,
                             _Atomic bool                   *cancel) {
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        if (i % 64 == 0 && canceled(cancel)) return;
        Iron_Node *d = program->decls[i];
        if (!d || d->kind == IRON_NODE_ERROR) continue;
        const char *nm = decl_name(d);
        if (!nm || !*nm) continue;
        /* Keep imports out of bucket 2 (they're module names, not
         * symbols). Plan 04-03 may surface them via bucket 3. */
        if (d->kind == IRON_NODE_IMPORT_DECL) continue;
        /* A method is reached through its receiver (`p.area()`), never by
         * its bare name; member completion lists it. */
        if (d->kind == IRON_NODE_METHOD_DECL) continue;
        if (patches_hidden_type(program, d)) continue;
        /* NEW Phase 10 TIER-03 (D-10): build tier-prefixed detail for
         * method-bearing decls (FUNC_DECL + METHOD_DECL only). Mutual
         * exclusion is parser-enforced (parser.c:3162-3180). FIELD,
         * ENUM_VARIANT, VAL_DECL, VAR_DECL, PARAM remain untouched. */
        const char *tier_prefix = "";
        switch ((int)d->kind) {
            case IRON_NODE_FUNC_DECL: {
                const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
                if      (fd->is_readonly) tier_prefix = "readonly func";
                else if (fd->is_pure)     tier_prefix = "pure func";
                else                       tier_prefix = "func";
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
                if      (md->is_readonly) tier_prefix = "readonly func";
                else if (md->is_pure)     tier_prefix = "pure func";
                else                       tier_prefix = "func";
                break;
            }
            default:
                tier_prefix = "";
                break;
        }
        maybe_push(out_arr, arena, nm, lsp_kind_from_decl(d),
                    ILSP_COMPLETION_BUCKET_TOP_LEVEL,
                    tier_prefix, canonical_path, nm,
                    decl_is_extern(d), false, query_prefix);
    }
}

/* ── Bucket 1: the bindings in scope at the cursor ───────────────── */

/* Every name a use at the cursor could resolve to inside the enclosing
 * declaration: its parameters, and the `val` / `var` bindings, `for`
 * variables, lambda parameters and match bindings whose scope contains
 * the cursor and that are declared before it. An inner binding replaces
 * an outer one of the same name. */
typedef struct {
    const char *name;
    const char *detail;
    int         kind;
} LocalBinding;

typedef struct {
    uint32_t      line, col;          /* the cursor, 1-based */
    Iron_Node    *stack[256];         /* ancestors of the visited node */
    int           depth;
    LocalBinding *found;              /* stb_ds */
    Iron_Arena   *arena;
} LocalsCtx;

static bool pos_in_span(const Iron_Span *sp, uint32_t line, uint32_t col) {
    if (sp->line == 0) return false;
    if (line < sp->line || line > sp->end_line) return false;
    if (line == sp->line && col < sp->col) return false;
    /* The cursor right after a block's last character is still in it. */
    if (line == sp->end_line && col > sp->end_col + 1) return false;
    return true;
}

static bool starts_before(const Iron_Span *sp, uint32_t line, uint32_t col) {
    return sp->line != 0 && (sp->line < line || (sp->line == line && sp->col < col));
}

static const char *typed_detail(LocalsCtx *c, const char *prefix, const char *name,
                                const Iron_Type *t) {
    const char *ts = t ? iron_type_to_string(t, c->arena) : NULL;
    char buf[256];
    if (ts) snprintf(buf, sizeof(buf), "%s%s: %s", prefix, name, ts);
    else snprintf(buf, sizeof(buf), "%s%s", prefix, name);
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

static void add_local(LocalsCtx *c, const char *name, const char *detail, int kind) {
    if (!name || !*name || strcmp(name, "_") == 0) return;
    for (ptrdiff_t i = 0; i < arrlen(c->found); i++) {
        if (strcmp(c->found[i].name, name) == 0) {
            c->found[i].detail = detail;
            c->found[i].kind = kind;
            return;
        }
    }
    LocalBinding b = { name, detail, kind };
    arrput(c->found, b);
}

static void add_pattern_bindings(LocalsCtx *c, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)n;
    for (int i = 0; i < p->binding_count; i++) {
        const char *bn = p->binding_names ? p->binding_names[i] : NULL;
        if (bn) add_local(c, bn, typed_detail(c, "", bn, NULL), LSP_CK_VARIABLE);
        else if (p->nested_patterns) add_pattern_bindings(c, p->nested_patterns[i]);
    }
}

/* The nearest block enclosing the visited node (the stack top). */
static Iron_Node *enclosing_block(LocalsCtx *c) {
    int top = c->depth - 2;
    if (top >= (int)(sizeof(c->stack) / sizeof(c->stack[0]))) return NULL;
    for (int i = top; i >= 0; i--) {
        Iron_NodeKind k = c->stack[i]->kind;
        if (k == IRON_NODE_BLOCK) return c->stack[i];
        if (k == IRON_NODE_FUNC_DECL || k == IRON_NODE_METHOD_DECL ||
            k == IRON_NODE_LAMBDA) return NULL;
    }
    return NULL;
}

static bool locals_visit(Iron_Visitor *v, Iron_Node *n) {
    LocalsCtx *c = (LocalsCtx *)v->ctx;
    if (n->kind == IRON_NODE_ERROR) return false;
    if (c->depth < (int)(sizeof(c->stack) / sizeof(c->stack[0]))) c->stack[c->depth] = n;
    c->depth++;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            Iron_Node *blk = enclosing_block(c);
            if (!blk || !pos_in_span(&blk->span, c->line, c->col)) break;
            /* Declared before the cursor, and not the binding being written. */
            if (!starts_before(&n->span, c->line, c->col)) break;
            if (pos_in_span(&n->span, c->line, c->col) &&
                !(n->span.end_line == c->line && n->span.end_col + 1 == c->col)) break;
            if (n->kind == IRON_NODE_VAL_DECL) {
                Iron_ValDecl *vd = (Iron_ValDecl *)n;
                if (vd->binding_count > 0) {
                    for (int i = 0; i < vd->binding_count; i++) {
                        const char *bn = vd->binding_names ? vd->binding_names[i] : NULL;
                        if (bn) add_local(c, bn, typed_detail(c, "val ", bn, NULL),
                                          LSP_CK_CONSTANT);
                    }
                } else if (vd->name) {
                    add_local(c, vd->name, typed_detail(c, "val ", vd->name, vd->declared_type),
                              LSP_CK_CONSTANT);
                }
            } else {
                Iron_VarDecl *vd = (Iron_VarDecl *)n;
                /* A value match's binding (match_value.c): the val that
                 * was written, or a hidden one that has no name to offer. */
                bool is_val = vd->match_result && vd->match_val;
                if (vd->name && !iron_is_match_result_name(vd->name))
                    add_local(c, vd->name,
                              typed_detail(c, is_val ? "val " : "var ", vd->name, vd->declared_type),
                              is_val ? LSP_CK_CONSTANT : LSP_CK_VARIABLE);
            }
            break;
        }
        case IRON_NODE_FUNC_DECL:
        case IRON_NODE_METHOD_DECL:
        case IRON_NODE_LAMBDA: {
            Iron_Node **params = NULL;
            int count = 0;
            Iron_Node *body = NULL;
            if (n->kind == IRON_NODE_FUNC_DECL) {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)n;
                params = fd->params; count = fd->param_count; body = fd->body;
            } else if (n->kind == IRON_NODE_METHOD_DECL) {
                Iron_MethodDecl *md = (Iron_MethodDecl *)n;
                params = md->params; count = md->param_count; body = md->body;
            } else {
                Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
                params = le->params; count = le->param_count; body = le->body;
            }
            if (!body || !pos_in_span(&body->span, c->line, c->col)) break;
            for (int i = 0; i < count; i++) {
                Iron_Param *pm = (Iron_Param *)params[i];
                if (!pm || pm->kind != IRON_NODE_PARAM || !pm->name) continue;
                add_local(c, pm->name, typed_detail(c, "", pm->name, pm->resolved_type),
                          LSP_CK_VARIABLE);
            }
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)n;
            if (!fs->body || !pos_in_span(&fs->body->span, c->line, c->col)) break;
            if (fs->var_name) add_local(c, fs->var_name,
                                        typed_detail(c, "", fs->var_name, NULL), LSP_CK_VARIABLE);
            if (fs->var_name2) add_local(c, fs->var_name2,
                                         typed_detail(c, "", fs->var_name2, NULL), LSP_CK_VARIABLE);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)n;
            if (!mc->body || !pos_in_span(&mc->body->span, c->line, c->col)) break;
            add_pattern_bindings(c, mc->pattern);
            break;
        }
        default:
            break;
    }
    return true;
}

static void locals_post(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    LocalsCtx *c = (LocalsCtx *)v->ctx;
    if (c->depth > 0) c->depth--;
}

/* The smallest function or method of the buffer whose span holds the
 * cursor. */
static Iron_Node *enclosing_func(Iron_Program *program, uint32_t line, uint32_t col) {
    Iron_Node *best = NULL;
    for (int i = 0; program && i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind == IRON_NODE_ERROR) continue;
        if (d->kind != IRON_NODE_FUNC_DECL && d->kind != IRON_NODE_METHOD_DECL) continue;
        if (!pos_in_span(&d->span, line, col)) continue;
        if (!best || (pos_in_span(&best->span, d->span.line, d->span.col) &&
                      pos_in_span(&best->span, d->span.end_line, d->span.end_col))) {
            best = d;
        }
    }
    return best;
}

static void emit_scope_locals(IronLsp_CompletionCandidate  **out_arr,
                              Iron_Arena                    *arena,
                              Iron_Program                  *program,
                              const struct IronLsp_Document *doc,
                              size_t                         cursor_byte,
                              const char                    *canonical_path,
                              const char                    *query_prefix,
                              _Atomic bool                  *cancel) {
    if (!program || !doc || !doc->text || canceled(cancel)) return;
    uint32_t line0 = ilsp_line_of_byte(&doc->line_idx, cursor_byte);
    size_t line_start = ilsp_byte_of_line(&doc->line_idx, line0);
    if (line_start > cursor_byte) line_start = cursor_byte;
    /* Scope is decided where the identifier being typed starts. */
    size_t word = cursor_byte;
    while (word > line_start) {
        unsigned char ch = (unsigned char)doc->text[word - 1];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_') { word--; continue; }
        break;
    }
    LocalsCtx c;
    memset(&c, 0, sizeof(c));
    c.line = line0 + 1;
    c.col = (uint32_t)(word - line_start) + 1;
    c.arena = arena;
    Iron_Node *fn = enclosing_func(program, c.line, c.col);
    if (!fn) return;
    Iron_Visitor v = { .ctx = &c, .visit_node = locals_visit, .post_visit = locals_post };
    iron_ast_walk(fn, &v);
    for (ptrdiff_t i = 0; i < arrlen(c.found); i++) {
        maybe_push(out_arr, arena, c.found[i].name, c.found[i].kind,
                   ILSP_COMPLETION_BUCKET_LOCAL, c.found[i].detail,
                   canonical_path, c.found[i].name, false, false, query_prefix);
    }
    arrfree(c.found);
}

/* ── The stdlib prelude and the compiler's builtin functions ──────── */

/* Types and functions of the stdlib the buffer is analyzed with (`Map`,
 * `Math` after `import math`...) and `println`, `len`, `range`... Names
 * starting with `_` are the stdlib's internals. */
static void emit_prelude(IronLsp_CompletionCandidate **out_arr,
                         Iron_Arena                   *arena,
                         const Iron_Program           *program,
                         bool                          in_library,
                         bool                          types_only,
                         const char                   *query_prefix,
                         _Atomic bool                 *cancel) {
    if (!types_only) {
        for (int i = 0; ilsp_builtin_funcs[i].name; i++) {
            maybe_push(out_arr, arena, ilsp_builtin_funcs[i].name, LSP_CK_FUNCTION,
                       ILSP_COMPLETION_BUCKET_STDLIB, ilsp_builtin_funcs[i].detail, "",
                       ilsp_builtin_funcs[i].name, false, false, query_prefix);
        }
    }
    if (!program) return;
    /* The declarations of one file are together: ask once per file. */
    const char *last_file = NULL;
    bool last_unimported = false;
    for (int i = program->decl_count; i < program->decl_count + program->prelude_decl_count;
         i++) {
        if (i % 64 == 0 && canceled(cancel)) return;
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        /* Not a name the document can write: http under `import websocket`. */
        if (d->span.filename != last_file) {
            last_file = d->span.filename;
            last_unimported = ilsp_nav_file_unimported(program, last_file);
        }
        if (last_unimported) continue;
        /* Nor what the library keeps to itself (E0320). */
        if (!in_library && ilsp_vis_library_private(program, d, NULL)) continue;
        const char *detail = NULL;
        switch ((int)d->kind) {
            case IRON_NODE_OBJECT_DECL:
                if (((Iron_ObjectDecl *)d)->is_patch) continue;
                detail = "object";
                break;
            case IRON_NODE_ENUM_DECL:      detail = "enum"; break;
            case IRON_NODE_INTERFACE_DECL: detail = "interface"; break;
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
                if (types_only || fd->is_extern || fd->is_test) continue;
                detail = "func";
                break;
            }
            default:
                continue;
        }
        const char *nm = decl_name(d);
        if (!nm || !*nm || nm[0] == '_') continue;
        maybe_push(out_arr, arena, nm, lsp_kind_from_decl(d), ILSP_COMPLETION_BUCKET_STDLIB,
                   detail, "", nm, false, false, query_prefix);
    }
}

/* ── Bucket 3: imported modules ───────────────────────────────────── */

static void emit_imported(IronLsp_CompletionCandidate **out_arr,
                            Iron_Arena              *arena,
                            Iron_Program            *program,
                            const char                     *canonical_path,
                            const char                     *query_prefix,
                            _Atomic bool                   *cancel) {
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        if (i % 64 == 0 && canceled(cancel)) return;
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL) continue;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)d;
        const char *label = imp->alias ? imp->alias : imp->path;
        if (!label || !*label) continue;
        maybe_push(out_arr, arena, label, LSP_CK_MODULE,
                    ILSP_COMPLETION_BUCKET_IMPORTED,
                    imp->path ? imp->path : "",
                    canonical_path, label,
                    false, false, query_prefix);
    }
}

/* ── Bucket 4: stdlib (importable) ────────────────────────────────── */

/* Collect the set of already-imported module names + aliases so we can
 * SKIP re-surfacing them in bucket 4/5. */
typedef struct { char *key; int value; } ImportedSet;

static void collect_imports(ImportedSet **out, Iron_Program *program) {
    sh_new_strdup(*out);
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_IMPORT_DECL) continue;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)d;
        if (imp->path)  shput(*out, imp->path,  1);
        if (imp->alias) shput(*out, imp->alias, 1);
    }
}

static void emit_stdlib(IronLsp_CompletionCandidate **out_arr,
                          Iron_Arena              *arena,
                          struct IronLsp_Server          *server,
                          ImportedSet                    *imported,
                          const char                     *query_prefix,
                          _Atomic bool                   *cancel,
                          bool                            import_path) {
    if (!server || !server->workspace_index) return;
    IronLsp_StdlibCache *sl = server->workspace_index->stdlib;
    /* After `import` the list below is the answer: the module names the
     * resolver accepts. The server does not load the parse cache, so
     * import completion offered no module at all (#1100: `import ml`).
     * Elsewhere the cache still gates the module candidates. */
    if (!sl && !import_path) return;

    /* The stdlib module list is fixed in Iron v1; enumerate by name
     * since stdlib_cache's iteration API is GET-only. We walk the known
     * module stems from the stdlib surface files. Plan 04-03 may
     * introduce a true iteration API if the list grows. */
    static const char *const stdlib_modules[] = {
        "testing",
        "math", "io", "time", "log", "hint", "os", "atomic", "net", "http",
        "websocket", "url", "json", "crypto", "encoding", "mysql", "ml", "string", "list", "raylib", "decimal", "compress", "binary", "csv", "regex", "image", "sqlite",
    };
    size_t n = sizeof(stdlib_modules) / sizeof(stdlib_modules[0]);
    for (size_t i = 0; i < n; i++) {
        if (i % 64 == 0 && canceled(cancel)) return;
        const char *name = stdlib_modules[i];
        /* Skip if already imported so we don't re-surface via bucket 4. */
        if (imported && shgeti(imported, name) >= 0) continue;
        /* Only emit if the cache actually has it (defensive). */
        if (sl && !ilsp_stdlib_cache_get(sl, name)) continue;
        maybe_push(out_arr, arena, name, LSP_CK_MODULE,
                    ILSP_COMPLETION_BUCKET_STDLIB,
                    "stdlib module", "",
                    name, false, true, query_prefix);
    }
}

/* ── Bucket 6: keywords ───────────────────────────────────────────── */

/* Phase 12 Plan 12-02 (KW-03, D-04..D-10) — per-keyword visibility filter.
 *
 * Threads doc + program + cursor + ctx through to ilsp_keyword_visible_at
 * for per-keyword arms. Cursor (line, col) derived from cursor_byte via
 * the document's line index. The legacy if-gate at the call site below
 * is dropped — the predicate's default arm bit-exactly preserves the
 * old "EXPR_HEAD || STATEMENT_HEAD" behaviour for the 38 pre-v3
 * keywords (D-10).
 *
 * Pitfall 5: surfaces the v3-deprecation note as detail string for `mut`
 * so editors render it in the completion list. */
static void emit_keywords(IronLsp_CompletionCandidate **out_arr,
                            Iron_Arena                    *arena,
                            const struct IronLsp_Document *doc,
                            const Iron_Program            *program,
                            size_t                         cursor_byte,
                            IronLsp_CompletionContext      ctx,
                            const char                    *query_prefix,
                            _Atomic bool                  *cancel) {
    /* Convert cursor_byte -> (line, col) once, both 0-indexed. */
    uint32_t cursor_line_0 = 0;
    uint32_t cursor_col_0  = 0;
    if (doc) {
        cursor_line_0 = ilsp_line_of_byte(&doc->line_idx, cursor_byte);
        size_t line_start = ilsp_byte_of_line(&doc->line_idx, cursor_line_0);
        if (line_start > cursor_byte) line_start = cursor_byte;
        cursor_col_0 = (uint32_t)(cursor_byte - line_start);
    }
    for (size_t i = 0; i < ILSP_COMPLETION_KEYWORD_COUNT; i++) {
        if (i % 64 == 0 && canceled(cancel)) return;
        const char *kw = ILSP_COMPLETION_KEYWORDS[i];
        if (!ilsp_keyword_visible_at(kw, doc, program,
                                       cursor_line_0, cursor_col_0, ctx)) {
            continue;
        }
        const char *detail = (strcmp(kw, "mut") == 0)
            ? "(v2 legacy — use of `mut` emits E0263)"
            : "keyword";
        maybe_push(out_arr, arena, kw, LSP_CK_KEYWORD,
                    ILSP_COMPLETION_BUCKET_KEYWORDS,
                    detail, "",
                    kw, false, false, query_prefix);
    }
}

/* ── MEMBER_AFTER_DOT ─────────────────────────────────────────────── */

/* Phase 11 PATCH-03 (Plan 11-02): visitor state for the patch-method
 * walk inside emit_member_fields. Each yielded (Iron_MethodDecl,
 * Iron_ObjectDecl) pair becomes a CompletionCandidate via maybe_push.
 * TIER-03 prefix machinery (Phase 10 D-10) is computed inline so the
 * member-after-dot detail rendering matches the native walk above. */
struct patch_member_emit_ctx {
    IronLsp_CompletionCandidate **out;
    Iron_Arena                   *arena;
    const char                   *prefix;
};

static bool emit_patch_member_field(Iron_MethodDecl *m,
                                      Iron_ObjectDecl *p,
                                      void           *ud) {
    struct patch_member_emit_ctx *st = (struct patch_member_emit_ctx *)ud;
    (void)p;
    if (!st || !m || !m->method_name) return true;
    if (m->is_static || m->is_init) return true;   /* called on the type */
    const char *tier_prefix = "func";
    if      (m->is_readonly) tier_prefix = "readonly func";
    else if (m->is_pure)     tier_prefix = "pure func";
    maybe_push(st->out, st->arena, m->method_name, LSP_CK_METHOD,
                ILSP_COMPLETION_BUCKET_LOCAL,
                tier_prefix, "", m->method_name,
                false, false, st->prefix);
    return true;
}

/* ── Members of the expression before the dot ──────────────────────
 *
 * The facade analyzed the buffer without the `.` and the member being
 * typed (complete.c), so the receiver expression is in the AST with its
 * type: a local, a parameter, a field chain (`p.q.`), a call result
 * (`f().`), a literal (`"abc".`), or a type name for statics (`Math.`,
 * `Color.`). */

typedef struct {
    uint32_t   line, col;  /* the receiver's last character */
    Iron_Node *best;
    /* `a.b.field.`: a field access's span stops before its field name, so
     * it is matched by its field name: the closest one starting before
     * the object's end (oline, ocol). */
    const char *field;
    size_t      field_len;
    uint32_t    oline, ocol;
    Iron_Node  *by_field;
} ReceiverFind;

static bool is_expr_node(const Iron_Node *n) {
    return (n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) ||
           n->kind == IRON_NODE_ENUM_CONSTRUCT;
}

static bool span_has(const Iron_Span *sp, uint32_t line, uint32_t col) {
    if (line < sp->line || line > sp->end_line) return false;
    if (line == sp->line && col < sp->col) return false;
    if (line == sp->end_line && col > sp->end_col) return false;
    return true;
}

/* The smallest expression covering the receiver's last character that
 * ends there (`p.q` for `p.q.`, not `p`). */
static bool receiver_visit(Iron_Visitor *v, Iron_Node *n) {
    ReceiverFind *f = (ReceiverFind *)v->ctx;
    if (n->kind == IRON_NODE_ERROR) return false;
    if (n->kind == IRON_NODE_FIELD_ACCESS && f->field) {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)n;
        bool starts_before = n->span.line < f->oline ||
                             (n->span.line == f->oline && n->span.col <= f->ocol);
        bool closer = !f->by_field ||
                      n->span.line > f->by_field->span.line ||
                      (n->span.line == f->by_field->span.line &&
                       n->span.col >= f->by_field->span.col);
        if (fa->field && strlen(fa->field) == f->field_len &&
            memcmp(fa->field, f->field, f->field_len) == 0 && starts_before && closer &&
            n->span.line + 8 >= f->oline) {
            f->by_field = n;
        }
    }
    if (!is_expr_node(n) || !span_has(&n->span, f->line, f->col)) return true;
    if (n->span.end_line != f->line || n->span.end_col != f->col) return true;
    if (!f->best || (span_has(&f->best->span, n->span.line, n->span.col) &&
                     span_has(&f->best->span, n->span.end_line, n->span.end_col))) {
        f->best = n;
    }
    return true;
}

static int all_decls(const Iron_Program *p) {
    return p->decl_count + p->prelude_decl_count;
}

/* Resolve the interface constraint for a generic type receiver such as
 * `T.`. Generic templates are checked only after instantiation, so the
 * receiver identifier deliberately has no analyzed type here. Completion
 * must recover its constraint from the enclosing declaration's syntax. */
static Iron_InterfaceDecl *generic_receiver_constraint(const Iron_Program *program,
                                                       const char *name, size_t name_len,
                                                       uint32_t line, uint32_t col) {
    if (!program || !name || name_len == 0) return NULL;
    const char *constraint_name = NULL;
    for (int i = 0; i < program->decl_count && !constraint_name; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || !span_has(&d->span, line, col)) continue;
        Iron_Node **gps = NULL;
        int gp_count = 0;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
            gps = fd->generic_params;
            gp_count = fd->generic_param_count;
        } else if (d->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)d;
            gps = md->generic_params;
            gp_count = md->generic_param_count;
        }
        for (int j = 0; j < gp_count; j++) {
            Iron_Node *gp_node = gps ? gps[j] : NULL;
            if (!gp_node || gp_node->kind != IRON_NODE_IDENT) continue;
            Iron_Ident *gp = (Iron_Ident *)gp_node;
            if (gp->name && strlen(gp->name) == name_len &&
                memcmp(gp->name, name, name_len) == 0) {
                constraint_name = gp->constraint_name;
                break;
            }
        }
    }
    if (!constraint_name) return NULL;
    for (int i = 0; i < all_decls(program); i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_INTERFACE_DECL) continue;
        Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)d;
        if (id->name && strcmp(id->name, constraint_name) == 0) return id;
    }
    return NULL;
}

static const char *type_str(const Iron_Type *t, Iron_Arena *arena) {
    const char *s = t ? iron_type_to_string(t, arena) : NULL;
    return s ? s : "?";
}

/* `readonly func upper() -> String`, `func put(key: K, value: V)`. */
static const char *method_detail(Iron_MethodDecl *md, Iron_Arena *arena) {
    char buf[512];
    size_t n = (size_t)snprintf(buf, sizeof(buf), "%sfunc %s(",
                                md->is_static ? "static " :
                                md->is_readonly ? "readonly " : md->is_pure ? "pure " : "",
                                md->method_name ? md->method_name : "?");
    bool first = true;
    for (int i = 0; i < md->param_count && n < sizeof(buf); i++) {
        Iron_Param *pm = (Iron_Param *)md->params[i];
        if (!pm || !pm->name || strcmp(pm->name, "self") == 0) continue;
        n += (size_t)snprintf(buf + n, sizeof(buf) - n, "%s%s: %s", first ? "" : ", ",
                              pm->name, type_str(pm->resolved_type, arena));
        first = false;
    }
    if (n < sizeof(buf)) n += (size_t)snprintf(buf + n, sizeof(buf) - n, ")");
    if (n < sizeof(buf) && md->resolved_return_type &&
        md->resolved_return_type->kind != IRON_TYPE_VOID) {
        snprintf(buf + n, sizeof(buf) - n, " -> %s", type_str(md->resolved_return_type, arena));
    }
    return iron_arena_strdup(arena, buf, strlen(buf));
}

static void push_interface_sigs(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                                Iron_InterfaceDecl *id, const char *prefix,
                                bool static_only) {
    for (int j = 0; id && j < id->method_count; j++) {
        Iron_FuncDecl *sig = (Iron_FuncDecl *)id->method_sigs[j];
        if (!sig || sig->kind != IRON_NODE_FUNC_DECL || !sig->name) continue;
        if (static_only ? !sig->is_static : !iron_iface_sig_dispatchable(sig)) continue;
        maybe_push(out, arena, sig->name, LSP_CK_METHOD,
                   ILSP_COMPLETION_BUCKET_LOCAL, id->name ? id->name : "",
                   "", sig->name, false, false, prefix);
    }
}

/* Methods the compiler provides by name (builtin_members.h), with the
 * receiver's element types written in. */
static void push_builtins(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                          const IronLsp_BuiltinMember *table, const Iron_Type *recv,
                          const char *prefix) {
    for (int i = 0; table[i].name; i++) {
        maybe_push(out, arena, table[i].name, LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL,
                   ilsp_builtin_signature(table[i].detail, recv, arena), "", table[i].name,
                   false, false, prefix);
    }
}

static void push_intrinsics(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                            const Iron_Type *recv, unsigned recv_mask, bool on_type,
                            const char *prefix) {
    if (!recv_mask) recv_mask = ilsp_intrinsic_receiver(recv);
    for (int i = 0; iron_intrinsic_table[i].name; i++) {
        const Iron_IntrinsicInfo *info = &iron_intrinsic_table[i];
        if (((info->recv & IRON_INTR_RECV_STATIC) != 0) != on_type) continue;
        if (!(info->recv & recv_mask & ~(unsigned)IRON_INTR_RECV_STATIC)) continue;
        maybe_push(out, arena, info->name, LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL,
                   ilsp_intrinsic_signature(info, recv, arena), info->doc, info->name,
                   false, false, prefix);
    }
}

/* Methods declared for `type_name` (the file's and the stdlib's), or the
 * list extensions (`func [T].map`) when `list`. */
/* Which methods a receiver can call: a value calls methods (not static
 * functions); a type name calls static functions and named inits, and the
 * standard library's namespace functions (`Math.sqrt`), but not a
 * program's own methods (E0351). */
typedef enum { MEMBERS_OF_VALUE, MEMBERS_OF_TYPE } MemberMode;

static void push_declared_methods(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                                  const Iron_Program *program, const char *type_name,
                                  bool list, const char *prefix, MemberMode mode) {
    for (int i = 0; i < all_decls(program); i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->method_name || md->is_synth_accessor) continue;
        if (list ? !md->is_array_extension
                 : (md->is_array_extension || !md->type_name || !type_name ||
                    strcmp(md->type_name, type_name) != 0)) continue;
        if (mode == MEMBERS_OF_VALUE && (md->is_init || md->is_static)) continue;
        if (mode == MEMBERS_OF_TYPE) {
            if (md->is_init && !md->init_name) continue;
            bool user = i < program->decl_count;
            if (user && !md->is_static && !md->is_init && iron_method_recv_count(md) == 1)
                continue;
        }
        maybe_push(out, arena, md->method_name, LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL,
                   method_detail(md, arena), "", md->method_name, false, false, prefix);
    }
    if (list || !type_name) return;
    /* The generated ml operators the analysis left out because the
     * document does not name them yet (ml_prune.h): offered all the same,
     * with the line that declares them. */
    int npruned = 0;
    const Iron_PrunedDecl *pruned = iron_ml_pruned(&npruned);
    for (int i = 0; i < npruned; i++) {
        const Iron_PrunedDecl *pd = &pruned[i];
        if (!pd->owner || !pd->name || strcmp(pd->owner, type_name) != 0) continue;
        if (!ilsp_fuzzy_has_match(prefix, pd->name)) continue;
        char sig[512];
        if (!iron_ml_pruned_signature(pd, sig, sizeof(sig))) sig[0] = '\0';
        if (mode == MEMBERS_OF_VALUE && strncmp(sig, "static ", 7) == 0) continue;
        maybe_push(out, arena, pd->name, LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL, sig, "",
                   pd->name, false, false, prefix);
    }
}

/* The fields of `od` a use in `doc` can name: not those the standard
 * library keeps to itself (E0320). */
static void push_fields(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                        const Iron_Program *program, const struct IronLsp_Document *doc,
                        Iron_ObjectDecl *od, const char *prefix) {
    bool in_library = doc_is_library(doc);
    for (int j = 0; j < od->field_count; j++) {
        Iron_Field *f = (Iron_Field *)od->fields[j];
        if (!f || !f->name) continue;
        if (!in_library && ilsp_vis_library_private(program, (Iron_Node *)f, od)) continue;
        char detail[256];
        snprintf(detail, sizeof(detail), "%s %s", f->is_var ? "var" : "val", f->name);
        maybe_push(out, arena, f->name, LSP_CK_FIELD, ILSP_COMPLETION_BUCKET_LOCAL,
                   detail, "", f->name, false, false, prefix);
    }
}

/* The vector or mask type `ix` writes out (`Simd[UInt8, 16]`), or NULL:
 * the name is not bound to anything, the lane type is a fixed-width
 * number and the lane count is an integer the type accepts. */
static const Iron_Type *written_vector_type(const Iron_IndexExpr *ix, Iron_Arena *arena) {
    if (!ix->object || ix->object->kind != IRON_NODE_IDENT || ix->type_arg_count != 2) return NULL;
    const Iron_Ident *base = (const Iron_Ident *)ix->object;
    if (base->resolved_sym || !base->name) return NULL;
    bool mask = strcmp(base->name, "Mask") == 0;
    if (!mask && strcmp(base->name, "Simd") != 0) return NULL;
    const Iron_Node *lane = ix->type_args[0], *count = ix->type_args[1];
    if (!lane || lane->kind != IRON_NODE_IDENT || !count || count->kind != IRON_NODE_INT_LIT)
        return NULL;
    if (((const Iron_Ident *)lane)->resolved_sym &&
        ((const Iron_Ident *)lane)->resolved_sym->sym_kind != IRON_SYM_TYPE) return NULL;
    const Iron_Type *elem = ilsp_primitive_type_named(((const Iron_Ident *)lane)->name);
    const char *digits = ((const Iron_IntLit *)count)->value;
    char *end = NULL;
    unsigned long lanes = digits ? strtoul(digits, &end, 10) : 0;
    if (!elem || !end || *end || lanes == 0 || lanes > 128) return NULL;
    return iron_type_make_simd(arena, (Iron_Type *)elem, (unsigned)lanes, mask);
}

/* `x.take()` on a value that is never copied implicitly (manual 6.8.1):
 * an interface value, an object or a tuple that owns a list, holds an
 * interface value or has a nocopy part, and an optional of one of these.
 * A list, a map and a set have their own; a handle and a pointer are
 * copied by naming them. */
static void push_move_take(IronLsp_CompletionCandidate **out, Iron_Arena *arena,
                           const Iron_Type *rt, const char *prefix) {
    const Iron_Type *in = rt && rt->kind == IRON_TYPE_NULLABLE ? rt->nullable.inner : rt;
    if (!in) return;
    if (in->kind == IRON_TYPE_OBJECT) {
        const char *n = in->object.decl ? in->object.decl->name : NULL;
        static const char *const kept[] = {
            "Map", "Set", "Box", "Mutex", "MutexGuard", "RWLock", "RWReadGuard", "RWWriteGuard",
            "Channel", "FileHandle", "Arena", "StringBuilder", "Task",
        };
        if (!n) return;
        for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
            if (strcmp(n, kept[i]) == 0) return;
    } else if (in->kind != IRON_TYPE_INTERFACE && in->kind != IRON_TYPE_TUPLE) {
        return;
    }
    if (!iron_type_owns_list(in) && !iron_type_holds_interface(in) && !iron_type_nocopy_part(in))
        return;
    char detail[256];
    snprintf(detail, sizeof(detail), "func take() -> %s", type_str(rt, arena));
    maybe_push(out, arena, "take", LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL,
               iron_arena_strdup(arena, detail, strlen(detail)), ILSP_TAKE_BINDING_DOC, "take",
               false, false, prefix);
}

static const Iron_Type *strip_handle(const Iron_Type *t) {
    for (int g = 0; t && g < 8; g++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else break;
    }
    return t;
}

/* The fields and methods of the object named `type_name`: its own and
 * the stdlib's methods and those patched in by other workspace files. */
static void emit_object_members_by_name(IronLsp_CompletionCandidate **out_arr,
                                        Iron_Arena *arena, struct IronLsp_Server *server,
                                        struct IronLsp_Document *doc,
                                        const Iron_Program *program,
                                        const char *type_name, const char *query_prefix) {
    for (int i = 0; i < all_decls(program); i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (od->is_patch || !od->name || strcmp(od->name, type_name) != 0) continue;
        push_fields(out_arr, arena, program, doc, od, query_prefix);
        break;
    }
    push_declared_methods(out_arr, arena, program, type_name, false, query_prefix,
                          MEMBERS_OF_VALUE);
    struct patch_member_emit_ctx ctx_pms = {
        .out = out_arr, .arena = arena, .prefix = query_prefix,
    };
    IronLsp_WorkspaceIndex *wi = server ? server->workspace_index : NULL;
    ilsp_patch_for_each_method((Iron_Program *)program, wi, type_name,
                               ilsp_nav_uri_to_path(doc->uri ? doc->uri : "", arena), emit_patch_member_field,
                               &ctx_pms, NULL);
}

/* The type written on the top-level `val` / `var` named by the identifier
 * ending at byte `last`, or NULL. */
static const char *annotated_type_of(const Iron_Program *program, const char *text,
                                     size_t last) {
    size_t end = last + 1, start = end;
    while (start > 0) {
        unsigned char c = (unsigned char)text[start - 1];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_') { start--; continue; }
        break;
    }
    size_t len = end - start;
    if (len == 0) return NULL;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        const char *name = NULL;
        Iron_Node *ann = NULL;
        if (d && d->kind == IRON_NODE_VAL_DECL) {
            name = ((Iron_ValDecl *)d)->name; ann = ((Iron_ValDecl *)d)->type_ann;
        } else if (d && d->kind == IRON_NODE_VAR_DECL) {
            name = ((Iron_VarDecl *)d)->name; ann = ((Iron_VarDecl *)d)->type_ann;
        }
        if (!name || strlen(name) != len || memcmp(name, text + start, len) != 0) continue;
        if (ann && ann->kind == IRON_NODE_TYPE_ANNOTATION) return ((Iron_TypeAnnotation *)ann)->name;
        return NULL;
    }
    return NULL;
}

static void emit_member_fields(IronLsp_CompletionCandidate **out_arr,
                                 Iron_Arena              *arena,
                                 struct IronLsp_Server          *server,
                                 struct IronLsp_Document        *doc,
                                 Iron_Program            *program,
                                 size_t                          cursor_byte,
                                 const char                     *query_prefix) {
    if (!doc || !doc->text || !program || cursor_byte == 0) return;
    /* Back up over the member being typed and the dot. */
    size_t cur = cursor_byte;
    while (cur > 0) {
        unsigned char c = (unsigned char)doc->text[cur - 1];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_') { cur--; continue; }
        break;
    }
    if (cur < 2 || doc->text[cur - 1] != '.') return;
    size_t last = cur - 2;  /* the receiver's last byte */
    while (last > 0 && (doc->text[last] == ' ' || doc->text[last] == '\t')) last--;

    uint32_t line0 = ilsp_line_of_byte(&doc->line_idx, last);
    size_t line_start = ilsp_byte_of_line(&doc->line_idx, line0);
    ReceiverFind f = { line0 + 1, (uint32_t)(last - line_start) + 1, NULL,
                       NULL, 0, 0, 0, NULL };
    /* The trailing identifier, and the object before its dot. */
    size_t id_start = last + 1;
    while (id_start > 0) {
        unsigned char c = (unsigned char)doc->text[id_start - 1];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_') { id_start--; continue; }
        break;
    }
    if (last + 1 - id_start == 3 && !memcmp(doc->text + id_start, "Ptr", 3)) {
        static const struct { const char *name, *signature; } methods[] = {
            { "of", "Ptr.of(place: T) -> *unchecked T" },
            { "cast", "Ptr.cast[U](p: *unchecked T) -> *unchecked U" },
            { "offset", "Ptr.offset(p: *unchecked T, n: Int) -> *unchecked T" },
            { "diff", "Ptr.diff(p: *unchecked T, q: *unchecked T) -> Int" },
        };
        for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++)
            maybe_push(out_arr, arena, methods[i].name, LSP_CK_METHOD, ILSP_COMPLETION_BUCKET_LOCAL,
                       methods[i].signature, "", methods[i].name, false, false, query_prefix);
        return;
    }
    if (id_start <= last && id_start >= 2 && doc->text[id_start - 1] == '.') {
        size_t obj_last = id_start - 2;
        uint32_t ol = ilsp_line_of_byte(&doc->line_idx, obj_last);
        f.field     = doc->text + id_start;
        f.field_len = last + 1 - id_start;
        f.oline     = ol + 1;
        f.ocol      = (uint32_t)(obj_last - ilsp_byte_of_line(&doc->line_idx, ol)) + 1;
    }
    Iron_Visitor v = { .ctx = &f, .visit_node = receiver_visit, .post_visit = NULL };
    for (int i = 0; i < program->decl_count; i++) {
        if (program->decls[i]) iron_ast_walk(program->decls[i], &v);
    }
    if (!f.best) f.best = f.by_field;
    Iron_InterfaceDecl *generic_iface = generic_receiver_constraint(
        program, doc->text + id_start, last + 1 - id_start, f.line, f.col);
    if (generic_iface) {
        push_interface_sigs(out_arr, arena, generic_iface, query_prefix, true);
        return;
    }

    /* Static compiler intrinsics also exist on synthetic namespaces such
     * as Hint, for which there is deliberately no declaration to find. */
    const Iron_Type *rt = f.best ? ((Iron_ExprNode *)f.best)->resolved_type : NULL;
    if (f.best && f.best->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)f.best;
        Iron_Symbol *sym = id->resolved_sym;
        unsigned mask = (!sym || sym->sym_kind == IRON_SYM_TYPE)
                            ? ilsp_static_intrinsic_receiver(id->name) : 0;
        if (sym && sym->sym_kind == IRON_SYM_TYPE && sym->type && sym->type->kind == IRON_TYPE_SIMD)
            mask = ilsp_intrinsic_receiver(sym->type);
        if (mask) {
            const Iron_Type *static_type = rt ? strip_handle(rt)
                                              : ilsp_primitive_type_named(id->name);
            push_intrinsics(out_arr, arena, static_type, mask, true, query_prefix);
            Iron_Node *td = sym ? sym->decl_node : NULL;
            if (!td || (td->kind != IRON_NODE_OBJECT_DECL && td->kind != IRON_NODE_ENUM_DECL))
                return;
        }
    }
    /* `Simd[UInt8, 16].` and `Mask[UInt8, 16].`: without the member the
     * receiver is a type where a value goes, which the checker reports
     * and leaves untyped. The brackets still name the type, and its
     * constructors are what can follow. A declaration or binding called
     * Simd or Mask resolved the name and is handled as any other. */
    if (f.best && f.best->kind == IRON_NODE_INDEX) {
        const Iron_Type *written = written_vector_type((Iron_IndexExpr *)f.best, arena);
        if (written) {
            push_intrinsics(out_arr, arena, written, ilsp_intrinsic_receiver(written), true,
                            query_prefix);
            return;
        }
    }
    /* No analyzed type (the program was only parsed, or the receiver
     * did not type): a binding written with its type still names it. */
    if (!rt && !(f.best && f.best->kind == IRON_NODE_IDENT &&
                 ((Iron_Ident *)f.best)->resolved_sym)) {
        const char *type_name = annotated_type_of(program, doc->text, last);
        if (type_name) emit_object_members_by_name(out_arr, arena, server, doc, program,
                                                   type_name, query_prefix);
        return;
    }

    /* A type name: its statics (`Math.sqrt`, `Math.PI`) or variants. */
    if (f.best->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((Iron_Ident *)f.best)->resolved_sym;
        Iron_Node *td = sym ? sym->decl_node : NULL;
        if (td && td->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)td;
            push_fields(out_arr, arena, program, doc, od, query_prefix);
            push_declared_methods(out_arr, arena, program, od->name, false, query_prefix,
                                  MEMBERS_OF_TYPE);
            return;
        }
        if (td && td->kind == IRON_NODE_ENUM_DECL) {
            Iron_EnumDecl *ed = (Iron_EnumDecl *)td;
            for (int j = 0; j < ed->variant_count; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                if (!ev || !ev->name) continue;
                maybe_push(out_arr, arena, ev->name, LSP_CK_ENUMMEMBER,
                           ILSP_COMPLETION_BUCKET_LOCAL, ed->name ? ed->name : "",
                           "", ev->name, false, false, query_prefix);
            }
            push_declared_methods(out_arr, arena, program, ed->name, false, query_prefix,
                                  MEMBERS_OF_TYPE);
            return;
        }
    }

    push_move_take(out_arr, arena, rt, query_prefix);
    const Iron_Type *t = strip_handle(rt);
    if (!t || t->kind == IRON_TYPE_ERROR) return;
    switch ((int)t->kind) {
        case IRON_TYPE_ARRAY:
            push_intrinsics(out_arr, arena, t, 0, false, query_prefix);
            push_builtins(out_arr, arena, ilsp_list_builtins, t, query_prefix);
            push_declared_methods(out_arr, arena, program, NULL, true, query_prefix,
                                  MEMBERS_OF_VALUE);
            return;
        case IRON_TYPE_VIEW:
            push_intrinsics(out_arr, arena, t, 0, false, query_prefix);
            return;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return;
            if (strcmp(od->name, "Map") == 0) {
                push_builtins(out_arr, arena, ilsp_map_builtins, t, query_prefix);
                return;
            }
            if (strcmp(od->name, "Set") == 0) {
                push_builtins(out_arr, arena, ilsp_set_builtins, t, query_prefix);
                return;
            }
            push_intrinsics(out_arr, arena, t, 0, false, query_prefix);
            emit_object_members_by_name(out_arr, arena, server, doc, program, od->name,
                                        query_prefix);
            return;
        }
        case IRON_TYPE_INTERFACE: {
            Iron_InterfaceDecl *id = t->interface.decl;
            /* Through an interface value only what it can dispatch (E0354). */
            push_interface_sigs(out_arr, arena, id, query_prefix, false);
            return;
        }
        case IRON_TYPE_ENUM:
            if (ilsp_type_is_result(t))
                push_builtins(out_arr, arena, ilsp_result_builtins, t, query_prefix);
            if (t->enu.decl) {
                push_declared_methods(out_arr, arena, program, t->enu.decl->name, false,
                                      query_prefix, MEMBERS_OF_VALUE);
            }
            return;
        default: {
            /* String, Int, Float...: the stdlib's `patch object String`. */
            push_intrinsics(out_arr, arena, t, 0, false, query_prefix);
            /* The checked conversions of every integer type. */
            if (iron_type_is_integer(t))
                push_builtins(out_arr, arena, ilsp_int_conversion_builtins, t, query_prefix);
            const char *name = type_str(t, arena);
            push_declared_methods(out_arr, arena, program, name, false, query_prefix,
                                  MEMBERS_OF_VALUE);
            return;
        }
    }
}

/* ── Public API ───────────────────────────────────────────────────── */

void ilsp_complete_buckets_build(struct IronLsp_Server             *server,
                                   struct IronLsp_Document           *doc,
                                   Iron_Program               *program,
                                   size_t                             cursor_byte_offset,
                                   IronLsp_CompletionContext          ctx,
                                   const char                        *query_prefix,
                                   _Atomic bool                      *cancel,
                                   Iron_Arena                 *arena,
                                   IronLsp_CompletionCandidate      **out_cands,
                                   size_t                            *out_n) {
    if (out_cands) *out_cands = NULL;
    if (out_n)    *out_n    = 0;
    /* `server` may be NULL in unit tests and on cold-start; bucket 4
     * simply emit nothing in that case. arena + out_cands + out_n are
     * hard-required. */
    if (!arena || !out_cands || !out_n) return;
    if (!query_prefix) query_prefix = "";

    IronLsp_CompletionCandidate *cands = NULL;

    /* MEMBER_AFTER_DOT short-circuits all 6 buckets. */
    if (ctx == ILSP_CCTX_MEMBER_AFTER_DOT) {
        if (emit_reflection_members(&cands, arena, doc,
                                    cursor_byte_offset, query_prefix))
            goto finish;
        emit_member_fields(&cands, arena, server, doc, program,
                            cursor_byte_offset, query_prefix);
        goto finish;
    }

    /* Deduce doc's canonical path for label attribution. */
    const char *canonical_path = doc && doc->uri ? doc->uri : "";

    /* IMPORT_PATH context: emit stdlib module names only. */
    if (ctx == ILSP_CCTX_IMPORT_PATH) {
        if (canceled(cancel)) goto finish;
        ImportedSet *imported = NULL;
        collect_imports(&imported, program);
        emit_stdlib(&cands, arena, server, imported, query_prefix, cancel, true);
        if (imported) shfree(imported);
        goto finish;
    }

    /* TYPE_POSITION: only Object / Interface / Enum decls + primitives. */
    if (ctx == ILSP_CCTX_TYPE_POSITION || ctx == ILSP_CCTX_GENERIC_CONSTRAINT ||
        ctx == ILSP_CCTX_UNCHECKED_POINTEE) {
        if (canceled(cancel)) goto finish;
        if (program) {
            for (int i = 0; i < program->decl_count; i++) {
                if (i % 64 == 0 && canceled(cancel)) goto finish;
                Iron_Node *d = program->decls[i];
                if (!d) continue;
                if (ctx == ILSP_CCTX_GENERIC_CONSTRAINT && d->kind != IRON_NODE_INTERFACE_DECL) continue;
                if (d->kind != IRON_NODE_OBJECT_DECL &&
                    d->kind != IRON_NODE_INTERFACE_DECL &&
                    d->kind != IRON_NODE_ENUM_DECL) continue;
                if (patches_hidden_type(program, d)) continue;
                const char *nm = decl_name(d);
                if (!nm) continue;
                maybe_push(&cands, arena, nm, lsp_kind_from_decl(d),
                            ILSP_COMPLETION_BUCKET_TOP_LEVEL,
                            "type", canonical_path, nm,
                            false, false, query_prefix);
            }
            /* The ml options objects the analysis left out (ml_prune.h). */
            int npruned = 0;
            const Iron_PrunedDecl *pruned = iron_ml_pruned(&npruned);
            for (int i = 0; ctx != ILSP_CCTX_GENERIC_CONSTRAINT && i < npruned; i++)
                if (!pruned[i].owner && pruned[i].name)
                    maybe_push(&cands, arena, pruned[i].name, LSP_CK_CLASS,
                               ILSP_COMPLETION_BUCKET_TOP_LEVEL, "type", canonical_path,
                               pruned[i].name, false, false, query_prefix);
        }
        if (ctx == ILSP_CCTX_GENERIC_CONSTRAINT) {
            maybe_push(&cands, arena, "ThreadSafe", LSP_CK_INTERFACE, ILSP_COMPLETION_BUCKET_TOP_LEVEL,
                       "built-in constraint", "", "ThreadSafe", false, false, query_prefix);
            goto finish;
        }
        maybe_push(&cands, arena, "threadsafe", LSP_CK_KEYWORD, ILSP_COMPLETION_BUCKET_KEYWORDS,
                   "type modifier", "", "threadsafe", false, false, query_prefix);
        emit_prelude(&cands, arena, program, doc_is_library(doc), true, query_prefix, cancel);
        /* Primitives. */
        static const char *const primitives[] = {
            "Int", "Int8", "Int16", "Int32", "Int64",
            "UInt", "UInt8", "UInt16", "UInt32", "UInt64",
            "Float", "Float32", "Float64",
            "Bool", "String", "Void",
        };
        size_t np = sizeof(primitives) / sizeof(primitives[0]);
        for (size_t i = 0; i < np; i++) {
            maybe_push(&cands, arena, primitives[i], LSP_CK_STRUCT,
                        ILSP_COMPLETION_BUCKET_TOP_LEVEL,
                        "primitive", "", primitives[i],
                        false, false, query_prefix);
        }
        goto finish;
    }

    /* Default: 6-bucket pipeline. */

    /* Bucket 1 (LOCAL). */
    if (canceled(cancel)) goto finish;
    emit_scope_locals(&cands, arena, program, doc, cursor_byte_offset, canonical_path,
                      query_prefix, cancel);

    /* Bucket 2 (TOP_LEVEL). */
    if (canceled(cancel)) goto finish;
    emit_top_level(&cands, arena, program, canonical_path, query_prefix, cancel);

    /* Bucket 3 (IMPORTED). */
    if (canceled(cancel)) goto finish;
    emit_imported(&cands, arena, program, canonical_path, query_prefix, cancel);

    /* Collect imported set for bucket 4 skip logic. */
    ImportedSet *imported = NULL;
    collect_imports(&imported, program);

    /* Bucket 4 (STDLIB). */
    if (canceled(cancel)) { if (imported) shfree(imported); goto finish; }
    emit_stdlib(&cands, arena, server, imported, query_prefix, cancel, false);
    if (imported) shfree(imported);
    emit_prelude(&cands, arena, program, doc_is_library(doc), false, query_prefix, cancel);

    /* Bucket 6 (KEYWORDS) — Phase 12 Plan 12-02 (KW-03, D-04..D-10):
     * the legacy if-gate is dropped. Per-keyword visibility is enforced
     * inside emit_keywords via ilsp_keyword_visible_at; the predicate's
     * default arm bit-exactly preserves the old "EXPR_HEAD ||
     * STATEMENT_HEAD" gate for the 38 pre-v3 keywords. */
    if (canceled(cancel)) goto finish;
    emit_keywords(&cands, arena, doc, program, cursor_byte_offset, ctx,
                   query_prefix, cancel);

finish:
    if (canceled(cancel)) {
        arrfree(cands);
        return;
    }
    size_t n = (size_t)arrlenu(cands);
    if (n == 0) {
        arrfree(cands);
        return;
    }
    /* Copy into an arena-backed array so the caller can own it. */
    IronLsp_CompletionCandidate *arr = (IronLsp_CompletionCandidate *)
        iron_arena_alloc(arena, n * sizeof(*arr),
                          _Alignof(IronLsp_CompletionCandidate));
    if (!arr) { arrfree(cands); return; }
    memcpy(arr, cands, n * sizeof(*arr));
    arrfree(cands);
    *out_cands = arr;
    *out_n    = n;
}
