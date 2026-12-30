/* Phase 3 Plan 04 Task 02 (NAV-09, D-04) -- textDocument/hover facade.
 *
 * Initial stub (Task 01 build gate). Full implementation lands in
 * Task 02 and covers:
 *   - Signature derivation for every decl kind per D-04 mapping
 *   - Doc-comment concatenation (NAV-14 plumbing from Plan 01)
 *   - Active-diagnostic italic footer
 *   - 200-line / 8 KB markdown cap
 *   - Primitive-type name-only short-circuit
 */

#include "analyzer/borrow.h"
#include "analyzer/borrow_why.h"
#include "lsp/facade/nav/nav_core.h"
#include "lsp/facade/nav/node_at.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/facade/nav/visibility.h"
#include "lsp/facade/nav/patch_lookup.h"
#include "lsp/facade/builtin_members.h"
#include "lsp/facade/compile.h"
#include "lsp/facade/span.h"
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"
#include "lsp/store/utf.h"
#include "lsp/server/server.h"
#include "analyzer/analyzer.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "parser/ast.h"
#include "parser/printer.h"
#include "lexer/lexer.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Cap constants (D-04) ────────────────────────────────────────── */

#define HOVER_MAX_LINES  200
#define HOVER_MAX_BYTES  8192

/* ── Small string-builder backed by an arena ─────────────────────── */

typedef struct {
    char        *buf;
    size_t       len;
    size_t       cap;
    Iron_Arena  *arena;
    bool         truncated;
} SB;

static void sb_init(SB *sb, Iron_Arena *arena) {
    sb->arena = arena;
    sb->cap   = 256;
    sb->len   = 0;
    sb->truncated = false;
    sb->buf = (char *)iron_arena_alloc(arena, sb->cap, 1);
    if (sb->buf) sb->buf[0] = '\0';
}

static void sb_reserve(SB *sb, size_t need) {
    if (!sb->buf) return;
    if (sb->len + need + 1 <= sb->cap) return;
    size_t ncap = sb->cap;
    while (ncap < sb->len + need + 1) ncap *= 2;
    char *nb = (char *)iron_arena_alloc(sb->arena, ncap, 1);
    if (!nb) return;
    memcpy(nb, sb->buf, sb->len + 1);
    sb->buf = nb;
    sb->cap = ncap;
}

static void sb_append(SB *sb, const char *s) {
    if (!sb->buf || !s) return;
    size_t slen = strlen(s);
    if (sb->len + slen > HOVER_MAX_BYTES) {
        sb->truncated = true;
        size_t room = (sb->len < HOVER_MAX_BYTES) ? HOVER_MAX_BYTES - sb->len : 0;
        if (room == 0) return;
        slen = (slen < room) ? slen : room;
    }
    sb_reserve(sb, slen);
    if (!sb->buf) return;
    memcpy(sb->buf + sb->len, s, slen);
    sb->len += slen;
    sb->buf[sb->len] = '\0';
}

static bool hover_reflection_loop_contains(const char *text, size_t len,
                                           size_t cursor,
                                           const char *receiver,
                                           size_t receiver_len) {
    if (!text || !receiver || receiver_len == 0 || cursor > len) return false;
    size_t best_open = len;
    for (size_t at = 0; at + 8 <= cursor; at++) {
        if (memcmp(text + at, "comptime", 8) != 0) continue;
        size_t p = at + 8;
#define SKIP_REFLECT_SPACE() while (p < cursor && isspace((unsigned char)text[p])) p++
        SKIP_REFLECT_SPACE();
        if (p + 3 > cursor || memcmp(text + p, "for", 3) != 0) continue;
        p += 3; SKIP_REFLECT_SPACE();
        if (p + receiver_len > cursor ||
            memcmp(text + p, receiver, receiver_len) != 0) continue;
        p += receiver_len; SKIP_REFLECT_SPACE();
        if (p + 2 > cursor || memcmp(text + p, "in", 2) != 0) continue;
        p += 2; SKIP_REFLECT_SPACE();
        if (p + 6 > cursor || memcmp(text + p, "fields", 6) != 0) continue;
        p += 6; SKIP_REFLECT_SPACE();
        if (p >= cursor || text[p] != '(') continue;
        while (p < cursor && text[p] != '{') p++;
        if (p < cursor) best_open = p;
#undef SKIP_REFLECT_SPACE
    }
    if (best_open == len) return false;
    int depth = 0;
    for (size_t p = best_open; p < cursor; p++) {
        if (text[p] == '{') depth++;
        else if (text[p] == '}') depth--;
    }
    return depth > 0;
}

static bool reflection_hover(const IronLsp_Document *doc,
                             IronLsp_Position pos,
                             IronLsp_PositionEncoding enc,
                             Iron_Arena *arena,
                             IronLsp_HoverResult *out) {
    if (!doc || !doc->text || !arena || !out) return false;
    size_t cursor = ilsp_document_position_to_byte(
        doc, pos.line, pos.character, enc);
    if (cursor >= doc->text_len ||
        !(isalnum((unsigned char)doc->text[cursor]) ||
          doc->text[cursor] == '_')) {
        if (cursor == 0 ||
            !(isalnum((unsigned char)doc->text[cursor - 1]) ||
              doc->text[cursor - 1] == '_')) return false;
        cursor--;
    }
    size_t start = cursor;
    size_t end = cursor + 1;
    while (start > 0 &&
           (isalnum((unsigned char)doc->text[start - 1]) ||
            doc->text[start - 1] == '_')) start--;
    while (end < doc->text_len &&
           (isalnum((unsigned char)doc->text[end]) ||
            doc->text[end] == '_')) end++;
    if (start == 0 || doc->text[start - 1] != '.') return false;
    size_t receiver_end = start - 1;
    size_t receiver_start = receiver_end;
    while (receiver_start > 0 &&
           (isalnum((unsigned char)doc->text[receiver_start - 1]) ||
            doc->text[receiver_start - 1] == '_')) receiver_start--;
    if (!hover_reflection_loop_contains(doc->text, doc->text_len, end,
                                        doc->text + receiver_start,
                                        receiver_end - receiver_start))
        return false;

    struct ReflectionHoverInfo {
        const char *name;
        const char *signature;
        const char *description;
    };
    static const struct ReflectionHoverInfo infos[] = {
        { "name", "field.name: String", "The declared field name as a compile-time string constant." },
        { "index", "field.index: Int", "The zero-based declaration index as a compile-time integer." },
        { "type", "field.type", "The declared field type, usable in type positions and comptime match." },
        { "is_var", "field.is_var: Bool", "Whether the field was declared var." },
        { "is_nullable", "field.is_nullable: Bool", "Whether the declared field type is nullable." },
        { "is_pub", "field.is_pub: Bool", "Whether the field is public." },
        { "visibility", "field.visibility: String", "The compile-time string public or private." },
        { "doc", "field.doc: String?", "The field's // documentation comment as a compile-time string, or null." },
        { "tag", "field.tag(name: String) -> String?", "The value of the field's //name:value directive as a compile-time string, or null." },
    };
    const struct ReflectionHoverInfo *info = NULL;
    for (size_t i = 0; i < sizeof(infos) / sizeof(infos[0]); i++) {
        size_t n = strlen(infos[i].name);
        if (n == end - start && memcmp(doc->text + start, infos[i].name, n) == 0) {
            info = &infos[i];
            break;
        }
    }
    if (!info) return false;

    SB md; sb_init(&md, arena);
    sb_append(&md, "```iron\n");
    sb_append(&md, info->signature);
    sb_append(&md, "\n```\n\n");
    sb_append(&md, info->description);
    out->markdown = md.buf;

    size_t line_start = ilsp_byte_of_line(&doc->line_idx, pos.line);
    size_t line_end = line_start;
    while (line_end < doc->text_len && doc->text[line_end] != '\n') line_end++;
    const char *line = doc->text + line_start;
    size_t line_len = line_end - line_start;
    size_t start_in_line = start >= line_start ? start - line_start : 0;
    size_t end_in_line = end >= line_start ? end - line_start : 0;
    out->range.start.line = pos.line;
    out->range.end.line = pos.line;
    if (enc == ILSP_ENC_UTF16) {
        out->range.start.character = ilsp_utf8_byte_to_utf16_column(
            line, line_len, start_in_line);
        out->range.end.character = ilsp_utf8_byte_to_utf16_column(
            line, line_len, end_in_line);
    } else {
        out->range.start.character = ilsp_utf8_byte_to_utf8_column(
            line, line_len, start_in_line);
        out->range.end.character = ilsp_utf8_byte_to_utf8_column(
            line, line_len, end_in_line);
    }
    out->has_range = true;
    return true;
}

