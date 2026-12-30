#include "parser/printer.h"
#include "parser/ast.h"
#include "util/strbuf.h"
#include "util/arena.h"
#include "analyzer/caps.h"      /* iron_caps_text */
#include "analyzer/types.h"     /* the type of a global with none written */
#include "analyzer/typecheck.h" /* iron_constant_int_value */
#include "hir/stdlib_origin.h"  /* IRON_STUB_LIBRARY_INIT */
#include "fmt/options.h"   /* IronFmtOptions */
#include "lexer/lexer.h"   /* Iron_TokenKind for operator names */
#include "vendor/stb_ds.h" /* Phase 9 Plan 09-02: shput/shget/arrput for the
                            * method-by-type-name index used by the
                            * OBJECT_DECL method-merge path (D-10 Approach 1). */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ── Method-by-type-name index (Phase 9 Plan 09-02 D-10) ─────────────────── */

/* Bucket value: a malloc-grown stb_ds dynamic array of receiver-form methods
 * owned by a single type. arrput'd; arrfree'd at teardown. */
typedef struct {
    Iron_MethodDecl **methods;
    /* Parallel to methods: the object or patch declaration of the printed
     * program each method is printed in (the one whose body contains it,
     * else the type's own declaration). Printing a type and a patch of it
     * printed every method in both (#455). */
    Iron_ObjectDecl **owners;
} MethodOwnerArr;

/* stb_ds shmap entry shape: shput(t, k, v) writes (t)[i].key=k and
 * (t)[i].value=v (see stb_ds.h:563-566), so the array element type must
 * have both `.key` and `.value` fields. Map type is `MethodIndexEntry *`
 * dynamic; iterate via shlen / map[i].value.methods. */
typedef struct {
    char           *key;     /* type name; stb_ds owns the realloc'd slot */
    MethodOwnerArr  value;
} MethodIndexEntry;

/* ── Printer context ─────────────────────────────────────────────────────── */

typedef struct {
    Iron_StrBuf          *sb;
    int                   indent_level;
    const IronFmtOptions *opts;   /* Phase 5 Plan 05-01: NULL means defaults */
    /* Phase 9 Plan 09-02 D-10 Approach 1: method-by-type-name index built
     * once per iron_print_ast call. NULL when print_node is invoked
     * recursively without a top-level Iron_Program (e.g., printing a single
     * AST subtree); in that case the merge logic short-circuits and methods
     * print at top level via the standalone METHOD_DECL arm. void* keeps
     * MethodOwnerArr private to printer.c. */
    void                 *method_index;  /* (MethodIndexEntry *) shmap or NULL */
    /* A trailing directive of a declaration with a body, written after the
     * body's opening brace by print_block. */
    const Iron_Directive *pending_trailing;
    int                   pending_trailing_count;
} PrintCtx;

/* ── Method index: build / lookup / free ─────────────────────────────────── */

/* Build a method-by-type-name index from program->decls[] including only
 * methods with is_receiver_form==true. The bit-explicit filter is the
 * Pitfall 3 mitigation: classic v2 `func Type.method(...)` decls leave
 * is_receiver_form=false (parser.c:3040-3041 and the v2 receiver-form
 * branch elsewhere) and therefore stay at top level on print, preserving
 * v2 byte output verbatim. v3 method-in-block / patch / init decls are
 * hoisted to program->decls[] by the parser (parser.c:3331-3460,
 * :3208-3335) and carry is_receiver_form=true; those are the only ones
 * pulled into their owning object body during printing. */
static MethodIndexEntry *method_index_build(Iron_Program *prog) {
    if (!prog) return NULL;
    MethodIndexEntry *map = NULL;
    /* Don't use sh_new_arena — the printer's arena is the OUTPUT string
     * arena and must not absorb transient bookkeeping. Plain shput uses
     * stb_ds default malloc; freed in method_index_free below. */
    int any = 0;
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->is_receiver_form) continue;
        if (!md->type_name) continue;
        any = 1;
        int idx = shgeti(map, md->type_name);
        if (idx < 0) {
            MethodOwnerArr empty = { .methods = NULL };
            shput(map, md->type_name, empty);
            idx = shgeti(map, md->type_name);
        }
        arrput(map[idx].value.methods, md);
    }
    if (!any) {
        if (map) shfree(map);
        return NULL;
    }
    for (ptrdiff_t b = 0; b < shlen(map); b++) {
        MethodOwnerArr *slot = &map[b].value;
        for (ptrdiff_t k = 0; k < arrlen(slot->methods); k++) {
            Iron_MethodDecl *md = slot->methods[k];
            Iron_ObjectDecl *own = NULL, *first = NULL, *first_obj = NULL;
            for (int i = 0; i < prog->decl_count; i++) {
                Iron_Node *d = prog->decls[i];
                if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
                const char *key = od->is_patch && od->target_type_name
                                      ? od->target_type_name : od->name;
                if (!key || strcmp(key, md->type_name) != 0) continue;
                if (!first) first = od;
                if (!first_obj && !od->is_patch) first_obj = od;
                bool same_file = od->span.filename == md->span.filename ||
                    (od->span.filename && md->span.filename &&
                     strcmp(od->span.filename, md->span.filename) == 0);
                if (!own && same_file && md->span.line >= od->span.line &&
                    md->span.line <= od->span.end_line &&
                    md->is_patch_member == od->is_patch)
                    own = od;
            }
            arrput(slot->owners, own ? own : (first_obj ? first_obj : first));
        }
    }
    return map;
}

/* Lookup the method bucket for a given type name. Returns NULL if no
 * receiver-form methods own that type. Safe on map==NULL. */
static MethodOwnerArr *method_index_lookup(MethodIndexEntry *map,
                                             const char *type_name) {
    if (!map || !type_name) return NULL;
    int idx = shgeti(map, type_name);
    if (idx < 0) return NULL;
    return &map[idx].value;
}

/* Test whether a given Iron_MethodDecl is in the suppression set — i.e.,
 * will be re-emitted inside the body of its owning Iron_ObjectDecl during
 * the OBJECT_DECL print and therefore must NOT print at top level too. */
static int method_index_should_suppress(MethodIndexEntry *map,
                                          Iron_MethodDecl *md) {
    if (!map || !md) return 0;
    if (!md->is_receiver_form || !md->type_name) return 0;
    return method_index_lookup(map, md->type_name) != NULL;
}

/* Free the index: each bucket's methods array (arrfree) plus the shmap
 * itself (shfree). Safe on NULL. */
static void method_index_free(MethodIndexEntry *map) {
    if (!map) return;
    for (ptrdiff_t i = 0; i < shlen(map); i++) {
        arrfree(map[i].value.methods);
        arrfree(map[i].value.owners);
    }
    shfree(map);
}

/* Forward decl (defined alongside print_node below). */
static void print_method_in_block(PrintCtx *ctx, Iron_MethodDecl *m);

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* Phase 5 Plan 05-01 (D-01, FMT-05): honor opts->use_tabs and
 * opts->indent_width. NULL opts or opts->indent_width <= 0 fall back
 * to 2 spaces -- byte-identical to pre-Phase-5 behavior (RESEARCH A1). */
static void print_indent(PrintCtx *ctx) {
    if (ctx->opts && ctx->opts->use_tabs) {
        for (int i = 0; i < ctx->indent_level; i++) {
            iron_strbuf_appendf(ctx->sb, "\t");
        }
    } else {
        int width = (ctx->opts && ctx->opts->indent_width > 0)
                    ? ctx->opts->indent_width
                    : 2;    /* preserve pre-Phase-5 default */
        for (int i = 0; i < ctx->indent_level; i++) {
            for (int j = 0; j < width; j++) iron_strbuf_appendf(ctx->sb, " ");
        }
    }
}

/* Documentation and directives (see Iron_Directive in ast.h). The caller
 * has written the indent of the declaration's line: each comment line is
 * written there, followed by a newline and the indent again. */
static void print_leading_comments(PrintCtx *ctx, const char *doc,
                                   const Iron_Directive *dirs, int count) {
    if (doc) {
        const char *line = doc;
        for (;;) {
            const char *nl = strchr(line, '\n');
            int len = nl ? (int)(nl - line) : (int)strlen(line);
            if (len > 0) iron_strbuf_appendf(ctx->sb, "// %.*s\n", len, line);
            else         iron_strbuf_appendf(ctx->sb, "//\n");
            print_indent(ctx);
            if (!nl) break;
            line = nl + 1;
        }
    }
    for (int i = 0; i < count; i++) {
        if (dirs[i].trailing) continue;
        iron_strbuf_appendf(ctx->sb, "//%s:%s\n", dirs[i].key, dirs[i].value);
        print_indent(ctx);
    }
}

/* A function marked fusible by `@fusible` (and not by a `//iron:fusible`
 * directive, printed with the others) is printed with the directive. */
static void print_fusible_hint(PrintCtx *ctx, bool is_fusible,
                               const Iron_Directive *dirs, int count) {
    if (!is_fusible) return;
    for (int i = 0; i < count; i++)
        if (strcmp(dirs[i].key, "iron") == 0 && strcmp(dirs[i].value, "fusible") == 0)
            return;
    iron_strbuf_appendf(ctx->sb, "//iron:fusible\n");
    print_indent(ctx);
}

/* Writes the trailing directive of a declaration at the end of its line. */
static void print_trailing_directives(PrintCtx *ctx, const Iron_Directive *dirs,
                                      int count) {
    for (int i = 0; i < count; i++) {
        if (dirs[i].trailing)
            iron_strbuf_appendf(ctx->sb, "  //%s:%s", dirs[i].key, dirs[i].value);
    }
}

/* Hands a declaration's trailing directive to the print_block of its body. */
static void defer_trailing_directives(PrintCtx *ctx, const Iron_Directive *dirs,
                                      int count, bool has_body) {
    if (has_body) {
        ctx->pending_trailing = dirs;
        ctx->pending_trailing_count = count;
    }
}

/* Operator token kind → string */
static const char *op_str(Iron_OpKind op) {
    switch ((int)op) {
        case IRON_TOK_PLUS:          return "+";
        case IRON_TOK_MINUS:         return "-";
        case IRON_TOK_STAR:          return "*";
        case IRON_TOK_SLASH:         return "/";
        case IRON_TOK_PERCENT:       return "%";
        case IRON_TOK_EQUALS:        return "==";
        case IRON_TOK_NOT_EQUALS:    return "!=";
        case IRON_TOK_LESS:          return "<";
        case IRON_TOK_GREATER:       return ">";
        case IRON_TOK_LESS_EQ:       return "<=";
        case IRON_TOK_GREATER_EQ:    return ">=";
        case IRON_TOK_AND:           return "and";
        case IRON_TOK_OR:            return "or";
        case IRON_TOK_ASSIGN:        return "=";
        case IRON_TOK_PLUS_ASSIGN:   return "+=";
        case IRON_TOK_MINUS_ASSIGN:  return "-=";
        case IRON_TOK_STAR_ASSIGN:   return "*=";
        case IRON_TOK_SLASH_ASSIGN:  return "/=";
        /* Bitwise operators (AUDIT-02 #1 fix — previously silently mapped to "?") */
        case IRON_TOK_AMP:           return "&";
        case IRON_TOK_PIPE:          return "|";
        case IRON_TOK_CARET:         return "^";
        case IRON_TOK_TILDE:         return "~";
        case IRON_TOK_SHL:           return "<<";
        case IRON_TOK_SHR:           return ">>";
        case IRON_TOK_SHL_ASSIGN:    return "<<=";
        case IRON_TOK_SHR_ASSIGN:    return ">>=";
        case IRON_TOK_AMP_ASSIGN:    return "&=";
        case IRON_TOK_PIPE_ASSIGN:   return "|=";
        case IRON_TOK_CARET_ASSIGN:  return "^=";
        /* -Wswitch-enum opt-out: op_str is operator-only; the ~60 non-operator
         * Iron_TokenKind values (literals, keywords, punctuation, errors)
         * are not valid Iron_OpKind values and intentionally fall through to
         * "?" so malformed AST round-trips print something rather than crash. */
        default:                     return "?";
    }
}

/* Forward-declare so print_node can be called recursively */
/* The body of a function or method as it was written: the one kept aside
 * when a value match in it was rewritten into statements (match_value.c,
 * Iron_FuncDecl.source_body). What is printed here is parsed again, as a
 * generic instance or from a library stub. */
static void stub_scan_global_uses(Iron_Node *node);

#define WRITTEN_BODY(d) ((d)->source_body ? (d)->source_body : (d)->body)

static void print_node(PrintCtx *ctx, Iron_Node *node);

/* The receiver of a call, a field or an index. A prefix operator takes the
 * chain after it, so `(try f()).len()` and `(-x).abs()` keep their
 * parentheses. */
static void print_receiver(PrintCtx *ctx, Iron_Node *object) {
    bool paren = object && object->kind == IRON_NODE_UNARY &&
                 ((Iron_UnaryExpr *)object)->op != IRON_OP_IMPLICIT_ADDRESS;
    if (paren) iron_strbuf_appendf(ctx->sb, "(");
    print_node(ctx, object);
    if (paren) iron_strbuf_appendf(ctx->sb, ")");
}

/* The parser stores string literals with their escapes decoded: write the
 * text back so it lexes to the same value. Braces are escaped too, since an
 * unescaped `{` would start an interpolation. (The lexer's escaped-brace
 * markers never reach the AST: both decoders turn them into braces.) */
static void print_string_text(PrintCtx *ctx, const Iron_StringLit *lit) {
    const char *s = lit->value;
    if (!s) return;
    size_t n = lit->len ? lit->len : strlen(s);   /* may hold zero bytes */
    for (const unsigned char *c = (const unsigned char *)s;
         c < (const unsigned char *)s + n; c++) {
        switch (*c) {
            case '\\': iron_strbuf_appendf(ctx->sb, "\\\\"); break;
            case '"':  iron_strbuf_appendf(ctx->sb, "\\\""); break;
            case '\n': iron_strbuf_appendf(ctx->sb, "\\n"); break;
            case '\t': iron_strbuf_appendf(ctx->sb, "\\t"); break;
            case '\r': iron_strbuf_appendf(ctx->sb, "\\r"); break;
            case '\0': iron_strbuf_appendf(ctx->sb, "\\0"); break;
            case '{':
                iron_strbuf_appendf(ctx->sb, "\\{"); break;
            case '}':
                iron_strbuf_appendf(ctx->sb, "\\}"); break;
            default:
                if (*c < 0x20 || *c == 0x7f)
                    iron_strbuf_appendf(ctx->sb, "\\u{%X}", (unsigned)*c);
                else
                    iron_strbuf_appendf(ctx->sb, "%c", *c);
        }
    }
}