/* ── Param rendering ──────────────────────────────────────────────── */

/* Map an Iron_TypeAnnotation AST node to a string. Favours
 * iron_type_to_string when a resolved type is present; otherwise
 * prints the annotation's own name/shape. */
static const char *render_type_ann(Iron_Node *n, Iron_Arena *arena) {
    if (!n) return "Void";
    return n->kind == IRON_NODE_TYPE_ANNOTATION ? iron_print_ast(n, NULL, arena) : "Unknown";
}

/* Render a function's parameter list (between parens, WITHOUT the
 * parens themselves): "a: Int, b: String". */
static void render_params(SB *sb, Iron_Node **params, int count,
                            Iron_Arena *arena) {
    for (int i = 0; i < count; i++) {
        if (i > 0) sb_append(sb, ", ");
        Iron_Node *p = params[i];
        if (!p || p->kind != IRON_NODE_PARAM) {
            sb_append(sb, "_");
            continue;
        }
        Iron_Param *pp = (Iron_Param *)p;
        sb_append(sb, pp->name ? pp->name : "_");
        sb_append(sb, ": ");
        sb_append(sb, render_type_ann(pp->type_ann, arena));
    }
}

/* ── Per-decl signature-line rendering (D-04) ────────────────────── */

static const char *signature_func(Iron_FuncDecl *fd, Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    /* Phase 10 D-11 / VIS-05: emit `pub ` prefix when func is publicly
     * visible. Order: pub -> readonly|pure -> func (Phase 9 D-10 lock).
     * Predicate normalises Iron_FuncDecl.is_private (v2 inverse) into a
     * positive boolean via the LSP-only adapter at visibility.c. */
    if (ilsp_vis_is_public((const Iron_Node *)fd)) sb_append(&sb, "pub ");
    /* Phase 9 AST-06: modifier prefix on hover signature line. Locked
     * order per CONTEXT.md D-10: readonly|pure -> func. Mutual exclusion
     * of readonly + pure is enforced by the parser at
     * src/parser/parser.c:3162-3180; both fields cannot be true at once,
     * so the order between them is academic for emission. */
    if (fd->is_static)   sb_append(&sb, "static ");
    if (fd->is_readonly) sb_append(&sb, "readonly ");
    if (fd->is_pure)     sb_append(&sb, "pure ");
    sb_append(&sb, "func ");
    sb_append(&sb, fd->name ? fd->name : "_");
    sb_append(&sb, "(");
    render_params(&sb, fd->params, fd->param_count, arena);
    sb_append(&sb, ")");
    if (fd->return_type) {
        sb_append(&sb, " -> ");
        sb_append(&sb, render_type_ann(fd->return_type, arena));
    }
    return sb.buf ? sb.buf : "";
}

static const char *signature_method(Iron_MethodDecl *md, Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    /* Phase 9 AST-06: init form precedes any tier modifier per parser
     * rules (src/parser/parser.c:3232-3247). Anonymous init: `init(...)`.
     * Named init: `init <name>(...)`. is_init excludes pub/readonly/pure
     * by parser grammar so the modifier prefix is emitted only on the
     * regular method form. */
    if (md->is_init) {
        sb_append(&sb, "init");
        if (md->init_name) {
            sb_append(&sb, " ");
            sb_append(&sb, md->init_name);
        }
        sb_append(&sb, "(");
        render_params(&sb, md->params, md->param_count, arena);
        sb_append(&sb, ")");
        if (md->return_type) {
            sb_append(&sb, " -> ");
            sb_append(&sb, render_type_ann(md->return_type, arena));
        }
        return sb.buf ? sb.buf : "";
    }
    /* Phase 10 D-11 / VIS-05: emit `pub ` prefix when regular method
     * (NOT init) is publicly visible. Order: pub -> readonly|pure ->
     * func Type.method (Phase 9 D-10 lock). is_init form is short-
     * circuited above per Pitfall 7 -- `pub init` is grammar-rejected
     * by the parser (src/parser/parser.c:3232-3247), so the early-
     * return at the top of signature_method ensures we never emit
     * `pub init`. */
    if (ilsp_vis_is_public((const Iron_Node *)md)) sb_append(&sb, "pub ");
    /* Regular method form: pub -> readonly|pure -> func Type.method. */
    if (md->is_static)   sb_append(&sb, "static ");
    if (md->is_readonly) sb_append(&sb, "readonly ");
    if (md->is_pure)     sb_append(&sb, "pure ");
    sb_append(&sb, "func ");
    sb_append(&sb, md->type_name ? md->type_name : "_");
    sb_append(&sb, ".");
    sb_append(&sb, md->method_name ? md->method_name : "_");
    sb_append(&sb, "(");
    /* The receiver is implicit in Iron source: `s.upper()`, not
     * `upper(self: String)`. */
    Iron_Node **params = md->params;
    int param_count = md->param_count;
    if (param_count > 0 && params[0] && params[0]->kind == IRON_NODE_PARAM &&
        ((Iron_Param *)params[0])->name &&
        strcmp(((Iron_Param *)params[0])->name, "self") == 0) {
        params++;
        param_count--;
    }
    render_params(&sb, params, param_count, arena);
    sb_append(&sb, ")");
    if (md->return_type) {
        sb_append(&sb, " -> ");
        sb_append(&sb, render_type_ann(md->return_type, arena));
    }
    return sb.buf ? sb.buf : "";
}

static const char *signature_object(Iron_ObjectDecl *od, Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    /* Phase 10 D-11 / VIS-05: emit `pub ` prefix when object is publicly
     * visible. Order: pub -> patch -> object (Phase 8 F5 grammar lock).
     * Per RESEARCH Conflict 3, Iron_ObjectDecl has no is_private bit;
     * the predicate defaults-true and all objects render `pub`. This
     * satisfies REQUIREMENTS.md VIS-05 ("Hover displays pub modifier
     * explicitly when present"): every object IS publicly visible (the
     * language cannot represent a private object today, since the
     * parser drops `private` on top-level decls per parser.c:4047). */
    if (ilsp_vis_is_public((const Iron_Node *)od)) sb_append(&sb, "pub ");
    /* Phase 9 AST-06: emit `patch ` prefix for patch decls so hover on
     * `patch object Int { ... }` does not silently render as a regular
     * `object Int` declaration. Phase 11 PATCH-02 will surface the
     * target_type_name relationship as a feature. */
    if (od->is_patch) sb_append(&sb, "patch ");
    if (od->is_threadsafe) sb_append(&sb, "threadsafe ");
    sb_append(&sb, "object ");
    sb_append(&sb, od->name ? od->name : "_");
    if (od->extends_name) {
        sb_append(&sb, " extends ");
        sb_append(&sb, od->extends_name);
    }
    if (od->implements_count > 0) {
        sb_append(&sb, " implements ");
        for (int i = 0; i < od->implements_count; i++) {
            if (i > 0) sb_append(&sb, ", ");
            sb_append(&sb, od->implements_names[i] ? od->implements_names[i] : "_");
        }
    }
    return sb.buf ? sb.buf : "";
}

static const char *signature_interface(Iron_InterfaceDecl *ifd,
                                          Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    if (ifd->is_threadsafe) sb_append(&sb, "threadsafe ");
    sb_append(&sb, "interface ");
    sb_append(&sb, ifd->name ? ifd->name : "_");
    sb_append(&sb, " {\n");
    int cap = 20;
    int shown = ifd->method_count < cap ? ifd->method_count : cap;
    for (int i = 0; i < shown; i++) {
        Iron_Node *m = ifd->method_sigs[i];
        if (!m) continue;
        sb_append(&sb, "  ");
        if (m->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)m;
            sb_append(&sb, md->method_name ? md->method_name : "_");
            sb_append(&sb, "(");
            render_params(&sb, md->params, md->param_count, arena);
            sb_append(&sb, ")");
            if (md->return_type) {
                sb_append(&sb, " -> ");
                sb_append(&sb, render_type_ann(md->return_type, arena));
            }
        } else if (m->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)m;
            sb_append(&sb, fd->name ? fd->name : "_");
            sb_append(&sb, "(");
            render_params(&sb, fd->params, fd->param_count, arena);
            sb_append(&sb, ")");
            if (fd->return_type) {
                sb_append(&sb, " -> ");
                sb_append(&sb, render_type_ann(fd->return_type, arena));
            }
        }
        sb_append(&sb, ";\n");
    }
    if (ifd->method_count > cap) {
        char line[64];
        snprintf(line, sizeof(line), "  … %d more\n", ifd->method_count - cap);
        sb_append(&sb, line);
    }
    sb_append(&sb, "}");
    return sb.buf ? sb.buf : "";
}