/* Print a type annotation */
static void print_type_ann(PrintCtx *ctx, Iron_Node *node) {
    if (!node) return;
    if (node->kind == IRON_NODE_TYPE_ANNOTATION) {
        Iron_TypeAnnotation *t = (Iron_TypeAnnotation *)node;
        if (t->reflected_field) {
            iron_strbuf_appendf(ctx->sb, "%s.type", t->reflected_field);
            return;
        }
        /* A leading question mark makes a pointer nullable. */
        if (t->is_pointer) {
            if (t->is_nullable) iron_strbuf_appendf(ctx->sb, "?");
            iron_strbuf_appendf(ctx->sb, t->is_unchecked ? "*unchecked " : "*");
            print_type_ann(ctx, t->pointer_pointee);
            return;
        }
        if (t->is_rc || t->is_weak_rc) {
            iron_strbuf_appendf(ctx->sb, t->is_rc ? "shared " : "weak ");
            print_type_ann(ctx, t->is_rc ? t->rc_inner : t->weak_rc_inner);
            return;
        }
        if (t->is_func) {
            if (t->is_array) iron_strbuf_appendf(ctx->sb, "[");
            iron_strbuf_appendf(ctx->sb, "%sfunc(", t->is_threadsafe ? "threadsafe " : "");
            for (int i = 0; i < t->func_param_count; i++) {
                if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                print_type_ann(ctx, t->func_params[i]);
            }
            iron_strbuf_appendf(ctx->sb, ") -> ");
            if (t->func_return) print_type_ann(ctx, t->func_return);
            else iron_strbuf_appendf(ctx->sb, "Void");
            if (t->is_array) iron_strbuf_appendf(ctx->sb, "]");
            if (t->is_nullable) iron_strbuf_appendf(ctx->sb, "?");
            return;
        }
        if (t->is_tuple) {
            iron_strbuf_appendf(ctx->sb, "(");
            for (int i = 0; i < t->tuple_elem_count; i++) {
                if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                print_type_ann(ctx, t->tuple_elems[i]);
            }
            iron_strbuf_appendf(ctx->sb, ")");
            if (t->is_nullable) iron_strbuf_appendf(ctx->sb, "?");
            return;
        }
        if (t->is_array) {
            iron_strbuf_appendf(ctx->sb, "[");
            if (t->array_elem_ann) print_type_ann(ctx, t->array_elem_ann);
            else iron_strbuf_appendf(ctx->sb, "%s", t->name);
            if (t->generic_arg_count > 0) {
                iron_strbuf_appendf(ctx->sb, "[");
                for (int i = 0; i < t->generic_arg_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_type_ann(ctx, t->generic_args[i]);
                }
                iron_strbuf_appendf(ctx->sb, "]");
            }
            if (t->array_size) {
                iron_strbuf_appendf(ctx->sb, t->bounded ? "; <=" : "; ");
                stub_scan_global_uses(t->array_size);
                print_node(ctx, t->array_size);
            }
            if (t->layout_hint == 1) iron_strbuf_appendf(ctx->sb, ", layout: soa");
            else if (t->layout_hint == 2) iron_strbuf_appendf(ctx->sb, ", layout: aos");
            if (t->storage_align == IRON_ALIGN_CACHELINE)
                iron_strbuf_appendf(ctx->sb, ", align: cacheline");
            else if (t->storage_align)
                iron_strbuf_appendf(ctx->sb, ", align: %u", (unsigned)t->storage_align);
            if (t->is_unordered) iron_strbuf_appendf(ctx->sb, ", unordered");
            iron_strbuf_appendf(ctx->sb, "]");
            if (t->is_nullable) iron_strbuf_appendf(ctx->sb, "?");
        } else {
            iron_strbuf_appendf(ctx->sb, "%s", t->name);
            if (t->generic_arg_count > 0) {
                iron_strbuf_appendf(ctx->sb, "[");
                for (int i = 0; i < t->generic_arg_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_type_ann(ctx, t->generic_args[i]);
                }
                iron_strbuf_appendf(ctx->sb, "]");
            }
            if (t->is_nullable) {
                iron_strbuf_appendf(ctx->sb, "?");
            }
        }
    } else {
        /* Fallback: print as identifier */
        print_node(ctx, node);
    }
}

/* Print a parameter */
static void print_param(PrintCtx *ctx, Iron_Node *node) {
    if (!node || node->kind != IRON_NODE_PARAM) return;
    Iron_Param *p = (Iron_Param *)node;
    if (p->is_var) iron_strbuf_appendf(ctx->sb, "var ");
    iron_strbuf_appendf(ctx->sb, "%s", p->name);
    if (p->type_ann) {
        iron_strbuf_appendf(ctx->sb, ": ");
        print_type_ann(ctx, p->type_ann);
    }
}

/* Print a comma-separated parameter list */
static void print_params(PrintCtx *ctx, Iron_Node **params, int count) {
    iron_strbuf_appendf(ctx->sb, "(");
    for (int i = 0; i < count; i++) {
        if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
        print_param(ctx, params[i]);
    }
    iron_strbuf_appendf(ctx->sb, ")");
}

/* Print optional generic params: [T, U] */
static void print_generic_params(PrintCtx *ctx, Iron_Node **gps, int count) {
    if (count == 0) return;
    iron_strbuf_appendf(ctx->sb, "[");
    for (int i = 0; i < count; i++) {
        if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
        if (gps[i]->kind == IRON_NODE_IDENT) {
            iron_strbuf_appendf(ctx->sb, "%s", ((Iron_Ident *)gps[i])->name);
        } else {
            print_type_ann(ctx, gps[i]);
        }
    }
    iron_strbuf_appendf(ctx->sb, "]");
}

/* Print a block with proper indentation */
static void print_block(PrintCtx *ctx, Iron_Node *node) {
    if (!node) return;
    if (node->kind != IRON_NODE_BLOCK) {
        print_node(ctx, node);
        return;
    }
    Iron_Block *blk = (Iron_Block *)node;
    iron_strbuf_appendf(ctx->sb, "{");
    if (ctx->pending_trailing) {
        const Iron_Directive *d = ctx->pending_trailing;
        int dn = ctx->pending_trailing_count;
        ctx->pending_trailing = NULL;
        ctx->pending_trailing_count = 0;
        print_trailing_directives(ctx, d, dn);
    }
    iron_strbuf_appendf(ctx->sb, "\n");
    ctx->indent_level++;
    for (int i = 0; i < blk->stmt_count; i++) {
        print_indent(ctx);
        print_node(ctx, blk->stmts[i]);
        iron_strbuf_appendf(ctx->sb, "\n");
    }
    ctx->indent_level--;
    print_indent(ctx);
    iron_strbuf_appendf(ctx->sb, "}");
}

/* Print a call argument list */
static void print_args(PrintCtx *ctx, Iron_Node **args, int count) {
    iron_strbuf_appendf(ctx->sb, "(");
    for (int i = 0; i < count; i++) {
        if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
        print_node(ctx, args[i]);
    }
    iron_strbuf_appendf(ctx->sb, ")");
}

/* Phase 9 Plan 09-02 D-10 Approach 1: print a single Iron_MethodDecl using
 * the v3 in-block source shape. Reached only for methods that the
 * OBJECT_DECL printer is re-merging into the body of their owning object
 * (i.e., methods that the parser hoisted out of an object/patch body via
 * the `is_receiver_form==true` path at parser.c:3208-3460). The
 * synthesized self param is at index 0 and is skipped from the rendered
 * param list to match the source shape (`func name(args)` not
 * `func name(self: T, args)`). */
static void print_method_in_block(PrintCtx *ctx, Iron_MethodDecl *m) {
    print_leading_comments(ctx, m->doc_comment, m->directives, m->directive_count);
    print_fusible_hint(ctx, m->is_fusible, m->directives, m->directive_count);
    defer_trailing_directives(ctx, m->directives, m->directive_count, m->body != NULL);
    /* `pub` on members is kept: a generic object is instantiated by
     * printing it and parsing the text again, and its pub init and methods
     * came back private (E0320 from every other file). */
    if (m->is_pub && !m->is_drop && !m->is_copy) iron_strbuf_appendf(ctx->sb, "pub ");
    if (m->is_private) iron_strbuf_appendf(ctx->sb, "private ");
    /* Init form precedes any tier modifier; tier modifiers on init are
     * rejected at parse time (parser.c:3219-3228), so this branch never
     * combines init with readonly/pure. The init grammar produces method
     * declarations with method_name=="init" (anonymous) or
     * method_name==init_name (named); we render the source-side decl
     * shape `init` / `init <name>` followed by the param list. */
    if (m->is_init) {
        iron_strbuf_appendf(ctx->sb, "init");
        if (m->init_name) {
            iron_strbuf_appendf(ctx->sb, " %s", m->init_name);
        }
        /* Skip the parser-synthesized implicit self at index 0
         * (parser.c:3297). The remainder are explicit init params. */
        if (m->param_count > 0) {
            print_params(ctx, m->params + 1, m->param_count - 1);
        } else {
            iron_strbuf_appendf(ctx->sb, "()");
        }
        if (m->body) {
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, WRITTEN_BODY(m));
        }
        return;
    }
    /* `copy { ... }` and `drop { ... }` keep their block form: a generic
     * object is instantiated by printing it and parsing the text again, and
     * `func drop()` there was a method named drop (E0237), `func copy()` a
     * method the copy glue never ran. */
    if (m->is_drop || m->is_copy) {
        if (m->is_readonly) iron_strbuf_appendf(ctx->sb, "readonly ");
        iron_strbuf_appendf(ctx->sb, "%s ", m->is_drop ? "drop" : "copy");
        if (m->body) print_block(ctx, WRITTEN_BODY(m));
        else iron_strbuf_appendf(ctx->sb, "{\n}");
        return;
    }
    /* Phase 9 Plan 09-02 D-10: visibility-before-tier-before-func order.
     * Iron_MethodDecl has no is_pub field — the parser silently drops
     * `pub` on methods (parser.c:3444 / :4385). For v3 fixtures whose
     * source includes `pub` on methods (e.g., v3_init_anonymous_and_named's
     * `pub readonly func read()`), the printer cannot recover the literal
     * `pub` token after parse — but the parser's lossy treatment of `pub`
     * on methods is deliberate (methods default public in v2.2/v3.0) and
     * the round-trip stable form drops `pub` on methods. The fixed-point
     * property still holds because both p1 and p2 in
     * iron_print_ast(parse(iron_print_ast(parse(src)))) drop the same bits. */
    if (m->is_static)   iron_strbuf_appendf(ctx->sb, "static ");
    if (m->is_readonly) iron_strbuf_appendf(ctx->sb, "readonly ");
    if (m->is_pure)     iron_strbuf_appendf(ctx->sb, "pure ");
    iron_strbuf_appendf(ctx->sb, "func %s", m->method_name);
    print_generic_params(ctx, m->generic_params, m->generic_param_count);
    /* Skip implicit self at index 0; matches Phase 82 / 85 / 86 synthesis
     * sites at parser.c:3297, :3409. A static function has none. */
    if (m->is_static) {
        print_params(ctx, m->params, m->param_count);
    } else if (m->param_count > 0) {
        print_params(ctx, m->params + 1, m->param_count - 1);
    } else {
        iron_strbuf_appendf(ctx->sb, "()");
    }
    if (m->return_type) {
        iron_strbuf_appendf(ctx->sb, " -> ");
        print_type_ann(ctx, m->return_type);
    }
    if (m->body) {
        iron_strbuf_appendf(ctx->sb, " ");
        print_block(ctx, WRITTEN_BODY(m));
    } else {
        print_trailing_directives(ctx, m->directives, m->directive_count);
    }
}

/* ── Main node printer ───────────────────────────────────────────────────── */

static void print_node(PrintCtx *ctx, Iron_Node *node) {
    if (!node) return;

    switch (node->kind) {

        /* ── Program ── */
        case IRON_NODE_PROGRAM: {
            Iron_Program *n = (Iron_Program *)node;
            /* Phase 9 Plan 09-02 D-10 Approach 1: skip receiver-form methods
             * that have been re-emitted inside their owning object body. The
             * separator-on-non-first logic must observe the same skip so
             * surviving decls keep single-blank-line separation (Pitfall 3:
             * a stray blank line where the suppressed method used to be
             * would diverge from the v2 baseline). */
            int printed = 0;
            for (int i = 0; i < n->decl_count; i++) {
                Iron_Node *d = n->decls[i];
                if (d && d->kind == IRON_NODE_METHOD_DECL) {
                    if (method_index_should_suppress(
                            (MethodIndexEntry *)ctx->method_index,
                            (Iron_MethodDecl *)d)) {
                        continue;  /* re-emitted inside owning object body */
                    }
                }
                if (printed > 0) iron_strbuf_appendf(ctx->sb, "\n");
                print_node(ctx, d);
                iron_strbuf_appendf(ctx->sb, "\n");
                printed++;
            }
            break;
        }

        /* ── Top-level declarations ── */
        case IRON_NODE_IMPORT_DECL: {
            Iron_ImportDecl *n = (Iron_ImportDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            iron_strbuf_appendf(ctx->sb, "import %s", n->path);
            if (n->alias) iron_strbuf_appendf(ctx->sb, " as %s", n->alias);
            print_trailing_directives(ctx, n->directives, n->directive_count);
            break;
        }

        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *n = (Iron_ObjectDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            /* Emit `pub` and/or `patch` prefixes in Iron source order:
             * `pub patch object T`. n->name and n->target_type_name
             * reference the same arena strdup for patches so we can
             * keep using n->name for the identifier. */
            if (n->is_pub)   iron_strbuf_appendf(ctx->sb, "pub ");
            if (n->is_patch) iron_strbuf_appendf(ctx->sb, "patch ");
            /* (A generic object is instantiated by printing it and parsing
             * it again: without the keyword its instances could be copied.) */
            if (n->is_threadsafe) iron_strbuf_appendf(ctx->sb, "threadsafe ");
            if (n->is_nocopy) iron_strbuf_appendf(ctx->sb, "nocopy ");
            iron_strbuf_appendf(ctx->sb, "object %s", n->name);
            print_generic_params(ctx, n->generic_params, n->generic_param_count);
            if (n->implements_count > 0) {
                /* `impl` is the conformance keyword for objects and patches. */
                iron_strbuf_appendf(ctx->sb, " impl ");
                for (int i = 0; i < n->implements_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    iron_strbuf_appendf(ctx->sb, "%s", n->implements_names[i]);
                }
            }
            iron_strbuf_appendf(ctx->sb, " {");
            print_trailing_directives(ctx, n->directives, n->directive_count);
            iron_strbuf_appendf(ctx->sb, "\n");
            ctx->indent_level++;
            for (int i = 0; i < n->field_count; i++) {
                print_indent(ctx);
                Iron_Field *f = (Iron_Field *)n->fields[i];
                print_leading_comments(ctx, f->doc_comment, f->directives, f->directive_count);
                /* Phase 9 Plan 09-02 D-10: pub prefix on field rendered
                 * inside an object body. Mirrors the standalone IRON_NODE_FIELD
                 * arm; this is the load-bearing path because that standalone
                 * arm is otherwise unreachable from iron_print_ast (fields
                 * only enter the printer through their owning object). */
                if (f->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
                iron_strbuf_appendf(ctx->sb, "%s %s", f->is_var ? "var" : "val", f->name);
                if (f->type_ann) {
                    iron_strbuf_appendf(ctx->sb, ": ");
                    if (f->is_threadsafe && !((Iron_TypeAnnotation *)f->type_ann)->is_threadsafe)
                        iron_strbuf_appendf(ctx->sb, "threadsafe ");
                    print_type_ann(ctx, f->type_ann);
                }
                print_trailing_directives(ctx, f->directives, f->directive_count);
                iron_strbuf_appendf(ctx->sb, "\n");
            }
            /* Phase 9 Plan 09-02 D-10 Approach 1: re-merge receiver-form
             * methods into the object body. The key is target_type_name when
             * is_patch=true and name otherwise — but parser.c:4448 sets
             * target_type_name == name for patches, so n->name covers both.
             * The bit-explicit `is_receiver_form` filter at index-build time
             * keeps classic v2 `func Type.method(...)` decls (which leave
             * is_receiver_form=false) at top level — Pitfall 3 mitigation. */
            MethodIndexEntry *map = (MethodIndexEntry *)ctx->method_index;
            if (map) {
                const char *key = n->is_patch && n->target_type_name
                                   ? n->target_type_name : n->name;
                MethodOwnerArr *slot = method_index_lookup(map, key);
                if (slot) {
                    for (ptrdiff_t i = 0; i < arrlen(slot->methods); i++) {
                        if (slot->owners && i < arrlen(slot->owners) &&
                            slot->owners[i] && slot->owners[i] != n) continue;
                        print_indent(ctx);
                        print_method_in_block(ctx, slot->methods[i]);
                        iron_strbuf_appendf(ctx->sb, "\n");
                    }
                }
            }
            ctx->indent_level--;
            print_indent(ctx);
            iron_strbuf_appendf(ctx->sb, "}");
            break;
        }

        case IRON_NODE_INTERFACE_DECL: {
            Iron_InterfaceDecl *n = (Iron_InterfaceDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            if (n->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
            iron_strbuf_appendf(ctx->sb, "%sinterface %s {", n->is_threadsafe ? "threadsafe " : "", n->name);
            print_trailing_directives(ctx, n->directives, n->directive_count);
            iron_strbuf_appendf(ctx->sb, "\n");
            ctx->indent_level++;
            for (int i = 0; i < n->method_count; i++) {
                print_indent(ctx);
                print_node(ctx, n->method_sigs[i]);
                iron_strbuf_appendf(ctx->sb, "\n");
            }
            ctx->indent_level--;
            print_indent(ctx);
            iron_strbuf_appendf(ctx->sb, "}");
            break;
        }

        case IRON_NODE_ENUM_DECL: {
            Iron_EnumDecl *n = (Iron_EnumDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            if (n->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
            iron_strbuf_appendf(ctx->sb, "enum %s", n->name);
            print_generic_params(ctx, n->generic_params, n->generic_param_count);
            iron_strbuf_appendf(ctx->sb, " {");
            print_trailing_directives(ctx, n->directives, n->directive_count);
            iron_strbuf_appendf(ctx->sb, "\n");
            ctx->indent_level++;
            for (int i = 0; i < n->variant_count; i++) {
                print_indent(ctx);
                Iron_EnumVariant *ev = (Iron_EnumVariant *)n->variants[i];
                print_leading_comments(ctx, ev->doc_comment, ev->directives, ev->directive_count);
                iron_strbuf_appendf(ctx->sb, "%s", ev->name);
                if (ev->payload_count > 0) {
                    iron_strbuf_appendf(ctx->sb, "(");
                    for (int j = 0; j < ev->payload_count; j++) {
                        if (j > 0) iron_strbuf_appendf(ctx->sb, ", ");
                        print_node(ctx, ev->payload_type_anns[j]);
                    }
                    iron_strbuf_appendf(ctx->sb, ")");
                }
                iron_strbuf_appendf(ctx->sb, ",");
                print_trailing_directives(ctx, ev->directives, ev->directive_count);
                iron_strbuf_appendf(ctx->sb, "\n");
            }
            ctx->indent_level--;
            print_indent(ctx);
            iron_strbuf_appendf(ctx->sb, "}");
            break;
        }

        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *n = (Iron_FuncDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            print_fusible_hint(ctx, n->is_fusible, n->directives, n->directive_count);
            defer_trailing_directives(ctx, n->directives, n->directive_count, n->body != NULL);
            if (n->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
            if (n->is_private) iron_strbuf_appendf(ctx->sb, "private ");
            /* Phase 9 Plan 09-02 D-10: tier modifier prefix in locked order
             * (visibility-before-tier-before-func). Iron_FuncDecl carries
             * is_readonly / is_pure for interface method signatures only —
             * top-level func decls reject these tokens at parse time
             * (parser.c:4937-4955), so on a parsed-clean program these bits
             * are only ever true for nodes stored inside an Iron_InterfaceDecl
             * method_sigs array. is_pub is intentionally absent on
             * Iron_FuncDecl (parser silently drops `pub` on object-block
             * methods at parser.c:3444 / :4385 and rejects it on top-level
             * func decls at parser.c:4937). */
            if (n->is_static)   iron_strbuf_appendf(ctx->sb, "static ");
            if (n->is_readonly) iron_strbuf_appendf(ctx->sb, "readonly ");
            if (n->is_pure)     iron_strbuf_appendf(ctx->sb, "pure ");
            iron_strbuf_appendf(ctx->sb, "func %s", n->name);
            print_generic_params(ctx, n->generic_params, n->generic_param_count);
            print_params(ctx, n->params, n->param_count);
            if (n->return_type) {
                iron_strbuf_appendf(ctx->sb, " -> ");
                print_type_ann(ctx, n->return_type);
            }
            if (n->body) {
                iron_strbuf_appendf(ctx->sb, " ");
                print_block(ctx, WRITTEN_BODY(n));
            } else {
                print_trailing_directives(ctx, n->directives, n->directive_count);
            }
            break;
        }

        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *n = (Iron_MethodDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            print_fusible_hint(ctx, n->is_fusible, n->directives, n->directive_count);
            defer_trailing_directives(ctx, n->directives, n->directive_count, n->body != NULL);
            if (n->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
            if (n->is_private) iron_strbuf_appendf(ctx->sb, "private ");
            /* Phase 9 Plan 09-02 D-10: tier modifier prefix on the standalone
             * (top-level) method print path. Locked order is
             * `[private] [readonly|pure] func ...`. Iron_MethodDecl has no
             * is_pub field — the parser silently drops `pub` on methods
             * (parser.c:3444 / :4385) because methods default public in
             * v2.2/v3.0. is_init / init_name are NOT printed on this
             * standalone path; the in-block init form `init [name](args)` is
             * emitted only via print_method_in_block (Task 3). On the
             * standalone path an init method (if any reaches it before the
             * Task 3 method-merge lands) falls through to the legacy
             * `func Type.init(...)` shape, which is acceptable as a transient
             * since v3 fixtures with init methods are exercised exclusively
             * by the parity test that the merge satisfies. */
            if (n->is_readonly) iron_strbuf_appendf(ctx->sb, "readonly ");
            if (n->is_pure)     iron_strbuf_appendf(ctx->sb, "pure ");
            if (n->is_static) {
                /* Outside its object body (a lone method printed by
                 * itself): the in-body spelling. */
                iron_strbuf_appendf(ctx->sb, "static func %s", n->method_name);
                print_generic_params(ctx, n->generic_params, n->generic_param_count);
                print_params(ctx, n->params, n->param_count);
            } else if (n->is_receiver_form && n->param_count > 0) {
                /* Receiver form: `func (recv: Type) method[G](rest...)`.
                 * By parser invariant, params[0] is the receiver. */
                Iron_Param *recv = (Iron_Param *)n->params[0];
                iron_strbuf_appendf(ctx->sb, "func (");
                /* Phase 79 MUT-01: `mut` is mutually exclusive with `var` at
                 * parse time, so only one of these two prints will fire. Print
                 * `mut` first to match the canonical Iron source order
                 * `func (mut t: T)`. */
                if (recv->is_mut_receiver) iron_strbuf_appendf(ctx->sb, "mut ");
                if (recv->is_var) iron_strbuf_appendf(ctx->sb, "var ");
                iron_strbuf_appendf(ctx->sb, "%s", recv->name);
                if (recv->type_ann) {
                    iron_strbuf_appendf(ctx->sb, ": ");
                    print_type_ann(ctx, recv->type_ann);
                }
                iron_strbuf_appendf(ctx->sb, ") %s", n->method_name);
                print_generic_params(ctx, n->generic_params, n->generic_param_count);
                print_params(ctx, n->params + 1, n->param_count - 1);
            } else {
                iron_strbuf_appendf(ctx->sb, "func %s.%s", n->type_name, n->method_name);
                print_generic_params(ctx, n->generic_params, n->generic_param_count);
                print_params(ctx, n->params, n->param_count);
            }
            if (n->return_type) {
                iron_strbuf_appendf(ctx->sb, " -> ");
                print_type_ann(ctx, n->return_type);
            }
            if (n->body) {
                iron_strbuf_appendf(ctx->sb, " ");
                print_block(ctx, WRITTEN_BODY(n));
            } else {
                print_trailing_directives(ctx, n->directives, n->directive_count);
            }
            break;
        }

        /* ── Statements ── */
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *n = (Iron_ValDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            if (n->binding_count > 0) {
                /* `val (a, _) = e`: the names are in binding_names and
                 * `name` is unset. It was printed as `val (null)`, so a
                 * generic function taking a tuple apart had no instance
                 * that parsed. */
                iron_strbuf_appendf(ctx->sb, "val (");
                for (int i = 0; i < n->binding_count; i++)
                    iron_strbuf_appendf(ctx->sb, "%s%s", i > 0 ? ", " : "",
                                        n->binding_names[i] ? n->binding_names[i] : "_");
                iron_strbuf_appendf(ctx->sb, ")");
            } else {
                iron_strbuf_appendf(ctx->sb, "val %s", n->name);
            }
            if (n->type_ann) {
                iron_strbuf_appendf(ctx->sb, ": ");
                print_type_ann(ctx, n->type_ann);
            }
            if (n->init) {
                iron_strbuf_appendf(ctx->sb, " = ");
                print_node(ctx, n->init);
            }
            print_trailing_directives(ctx, n->directives, n->directive_count);
            break;
        }

        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *n = (Iron_VarDecl *)node;
            print_leading_comments(ctx, n->doc_comment, n->directives, n->directive_count);
            iron_strbuf_appendf(ctx->sb, "var %s", n->name);
            if (n->type_ann) {
                iron_strbuf_appendf(ctx->sb, ": ");
                print_type_ann(ctx, n->type_ann);
            }
            if (n->init) {
                iron_strbuf_appendf(ctx->sb, " = ");
                print_node(ctx, n->init);
            }
            print_trailing_directives(ctx, n->directives, n->directive_count);
            break;
        }

        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *n = (Iron_AssignStmt *)node;
            print_node(ctx, n->target);
            iron_strbuf_appendf(ctx->sb, " %s ", op_str(n->op));
            print_node(ctx, n->value);
            break;
        }

        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *n = (Iron_ReturnStmt *)node;
            if (n->value) {
                iron_strbuf_appendf(ctx->sb, "return ");
                print_node(ctx, n->value);
            } else {
                iron_strbuf_appendf(ctx->sb, "return");
            }
            break;
        }

        case IRON_NODE_IF: {
            Iron_IfStmt *n = (Iron_IfStmt *)node;
            if (n->is_comptime) iron_strbuf_appendf(ctx->sb, "comptime ");
            iron_strbuf_appendf(ctx->sb, "if ");
            print_node(ctx, n->condition);
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, n->body);
            for (int i = 0; i < n->elif_count; i++) {
                iron_strbuf_appendf(ctx->sb, " elif ");
                print_node(ctx, n->elif_conds[i]);
                iron_strbuf_appendf(ctx->sb, " ");
                print_block(ctx, n->elif_bodies[i]);
            }
            if (n->else_body) {
                iron_strbuf_appendf(ctx->sb, " else ");
                print_block(ctx, n->else_body);
            }
            break;
        }

        case IRON_NODE_WHILE: {
            Iron_WhileStmt *n = (Iron_WhileStmt *)node;
            iron_strbuf_appendf(ctx->sb, "while ");
            print_node(ctx, n->condition);
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, n->body);
            break;
        }

        case IRON_NODE_FOR: {
            Iron_ForStmt *n = (Iron_ForStmt *)node;
            if (n->is_comptime) iron_strbuf_appendf(ctx->sb, "comptime ");
            if (n->var_name2) iron_strbuf_appendf(ctx->sb, "for (%s, %s) in ", n->var_name, n->var_name2);
            else iron_strbuf_appendf(ctx->sb, "for %s in ", n->var_name);
            print_node(ctx, n->iterable);
            if (n->is_parallel) {
                iron_strbuf_appendf(ctx->sb, " parallel");
                if (n->pool_expr) {
                    iron_strbuf_appendf(ctx->sb, "(");
                    print_node(ctx, n->pool_expr);
                    iron_strbuf_appendf(ctx->sb, ")");
                }
            }
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, n->body);
            break;
        }

        case IRON_NODE_IN_ARENA: {  /* Phase 28 ARENA-02 (Plan 28-03) */
            Iron_InArenaBlock *n = (Iron_InArenaBlock *)node;
            iron_strbuf_appendf(ctx->sb, "in ");
            print_node(ctx, n->arena_expr);
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, n->body);
            break;
        }

        case IRON_NODE_MATCH_EXPR:
            print_node(ctx, ((Iron_MatchExpr *)node)->match);
            break;

        case IRON_NODE_MATCH: {
            Iron_MatchStmt *n = (Iron_MatchStmt *)node;
            if (n->is_comptime) iron_strbuf_appendf(ctx->sb, "comptime ");
            iron_strbuf_appendf(ctx->sb, "match ");
            if (n->is_comptime) print_type_ann(ctx, n->subject);
            else print_node(ctx, n->subject);
            iron_strbuf_appendf(ctx->sb, " {\n");
            ctx->indent_level++;
            for (int i = 0; i < n->case_count; i++) {
                print_indent(ctx);
                Iron_MatchCase *mc = (Iron_MatchCase *)n->cases[i];
                if (n->is_comptime) print_type_ann(ctx, mc->pattern);
                else print_node(ctx, mc->pattern);
                iron_strbuf_appendf(ctx->sb, " -> ");
                if (mc->body->kind == IRON_NODE_BLOCK) {
                    print_block(ctx, mc->body);
                } else {
                    print_node(ctx, mc->body);
                }
                iron_strbuf_appendf(ctx->sb, "\n");
            }
            if (n->else_body) {
                print_indent(ctx);
                iron_strbuf_appendf(ctx->sb, "else -> ");
                if (n->else_body->kind == IRON_NODE_BLOCK) {
                    print_block(ctx, n->else_body);
                } else {
                    print_node(ctx, n->else_body);
                }
                iron_strbuf_appendf(ctx->sb, "\n");
            }
            ctx->indent_level--;
            print_indent(ctx);
            iron_strbuf_appendf(ctx->sb, "}");
            break;
        }

        case IRON_NODE_DEFER: {
            Iron_DeferStmt *n = (Iron_DeferStmt *)node;
            iron_strbuf_appendf(ctx->sb, "defer ");
            print_node(ctx, n->expr);
            break;
        }

        case IRON_NODE_BREAK: {
            iron_strbuf_appendf(ctx->sb, "break");
            break;
        }

        case IRON_NODE_CONTINUE: {
            iron_strbuf_appendf(ctx->sb, "continue");
            break;
        }

        case IRON_NODE_FREE: {
            Iron_FreeStmt *n = (Iron_FreeStmt *)node;
            iron_strbuf_appendf(ctx->sb, "free ");
            print_node(ctx, n->expr);
            break;
        }

        case IRON_NODE_LEAK: {
            Iron_LeakStmt *n = (Iron_LeakStmt *)node;
            iron_strbuf_appendf(ctx->sb, "leak ");
            print_node(ctx, n->expr);
            break;
        }

        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *n = (Iron_SpawnStmt *)node;
            iron_strbuf_appendf(ctx->sb, "spawn(\"%s\"", n->name ? n->name : "");
            if (n->pool_expr) {
                iron_strbuf_appendf(ctx->sb, ", ");
                print_node(ctx, n->pool_expr);
            }
            iron_strbuf_appendf(ctx->sb, ") ");
            print_block(ctx, n->body);
            break;
        }

        case IRON_NODE_BLOCK: {
            print_block(ctx, node);
            break;
        }

        /* ── Expressions ── */
        case IRON_NODE_INT_LIT: {
            iron_strbuf_appendf(ctx->sb, "%s", ((Iron_IntLit *)node)->value);
            break;
        }

        case IRON_NODE_FLOAT_LIT: {
            iron_strbuf_appendf(ctx->sb, "%s", ((Iron_FloatLit *)node)->value);
            break;
        }

        case IRON_NODE_STRING_LIT: {
            iron_strbuf_appendf(ctx->sb, "\"");
            print_string_text(ctx, (Iron_StringLit *)node);
            iron_strbuf_appendf(ctx->sb, "\"");
            break;
        }

        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *n = (Iron_InterpString *)node;
            iron_strbuf_appendf(ctx->sb, "\"");
            for (int i = 0; i < n->part_count; i++) {
                Iron_Node *part = n->parts[i];
                if (part->kind == IRON_NODE_STRING_LIT) {
                    /* Literal segment: print without quotes */
                    print_string_text(ctx, (Iron_StringLit *)part);
                } else {
                    /* Expression segment: wrap in {} */
                    iron_strbuf_appendf(ctx->sb, "{");
                    print_node(ctx, part);
                    iron_strbuf_appendf(ctx->sb, "}");
                }
            }
            iron_strbuf_appendf(ctx->sb, "\"");
            break;
        }

        case IRON_NODE_BOOL_LIT: {
            iron_strbuf_appendf(ctx->sb, "%s",
                                ((Iron_BoolLit *)node)->value ? "true" : "false");
            break;
        }

        case IRON_NODE_NULL_LIT: {
            iron_strbuf_appendf(ctx->sb, "null");
            break;
        }

        case IRON_NODE_IDENT: {
            iron_strbuf_appendf(ctx->sb, "%s", ((Iron_Ident *)node)->name);
            break;
        }

        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *n = (Iron_BinaryExpr *)node;
            iron_strbuf_appendf(ctx->sb, "(");
            print_node(ctx, n->left);
            iron_strbuf_appendf(ctx->sb, " %s ", op_str(n->op));
            print_node(ctx, n->right);
            iron_strbuf_appendf(ctx->sb, ")");
            break;
        }

        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *n = (Iron_UnaryExpr *)node;
            if (n->op == IRON_OP_IMPLICIT_ADDRESS) {
                print_node(ctx, n->operand);
                break;
            }
            if ((Iron_TokenKind)n->op == IRON_TOK_NOT) {
                iron_strbuf_appendf(ctx->sb, "not ");
            } else if ((Iron_TokenKind)n->op == IRON_TOK_TRY) {
                iron_strbuf_appendf(ctx->sb, "try ");
            } else {
                iron_strbuf_appendf(ctx->sb, "%s", op_str(n->op));
            }
            /* `is` binds looser than any unary operator: `not (s is T)`
             * keeps its parentheses, or it would read `(not s) is T`. */
            bool paren = n->operand && n->operand->kind == IRON_NODE_IS;
            if (paren) iron_strbuf_appendf(ctx->sb, "(");
            print_node(ctx, n->operand);
            if (paren) iron_strbuf_appendf(ctx->sb, ")");
            break;
        }

        case IRON_NODE_CALL: {
            Iron_CallExpr *n = (Iron_CallExpr *)node;
            /* A method of a Result, or a checked integer conversion, as the
             * program wrote it. */
            if (n->callee && n->callee->kind == IRON_NODE_IDENT &&
                ((Iron_Ident *)n->callee)->result_method && n->arg_count >= 1) {
                Iron_Node *recv = n->args[0];
                if (((Iron_Ident *)n->callee)->recv_widened && recv &&
                    recv->kind == IRON_NODE_CALL && ((Iron_CallExpr *)recv)->arg_count == 1)
                    recv = ((Iron_CallExpr *)recv)->args[0];
                print_receiver(ctx, recv);
                iron_strbuf_appendf(ctx->sb, ".%s", ((Iron_Ident *)n->callee)->result_method);
                print_args(ctx, n->args + 1, n->arg_count - 1);
                break;
            }
            print_node(ctx, n->callee);
            print_args(ctx, n->args, n->arg_count);
            break;
        }

        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *n = (Iron_MethodCallExpr *)node;
            print_receiver(ctx, n->object);
            iron_strbuf_appendf(ctx->sb, ".%s", n->method);
            /* `x.m[T](...)`: a generic body is printed and parsed again for
             * each instance, and the call has to keep what was written. */
            for (int i = 0; i < n->generic_arg_count; i++) {
                iron_strbuf_appendf(ctx->sb, i ? ", " : "[");
                print_node(ctx, n->generic_args[i]);
            }
            if (n->generic_arg_count > 0) iron_strbuf_appendf(ctx->sb, "]");
            print_args(ctx, n->args, n->arg_count);
            break;
        }

        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *n = (Iron_FieldAccess *)node;
            print_receiver(ctx, n->object);
            if (n->reflected_field)
                iron_strbuf_appendf(ctx->sb, ".(%s)", n->reflected_field);
            else
                iron_strbuf_appendf(ctx->sb, ".%s", n->field);
            break;
        }

        case IRON_NODE_INDEX: {
            Iron_IndexExpr *n = (Iron_IndexExpr *)node;
            print_receiver(ctx, n->object);
            iron_strbuf_appendf(ctx->sb, "[");
            if (n->type_args && n->type_arg_count > 0) {
                /* `Map[K, V]`: every type argument (a generic instance is
                 * re-parsed from this text; printing the first alone made
                 * `Map[K, Int]()` in a generic body `Map[K]()`). */
                for (int i = 0; i < n->type_arg_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_node(ctx, n->type_args[i]);
                }
            } else {
                print_node(ctx, n->index);
            }
            iron_strbuf_appendf(ctx->sb, "]");
            break;
        }

        case IRON_NODE_SLICE: {
            Iron_SliceExpr *n = (Iron_SliceExpr *)node;
            print_receiver(ctx, n->object);
            iron_strbuf_appendf(ctx->sb, "[");
            if (n->start) print_node(ctx, n->start);
            iron_strbuf_appendf(ctx->sb, "..");
            if (n->end) print_node(ctx, n->end);
            iron_strbuf_appendf(ctx->sb, "]");
            break;
        }

        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *n = (Iron_LambdaExpr *)node;
            iron_strbuf_appendf(ctx->sb, "func");
            print_params(ctx, n->params, n->param_count);
            if (n->return_type) {
                iron_strbuf_appendf(ctx->sb, " -> ");
                print_type_ann(ctx, n->return_type);
            }
            iron_strbuf_appendf(ctx->sb, " ");
            print_block(ctx, n->body);
            break;
        }

        case IRON_NODE_HEAP: {
            Iron_HeapExpr *n = (Iron_HeapExpr *)node;
            /* The options too: generic instances are printed and parsed
             * again, and an instance without `in:` allocated on the heap. */
            if (n->arena_expr) {
                iron_strbuf_appendf(ctx->sb, "heap(in: ");
                print_node(ctx, n->arena_expr);
                iron_strbuf_appendf(ctx->sb, "%s) ", n->allow_drop_skip ? ", allow_drop_skip: true" : "");
            } else if (n->allow_drop_skip) {
                iron_strbuf_appendf(ctx->sb, "heap(allow_drop_skip: true) ");
            } else {
                iron_strbuf_appendf(ctx->sb, "heap ");
            }
            print_node(ctx, n->inner);
            break;
        }

        case IRON_NODE_RC: {
            Iron_RcExpr *n = (Iron_RcExpr *)node;
            iron_strbuf_appendf(ctx->sb, "shared ");
            print_node(ctx, n->inner);
            break;
        }

        case IRON_NODE_WEAK_RC_NULL: {
            /* Phase 27 POL-08 (Plan 27-02): `weak null` constructor. */
            iron_strbuf_appendf(ctx->sb, "weak null");
            break;
        }

        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *n = (Iron_ComptimeExpr *)node;
            iron_strbuf_appendf(ctx->sb, "comptime ");
            print_node(ctx, n->inner);
            break;
        }

        case IRON_NODE_IS: {
            Iron_IsExpr *n = (Iron_IsExpr *)node;
            print_node(ctx, n->expr);
            iron_strbuf_appendf(ctx->sb, " is %s", n->type_name);
            break;
        }

        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *n = (Iron_AwaitExpr *)node;
            iron_strbuf_appendf(ctx->sb, "await ");
            print_node(ctx, n->handle);
            break;
        }

        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *n = (Iron_ConstructExpr *)node;
            iron_strbuf_appendf(ctx->sb, "%s", n->type_name);
            if (n->generic_arg_count > 0) {
                iron_strbuf_appendf(ctx->sb, "[");
                for (int i = 0; i < n->generic_arg_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_type_ann(ctx, n->generic_args[i]);
                }
                iron_strbuf_appendf(ctx->sb, "]");
            }
            print_args(ctx, n->args, n->arg_count);
            break;
        }

        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *n = (Iron_ArrayLit *)node;
            /* A tuple literal shares the node, tagged by an is_tuple
             * annotation: it printed as a list, so a generic body or an
             * interface default returning `(a, b)` became `[a, b]`. */
            if (n->type_ann && n->type_ann->kind == IRON_NODE_TYPE_ANNOTATION &&
                ((Iron_TypeAnnotation *)n->type_ann)->is_tuple &&
                !((Iron_TypeAnnotation *)n->type_ann)->tuple_elems) {
                iron_strbuf_appendf(ctx->sb, "(");
                for (int i = 0; i < n->element_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_node(ctx, n->elements[i]);
                }
                iron_strbuf_appendf(ctx->sb, ")");
                break;
            }
            iron_strbuf_appendf(ctx->sb, "[");
            if (n->type_ann && n->size) {
                print_type_ann(ctx, n->type_ann);
                iron_strbuf_appendf(ctx->sb, "; ");
                print_node(ctx, n->size);
            } else {
                for (int i = 0; i < n->element_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_node(ctx, n->elements[i]);
                }
            }
            iron_strbuf_appendf(ctx->sb, "]");
            break;
        }

        case IRON_NODE_ERROR: {
            iron_strbuf_appendf(ctx->sb, "/* error */");
            break;
        }

        /* ── Helpers (printed inline above, but handle here as fallback) ── */
        case IRON_NODE_PARAM: {
            print_param(ctx, node);
            break;
        }

        case IRON_NODE_FIELD: {
            Iron_Field *f = (Iron_Field *)node;
            print_leading_comments(ctx, f->doc_comment, f->directives, f->directive_count);
            /* Phase 9 Plan 09-02 D-10: pub prefix on field. Iron_Field is
             * the only ast node that carries is_pub on the v3 surface
             * (parser.c:3529); FuncDecl / MethodDecl have no equivalent
             * because methods default public. */
            if (f->is_pub) iron_strbuf_appendf(ctx->sb, "pub ");
            iron_strbuf_appendf(ctx->sb, "%s %s", f->is_var ? "var" : "val", f->name);
            if (f->type_ann) {
                iron_strbuf_appendf(ctx->sb, ": ");
                if (f->is_threadsafe && !((Iron_TypeAnnotation *)f->type_ann)->is_threadsafe)
                    iron_strbuf_appendf(ctx->sb, "threadsafe ");
                print_type_ann(ctx, f->type_ann);
            }
            print_trailing_directives(ctx, f->directives, f->directive_count);
            break;
        }

        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            print_node(ctx, mc->pattern);
            iron_strbuf_appendf(ctx->sb, " -> ");
            if (mc->body->kind == IRON_NODE_BLOCK) {
                print_block(ctx, mc->body);
            } else {
                print_node(ctx, mc->body);
            }
            break;
        }

        case IRON_NODE_ENUM_VARIANT: {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)node;
            print_leading_comments(ctx, ev->doc_comment, ev->directives, ev->directive_count);
            iron_strbuf_appendf(ctx->sb, "%s", ev->name);
            if (ev->payload_count > 0) {
                iron_strbuf_appendf(ctx->sb, "(");
                for (int j = 0; j < ev->payload_count; j++) {
                    if (j > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    print_node(ctx, ev->payload_type_anns[j]);
                }
                iron_strbuf_appendf(ctx->sb, ")");
            }
            print_trailing_directives(ctx, ev->directives, ev->directive_count);
            break;
        }

        case IRON_NODE_TYPE_ANNOTATION: {
            print_type_ann(ctx, node);
            break;
        }

        case IRON_NODE_PATTERN: {
            Iron_Pattern *n = (Iron_Pattern *)node;
            if (n->enum_name) iron_strbuf_appendf(ctx->sb, "%s.", n->enum_name);
            iron_strbuf_appendf(ctx->sb, "%s", n->variant_name ? n->variant_name : "_");
            if (n->binding_count > 0) {
                iron_strbuf_appendf(ctx->sb, "(");
                for (int i = 0; i < n->binding_count; i++) {
                    if (i > 0) iron_strbuf_appendf(ctx->sb, ", ");
                    if (n->nested_patterns && n->nested_patterns[i]) {
                        print_node(ctx, n->nested_patterns[i]);
                    } else {
                        iron_strbuf_appendf(ctx->sb, "%s",
                            (n->binding_names && n->binding_names[i]) ? n->binding_names[i] : "_");
                    }
                }
                iron_strbuf_appendf(ctx->sb, ")");
            }
            break;
        }

        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *n = (Iron_EnumConstruct *)node;
            if (n->enum_name) iron_strbuf_appendf(ctx->sb, "%s.", n->enum_name);
            iron_strbuf_appendf(ctx->sb, "%s", n->variant_name ? n->variant_name : "");
            if (n->arg_count > 0 || n->reserved_flags[0]) {
                print_args(ctx, n->args, n->arg_count);
            }
            break;
        }

        case IRON_NODE_COUNT:
            break;
    }
}