static const char *signature_enum(Iron_EnumDecl *ed, Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    sb_append(&sb, "enum ");
    sb_append(&sb, ed->name ? ed->name : "_");
    sb_append(&sb, " {\n");
    int cap = 30;
    int shown = ed->variant_count < cap ? ed->variant_count : cap;
    for (int i = 0; i < shown; i++) {
        Iron_Node *v = ed->variants[i];
        if (!v || v->kind != IRON_NODE_ENUM_VARIANT) continue;
        Iron_EnumVariant *ev = (Iron_EnumVariant *)v;
        sb_append(&sb, "  ");
        sb_append(&sb, ev->name ? ev->name : "_");
        if (ev->payload_count > 0) {
            sb_append(&sb, "(");
            for (int j = 0; j < ev->payload_count; j++) {
                if (j > 0) sb_append(&sb, ", ");
                sb_append(&sb, render_type_ann(ev->payload_type_anns[j], arena));
            }
            sb_append(&sb, ")");
        }
        sb_append(&sb, ",\n");
    }
    if (ed->variant_count > cap) {
        char line[64];
        snprintf(line, sizeof(line), "  … %d more\n", ed->variant_count - cap);
        sb_append(&sb, line);
    }
    sb_append(&sb, "}");
    return sb.buf ? sb.buf : "";
}

/* Phase 34 LSP-01 (Plan 34-02): render the binding's effective type.
 *
 * Read priority is `declared_type` first, then `sym->type`, then the
 * source-level type_ann as last resort. The flip-from-source-first is
 * deliberate: render_type_ann only knows the AST shapes ("Path style":
 * name + ? + array brackets) per its inline doc, which means it
 * silently truncates `*unchecked Int` to `*` and `shared Point` to `Point`.
 * iron_type_to_string in analyzer/types.c handles every Iron_TypeKind
 * including pointers, shared, weak, arrays, tuples, generic enum
 * mangling, and is what `ironc` already uses for diagnostic
 * formatting -- so HARD-24 parity intent is preserved.
 *
 * Falls back to render_type_ann only when the analyzer never populated
 * a resolved type (e.g. on a fixture that parses cleanly but fails type
 * checking before reaching the binding); final fallback is "Void". */
static const char *render_decl_type(Iron_Node *type_ann,
                                       struct Iron_Type *declared_type,
                                       const Iron_Symbol *sym,
                                       Iron_Arena *arena) {
    if (declared_type) return iron_type_to_string(declared_type, arena);
    if (sym && sym->type) return iron_type_to_string(sym->type, arena);
    if (type_ann) return render_type_ann(type_ann, arena);
    return "Void";
}

static const char *signature_val(Iron_ValDecl *vd,
                                    const Iron_Symbol *sym,
                                    Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    sb_append(&sb, "val ");
    sb_append(&sb, vd->name ? vd->name : "_");
    sb_append(&sb, ": ");
    sb_append(&sb, render_decl_type(vd->type_ann, vd->declared_type, sym, arena));
    return sb.buf ? sb.buf : "";
}

static const char *signature_var(Iron_VarDecl *vd,
                                    const Iron_Symbol *sym,
                                    Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    /* `val n = match ...` is lowered to a var the match's arms set
     * (match_value.c): it is the val that was written. */
    sb_append(&sb, vd->match_result && vd->match_val ? "val " : "var ");
    sb_append(&sb, vd->name ? vd->name : "_");
    sb_append(&sb, ": ");
    sb_append(&sb, render_decl_type(vd->type_ann, vd->declared_type, sym, arena));
    return sb.buf ? sb.buf : "";
}

/* ── Phase 34 LSP-01/LSP-02 (Plan 34-02): memory-model annotation block ──
 *
 * Each derive_* helper inspects the already-resolved Iron_Symbol/Iron_Type
 * on the AST and returns either a const char* (NULL = field is at its
 * default, omit from output) or a bool (false = default, omit). The
 * derivations NEVER call iron_analyze_buffer -- CORE-22 invariant. They
 * read fields populated by the single per-document compile pass.
 *
 * Field default convention (per 34-CONTEXT.md "Hover content"):
 *   policy   default = stack    (omit when NULL)
 *   regime   default = checked  (omit when NULL)
 *   readonly default = no       (omit when false)
 *   nocopy   default = no       (omit when false)
 *
 * Rendering a hover with no non-default fields produces NO annotation
 * block at all (verified by hover_policy_stack fixture). */

/* Resolve the effective Iron_Type for a binding/decl. Reads in priority
 * order: resolved Iron_Symbol, val/var declared_type cache (set by the
 * type checker on every binding regardless of source annotation),
 * NULL. Used by all four derive_* helpers so they work whether the
 * cursor landed on an IDENT (sym non-NULL) or directly on a VAL_DECL /
 * VAR_DECL (sym NULL after hover_descend_into_func_body). */
static const Iron_Type *effective_type(const Iron_Node *decl,
                                          const Iron_Symbol *sym) {
    if (sym && sym->type) return sym->type;
    if (!decl) return NULL;
    if (decl->kind == IRON_NODE_VAL_DECL) {
        return ((const Iron_ValDecl *)decl)->declared_type;
    }
    if (decl->kind == IRON_NODE_VAR_DECL) {
        return ((const Iron_VarDecl *)decl)->declared_type;
    }
    return NULL;
}

/* Derive lifecycle policy from val/var init shape + type kind.
 * Returns "heap" | "shared" | "weak" | NULL (= stack, default, omit). */
static const char *derive_policy(const Iron_Node *decl,
                                    const Iron_Symbol *sym) {
    /* Step 1: inspect val/var init expression shape. The init kind is the
     * direct evidence of policy at the binding site (RESEARCH §1). */
    if (decl) {
        const Iron_Node *init = NULL;
        if (decl->kind == IRON_NODE_VAL_DECL) {
            init = ((const Iron_ValDecl *)decl)->init;
        } else if (decl->kind == IRON_NODE_VAR_DECL) {
            init = ((const Iron_VarDecl *)decl)->init;
        }
        if (init) {
            if (init->kind == IRON_NODE_HEAP)         return "heap";
            if (init->kind == IRON_NODE_RC)           return "shared";
            if (init->kind == IRON_NODE_WEAK_RC_NULL) return "weak";
        }
    }
    /* Step 2: fall back to the resolved type kind. Catches bindings whose
     * initializer hides the policy behind a method call (`.weak()`
     * yields IRON_TYPE_WEAK_RC; shared-typed parameters; etc.). */
    const Iron_Type *t = effective_type(decl, sym);
    if (t) {
        if (t->kind == IRON_TYPE_RC)      return "shared";
        if (t->kind == IRON_TYPE_WEAK_RC) return "weak";
    }
    return NULL;  /* default = stack; omit. */
}

/* Derive safety regime from Iron_Type.ptr.is_unchecked.
 * Returns "unchecked" | NULL (= checked, default, omit). */
static const char *derive_regime(const Iron_Node *decl,
                                    const Iron_Symbol *sym) {
    const Iron_Type *t = effective_type(decl, sym);
    if (!t || t->kind != IRON_TYPE_PTR) return NULL;
    return t->ptr.is_unchecked ? "unchecked" : NULL;
}

/* Derive the readonly flag.
 *   - For Iron_FuncDecl / Iron_MethodDecl: direct AST bit (always present).
 *   - For value bindings: Phase 22 READ-06 transitivity cache on the
 *     resolved type. The cache may be conservative-zero until the analyzer
 *     populates it on first walk; we only render `readonly: yes` when the
 *     cache is positively true.
 * Returns true (= render `readonly: yes`) or false (= default, omit). */
static bool derive_readonly(const Iron_Node *decl, const Iron_Symbol *sym) {
    if (decl) {
        if (decl->kind == IRON_NODE_FUNC_DECL) {
            return ((const Iron_FuncDecl *)decl)->is_readonly;
        }
        if (decl->kind == IRON_NODE_METHOD_DECL) {
            return ((const Iron_MethodDecl *)decl)->is_readonly;
        }
    }
    const Iron_Type *t = effective_type(decl, sym);
    if (t && t->is_readonly_compatible) return true;
    return false;
}

/* Derive the nocopy flag via two-step deref (RESEARCH Pitfall 10):
 *   type (IRON_TYPE_OBJECT) -> object.decl (Iron_ObjectDecl) -> is_nocopy. */
static bool derive_nocopy(const Iron_Node *decl, const Iron_Symbol *sym) {
    const Iron_Type *t = effective_type(decl, sym);
    if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)t->object.decl;
    if (!od) return false;
    return od->is_nocopy;
}

static const char *signature_field(Iron_Field *fd,
                                     const char *owner_name,
                                     Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    /* Phase 9 AST-06: emit `pub ` prefix when is_pub is true so hover
     * on `pub var health: Int` no longer hides the visibility modifier.
     * Phase 10 VIS-05 will turn this into a feature with semantic
     * meaning. */
    if (fd->is_pub) sb_append(&sb, "pub ");
    if (owner_name) {
        sb_append(&sb, owner_name);
        sb_append(&sb, ".");
    }
    sb_append(&sb, fd->name ? fd->name : "_");
    sb_append(&sb, ": ");
    if (fd->is_threadsafe && fd->type_ann && !((Iron_TypeAnnotation *)fd->type_ann)->is_threadsafe)
        sb_append(&sb, "threadsafe ");
    sb_append(&sb, render_type_ann(fd->type_ann, arena));
    return sb.buf ? sb.buf : "";
}

static const char *signature_enum_variant(Iron_EnumVariant *ev,
                                             const char *owner_name,
                                             Iron_Arena *arena) {
    SB sb; sb_init(&sb, arena);
    if (owner_name) {
        sb_append(&sb, owner_name);
        sb_append(&sb, ".");
    }
    sb_append(&sb, ev->name ? ev->name : "_");
    if (ev->payload_count > 0) {
        sb_append(&sb, "(");
        for (int j = 0; j < ev->payload_count; j++) {
            if (j > 0) sb_append(&sb, ", ");
            sb_append(&sb, render_type_ann(ev->payload_type_anns[j], arena));
        }
        sb_append(&sb, ")");
    }
    return sb.buf ? sb.buf : "";
}

/* ── Owner lookup (for Field and EnumVariant container name) ─────── */

static const char *find_field_owner(const Iron_Program *program,
                                      const Iron_Node    *decl) {
    if (!program || !decl) return NULL;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)d;
            for (int j = 0; j < o->field_count; j++) {
                if (o->fields[j] == decl) return o->name;
            }
        } else if (d->kind == IRON_NODE_ENUM_DECL) {
            Iron_EnumDecl *e = (Iron_EnumDecl *)d;
            for (int j = 0; j < e->variant_count; j++) {
                if (e->variants[j] == decl) return e->name;
            }
        }
    }
    return NULL;
}

/* ── Hover-only body walker (Phase 34 LSP-01) ─────────────────────────
 *
 * The shared ilsp_nav_node_at (src/lsp/facade/nav/node_at.c) returns the
 * top-level decl whose span covers the cursor and explicitly STOPS at
 * function/method bodies (see node_at.c:130-133 comment). That's the
 * right default for definition/references/declaration but it leaves
 * cursor-on-binding-inside-body queries unresolved -- hover on
 * `val buffer = heap T(...)` inside a func body always returned the
 * enclosing FUNC_DECL pre-Phase-34, so the policy annotation never had
 * a binding to attach to.
 *
 * descend_into_body walks the function/method body block looking for
 * the smallest-covering VAL_DECL / VAR_DECL / PARAM / IDENT whose span
 * (or, for decls, whose name span -- approximated by the decl span)
 * covers (line, col). Walks parallel statement structures (if/while/
 * for/match/spawn/defer/block) recursively so nested bindings resolve.
 *
 * Scoped narrowly to hover.c so other nav endpoints retain their
 * existing decl-level behavior. Idempotent in the sense that if no
 * narrower node covers, returns NULL and the caller keeps the
 * original FUNC_DECL fallback. */

static bool hover_span_covers(const Iron_Span *sp, uint32_t line, uint32_t col) {
    if (!sp) return false;
    if (line < sp->line || line > sp->end_line) return false;
    if (line == sp->line && col < sp->col) return false;
    if (line == sp->end_line && col > sp->end_col) return false;
    return true;
}

/* Forward decl: mutually recursive with walk_stmt_for_hover. */
static Iron_Node *walk_node_for_hover(Iron_Node *n, uint32_t line, uint32_t col);

static Iron_Node *walk_block_for_hover(Iron_Node *blk_node,
                                         uint32_t line, uint32_t col) {
    if (!blk_node || blk_node->kind != IRON_NODE_BLOCK) return NULL;
    Iron_Block *b = (Iron_Block *)blk_node;
    for (int i = 0; i < b->stmt_count; i++) {
        Iron_Node *r = walk_node_for_hover(b->stmts[i], line, col);
        if (r) return r;
    }
    return NULL;
}

static Iron_Node *walk_node_for_hover(Iron_Node *n, uint32_t line, uint32_t col) {
    if (!n) return NULL;
    if (n->kind == IRON_NODE_ERROR) return NULL;
    if (!hover_span_covers(&n->span, line, col)) return NULL;

    /* Bindings + identifiers: return the smallest covering instance. The
     * caller resolves the ident -> Iron_Symbol -> decl_node chain so
     * returning a bare IDENT is fine here. */
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL:
        case IRON_NODE_PARAM:
        case IRON_NODE_IDENT:
            /* Recurse into init to catch identifier-on-RHS hover.
             * Inits are often binops/calls -- those types aren't in our
             * walk vocabulary, so the recursion is bounded and falls
             * back to the binding itself when nothing narrower covers. */
            if (n->kind == IRON_NODE_VAL_DECL) {
                Iron_ValDecl *v = (Iron_ValDecl *)n;
                Iron_Node *r = walk_node_for_hover(v->init, line, col);
                if (r) return r;
            } else if (n->kind == IRON_NODE_VAR_DECL) {
                Iron_VarDecl *v = (Iron_VarDecl *)n;
                Iron_Node *r = walk_node_for_hover(v->init, line, col);
                if (r) return r;
            }
            return n;

        /* Composite statements: recurse into children. */
        case IRON_NODE_BLOCK:
            return walk_block_for_hover(n, line, col);
        case IRON_NODE_IF: {
            Iron_IfStmt *s = (Iron_IfStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->condition, line, col);
            if (r) return r;
            r = walk_node_for_hover(s->body, line, col);
            if (r) return r;
            for (int i = 0; i < s->elif_count; i++) {
                r = walk_node_for_hover(s->elif_conds[i], line, col);
                if (r) return r;
                r = walk_node_for_hover(s->elif_bodies[i], line, col);
                if (r) return r;
            }
            r = walk_node_for_hover(s->else_body, line, col);
            return r;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *s = (Iron_WhileStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->condition, line, col);
            if (r) return r;
            return walk_node_for_hover(s->body, line, col);
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *s = (Iron_ForStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->iterable, line, col);
            if (r) return r;
            return walk_node_for_hover(s->body, line, col);
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *s = (Iron_MatchStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->subject, line, col);
            if (r) return r;
            for (int i = 0; i < s->case_count; i++) {
                r = walk_node_for_hover(s->cases[i], line, col);
                if (r) return r;
            }
            return walk_node_for_hover(s->else_body, line, col);
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)n;
            return walk_node_for_hover(mc->body, line, col);
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *s = (Iron_DeferStmt *)n;
            return walk_node_for_hover(s->expr, line, col);
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *s = (Iron_FreeStmt *)n;
            return walk_node_for_hover(s->expr, line, col);
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *s = (Iron_LeakStmt *)n;
            return walk_node_for_hover(s->expr, line, col);
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *s = (Iron_SpawnStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->pool_expr, line, col);
            if (r) return r;
            return walk_node_for_hover(s->body, line, col);
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *s = (Iron_AssignStmt *)n;
            Iron_Node *r = walk_node_for_hover(s->target, line, col);
            if (r) return r;
            return walk_node_for_hover(s->value, line, col);
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *s = (Iron_ReturnStmt *)n;
            return walk_node_for_hover(s->value, line, col);
        }

        default:
            /* Expressions (binop/call/etc): we do not walk every shape.
             * The covering check above already passed; return the node
             * itself so callers can still resolve the type. The bare
             * decl-level fallback below handles the common case. */
            return n;
    }
}