/* ── Public API ──────────────────────────────────────────────────────────── */

/* Phase 9 Plan 09-02 D-10 Approach 1: build the method-by-type-name index
 * if the print root is a top-level Iron_Program, NULL otherwise. Recursive
 * print of an AST subtree (e.g., a single FuncDecl) bypasses the merge —
 * methods would not be re-emitted inside an absent owning object body, so
 * they print at top level via the standalone METHOD_DECL arm. */
static MethodIndexEntry *build_print_index_for_root(Iron_Node *root) {
    if (!root) return NULL;
    if (root->kind != IRON_NODE_PROGRAM) return NULL;
    return method_index_build((Iron_Program *)root);
}

char *iron_print_ast(Iron_Node *root, const IronFmtOptions *opts, Iron_Arena *arena) {
    Iron_StrBuf       sb  = iron_strbuf_create(512);
    MethodIndexEntry *idx = build_print_index_for_root(root);
    PrintCtx          ctx = { &sb, 0, opts, idx, NULL, 0 };
    print_node(&ctx, root);
    method_index_free(idx);

    /* Copy result into arena */
    const char *result = iron_strbuf_get(&sb);
    size_t      len    = sb.len;
    char       *out    = (char *)iron_arena_alloc(arena, len + 1, 1);
    if (!out) iron_oom_abort("printer.c:iron_print_ast");
    memcpy(out, result, len + 1);
    iron_strbuf_free(&sb);
    return out;
}