/* Public-to-hover.c entry: given the FUNC_DECL or METHOD_DECL returned
 * by ilsp_nav_node_at, descend into the body looking for the smallest
 * binding-shape node that covers (line, col). Returns NULL on no match
 * so the caller falls back to the original FUNC_DECL. */
static Iron_Node *hover_descend_into_func_body(Iron_Node *decl,
                                                 uint32_t line, uint32_t col) {
    if (!decl) return NULL;
    Iron_Node *body = NULL;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        body = ((Iron_FuncDecl *)decl)->body;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        body = ((Iron_MethodDecl *)decl)->body;
    } else {
        return NULL;
    }
    if (!body) return NULL;
    return walk_block_for_hover(body, line, col);
}

/* Convert IronLsp_Position -> 1-based (line, col) the way Iron_Span uses.
 * Mirrors position_to_iron_line_col in node_at.c; we re-derive here so
 * the hover-only walker is not coupled to node_at's internal helpers. */
static bool hover_pos_to_line_col(struct IronLsp_Document *doc,
                                     IronLsp_Position pos,
                                     IronLsp_PositionEncoding enc,
                                     uint32_t *out_line, uint32_t *out_col) {
    if (!doc || !doc->text) return false;
    uint32_t line0 = pos.line;
    size_t line_start = ilsp_byte_of_line(&doc->line_idx, line0);
    if (line_start > doc->text_len) return false;
    size_t next_start = line_start;
    while (next_start < doc->text_len && doc->text[next_start] != '\n') {
        next_start++;
    }
    size_t line_len = next_start - line_start;
    const char *line_text = doc->text + line_start;
    size_t byte_in_line;
    if (enc == ILSP_ENC_UTF16) {
        byte_in_line = ilsp_utf16_column_to_utf8_byte(line_text, line_len,
                                                       pos.character);
    } else {
        byte_in_line = ilsp_utf8_column_to_utf8_byte(line_text, line_len,
                                                      pos.character);
    }
    if (byte_in_line > line_len) byte_in_line = line_len;
    *out_line = line0 + 1;
    *out_col  = (uint32_t)byte_in_line + 1;
    return true;
}

/* ── Markdown assembly (D-04 ordering) ────────────────────────────── */

/* Cap buf to HOVER_MAX_LINES lines. Mutates *buf in-place, appending
 * "\n… <N more lines>\n" if truncated. */
static const char *cap_lines(const char *in, Iron_Arena *arena) {
    if (!in) return in;
    int line_count = 0;
    for (const char *p = in; *p; p++) if (*p == '\n') line_count++;
    if (line_count <= HOVER_MAX_LINES) return in;
    /* Find the HOVER_MAX_LINES-th '\n'. */
    int seen = 0;
    const char *cut = in;
    for (const char *p = in; *p; p++) {
        if (*p == '\n') {
            seen++;
            if (seen == HOVER_MAX_LINES) { cut = p + 1; break; }
        }
    }
    size_t kept = (size_t)(cut - in);
    SB sb; sb_init(&sb, arena);
    sb_reserve(&sb, kept + 64);
    if (!sb.buf) return in;
    memcpy(sb.buf, in, kept);
    sb.len = kept;
    sb.buf[sb.len] = '\0';
    char extra[64];
    snprintf(extra, sizeof(extra), "… %d more lines\n", line_count - HOVER_MAX_LINES);
    sb_append(&sb, extra);
    return sb.buf;
}

static bool is_primitive_decl_like(const Iron_Symbol *sym) {
    /* Iron primitives are registered as IRON_SYM_TYPE with a primitive
     * Iron_Type kind. If kind == IRON_SYM_TYPE and the type is a
     * primitive (or the decl_node is NULL), treat as primitive. */
    if (!sym) return false;
    if (sym->sym_kind != IRON_SYM_TYPE) return false;
    if (!sym->type) return !sym->decl_node;
    switch ((int)sym->type->kind) {
        case IRON_TYPE_INT:
        case IRON_TYPE_INT8:  case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32:case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL:  case IRON_TYPE_STRING:
        case IRON_TYPE_VOID:
            return true;
        default:
            return false;
    }
}

/* Is `target` the receiver of the to_string() call the checker writes for an
 * interpolated `T?`? It is typed `T` there; what the program wrote is a `T?`. */
typedef struct {
    const Iron_Node *target;
    bool             found;
} OptionalText;

static bool optional_text_visit(Iron_Visitor *v, Iron_Node *node) {
    OptionalText *o = (OptionalText *)v->ctx;
    if (node && node->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)node)->receiver_is_optional &&
        ((const Iron_MethodCallExpr *)node)->object == o->target)
        o->found = true;
    return !o->found;
}

static bool is_optional_text(Iron_Program *program, const Iron_Node *node) {
    OptionalText o = { .target = node };
    Iron_Visitor v = { .ctx = &o, .visit_node = optional_text_visit, .post_visit = NULL };
    for (int i = 0; i < program->decl_count && !o.found; i++) {
        Iron_Node *d = program->decls[i];
        if (d && hover_span_covers(&d->span, node->span.line, node->span.col))
            iron_ast_walk(d, &v);
    }
    return o.found;
}

/* Hover for an expression with no declaration behind it: its type, and for
 * a builtin method (Map.put, String.len...) the receiver and the method. */
static const char *expression_type_markdown(Iron_Program *program, Iron_Node *node,
                                            Iron_Arena *arena) {
    const Iron_Type *t = ((Iron_ExprNode *)node)->resolved_type;
    if (!t || t->kind == IRON_TYPE_ERROR) return NULL;
    const char *ts = iron_type_to_string(t, arena);
    if (!ts) return NULL;
    SB sb; sb_init(&sb, arena);
    sb_append(&sb, "```iron\n");
    if (node->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
        const Iron_IntrinsicInfo *info = iron_intrinsic_info(mc->intrinsic);
        const Iron_Type *rt = mc->object
            ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
        if (!rt && mc->intrinsic == IRON_INTR_FROM_BITS) rt = t;
        if (info) {
            sb_append(&sb, ilsp_intrinsic_signature(info, rt, arena));
            sb_append(&sb, "\n```");
            if (info->doc && info->doc[0]) {
                sb_append(&sb, "\n\n");
                sb_append(&sb, info->doc);
            }
            return sb.buf;
        }
        const char *rs = rt ? iron_type_to_string(rt, arena) : NULL;
        if (rs) {
            sb_append(&sb, rs);
            sb_append(&sb, ".");
        }
        sb_append(&sb, mc->method ? mc->method : "?");
        sb_append(&sb, "(...) -> ");
    }
    sb_append(&sb, ts);
    if (is_optional_text(program, node)) sb_append(&sb, "?");
    sb_append(&sb, "\n```");
    return sb.buf;
}

/* ── `try` (#2037) ────────────────────────────────────────────────── */

/* The Result[T, E] a `try` works on: the prelude's enum of two type
 * arguments. A program cannot declare another type of that name (E0201). */
static bool hover_is_result(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->name &&
           strcmp(t->enu.decl->name, "Result") == 0 && t->enu.type_arg_count == 2 &&
           t->enu.type_args && t->enu.type_args[0] && t->enu.type_args[1];
}

typedef struct {
    const Iron_Node *target;
    const Iron_Node *funcs[64];   /* the functions and lambdas around the walk */
    int              depth;
    const Iron_Node *found;       /* the innermost one around `target` */
    bool             done;
} TryOwner;

static bool is_function_node(const Iron_Node *n) {
    return n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL ||
           n->kind == IRON_NODE_LAMBDA;
}

static bool try_owner_visit(Iron_Visitor *v, Iron_Node *n) {
    TryOwner *o = (TryOwner *)v->ctx;
    if (o->done) return false;
    if (n == o->target) {
        o->found = (o->depth > 0 && o->depth <= 64) ? o->funcs[o->depth - 1] : NULL;
        o->done = true;
        return false;
    }
    if (is_function_node(n)) {
        if (o->depth < 64) o->funcs[o->depth] = n;
        o->depth++;
    }
    return true;
}

static void try_owner_leave(Iron_Visitor *v, Iron_Node *n) {
    TryOwner *o = (TryOwner *)v->ctx;
    if (!o->done && is_function_node(n)) o->depth--;
}

/* Hover on the `try` keyword: what the expression gives and where an Err
 * goes, with the types of this site when the checker resolved them. NULL
 * when (line, col) is not on the keyword; the hover of the expression
 * shows then. */
static const char *try_keyword_markdown(const IronLsp_Document *doc, Iron_Program *program,
                                        Iron_Node *node, uint32_t line, uint32_t col,
                                        Iron_Arena *arena, Iron_Span *out_span) {
    if (node->kind != IRON_NODE_UNARY) return NULL;
    Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
    if ((int)ue->op != (int)IRON_TOK_TRY) return NULL;
    if (line != node->span.line || col < node->span.col || col > node->span.col + 2) return NULL;
    size_t off = ilsp_byte_of_line(&doc->line_idx, line - 1) + (node->span.col - 1);
    if (off + 3 > doc->text_len || memcmp(doc->text + off, "try", 3) != 0) return NULL;
    *out_span = iron_span_make(node->span.filename, line, node->span.col,
                               line, node->span.col + 2);

    SB sb; sb_init(&sb, arena);
    const Iron_Type *ot = ue->operand
        ? ((Iron_ExprNode *)ue->operand)->resolved_type : NULL;
    if (!hover_is_result(ot) || ot->enu.type_args[0]->kind == IRON_TYPE_ERROR ||
        ot->enu.type_args[1]->kind == IRON_TYPE_ERROR) {
        sb_append(&sb, "`try e` takes a `Result[T, E]`: it gives the `T` of an `Ok`, and "
                       "an `Err` is returned from the enclosing function at once.");
        return sb.buf;
    }
    const Iron_Type *T = ot->enu.type_args[0];
    const char *ts = iron_type_to_string(T, arena);
    const char *es = iron_type_to_string(ot->enu.type_args[1], arena);
    sb_append(&sb, "```iron\ntry: ");
    sb_append(&sb, ts ? ts : "?");
    sb_append(&sb, "\n```\n\n");
    if (T->kind == IRON_TYPE_VOID) {
        sb_append(&sb, "Goes on after an `Ok`.");
    } else {
        sb_append(&sb, "The `");
        sb_append(&sb, ts ? ts : "?");
        sb_append(&sb, "` of an `Ok`.");
    }

    /* Where the Err goes: the innermost function or lambda, when it
     * returns a Result. Anything else is an error the checker reports. */
    TryOwner owner = { .target = node };
    Iron_Visitor v = { .ctx = &owner, .visit_node = try_owner_visit,
                       .post_visit = try_owner_leave };
    for (int i = 0; i < program->decl_count && !owner.done; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || !hover_span_covers(&d->span, line, col)) continue;
        owner.depth = 0;
        iron_ast_walk(d, &v);
    }
    const Iron_Type *rt = NULL;
    const char *type_name = NULL, *name = NULL;
    if (owner.found && owner.found->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)owner.found;
        rt = fd->resolved_return_type;
        name = fd->name;
    } else if (owner.found && owner.found->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)owner.found;
        rt = md->resolved_return_type;
        type_name = md->type_name;
        name = md->method_name;
    } else if (owner.found) {
        const Iron_Type *lt = ((const Iron_LambdaExpr *)owner.found)->resolved_type;
        rt = lt && lt->kind == IRON_TYPE_FUNC ? lt->func.return_type : NULL;
    }
    if (owner.found && hover_is_result(rt) && (name || owner.found->kind == IRON_NODE_LAMBDA)) {
        const char *rs = iron_type_to_string(rt, arena);
        sb_append(&sb, " An `Err(");
        sb_append(&sb, es ? es : "?");
        sb_append(&sb, ")` is returned at once from ");
        if (name) {
            sb_append(&sb, "`");
            if (type_name) {
                sb_append(&sb, type_name);
                sb_append(&sb, ".");
            }
            sb_append(&sb, name);
            sb_append(&sb, "`");
        } else {
            sb_append(&sb, "the lambda");
        }
        sb_append(&sb, ", as the `Err` of its `");
        sb_append(&sb, rs ? rs : "?");
        sb_append(&sb, "`.");
    } else {
        sb_append(&sb, " An `Err(");
        sb_append(&sb, es ? es : "?");
        sb_append(&sb, ")` is returned at once from the enclosing function.");
    }
    return sb.buf;
}

/* The borrow checker's record of a function or method declaration. */
static const Iron_BorrowFunc *borrow_func_of(const struct Iron_BorrowResult *borrow,
                                             const Iron_Node *decl) {
    if (!borrow || !decl) return NULL;
    if (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL) return NULL;
    for (int i = 0; i < borrow->count; i++)
        if (borrow->funcs[i].decl == decl) return &borrow->funcs[i];
    return NULL;
}

/* Hover on a borrow-check error: its loan path, and the loans live after
 * its line with what keeps each one live (analyzer/borrow_why.h). NULL when
 * the position is on no borrow-check error. */
static const char *borrow_error_hover(Iron_Program *program, struct Iron_BorrowResult *borrow,
                                      const Iron_DiagList *diags, uint32_t line, uint32_t col,
                                      Iron_Arena *arena, Iron_Span *range) {
    const Iron_Diagnostic *hit = NULL;
    for (int i = 0; diags->items && i < diags->count && !hit; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        if (!iron_borrow_rule_of_code(d->code) || d->level != IRON_DIAG_ERROR) continue;
        Iron_Span s = d->span;
        uint32_t el = s.end_line ? s.end_line : s.line;
        if (line < s.line || line > el) continue;
        if (line == s.line && col < s.col) continue;
        if (line == el && col > s.end_col + 1) continue;
        hit = d;
    }
    if (!hit) return NULL;
    *range = hit->span;
    SB sb; sb_init(&sb, arena);
    char buf[512];
    snprintf(buf, sizeof(buf), "**E%04d** (%s): ", hit->code, iron_borrow_rule_of_code(hit->code));
    sb_append(&sb, buf);
    sb_append(&sb, hit->message ? hit->message : "");
    if (hit->step_count > 0) {
        sb_append(&sb, "\n\nLoan path:");
        for (int k = 0; k < hit->step_count; k++) {
            const Iron_DiagStep *st = &hit->steps[k];
            snprintf(buf, sizeof(buf), "\n- %s, line %u%s%s", st->role, (unsigned)st->span.line,
                     st->label ? ": " : "", st->label ? st->label : "");
            sb_append(&sb, buf);
        }
    }
    Iron_BorrowWhy w;
    if (iron_borrow_why(program, borrow, hit->span.filename, hit->span.line, 0, arena, &w) &&
        w.count > 0) {
        snprintf(buf, sizeof(buf), "\n\nLive after line %u:", (unsigned)hit->span.line);
        sb_append(&sb, buf);
        for (int i = 0; i < w.count; i++) {
            const Iron_WhyLoan *l = &w.loans[i];
            snprintf(buf, sizeof(buf), "\n- %s `%s`%s borrows from", l->carrier, l->name,
                     l->whole ? " (followed as a whole)" : "");
            sb_append(&sb, buf);
            for (int k = 0; k < l->origin_count; k++) {
                snprintf(buf, sizeof(buf), "%s %s `%s`", k ? "," : "", l->origins[k].kind,
                         l->origins[k].name ? l->origins[k].name : "?");
                sb_append(&sb, buf);
            }
            if (l->callee) {
                snprintf(buf, sizeof(buf), " through `%s`", l->callee);
                sb_append(&sb, buf);
            }
            snprintf(buf, sizeof(buf), "; %s line %u",
                     strcmp(l->live, "use") == 0     ? "read again at"
                     : strcmp(l->live, "defer") == 0 ? "read by a deferred statement at"
                                                     : "its `drop` block runs at",
                     (unsigned)l->live_at.line);
            sb_append(&sb, buf);
        }
    }
    return sb.buf;
}

/* The `iron.borrowWhy` and `iron.borrowWhySummary` commands: the JSON of
 * `iron check --why` / `--why-summary` for the document, as a malloc'd
 * string; NULL when the document does not compile or the function is not
 * found. The analysis is the one kept for these commands while the text is
 * unchanged (ilsp_facade_analysis_acquire): only the function asked about
 * is analyzed again. */