void iron_print_ast_to_file(Iron_Node *root, const IronFmtOptions *opts, FILE *out) {
    Iron_StrBuf       sb  = iron_strbuf_create(512);
    MethodIndexEntry *idx = build_print_index_for_root(root);
    PrintCtx          ctx = { &sb, 0, opts, idx, NULL, 0 };
    print_node(&ctx, root);
    method_index_free(idx);
    fprintf(out, "%s", iron_strbuf_get(&sb));
    iron_strbuf_free(&sb);
}

/* ── Phase 94 LIB-02: pub-stub generator ─────────────────────────────────── */

/* Pull a decl's name for sorting, regardless of which top-level decl kind. */
static const char *stub_decl_name(Iron_Node *n) {
    if (!n) return "";
    /* Cast to int so -Werror=switch-enum accepts the default arm. */
    switch ((int)n->kind) {
        case IRON_NODE_FUNC_DECL:   return ((Iron_FuncDecl *)n)->name   ? ((Iron_FuncDecl *)n)->name   : "";
        case IRON_NODE_OBJECT_DECL: return ((Iron_ObjectDecl *)n)->name ? ((Iron_ObjectDecl *)n)->name : "";
        case IRON_NODE_ENUM_DECL:   return ((Iron_EnumDecl *)n)->name   ? ((Iron_EnumDecl *)n)->name   : "";
        case IRON_NODE_INTERFACE_DECL:
            return ((Iron_InterfaceDecl *)n)->name ? ((Iron_InterfaceDecl *)n)->name : "";
        default:                    return "";
    }
}

static int stub_cmp_decl_name(const void *a, const void *b) {
    Iron_Node *x = *(Iron_Node *const *)a;
    Iron_Node *y = *(Iron_Node *const *)b;
    return strcmp(stub_decl_name(x), stub_decl_name(y));
}

static int stub_cmp_method_name(const void *a, const void *b) {
    Iron_MethodDecl *x = *(Iron_MethodDecl *const *)a;
    Iron_MethodDecl *y = *(Iron_MethodDecl *const *)b;
    const char *xn = x->method_name ? x->method_name : "";
    const char *yn = y->method_name ? y->method_name : "";
    return strcmp(xn, yn);
}

/* Forward-declare so stub_emit_param can recurse into the shared helper. */
static void stub_emit_type_ann(FILE *out, Iron_Node *node);

/* Emit a parameter list: (name: Type, ...). Mirrors print_param/print_params
 * but writes directly to FILE *out so the stub generator avoids round-tripping
 * through the strbuf-backed PrintCtx machinery. */
static void stub_emit_param(FILE *out, Iron_Node *node) {
    if (!node || node->kind != IRON_NODE_PARAM) return;
    Iron_Param *p = (Iron_Param *)node;
    if (p->is_var) fprintf(out, "var ");
    fprintf(out, "%s", p->name ? p->name : "_");
    if (p->type_ann && p->type_ann->kind == IRON_NODE_TYPE_ANNOTATION) {
        fprintf(out, ": ");
        stub_emit_type_ann(out, p->type_ann);
    }
}

static void stub_emit_params(FILE *out, Iron_Node **params, int count) {
    fprintf(out, "(");
    for (int i = 0; i < count; i++) {
        if (i > 0) fprintf(out, ", ");
        stub_emit_param(out, params[i]);
    }
    fprintf(out, ")");
}

static void stub_emit_type_ann(FILE *out, Iron_Node *node) {
    Iron_StrBuf buf = iron_strbuf_create(64);
    PrintCtx ctx = { .sb = &buf };
    print_type_ann(&ctx, node);
    fputs(iron_strbuf_get(&buf), out);
    iron_strbuf_free(&buf);
}

static void stub_emit_generic_params(FILE *out, Iron_Node **gps, int count) {
    if (count == 0) return;
    fprintf(out, "[");
    for (int i = 0; i < count; i++) {
        if (i > 0) fprintf(out, ", ");
        if (gps[i]->kind == IRON_NODE_IDENT) {
            Iron_Ident *id = (Iron_Ident *)gps[i];
            fprintf(out, "%s", id->name);
            if (id->constraint_name)
                fprintf(out, ": %s", id->constraint_name);
        } else if (gps[i]->kind == IRON_NODE_TYPE_ANNOTATION) {
            stub_emit_type_ann(out, gps[i]);
        }
    }
    fprintf(out, "]");
}

/* The borrow hints of the stub being written, or NULL (single-threaded:
 * a stub is written by the build of its library). */
static const Iron_StubBorrow *g_stub_borrow;

/* Documentation and directives in a stub, so the package's users see them
 * on hover too. `indent` prefixes each comment line. */
static void stub_emit_comments(FILE *out, const char *indent, const char *doc,
                               const Iron_Directive *dirs, int count, bool inferred_caps) {
    if (doc) {
        const char *line = doc;
        for (;;) {
            const char *nl = strchr(line, '\n');
            int len = nl ? (int)(nl - line) : (int)strlen(line);
            if (len > 0) fprintf(out, "%s// %.*s\n", indent, len, line);
            else         fprintf(out, "%s//\n", indent);
            if (!nl) break;
            line = nl + 1;
        }
    }
    for (int i = 0; i < count; i++) {
        if (dirs[i].trailing) continue;
        /* A source bound is checked in the library. Where the stub writer
         * states the inferred capabilities, keeping that bound as well
         * gives the reader two declarations (#1636). A template still
         * needs its bound when the consumer checks its body. */
        const char *value = dirs[i].value;
        if (inferred_caps && g_stub_borrow && g_stub_borrow->emit &&
            strcmp(dirs[i].key, "iron") == 0 && strncmp(value, "caps", 4) == 0 &&
            (value[4] == '\0' || value[4] == ' ' || value[4] == '\t'))
            continue;
        fprintf(out, "%s//%s:%s\n", indent, dirs[i].key, value);
    }
}

static void stub_emit_leading(FILE *out, const char *indent, const char *doc,
                              const Iron_Directive *dirs, int count) {
    stub_emit_comments(out, indent, doc, dirs, count, false);
}

static void stub_emit_trailing(FILE *out, const Iron_Directive *dirs, int count) {
    for (int i = 0; i < count; i++)
        if (dirs[i].trailing) fprintf(out, "  //%s:%s", dirs[i].key, dirs[i].value);
}

static void stub_emit_borrow(FILE *out, const char *indent, const Iron_Node *decl) {
    if (g_stub_borrow && g_stub_borrow->emit)
        g_stub_borrow->emit(g_stub_borrow->ctx, decl, indent, out);
}

/* A public C declaration and a private one used by a generic body
 * have the same form in a stub. Neither has a body in the archive. */
static void stub_emit_extern(FILE *out, Iron_FuncDecl *fd) {
    stub_emit_leading(out, "", fd->doc_comment, fd->directives, fd->directive_count);
    fprintf(out, "%sextern func %s", fd->is_pub ? "pub " : "", fd->name);
    stub_emit_params(out, fd->params, fd->param_count);
    if (fd->return_type) {
        fprintf(out, " -> ");
        stub_emit_type_ann(out, fd->return_type);
    }
    stub_emit_trailing(out, fd->directives, fd->directive_count);
    fputs("\n\n", out);
}

/* A function of the library, defined in its archive: the signature and an
 * empty body. A private one (one a generic body the stub prints names) is
 * written without `pub`. */
static void stub_emit_func(FILE *out, Iron_FuncDecl *fd) {
    stub_emit_comments(out, "", fd->doc_comment, fd->directives, fd->directive_count, fd->caps_known);
    stub_emit_borrow(out, "", (const Iron_Node *)fd);
    fprintf(out, "%sfunc %s", fd->is_pub ? "pub " : "", fd->name ? fd->name : "?");
    stub_emit_generic_params(out, fd->generic_params, fd->generic_param_count);
    stub_emit_params(out, fd->params, fd->param_count);
    if (fd->return_type) {
        fprintf(out, " -> ");
        stub_emit_type_ann(out, fd->return_type);
    }
    fprintf(out, " {");
    stub_emit_trailing(out, fd->directives, fd->directive_count);
    fprintf(out, "\n}\n\n");
}

/* One name of a global declaration (a destructuring `val (a, b) = e`
 * has several): the stub declares each global its consumer needs by
 * its name and type, `pub val limit: Int` (#1612). The global is the one
 * of the library's archive, which initializes it, so no initializer is
 * written; only an integer constant keeps its value, since a program may
 * name such a `val` as the size of a fixed array (manual 2.3). */
typedef struct {
    Iron_Node  *decl;   /* Iron_ValDecl or Iron_VarDecl */
    const char *name;
    int         index;  /* of the name in a destructuring; -1 otherwise */
    bool        is_private;
} StubGlobal;

static int stub_cmp_global(const void *a, const void *b) {
    return strcmp(((const StubGlobal *)a)->name, ((const StubGlobal *)b)->name);
}

/* Returns false, and writes nothing, for a global whose type is neither
 * written nor known (a program that was not type-checked). */
static bool stub_emit_global(FILE *out, const StubGlobal *g) {
    /* Iron_ValDecl and Iron_VarDecl begin alike, up to declared_type. */
    Iron_ValDecl *vd = (Iron_ValDecl *)g->decl;
    bool is_var = g->decl->kind == IRON_NODE_VAR_DECL;
    Iron_Node *ann = g->index < 0 ? vd->type_ann : NULL;
    const Iron_Type *type = vd->declared_type;
    if (g->index >= 0)
        type = type && type->kind == IRON_TYPE_TUPLE && g->index < type->tuple.elem_count
                   ? type->tuple.elem_types[g->index] : NULL;
    if (!(ann && ann->kind == IRON_NODE_TYPE_ANNOTATION) &&
        (!type || type->kind == IRON_TYPE_ERROR))
        return false;
    if (is_var) {
        Iron_VarDecl *var = (Iron_VarDecl *)g->decl;
        stub_emit_leading(out, "", var->doc_comment, var->directives, var->directive_count);
    } else {
        stub_emit_leading(out, "", vd->doc_comment, vd->directives, vd->directive_count);
    }
    stub_emit_borrow(out, "", g->decl);
    fprintf(out, "%s%s %s: ", g->is_private ? "" : "pub ", is_var ? "var" : "val", g->name);
    if (ann && ann->kind == IRON_NODE_TYPE_ANNOTATION) {
        stub_emit_type_ann(out, ann);
    } else {
        Iron_Arena scratch = iron_arena_create(256);
        fputs(iron_type_to_string(type, &scratch), out);
        iron_arena_free(&scratch);
    }
    /* (Of an integer type: a `Float` may be initialized with one too.) */
    long long value;
    if (!is_var && g->index < 0 && vd->init && (!type || iron_type_is_integer(type)) &&
        iron_constant_int_value(vd->init, &value))
        fprintf(out, " = %lld", value);
    fprintf(out, "\n\n");
    return true;
}

bool iron_print_stub_global(FILE *out, Iron_Node *global, bool is_pub) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)global;
    if (global->kind != IRON_NODE_VAL_DECL || vd->binding_count == 0) {
        StubGlobal g = { global, vd->name, -1, !is_pub };
        return vd->name && stub_emit_global(out, &g);
    }
    bool all = true;
    for (int b = 0; b < vd->binding_count; b++) {
        StubGlobal g = { global, vd->binding_names[b], b, !is_pub };
        if (vd->binding_names[b]) all = stub_emit_global(out, &g) && all;
    }
    return all;
}

/* Emit a method nested inside an object stub. Indented four spaces.
 * Init methods print as `pub init(...) {}` (`pub init <name>(...) {}` for
 * a named init, and without `pub` for one the library keeps to itself);
 * plain methods print as `pub func <name>(...) {}`; the `drop` and `copy`
 * blocks as `drop {}` and `copy {}`.
 *
 * Round-trip critical: in-block methods carry a parser-synthesized `self`
 * receiver as params[0] (parser.c:3098-3134). When the consumer re-parses
 * the stub, the parser will synthesize ANOTHER `self`, producing duplicate
 * receivers. We must therefore skip params[0] when emitting nested method
 * decls so the round-trip is identity-preserving. */
static void stub_emit_method(FILE *out, Iron_MethodDecl *md) {
    if (md->is_drop || md->is_copy) {
        /* The block has no signature to state, and its stamp and
         * capabilities stand above the object. */
        stub_emit_borrow(out, "    ", (const Iron_Node *)md);
        fprintf(out, "    %s {\n    }\n", md->is_drop ? "drop" : "copy");
        return;
    }
    stub_emit_comments(out, "    ", md->doc_comment, md->directives, md->directive_count, md->caps_known);
    stub_emit_borrow(out, "    ", (const Iron_Node *)md);
    /* The archive supplies the getter. Preserve its identity so a call
     * uses the stored function's parameters in the client too (#1835). */
    if (md->is_synth_accessor && md->is_readonly && md->resolved_return_type &&
        md->resolved_return_type->kind == IRON_TYPE_FUNC)
        fputs("    //iron:callback_getter\n", out);
    fprintf(out, "    %s", md->is_pub ? "pub " : "");
    if (md->is_init) {
        if (md->init_name) {
            fprintf(out, "init %s", md->init_name);
        } else {
            fprintf(out, "init");
        }
    } else {
        if (md->is_static) fprintf(out, "static ");
        else if (md->is_readonly) fprintf(out, "readonly ");
        else if (md->is_pure) fprintf(out, "pure ");
        fprintf(out, "func %s", md->method_name ? md->method_name : "?");
    }
    stub_emit_generic_params(out, md->generic_params, md->generic_param_count);

    /* Skip params[0] when it's the synthesized `self` receiver. Detect via
     * is_receiver_form (Phase 82 in-block + Phase 79 receiver-form both set
     * this) AND a "self"-named first param. The defensive name check covers
     * the `func (recv: T) name()` form where the receiver might be named
     * something other than "self" (in which case we keep all params). */
    Iron_Node **emit_params = md->params;
    int emit_count = md->param_count;
    if (md->is_receiver_form && md->param_count > 0) {
        Iron_Param *p0 = (Iron_Param *)md->params[0];
        if (p0 && p0->name && strcmp(p0->name, "self") == 0) {
            emit_params = md->params + 1;
            emit_count  = md->param_count - 1;
        }
    }
    stub_emit_params(out, emit_params, emit_count);

    if (md->return_type) {
        fprintf(out, " -> ");
        stub_emit_type_ann(out, md->return_type);
    }
    fprintf(out, " {");
    stub_emit_trailing(out, md->directives, md->directive_count);
    fprintf(out, "\n    }\n");
}

/* Whether `name` is a method of an interface in the object's `impl` list.
 * Such a method is as visible as the interface whether or not it is `pub`
 * (typecheck.c, method_implements_interface), and a consumer checks the
 * `impl` list of every object the stub declares (#1613). */
static bool stub_method_implements(Iron_ObjectDecl *od, Iron_Program *prog, const char *name) {
    if (!name) return false;
    for (int j = 0; j < od->implements_count; j++) {
        if (!od->implements_names[j]) continue;
        for (int k = 0; k < prog->decl_count; k++) {
            Iron_Node *d = prog->decls[k];
            if (!d || d->kind != IRON_NODE_INTERFACE_DECL ||
                strcmp(((Iron_InterfaceDecl *)d)->name, od->implements_names[j]) != 0)
                continue;
            Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)d;
            for (int m = 0; m < iface->method_count; m++) {
                Iron_Node *sn = iface->method_sigs[m];
                if (sn && sn->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)sn)->name &&
                    strcmp(((Iron_FuncDecl *)sn)->name, name) == 0)
                    return true;
            }
        }
    }
    return false;
}

/* ── Private methods a stub names (#1614) ────────────────────────────────
 *
 * The body of a generic function or method is printed whole, and it may
 * call a private method of a library object that is not generic. Such a
 * method is declared in its object, without `pub`, once anything the stub
 * prints names it (see StubPrivate). The methods of one name are taken
 * together, whichever object they are of: the text does not say. */
typedef struct {
    Iron_MethodDecl *md;
    bool             taken;
} StubMethod;

static StubMethod *g_stub_methods;      /* sorted by method name */
static size_t      g_stub_method_count;

static int stub_cmp_private_method(const void *a, const void *b) {
    const StubMethod *x = (const StubMethod *)a, *y = (const StubMethod *)b;
    return strcmp(x->md->method_name, y->md->method_name);
}

/* The first private method named `name` (of `len` bytes), or the count. */
static size_t stub_method_first(const char *name, size_t len) {
    size_t lo = 0, hi = g_stub_method_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const char *mn = g_stub_methods[mid].md->method_name;
        int c = strncmp(mn, name, len);
        if (c == 0 && mn[len] != '\0') c = 1;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static bool stub_method_taken(const Iron_MethodDecl *md) {
    if (!md->method_name || g_stub_method_count == 0) return false;
    size_t len = strlen(md->method_name);
    for (size_t i = stub_method_first(md->method_name, len); i < g_stub_method_count; i++) {
        const StubMethod *m = &g_stub_methods[i];
        if (strcmp(m->md->method_name, md->method_name) != 0) break;
        if (m->md == md) return m->taken;
    }
    return false;
}

/* One method of an object the stub declares: the whole source of a generic
 * one or of one of a generic object, the signature of any other. */
static void stub_emit_object_method(FILE *out, Iron_ObjectDecl *od, Iron_MethodDecl *md) {
    if (od->generic_param_count || md->generic_param_count) {
        stub_emit_borrow(out, "    ", (const Iron_Node *)md);
        Iron_StrBuf buf = iron_strbuf_create(256);
        PrintCtx ctx = { .sb = &buf, .indent_level = 1 };
        stub_scan_global_uses((Iron_Node *)md);
        print_method_in_block(&ctx, md);
        fprintf(out, "    %s\n", iron_strbuf_get(&buf));
        iron_strbuf_free(&buf);
    } else {
        stub_emit_method(out, md);
    }
}

/* Emit an object: header line, fields preserved (type only), methods
 * regrouped from prog->decls by type_name (alphabetic by method_name).
 * A private object (one a public declaration names) is written without
 * `pub`. */
static void stub_emit_object_as(FILE *out, Iron_ObjectDecl *od, Iron_Program *prog, bool fields_only) {
    stub_emit_comments(out, "", od->doc_comment, od->directives, od->directive_count, od->block_caps_known);
    stub_emit_borrow(out, "", (const Iron_Node *)od);
    if (od->is_generic_instance) fputs("//iron:instance\n", out);
    fprintf(out, "%s%s%sobject %s", od->is_pub ? "pub " : "", od->is_threadsafe ? "threadsafe " : "",
            od->is_nocopy ? "nocopy " : "", od->name ? od->name : "?");
    stub_emit_generic_params(out, od->generic_params, od->generic_param_count);
    for (int i = 0; i < od->implements_count; i++)
        fprintf(out, "%s%s", i ? ", " : " impl ", od->implements_names[i]);
    fprintf(out, " {");
    stub_emit_trailing(out, od->directives, od->directive_count);
    fprintf(out, "\n");

    /* Fields: preserve types (no values; field initializers are not part of
     * the public surface — consumers construct via pub init). */
    for (int fi = 0; fi < od->field_count; fi++) {
        Iron_Field *f = (Iron_Field *)od->fields[fi];
        if (!f) continue;
        stub_emit_leading(out, "    ", f->doc_comment, f->directives, f->directive_count);
        fprintf(out, "    %s%s %s", f->is_pub ? "pub " : "",
                f->is_var ? "var" : "val",
                f->name ? f->name : "_");
        if (f->type_ann) {
            fprintf(out, ": ");
            if (f->is_threadsafe && !((Iron_TypeAnnotation *)f->type_ann)->is_threadsafe)
                fprintf(out, "threadsafe ");
            stub_emit_type_ann(out, f->type_ann);
        }
        stub_emit_trailing(out, f->directives, f->directive_count);
        fprintf(out, "\n");
    }

    /* A patch contributes members to the library's own object, just
     * like members in its body (#1637). Never add them to an imported
     * object. Sort by method name for stable output. */
    Iron_MethodDecl **methods = NULL;
    size_t mc = 0, mcap = 0;
    for (int k = 0; !fields_only && k < prog->decl_count + prog->generic_template_count; k++) {
        Iron_Node *m = k < prog->decl_count ? prog->decls[k] : prog->generic_templates[k - prog->decl_count];
        if (!m || m->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)m;
        if (od->generic_param_count && md->is_synth_accessor) continue;
        if (md->is_generic_instance && !od->is_generic_instance) continue;
        /* What a consumer runs without naming it is declared whether or
         * not it is `pub`: an `init`, which `Name(args)` calls, and the
         * `drop` and `copy` blocks (#1611). Without them the consumer
         * built the value field by field and ran no block. So is a
         * private method that a generic body of the stub names (#1614). */
        if (!md->type_name || strcmp(md->type_name, od->name) != 0) continue;
        if (!md->is_pub && !od->generic_param_count &&
            !md->is_init && !md->is_drop && !md->is_copy &&
            !stub_method_implements(od, prog, md->method_name) && !stub_method_taken(md))
            continue;
        if (md->is_array_extension) continue;
        if (md->is_patch_member && iron_stdlib_origin_is_stub_file(od->span.filename))
            continue;
        /* A consumer copies defaults for the instances it makes. For
         * ordinary objects the archive owns those copies (#2886). */
        if (od->generic_param_count && md->is_iface_default) continue;
        if (mc == mcap) {
            mcap = mcap ? mcap * 2 : 4;
            methods = (Iron_MethodDecl **)realloc(methods, mcap * sizeof(*methods));
        }
        methods[mc++] = md;
    }
    if (mc > 1) qsort(methods, mc, sizeof(*methods), stub_cmp_method_name);
    for (size_t mi = 0; mi < mc; mi++) {
        stub_emit_object_method(out, od, methods[mi]);
    }
    free(methods);
    /* (An object with a `var` field has to have an `init`, E0264.) */
    if (fields_only) fputs("    init() {\n    }\n", out);

    fprintf(out, "}\n\n");
}

static void stub_emit_object(FILE *out, Iron_ObjectDecl *od, Iron_Program *prog) {
    stub_emit_object_as(out, od, prog, false);
}

/* Emit an enum: full variant list (variants are pure type defs; nothing
 * to strip). Uses payload type-annotation names directly. A private enum
 * is written without `pub`. */
static void stub_emit_enum(FILE *out, Iron_EnumDecl *ed) {
    stub_emit_leading(out, "", ed->doc_comment, ed->directives, ed->directive_count);
    fprintf(out, "%senum %s", ed->is_pub ? "pub " : "", ed->name ? ed->name : "?");
    stub_emit_generic_params(out, ed->generic_params, ed->generic_param_count);
    fprintf(out, " {");
    stub_emit_trailing(out, ed->directives, ed->directive_count);
    fprintf(out, "\n");
    for (int i = 0; i < ed->variant_count; i++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
        if (!ev) continue;
        stub_emit_leading(out, "    ", ev->doc_comment, ev->directives, ev->directive_count);
        fprintf(out, "    %s", ev->name ? ev->name : "?");
        if (ev->payload_count > 0) {
            fprintf(out, "(");
            for (int j = 0; j < ev->payload_count; j++) {
                if (j > 0) fprintf(out, ", ");
                stub_emit_type_ann(out, ev->payload_type_anns[j]);
            }
            fprintf(out, ")");
        }
        fprintf(out, ",");
        stub_emit_trailing(out, ev->directives, ev->directive_count);
        fprintf(out, "\n");
    }
    fprintf(out, "}\n\n");
}

/* Emit an interface with its method signatures; without `pub` when it is
 * private. */
static void stub_emit_interface(FILE *out, Iron_InterfaceDecl *iface) {
    stub_emit_leading(out, "", iface->doc_comment, iface->directives, iface->directive_count);
    fprintf(out, "%s%sinterface %s {\n", iface->is_pub ? "pub " : "",
            iface->is_threadsafe ? "threadsafe " : "", iface->name);
    for (int m = 0; m < iface->method_count; m++) {
        stub_emit_borrow(out, "    ", iface->method_sigs[m]);
        fputs("    ", out);
        stub_scan_global_uses(iface->method_sigs[m]);
        iron_print_ast_to_file(iface->method_sigs[m], NULL, out);
        fputc('\n', out);
    }
    fputs("}\n\n", out);
}

/* ── Private declarations a stub names (#1430, #1614) ────────────────────
 *
 * What the stub prints for a public declaration can name a private object,
 * enum or interface of the library: a field of a public object (private
 * fields are printed too, for the layout), a parameter or result, a
 * payload, an `impl` list, a generic bound, or anything in the source of a
 * public generic template. The stub declares, without `pub`, every such
 * private type, and the private types those name in turn.
 *
 * The source of a generic template can also call a private function of
 * the library or a private method of one of its objects. The consumer
 * instantiates the template, so the stub declares those too, without
 * `pub`: a function that is not generic by its signature (the archive
 * defines it, as it does a public one), a generic one by its whole source,
 * an `extern func` as the library declares it, a method inside its object
 * (StubMethod). What these name in turn is declared the same way.
 *
 * The names are taken from the text the stub prints, lexed as Iron: every
 * identifier, and every word inside a string literal (an interpolation is
 * code). Comments are not read. A name is therefore never missed; a word
 * of a string that happens to be a private type's name declares that type
 * too, which is harmless. */
typedef struct {
    Iron_Node  *decl;
    const char *name;
    int         rank;    /* 0 enum, 1 interface, 2 object, 3 function, 4 global */
    int         index;   /* binding of a destructuring, as in StubGlobal */
    bool        taken;
    bool        late;    /* only the late lines name it (Iron_StubBorrow.late) */
    char       *text;    /* what the stub prints for it, once taken */
    size_t      len;
} StubPrivate;

typedef struct {
    StubPrivate *items;  /* sorted by name */
    size_t       count;
    size_t      *queue;  /* taken, not yet scanned */
    size_t       qlen, qcap;
    size_t      *mqueue; /* private methods (g_stub_methods) taken, not yet scanned */
    size_t       mqlen, mqcap;
    bool         methods_taken;
    bool         late;       /* the late lines are being read */
    bool         types_only; /* ... and what is read runs no code */
} StubPrivates;

static int stub_cmp_private(const void *a, const void *b) {
    const StubPrivate *x = (const StubPrivate *)a, *y = (const StubPrivate *)b;
    int c = strcmp(x->name, y->name);
    if (c) return c;
    return x->rank - y->rank;
}

static void stub_private_binding(StubPrivates *ps, size_t *cap, Iron_Node *d,
                                 const char *name, int rank, int index) {
    if (!name || !*name) return;
    for (size_t i = 0; i < ps->count; i++)
        if (ps->items[i].decl == d && ps->items[i].index == index) return;
    if (ps->count == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        ps->items = (StubPrivate *)realloc(ps->items, *cap * sizeof(*ps->items));
        if (!ps->items) iron_oom_abort("printer.c:stub_private_binding");
    }
    ps->items[ps->count++] = (StubPrivate){ .decl = d, .name = name, .rank = rank, .index = index };
}

static void stub_private_add(StubPrivates *ps, size_t *cap, Iron_Node *d) {
    int rank;
    bool is_private;
    switch ((int)d->kind) {
        case IRON_NODE_ENUM_DECL:
            rank = 0; is_private = !((Iron_EnumDecl *)d)->is_pub; break;
        case IRON_NODE_INTERFACE_DECL:
            rank = 1; is_private = !((Iron_InterfaceDecl *)d)->is_pub; break;
        case IRON_NODE_OBJECT_DECL:
            rank = 2;
            /* An instance is not another public type. Declare it only
             * if needed for an interface layout or named by the stub. */
            is_private = (!((Iron_ObjectDecl *)d)->is_pub || ((Iron_ObjectDecl *)d)->is_generic_instance) &&
                         !((Iron_ObjectDecl *)d)->is_patch;
            break;
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
            rank = 3;
            is_private = !fd->is_pub && !fd->is_test;
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)d;
            if (vd->is_pub || iron_stdlib_origin_is_stub_file(d->span.filename)) return;
            if (!vd->binding_count) stub_private_binding(ps, cap, d, vd->name, 4, -1);
            for (int i = 0; i < vd->binding_count; i++)
                stub_private_binding(ps, cap, d, vd->binding_names[i], 4, i);
            return;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)d;
            if (!vd->is_pub && !iron_stdlib_origin_is_stub_file(d->span.filename))
                stub_private_binding(ps, cap, d, vd->name, 4, -1);
            return;
        }
        default: return;
    }
    if (is_private) stub_private_binding(ps, cap, d, stub_decl_name(d), rank, -1);
}