char *ilsp_facade_borrow_why(struct IronLsp_Document *doc, uint32_t line, uint32_t col,
                             const char *func) {
    if (!doc) return NULL;
    IronLsp_Analysis an;
    if (!ilsp_facade_analysis_acquire(doc, &an, NULL)) return NULL;
    Iron_Arena walk_arena = iron_arena_create(64 * 1024);
    char *json = NULL;
    FILE *tmp = an.program && an.borrow ? tmpfile() : NULL;
    if (tmp) {
        bool ok;
        if (func) {
            Iron_BorrowWhySummary w;
            ok = iron_borrow_why_summary(an.program, an.borrow, func, &walk_arena, &w);
            if (ok) iron_borrow_why_summary_json(tmp, &w);
        } else {
            Iron_BorrowWhy w;
            /* The document's own functions: the prelude's have lines too. */
            iron_borrow_why(an.program, an.borrow, doc->uri, line, col, &walk_arena, &w);
            w.at.filename = doc->uri;
            iron_borrow_why_json(tmp, &w, an.diags);
            ok = true;
        }
        long len = ok ? ftell(tmp) : -1;
        if (len > 0 && fseek(tmp, 0, SEEK_SET) == 0) {
            json = (char *)malloc((size_t)len + 1);
            if (json && fread(json, 1, (size_t)len, tmp) == (size_t)len) {
                json[len] = '\0';
            } else {
                free(json);
                json = NULL;
            }
        }
        fclose(tmp);
    }
    iron_arena_free(&walk_arena);
    ilsp_facade_analysis_release();
    return json;
}