/* Take every private type and function named `name` (a name has one, but
 * an object and an enum of one name would both be reported E0201 by the
 * library's own build only after this point), and the private methods of
 * that name. */
static void stub_private_take(StubPrivates *ps, const char *name, size_t len, bool global) {
    size_t lo = 0, hi = ps->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strncmp(ps->items[mid].name, name, len);
        if (c == 0 && ps->items[mid].name[len] != '\0') c = 1;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    for (size_t i = lo; i < ps->count; i++) {
        StubPrivate *p = &ps->items[i];
        if (strncmp(p->name, name, len) != 0 || p->name[len] != '\0') break;
        if (p->taken || ((p->rank == 4) != global) || (ps->types_only && p->rank == 3)) continue;
        p->taken = true;
        /* (A constant that gives the size of an array is one of them.) */
        p->late = ps->late && (p->rank < 3 || (p->rank == 4 && ps->types_only));
        if (ps->qlen == ps->qcap) {
            ps->qcap = ps->qcap ? ps->qcap * 2 : 8;
            ps->queue = (size_t *)realloc(ps->queue, ps->qcap * sizeof(*ps->queue));
        }
        ps->queue[ps->qlen++] = i;
    }
    if (global || ps->types_only) return;
    for (size_t i = stub_method_first(name, len); i < g_stub_method_count; i++) {
        StubMethod *m = &g_stub_methods[i];
        if (strncmp(m->md->method_name, name, len) != 0 || m->md->method_name[len] != '\0') break;
        if (m->taken) continue;
        m->taken = true;
        ps->methods_taken = true;
        if (ps->mqlen == ps->mqcap) {
            ps->mqcap = ps->mqcap ? ps->mqcap * 2 : 8;
            ps->mqueue = (size_t *)realloc(ps->mqueue, ps->mqcap * sizeof(*ps->mqueue));
        }
        ps->mqueue[ps->mqlen++] = i;
    }
}

/* A global is a binding, so a word in a string or the name of a
 * parameter must not export storage. Templates are resolved only when
 * instantiated. Follow their expression identifiers, keeping the names
 * bound between each use and the top level. Scan only bodies and array
 * sizes actually printed, including those found through private helpers. */
static _Thread_local StubPrivates *g_stub_uses;

typedef struct {
    const char **locals;
    ptrdiff_t   *scopes;
} StubUses;

static bool stub_use_visit(Iron_Visitor *v, Iron_Node *node) {
    StubUses *u = v->ctx;
    switch ((int)node->kind) {
        case IRON_NODE_IDENT: {
            const char *name = ((Iron_Ident *)node)->name;
            if (!name) return false;
            for (ptrdiff_t i = arrlen(u->locals); i-- > 0;)
                if (u->locals[i] && strcmp(u->locals[i], name) == 0) return false;
            stub_private_take(g_stub_uses, name, strlen(name), true);
            return false;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *f = (Iron_ForStmt *)node;
            iron_ast_walk(f->iterable, v);
            iron_ast_walk(f->pool_expr, v);
            ptrdiff_t mark = arrlen(u->locals);
            arrput(u->locals, f->var_name);
            arrput(u->locals, f->var_name2);
            iron_ast_walk(f->body, v);
            arrsetlen(u->locals, mark);
            return false;
        }
        case IRON_NODE_BLOCK:
        case IRON_NODE_MATCH_CASE:
        case IRON_NODE_LAMBDA:
            arrput(u->scopes, arrlen(u->locals));
            break;
        case IRON_NODE_PATTERN: {
            Iron_Pattern *p = (Iron_Pattern *)node;
            for (int i = 0; p->binding_names && i < p->binding_count; i++)
                arrput(u->locals, p->binding_names[i]);
            break;
        }
        default: break;
    }
    return true;
}

static void stub_use_leave(Iron_Visitor *v, Iron_Node *node) {
    StubUses *u = v->ctx;
    switch ((int)node->kind) {
        /* A binding enters scope after its initializer. */
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *d = (Iron_ValDecl *)node;
            if (!d->binding_count) arrput(u->locals, d->name);
            for (int i = 0; i < d->binding_count; i++) arrput(u->locals, d->binding_names[i]);
            break;
        }
        case IRON_NODE_VAR_DECL: arrput(u->locals, ((Iron_VarDecl *)node)->name); break;
        case IRON_NODE_PARAM: arrput(u->locals, ((Iron_Param *)node)->name); break;
        case IRON_NODE_BLOCK:
        case IRON_NODE_MATCH_CASE:
        case IRON_NODE_LAMBDA: {
            ptrdiff_t mark = arrpop(u->scopes);
            if (u->locals) arrsetlen(u->locals, mark);
            break;
        }
        default: break;
    }
}

static void stub_scan_global_uses(Iron_Node *node) {
    if (!g_stub_uses) return;
    StubUses uses = {0};
    Iron_Visitor visitor = { &uses, stub_use_visit, stub_use_leave };
    iron_ast_walk(node, &visitor);
    arrfree(uses.scopes);
    arrfree(uses.locals);
}

static bool stub_word_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool stub_word_char(char c) {
    return stub_word_start(c) || (c >= '0' && c <= '9');
}

/* Take the private declarations named in `text`, Iron source the stub
 * prints. */
static void stub_private_scan(StubPrivates *ps, const char *text, size_t len) {
    if ((ps->count == 0 && g_stub_method_count == 0) || len == 0) return;
    char *src = (char *)malloc(len + 1);
    memcpy(src, text, len);
    src[len] = '\0';
    Iron_Arena arena = iron_arena_create(4096);
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(src, "stub", &arena, &diags);
    Iron_Token *toks = iron_lex_all(&lexer);
    for (ptrdiff_t i = 0; toks && i < arrlen(toks); i++) {
        const Iron_Token *t = &toks[i];
        if (!t->value) continue;
        if (t->kind == IRON_TOK_IDENTIFIER) {
            stub_private_take(ps, t->value, strlen(t->value), false);
        } else if (t->kind == IRON_TOK_STRING || t->kind == IRON_TOK_INTERP_STRING ||
                   /* `//iron:changes` names the types of the places a
                    * function changes: a consumer resolves them (#1635). */
                   ((t->comment & IRON_COMMENT_DIRECTIVE) &&
                    (strncmp(t->value, "iron:changes ", 13) == 0 ||
                     strncmp(t->value, "iron:clashes ", 13) == 0))) {
            size_t n = t->value_len ? t->value_len : strlen(t->value);
            /* `//iron:clashes` names types in braces, and functions it
             * gives to another as `fn(NAME)`; what else it has are words
             * of its own, locals and globals (#1770). */
            bool clashes = t->kind != IRON_TOK_STRING && t->kind != IRON_TOK_INTERP_STRING &&
                           strncmp(t->value, "iron:clashes ", 13) == 0;
            int braces = 0;
            for (size_t k = 0; k < n;) {
                if (t->value[k] == '{') braces++;
                else if (t->value[k] == '}') braces--;
                if (!stub_word_start(t->value[k]) || (k > 0 && stub_word_char(t->value[k - 1])) ||
                    (clashes && braces <= 0 &&
                     !(k > 3 && strncmp(t->value + k - 3, "fn(", 3) == 0 &&
                       !stub_word_char(t->value[k - 4])))) {
                    k++;
                    continue;
                }
                size_t e = k;
                while (e < n && stub_word_char(t->value[e])) e++;
                stub_private_take(ps, t->value + k, e - k, false);
                k = e;
            }
        }
    }
    arrfree(toks);
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(src);
}

/* The whole content of `f`, written so far, as a malloc'd string. */
static char *stub_read_back(FILE *f, size_t *len) {
    *len = 0;
    if (fflush(f) != 0 || ferror(f)) return NULL;
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) return NULL;
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) return NULL;
    size_t got = fread(buf, 1, (size_t)n, f);
    if (got != (size_t)n) { free(buf); return NULL; }
    buf[got] = '\0';
    *len = got;
    return buf;
}

/* A generic object is printed with the source of its methods. One that only
 * the late lines name is there for its fields. */
static bool stub_late_fields(const StubPrivate *p) {
    const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)p->decl;
    return p->late && p->rank == 2 && od->generic_param_count > 0 && od->implements_count == 0;
}

static void stub_emit_private(FILE *out, StubPrivate *p, Iron_Program *prog) {
    switch (p->rank) {
        case 0: stub_emit_enum(out, (Iron_EnumDecl *)p->decl); break;
        case 1: stub_emit_interface(out, (Iron_InterfaceDecl *)p->decl); break;
        case 2: stub_emit_object_as(out, (Iron_ObjectDecl *)p->decl, prog, stub_late_fields(p)); break;
        case 4: {
            bool is_pub = p->decl->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)p->decl)->is_pub
                                                              : ((Iron_ValDecl *)p->decl)->is_pub;
            StubGlobal g = { p->decl, p->name, p->index, !is_pub };
            stub_emit_global(out, &g);
            break;
        }
        default: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)p->decl;
            if (fd->is_extern) {
                stub_emit_extern(out, fd);
            } else if (fd->generic_param_count) {
                stub_emit_borrow(out, "", p->decl);
                stub_scan_global_uses(p->decl);
                iron_print_ast_to_file(p->decl, NULL, out);
                fputs("\n\n", out);
            } else {
                stub_emit_func(out, fd);
            }
            break;
        }
    }
}

int iron_print_pub_stubs(Iron_Program *prog, FILE *out,
                         const char *pkg_name, const char *pkg_version) {
    return iron_print_pub_stubs_borrow(prog, out, pkg_name, pkg_version, NULL);
}

/* The package the stub being written is of (for the borrow hints). */
static const char *g_stub_package;
/* The private types that only its late lines name (stb_ds, borrowed). */
static _Thread_local const char **g_stub_late;

static int stub_print(Iron_Program *prog, FILE *out, const char ***globals);
static void stub_write_late(FILE *out, const char *text, size_t len);

static int stub_write(Iron_Program *prog, FILE *out, const char *pkg_name,
                      const char *pkg_version, const Iron_StubBorrow *borrow,
                      const char ***globals) {
    /* The first line is unchanged, so a reader that knows nothing of the
     * borrow hints still accepts the file; they are comments to it. */
    fprintf(out, "-- iron-stub: auto-generated from src/lib.iron of %s v%s. Do not edit.\n",
            pkg_name ? pkg_name : "?", pkg_version ? pkg_version : "?");
    if (borrow) fprintf(out, "-- iron-stub-borrow: %d\n", borrow->version);
    fprintf(out, "\n");
    g_stub_borrow = borrow;
    g_stub_package = pkg_name;
    /* Analysis and lowering need the imported stubs. The output stub
     * describes this archive only. Filter both lists before collecting
     * public declarations, their private dependencies and methods, so
     * naming a type from another stub cannot pull it back in (#3074). */
    Iron_Program own = { .kind = IRON_NODE_PROGRAM };
    for (int i = 0; prog && i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (d && !iron_origin_is_library_stub(d->span.filename)) arrput(own.decls, d);
    }
    for (int i = 0; prog && i < prog->generic_template_count; i++) {
        Iron_Node *d = prog->generic_templates[i];
        if (d && !iron_origin_is_library_stub(d->span.filename)) arrput(own.generic_templates, d);
    }
    own.decl_count = (int)arrlen(own.decls);
    own.generic_template_count = (int)arrlen(own.generic_templates);
    int emitted = stub_print(&own, out, globals);
    arrfree(own.generic_templates);
    arrfree(own.decls);
    g_stub_borrow = NULL;
    g_stub_package = NULL;
    /* The initialization of the library, which a program that uses the
     * stub runs before its own (hir/stdlib_origin.h). */
    char word[256];
    iron_origin_package_word(pkg_name, word, sizeof(word));
    if (prog->initializer_caps_known) {
        char list[96];
        fprintf(out, "//iron:caps %s\n", iron_caps_text(prog->initializer_caps, list, sizeof(list)));
    }
    fprintf(out, "func %s%s() {\n}\n\n", IRON_STUB_LIBRARY_INIT, word);
    if (borrow && borrow->finish) {
        /* What it declares may name a type under the stub's own name for it. */
        FILE *tmp = arrlen(g_stub_late) ? tmpfile() : NULL;
        size_t len = 0;
        borrow->finish(borrow->ctx, tmp ? tmp : out, pkg_name);
        char *text = tmp ? stub_read_back(tmp, &len) : NULL;
        if (tmp) fclose(tmp);
        g_stub_package = pkg_name;
        if (text) stub_write_late(out, text, len);
        free(text);
        g_stub_package = NULL;
    }
    arrfree(g_stub_late);
    g_stub_late = NULL;
    return emitted;
}

int iron_print_pub_stubs_borrow(Iron_Program *prog, FILE *out,
                                const char *pkg_name, const char *pkg_version,
                                const Iron_StubBorrow *borrow) {
    return stub_write(prog, out, pkg_name, pkg_version, borrow, NULL);
}

bool iron_prepare_library_stub(Iron_Program *prog, Iron_Arena *arena, Iron_LibraryStub *stub,
                               const char *package, const char *version, const Iron_StubBorrow *borrow) {
    FILE *tmp = tmpfile();
    if (!tmp) return false;
    stub->public_count = stub_write(prog, tmp, package, version, borrow, &stub->private_globals);
    char *text = stub_read_back(tmp, &stub->len);
    fclose(tmp);
    if (!text) {
        arrfree(stub->private_globals);
        return false;
    }
    stub->text = iron_arena_strdup(arena, text, stub->len);
    free(text);
    if (!stub->text) iron_oom_abort("printer.c:iron_prepare_library_stub");
    return true;
}

static int stub_print_public(Iron_Program *prog, FILE *out);

/* Whether the stub declares an interface named `name`: a public one, or a
 * private one already taken. */
static bool stub_declares_interface(StubPrivates *ps, Iron_Program *prog, const char *name) {
    for (int k = 0; k < prog->decl_count; k++) {
        Iron_Node *d = prog->decls[k];
        if (d && d->kind == IRON_NODE_INTERFACE_DECL && ((Iron_InterfaceDecl *)d)->is_pub &&
            strcmp(((Iron_InterfaceDecl *)d)->name, name) == 0)
            return true;
    }
    for (size_t i = 0; i < ps->count; i++)
        if (ps->items[i].rank == 1 && ps->items[i].taken && strcmp(ps->items[i].name, name) == 0)
            return true;
    return false;
}

/* Take the private objects that implement an interface the stub declares
 * (#1684). A value of the interface is a tag and a union over all of its
 * implementors, and a list of them has an array per implementor: a
 * consumer that did not know a private implementor would number the tags
 * and lay out both differently from the library. */
static void stub_private_take_implementors(StubPrivates *ps, Iron_Program *prog) {
    for (size_t i = 0; i < ps->count; i++) {
        StubPrivate *p = &ps->items[i];
        if (p->rank != 2 || p->taken) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)p->decl;
        for (int j = 0; j < od->implements_count; j++) {
            if (!od->implements_names[j] ||
                !stub_declares_interface(ps, prog, od->implements_names[j]))
                continue;
            stub_private_take(ps, p->name, strlen(p->name), false);
            break;
        }
    }
}

/* The object named `name` that is not a patch, or NULL. */
static Iron_ObjectDecl *stub_object_named(Iron_Program *prog, const char *name) {
    for (int k = 0; k < prog->decl_count + prog->generic_template_count; k++) {
        Iron_Node *d = k < prog->decl_count ? prog->decls[k] : prog->generic_templates[k - prog->decl_count];
        if (d && d->kind == IRON_NODE_OBJECT_DECL && !((Iron_ObjectDecl *)d)->is_patch &&
            ((Iron_ObjectDecl *)d)->name && strcmp(((Iron_ObjectDecl *)d)->name, name) == 0)
            return (Iron_ObjectDecl *)d;
    }
    return NULL;
}

/* The private methods a generic body could call: those of the objects that
 * are not generic (a generic object is printed with all of its methods).
 * A template may call a private member supplied by a patch too. */
static void stub_methods_collect(Iron_Program *prog) {
    size_t cap = 0;
    for (int k = 0; k < prog->decl_count + prog->generic_template_count; k++) {
        Iron_Node *d = k < prog->decl_count ? prog->decls[k] : prog->generic_templates[k - prog->decl_count];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (md->is_pub || md->is_init || md->is_drop || md->is_copy || md->is_array_extension ||
            md->is_synth_accessor || !md->method_name || !md->type_name)
            continue;
        Iron_ObjectDecl *od = stub_object_named(prog, md->type_name);
        if (!od || od->generic_param_count || iron_stdlib_origin_is_stub_file(od->span.filename)) continue;
        if (g_stub_method_count == cap) {
            cap = cap ? cap * 2 : 8;
            g_stub_methods = (StubMethod *)realloc(g_stub_methods, cap * sizeof(*g_stub_methods));
        }
        g_stub_methods[g_stub_method_count++] = (StubMethod){ .md = md };
    }
    if (g_stub_method_count > 1)
        qsort(g_stub_methods, g_stub_method_count, sizeof(*g_stub_methods), stub_cmp_private_method);
}

/* What a private method taken just now names, when the stub declares its
 * object: that object was printed without it. (An object taken later is
 * printed with it.) */
static bool stub_private_scan_method(StubPrivates *ps, Iron_Program *prog, Iron_MethodDecl *md) {
    Iron_ObjectDecl *od = stub_object_named(prog, md->type_name);
    if (!od) return true;
    if (!od->is_pub) {
        bool declared = false;
        for (size_t i = 0; i < ps->count && !declared; i++)
            declared = ps->items[i].decl == (Iron_Node *)od && ps->items[i].taken;
        if (!declared) return true;
    }
    FILE *one = tmpfile();
    if (!one) return false;
    stub_emit_object_method(one, od, md);
    size_t len = 0;
    char *text = stub_read_back(one, &len);
    fclose(one);
    if (!text) return false;
    stub_private_scan(ps, text, len);
    free(text);
    return true;
}

/* Take what the taken declarations name, until nothing is new. False when
 * there is no scratch file to print one to. */
static bool stub_private_close(StubPrivates *ps, Iron_Program *prog) {
    for (;;) {
        if (ps->mqlen > 0) {
            if (!stub_private_scan_method(ps, prog, g_stub_methods[ps->mqueue[--ps->mqlen]].md)) return false;
            continue;
        }
        if (ps->qlen == 0) {
            /* Everything taken is scanned: the interfaces declared so far
             * have implementors too, which may name more. */
            stub_private_take_implementors(ps, prog);
            if (ps->qlen == 0 && ps->mqlen == 0) return true;
            continue;
        }
        StubPrivate *p = &ps->items[ps->queue[--ps->qlen]];
        FILE *one = tmpfile();
        if (one) {
            stub_emit_private(one, p, prog);
            p->text = stub_read_back(one, &p->len);
            fclose(one);
        }
        if (!p->text) return false;
        /* (The methods of a generic object are printed with their bodies.) */
        ps->types_only = p->late && !(p->rank == 2 && ((Iron_ObjectDecl *)p->decl)->generic_param_count > 0 &&
                                      !stub_late_fields(p));
        stub_private_scan(ps, p->text, p->len);
        ps->types_only = ps->late;
    }
}

/* The late lines of the borrow hints, as a malloc'd string, or NULL. */
static char *stub_late_text(size_t *len) {
    *len = 0;
    if (!g_stub_borrow || !g_stub_borrow->late) return NULL;
    FILE *tmp = tmpfile();
    if (!tmp) return NULL;
    g_stub_borrow->late(g_stub_borrow->ctx, tmp, g_stub_package);
    char *text = stub_read_back(tmp, len);
    fclose(tmp);
    return text;
}

/* Note the names of the types that only the late lines name. */
static void stub_late_names(const StubPrivates *ps) {
    /* A type of a library below has its name of the stub's own already. */
    static const size_t own = sizeof(IRON_STUB_OWN) - 1;
    for (size_t i = 0; i < ps->count; i++)
        if (ps->items[i].late && strncmp(ps->items[i].name, IRON_STUB_OWN, own) != 0)
            arrput(g_stub_late, ps->items[i].name);
}

static bool stub_late_type(const char *name, size_t len) {
    ptrdiff_t lo = 0, hi = arrlen(g_stub_late); /* sorted, as the declarations are */
    while (lo < hi) {
        ptrdiff_t mid = lo + (hi - lo) / 2;
        int c = strncmp(g_stub_late[mid], name, len);
        if (c == 0 && g_stub_late[mid][len] != '\0') c = 1;
        if (c == 0) return true;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return false;
}

/* `text` with each type that only the late lines name under the stub's own
 * name for it. Nothing else of the stub names one: what does is late too. */
static void stub_write_late(FILE *out, const char *text, size_t len) {
    char word[256];
    iron_origin_package_word(g_stub_package, word, sizeof(word));
    for (size_t k = 0; k < len;) {
        size_t e = k;
        if (stub_word_start(text[k]))
            while (e < len && stub_word_char(text[e])) e++;
        else e++;
        if (stub_word_start(text[k]) && stub_late_type(text + k, e - k)) fprintf(out, "%s%zu_%s_", IRON_STUB_OWN, strlen(word), word);
        fwrite(text + k, 1, e - k, out);
        k = e;
    }
}

/* The public declarations, then the private types and functions they name
 * (see StubPrivate) and the private implementors of the interfaces
 * declared. */
static int stub_print(Iron_Program *prog, FILE *out, const char ***globals) {
    if (!prog) return 0;
    StubPrivates ps = {0};
    size_t cap = 0;
    for (int k = 0; k < prog->decl_count + prog->generic_template_count; k++) {
        Iron_Node *d = k < prog->decl_count ? prog->decls[k] : prog->generic_templates[k - prog->decl_count];
        if (d) stub_private_add(&ps, &cap, d);
    }
    stub_methods_collect(prog);
    if (ps.count == 0 && g_stub_method_count == 0) {
        int count = stub_print_public(prog, out);
        if (g_stub_borrow && g_stub_borrow->late) g_stub_borrow->late(g_stub_borrow->ctx, out, g_stub_package);
        return count;
    }
    if (ps.count > 1) qsort(ps.items, ps.count, sizeof(*ps.items), stub_cmp_private);

    for (size_t i = 0; i < ps.count; i++)
        if (ps.items[i].rank == 4) { g_stub_uses = &ps; break; }

    /* Without a scratch file to read the printed text back from, every
     * private type, function, method and global is declared: more than needed,
     * never less. */
    bool all = false;
    int emitted = 0;
    FILE *tmp = tmpfile();
    char *text = NULL;
    size_t len = 0;
    if (tmp) {
        emitted = stub_print_public(prog, tmp);
        text = stub_read_back(tmp, &len);
        fclose(tmp);
    }
    if (text) stub_private_scan(&ps, text, len);
    else all = true;
    if (!all) all = !stub_private_close(&ps, prog);
    size_t late_len = 0;
    char *late = stub_late_text(&late_len);
    if (late && !all) {
        ps.late = ps.types_only = true;
        stub_private_scan(&ps, late, late_len);
        all = !stub_private_close(&ps, prog);
    }
    if (!all) stub_late_names(&ps);
    g_stub_uses = NULL;
    for (size_t i = 0; all && i < g_stub_method_count; i++) g_stub_methods[i].taken = true;
    /* The text read back stands, unless a method was taken after its
     * object was printed: then everything is printed again. */
    bool again = all || ps.methods_taken;
    if (again) emitted = stub_print_public(prog, out);
    else fwrite(text, 1, len, out);
    free(text);
    for (int rank = 0; rank <= 4; rank++) {
        for (size_t i = 0; i < ps.count; i++) {
            StubPrivate *p = &ps.items[i];
            if (p->rank != rank || !(p->taken || all)) continue;
            if (rank == 4 && globals && (!p->late || all)) arrput(*globals, p->name);
            if (p->text && p->late && !all) stub_write_late(out, p->text, p->len);
            else if (p->text && !again) fwrite(p->text, 1, p->len, out);
            else stub_emit_private(out, p, prog);
        }
    }
    if (late && !all) stub_write_late(out, late, late_len);
    else if (late) fwrite(late, 1, late_len, out);
    free(late);
    for (size_t i = 0; i < ps.count; i++) free(ps.items[i].text);
    free(ps.items);
    free(ps.queue);
    free(ps.mqueue);
    free(g_stub_methods);
    g_stub_methods = NULL;
    g_stub_method_count = 0;
    return emitted;
}

static int stub_print_public(Iron_Program *prog, FILE *out) {
    if (g_stub_borrow && g_stub_borrow->begin)
        g_stub_borrow->begin(g_stub_borrow->ctx, out, g_stub_package);
    /* 1. Bucket public declarations by kind. Collect the object itself
     * once, never a separate declaration for a patch. */
    Iron_Node **pub_funcs   = NULL; size_t fc = 0, fcap = 0;
    Iron_Node **pub_objects = NULL; size_t oc = 0, ocap = 0;
    Iron_Node **pub_enums   = NULL; size_t ec = 0, ecap = 0;
    StubGlobal *pub_globals = NULL; /* stb_ds array */

    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d) continue;
        /* Cast to int so -Werror=switch-enum accepts the default arm. */
        switch ((int)d->kind) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
                if (fd->is_generic_instance) break;
                if (fd->is_pub) {
                    if (fc == fcap) {
                        fcap = fcap ? fcap * 2 : 8;
                        pub_funcs = (Iron_Node **)realloc(pub_funcs, fcap * sizeof(*pub_funcs));
                    }
                    pub_funcs[fc++] = d;
                }
                break;
            }
            case IRON_NODE_OBJECT_DECL: {
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
                if (od->is_pub && !od->is_patch) {
                    if (od->is_generic_instance) break;
                    if (oc == ocap) {
                        ocap = ocap ? ocap * 2 : 8;
                        pub_objects = (Iron_Node **)realloc(pub_objects, ocap * sizeof(*pub_objects));
                    }
                    pub_objects[oc++] = d;
                }
                break;
            }
            case IRON_NODE_ENUM_DECL: {
                Iron_EnumDecl *ed = (Iron_EnumDecl *)d;
                if (ed->is_pub) {
                    if (ec == ecap) {
                        ecap = ecap ? ecap * 2 : 8;
                        pub_enums = (Iron_Node **)realloc(pub_enums, ecap * sizeof(*pub_enums));
                    }
                    pub_enums[ec++] = d;
                }
                break;
            }
            case IRON_NODE_VAL_DECL: {
                Iron_ValDecl *vd = (Iron_ValDecl *)d;
                if (!vd->is_pub) break;
                /* Each name of a destructuring `pub val (a, b) = e` is a
                 * global of its own, declared by itself. */
                for (int b = 0; b < vd->binding_count; b++) {
                    if (!vd->binding_names[b]) continue;
                    StubGlobal g = { d, vd->binding_names[b], b, false };
                    arrput(pub_globals, g);
                }
                if (vd->binding_count == 0 && vd->name) {
                    StubGlobal g = { d, vd->name, -1, false };
                    arrput(pub_globals, g);
                }
                break;
            }
            case IRON_NODE_VAR_DECL: {
                Iron_VarDecl *vd = (Iron_VarDecl *)d;
                if (vd->is_pub && vd->name) {
                    StubGlobal g = { d, vd->name, -1, false };
                    arrput(pub_globals, g);
                }
                break;
            }
            default: break;
        }
    }

    /* 2. Sort each bucket alphabetically by name (case-sensitive strcmp / C locale). */
    if (fc > 1) qsort(pub_funcs,   fc, sizeof(*pub_funcs),   stub_cmp_decl_name);
    if (oc > 1) qsort(pub_objects, oc, sizeof(*pub_objects), stub_cmp_decl_name);
    if (ec > 1) qsort(pub_enums,   ec, sizeof(*pub_enums),   stub_cmp_decl_name);

    int emitted = 0;

    /* 3. Emit enums first (pure type defs, no body to strip). */
    for (size_t i = 0; i < ec; i++) {
        stub_emit_enum(out, (Iron_EnumDecl *)pub_enums[i]);
        emitted++;
    }

    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *decl = prog->decls[i];
        if (decl && decl->kind == IRON_NODE_INTERFACE_DECL && ((Iron_InterfaceDecl *)decl)->is_pub) {
            stub_emit_interface(out, (Iron_InterfaceDecl *)decl);
            emitted++;
        }
    }

    /* 4. Emit objects with regrouped methods inside braces. */
    for (size_t i = 0; i < oc; i++) {
        stub_emit_object(out, (Iron_ObjectDecl *)pub_objects[i], prog);
        emitted++;
    }

    /* Generic entry points are materialized by their callers. Preserve their
     * source and the inferred task contract even when the library itself
     * never requested an instance. */
    for (int i = 0; i < prog->generic_template_count; i++) {
        Iron_Node *d = prog->generic_templates[i];
        if (d->kind == IRON_NODE_OBJECT_DECL && ((Iron_ObjectDecl *)d)->is_pub &&
            !((Iron_ObjectDecl *)d)->is_patch) {
            stub_emit_object(out, (Iron_ObjectDecl *)d, prog);
            emitted++;
            continue;
        }
        if (d->kind != IRON_NODE_FUNC_DECL || !((Iron_FuncDecl *)d)->is_pub) continue;
        stub_emit_borrow(out, "", d);
        stub_scan_global_uses(d);
        iron_print_ast_to_file(d, NULL, out);
        fputs("\n\n", out);
        emitted++;
    }
    /* The globals, after the types theirs may name. */
    if (arrlen(pub_globals) > 1)
        qsort(pub_globals, (size_t)arrlen(pub_globals), sizeof(*pub_globals), stub_cmp_global);
    for (ptrdiff_t i = 0; i < arrlen(pub_globals); i++)
        if (stub_emit_global(out, &pub_globals[i])) emitted++;
    arrfree(pub_globals);

    /* 5. Emit free funcs (no enclosing object). */
    for (size_t i = 0; i < fc; i++) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)pub_funcs[i];
        if (fd->is_extern) stub_emit_extern(out, fd);
        else stub_emit_func(out, fd);
        emitted++;
    }

    free(pub_funcs);
    free(pub_objects);
    free(pub_enums);
    return emitted;
}