void ilsp_facade_hover(struct IronLsp_Server   *server,
                        struct IronLsp_Document *doc,
                        IronLsp_Position         pos,
                        _Atomic bool            *cancel,
                        Iron_Arena              *arena,
                        IronLsp_HoverResult     *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!server || !doc || !arena) return;

    IronLsp_PositionEncoding enc = server->position_encoding;

    if (reflection_hover(doc, pos, enc, arena, out)) return;

    Iron_Arena walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags   = iron_diaglist_create();
    struct Iron_BorrowResult *borrow = NULL;
    IronLsp_CompileRequest req = { .server = server, .version = doc->version,
                                    .cancel_flag = cancel,
                                    .borrow_out = &borrow };
    Iron_Program *program = ilsp_facade_compile_for_nav(
        doc, &req, &walk_arena, &diags);
    if (!program) goto done;
    if (cancel && atomic_load(cancel)) goto done;

    {
        uint32_t bl = 0, bc = 0;
        Iron_Span range;
        const char *md = hover_pos_to_line_col(doc, pos, enc, &bl, &bc)
                             ? borrow_error_hover(program, borrow, &diags, bl, bc, arena, &range)
                             : NULL;
        if (md) {
            out->markdown = md;
            out->range = ilsp_span_to_lsp_range(range, doc, enc);
            out->has_range = true;
            goto done;
        }
    }

    Iron_Node *node = ilsp_nav_node_at(doc, program, pos, enc);
    if (!node) goto done;

    /* Phase 34 LSP-01 (Plan 34-02): hover-only descent into function
     * bodies. The shared node_at stops at FUNC_DECL / METHOD_DECL
     * boundaries by design (definition + references want the enclosing
     * decl, not the bindings inside). Hover needs the binding so the
     * memory-model annotation block has something to annotate. */
    if (node->kind == IRON_NODE_FUNC_DECL ||
        node->kind == IRON_NODE_METHOD_DECL) {
        uint32_t line = 0, col = 0;
        if (hover_pos_to_line_col(doc, pos, enc, &line, &col)) {
            Iron_Node *inner = hover_descend_into_func_body(node, line, col);
            if (inner) node = inner;
        }
    }

    /* The `try` keyword explains itself; its operand hovers as ever. */
    {
        uint32_t tl = 0, tc = 0;
        Iron_Span range;
        const char *md = hover_pos_to_line_col(doc, pos, enc, &tl, &tc)
                             ? try_keyword_markdown(doc, program, node, tl, tc, arena, &range)
                             : NULL;
        if (md) {
            out->markdown = md;
            out->range = ilsp_span_to_lsp_range(range, doc, enc);
            out->has_range = true;
            goto done;
        }
    }

    const Iron_Symbol *sym = NULL;
    Iron_Node *decl = NULL;
    Iron_Span target_span = node->span;
    if (ilsp_is_place_take(node)) {
        /* `self.pending.take()`: the method as it is written, with the
         * type it gives here. */
        const Iron_Type *tt = NULL;
        if (node->kind == IRON_NODE_CALL) {
            tt = ((Iron_CallExpr *)node)->resolved_type;
        } else if (node->kind == IRON_NODE_IDENT) {
            /* The callee: the instance of the library function for the
             * type of the place. */
            const Iron_Ident *cid = (const Iron_Ident *)node;
            const Iron_Node *cd = cid->resolved_sym ? cid->resolved_sym->decl_node : NULL;
            if (cd && cd->kind == IRON_NODE_FUNC_DECL)
                tt = ((const Iron_FuncDecl *)cd)->resolved_return_type;
        }
        SB sb; sb_init(&sb, arena);
        sb_append(&sb, "```iron\nfunc take()");
        if (tt && tt->kind != IRON_TYPE_ERROR && tt->kind != IRON_TYPE_VOID) {
            sb_append(&sb, " -> ");
            sb_append(&sb, iron_type_to_string(tt, arena));
        }
        sb_append(&sb, "\n```\n\n" ILSP_TAKE_PLACE_DOC);
        out->markdown = sb.buf;
        out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
        out->has_range = true;
        goto done;
    } else if (ilsp_result_method_of(node)) {
        /* `r.is_ok()`: the checker calls a library function for a method
         * of a Result. The hover is the method as it is written. */
        const char *mname = ilsp_result_method_of(node);
        const char *detail = ilsp_builtin_find(ilsp_result_builtins, mname);
        /* `n.to_int32()`: a checked conversion of an integer is the same
         * kind of call. */
        const char *conv = detail ? NULL : ilsp_builtin_find(ilsp_int_conversion_builtins, mname);
        if (!detail && !conv) goto done;
        SB sb; sb_init(&sb, arena);
        if (conv) {
            /* Every integer type has it: no receiver type is written. */
            sb_append(&sb, "```iron\nfunc ");
            detail = conv;
        } else {
            sb_append(&sb, "```iron\nfunc Result[T, E].");
        }
        sb_append(&sb, detail + strlen("func "));
        sb_append(&sb, "\n```");
        const char *mdoc = conv ? ilsp_int_conversion_doc(mname) : ilsp_result_method_doc(mname);
        if (mdoc) {
            sb_append(&sb, "\n\n");
            sb_append(&sb, mdoc);
        }
        out->markdown = sb.buf;
        out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
        out->has_range = true;
        goto done;
    } else if (node->kind == IRON_NODE_IDENT &&
               iron_is_match_result_name(((Iron_Ident *)node)->name)) {
        /* A value match used as an operand: the type it gives. */
        out->markdown = expression_type_markdown(program, node, arena);
        if (!out->markdown) goto done;
        out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
        out->has_range = true;
        goto done;
    } else if (node->kind == IRON_NODE_VAR_DECL &&
               iron_is_match_result_name(((Iron_VarDecl *)node)->name)) {
        goto done;
    } else if (node->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)node;
        sym = id->resolved_sym;
        if (sym) decl = sym->decl_node;
    } else if (node->kind == IRON_NODE_TYPE_ANNOTATION) {
        /* A type name: the type's declaration (nothing for builtins). */
        decl = ilsp_nav_member_decl(program, node, arena);
        if (!decl) goto done;
    } else if ((node->kind >= IRON_NODE_INT_LIT && node->kind <= IRON_NODE_AWAIT) ||
               node->kind == IRON_NODE_ENUM_CONSTRUCT) {
        /* An expression: the method or field it names, else its type. */
        decl = ilsp_nav_member_decl(program, node, arena);
        if (!decl) {
            out->markdown = expression_type_markdown(program, node, arena);
            if (!out->markdown) goto done;
            out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
            out->has_range = true;
            goto done;
        }
    } else {
        /* Cursor on a decl itself -- hover shows its own signature. */
        decl = node;
    }

    /* Primitive short-circuit: name-only, no doc comment, no diags. */
    if (sym && is_primitive_decl_like(sym)) {
        SB sb; sb_init(&sb, arena);
        sb_append(&sb, "```iron\n");
        sb_append(&sb, sym->name ? sym->name : "");
        sb_append(&sb, "\n```");
        out->markdown = sb.buf;
        out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
        out->has_range = true;
        goto done;
    }

    if (!decl) goto done;

    /* A name the standard library keeps to itself (E0320): the checker
     * rejects the use, so it is not shown as one (#1559). Its own files
     * use it freely. */
    if (ilsp_vis_library_private(program, decl, NULL) &&
        !(doc->uri && ilsp_facade_is_stdlib_path(doc->uri)))
        goto done;

    /* Derive signature + doc_comment based on decl kind. */
    const char *sig = NULL;
    const char *dc = NULL;
    switch ((int)decl->kind) {
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
            sig = signature_func(fd, arena);
            dc  = fd->doc_comment;
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
            sig = signature_method(md, arena);
            dc  = md->doc_comment;
            break;
        }
        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
            sig = signature_object(od, arena);
            dc  = od->doc_comment;
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            Iron_InterfaceDecl *ifd = (Iron_InterfaceDecl *)decl;
            sig = signature_interface(ifd, arena);
            dc  = ifd->doc_comment;
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            Iron_EnumDecl *ed = (Iron_EnumDecl *)decl;
            sig = signature_enum(ed, arena);
            dc  = ed->doc_comment;
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)decl;
            sig = signature_val(vd, sym, arena);
            dc  = vd->doc_comment;
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)decl;
            sig = signature_var(vd, sym, arena);
            dc  = vd->doc_comment;
            break;
        }
        case IRON_NODE_FIELD: {
            Iron_Field *fd = (Iron_Field *)decl;
            const char *owner = find_field_owner(program, decl);
            sig = signature_field(fd, owner, arena);
            dc  = fd->doc_comment;
            break;
        }
        case IRON_NODE_ENUM_VARIANT: {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)decl;
            const char *owner = find_field_owner(program, decl);
            sig = signature_enum_variant(ev, owner, arena);
            dc  = ev->doc_comment;
            break;
        }
        case IRON_NODE_PARAM: {
            Iron_Param *pd = (Iron_Param *)decl;
            SB sb; sb_init(&sb, arena);
            sb_append(&sb, pd->is_var ? "var " : "");
            sb_append(&sb, pd->name ? pd->name : "_");
            sb_append(&sb, ": ");
            const char *ts = pd->resolved_type
                ? iron_type_to_string(pd->resolved_type, arena) : NULL;
            sb_append(&sb, ts ? ts : "?");
            sig = sb.buf;
            break;
        }
        case IRON_NODE_IMPORT_DECL: {
            Iron_ImportDecl *imp = (Iron_ImportDecl *)decl;
            SB sb; sb_init(&sb, arena);
            sb_append(&sb, "import ");
            sb_append(&sb, imp->path ? imp->path : "");
            if (imp->alias) {
                sb_append(&sb, " as ");
                sb_append(&sb, imp->alias);
            }
            sig = sb.buf;
            dc  = imp->doc_comment;
            break;
        }
        default:
            /* Unsupported decl kind; degrade gracefully. */
            goto done;
    }
    if (!sig) goto done;

    /* Build the final markdown per D-04 ordering. */
    SB md; sb_init(&md, arena);

    /* PATCH-04 (Plan 11-03): prepend italic context line for patch-contributed
     * methods. Predicate-gated: ilsp_patch_enclosing_for_method returns NULL
     * for non-patch methods, so native hover renders unchanged (D-13). The
     * italic line precedes the existing fenced code block so editors that
     * render markdown show "_From `patch object T { … }` in <module>_" above
     * the existing signature. The same line is suppressed when the cursor is
     * on a non-method decl (function, field, object, enum, etc.) because the
     * predicate-gated condition checks decl->kind == IRON_NODE_METHOD_DECL.
     * Phase 9 AST-06 `patch object T` prefix on object-level hover is
     * UNTOUCHED (lives in signature_object). */
    if (decl && decl->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md_node = (Iron_MethodDecl *)decl;
        Iron_ObjectDecl *patch_od =
            ilsp_patch_enclosing_for_method(
                program,
                md_node,
                server ? server->workspace_index : NULL);
        if (patch_od && patch_od->span.filename) {
            sb_append(&md, "_From `patch object ");
            sb_append(&md, patch_od->target_type_name
                           ? patch_od->target_type_name : "_");
            sb_append(&md, " { … }` in ");
            sb_append(&md, patch_od->span.filename);
            sb_append(&md, "_\n\n");
        }
    }

    sb_append(&md, "```iron\n");
    sb_append(&md, sig);
    sb_append(&md, "\n```");

    /* Phase 34 LSP-01/LSP-02 (Plan 34-02): memory-model annotation block.
     * Read every field from the already-resolved sym/decl/type populated
     * by the single per-document compile pass -- never re-derive, never
     * call iron_analyze_buffer again (CORE-22). Omit fields at their
     * default value to keep tooltips quiet on simple primitives
     * (verified by hover_policy_stack fixture: empty annotation block on
     * `val count: Int = 42`).
     *
     * Field order locked by 34-CONTEXT.md "Hover content":
     *   policy -> regime -> readonly -> nocopy
     * Each non-default field renders on its own line as
     *   <field>: <value>
     * Multiple fields stack vertically with single \n separators; the
     * whole block is separated from the fenced signature by \n\n. */
    const char *policy = derive_policy(decl, sym);
    const char *regime = derive_regime(decl, sym);
    bool        ro     = derive_readonly(decl, sym);
    bool        nocopy = derive_nocopy(decl, sym);
    if (policy || regime || ro || nocopy) {
        sb_append(&md, "\n\n");
        bool first = true;
        if (policy) {
            sb_append(&md, "policy: ");
            sb_append(&md, policy);
            first = false;
        }
        if (regime) {
            if (!first) sb_append(&md, "\n");
            sb_append(&md, "regime: ");
            sb_append(&md, regime);
            first = false;
        }
        if (ro) {
            if (!first) sb_append(&md, "\n");
            sb_append(&md, "readonly: yes");
            first = false;
        }
        if (nocopy) {
            if (!first) sb_append(&md, "\n");
            sb_append(&md, "nocopy: yes");
            first = false;
        }
    }

    /* The borrow checker's verdict on a function (analyzer/borrow.h): its
     * stamp, whether it is fully verified, and its summary when it is not
     * the default. Read from the
     * same analysis; a function the pass did not reach shows nothing. */
    {
        const Iron_BorrowFunc *bf = borrow_func_of(borrow, decl);
        if (bf) {
            sb_append(&md, (policy || regime || ro || nocopy) ? "\n" : "\n\n");
            sb_append(&md, "borrow check: ");
            sb_append(&md, iron_borrow_stamp_name(bf->stamp));
            /* Nothing it can reach through calls is unverified either. */
            if (bf->fully_verified) sb_append(&md, " (fully)");
            if (bf->summary && strcmp(bf->summary, "none") != 0) {
                sb_append(&md, "\nsummary: ");
                sb_append(&md, bf->summary);
            }
        }
    }

    if (dc && *dc) {
        sb_append(&md, "\n\n");
        sb_append(&md, dc);
    }

    /* Directive comments (`//key:value`), as written, in source order. */
    {
        const Iron_Directive *dirs = NULL;
        int ndirs = 0;
        (void)iron_node_doc(decl, NULL, &dirs, &ndirs);
        if (ndirs > 0) {
            sb_append(&md, "\n\n```iron\n");
            for (int i = 0; i < ndirs; i++) {
                if (i > 0) sb_append(&md, "\n");
                sb_append(&md, "//");
                sb_append(&md, dirs[i].key);
                sb_append(&md, ":");
                sb_append(&md, dirs[i].value);
            }
            sb_append(&md, "\n```");
        }
    }

    /* Active-diag footer (D-04 step 4): scan diags from the
     * compile-for-nav call. Use the first diag whose span covers the
     * target_span's start. */
    for (int i = 0; diags.items && i < diags.count; i++) {
        Iron_Diagnostic *dg = &diags.items[i];
        Iron_Span ds = dg->span;
        if (ds.line > target_span.line) continue;
        if (ds.end_line < target_span.line) continue;
        if (ds.line == target_span.line && ds.col > target_span.col) continue;
        if (ds.end_line == target_span.line && ds.end_col < target_span.col) continue;
        sb_append(&md, "\n\n_");
        sb_append(&md, dg->message ? dg->message : "");
        char code[32];
        snprintf(code, sizeof(code), " (iron E%04d)", dg->code);
        sb_append(&md, code);
        sb_append(&md, "_");
        break;
    }

    out->markdown = cap_lines(md.buf, arena);
    out->range = ilsp_span_to_lsp_range(target_span, doc, enc);
    out->has_range = true;

done:
    iron_diaglist_free(&diags);
    iron_arena_free(&walk_arena);
}
