/* User generics by monomorphisation. See generics.h. */

#include "analyzer/generics.h"
#include "analyzer/check_reuse.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/method_index.h"
#include "analyzer/resolve.h"
#include "analyzer/capture.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "parser/decl_text.h"
#include "parser/parser.h"
#include "parser/printer.h"
#include "util/strbuf.h"
#include "vendor/stb_ds.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Iron_Node   *decl;          /* template FuncDecl / ObjectDecl */
    const char  *mangled;
    const char **arg_texts;     /* stb_ds: source spelling per type argument */
    Iron_Type  **arg_types;     /* arena copy of the type arguments */
    int          arg_count;
    bool         materialized;
    Iron_Span    site;          /* where this instance was requested */
} GenInst;

/* Per thread: the language server analyzes documents on several worker
 * threads at once, and each analysis owns its instance table from reset to
 * drop_templates (a shared table raced and one analysis reset another's). */
static _Thread_local GenInst *g_insts;        /* stb_ds */

void iron_generics_reset(void) {
    for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) arrfree(g_insts[i].arg_texts);
    arrfree(g_insts);
    g_insts = NULL;
}

static const char *decl_name(Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((Iron_FuncDecl *)d)->name;
    if (d->kind == IRON_NODE_OBJECT_DECL) return ((Iron_ObjectDecl *)d)->name;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((Iron_MethodDecl *)d)->method_name;
    return NULL;
}

static int decl_generic_count(Iron_Node *d) {
    if (!d) return 0;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((Iron_FuncDecl *)d)->generic_param_count;
    if (d->kind == IRON_NODE_OBJECT_DECL) return ((Iron_ObjectDecl *)d)->generic_param_count;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((Iron_MethodDecl *)d)->generic_param_count;
    return 0;
}

static Iron_Node **decl_generic_params(Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((Iron_FuncDecl *)d)->generic_params;
    if (d->kind == IRON_NODE_OBJECT_DECL) return ((Iron_ObjectDecl *)d)->generic_params;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((Iron_MethodDecl *)d)->generic_params;
    return NULL;
}

static bool is_user_decl(Iron_Node *d) {
    if (!d) return false;
    if (iron_origin_is_library_stub(d->span.filename)) return true;
    /* The `rc [T]` wrapper is a stdlib template instantiated like a user
     * generic (its instances are ordinary objects). */
    if (d->kind == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (od->name && strcmp(od->name, "__RcList") == 0) return true;
    }
    /* A generic free function the stdlib writes in Iron (json.iron's
     * json_encode_list) is instantiated like a user one; only the runtime
     * stubs (empty bodies) are by-name builtins. */
    if (d->kind == IRON_NODE_FUNC_DECL) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
        if (fd->body && fd->body->kind == IRON_NODE_BLOCK &&
            ((Iron_Block *)fd->body)->stmt_count > 0)
            return true;
    }
    /* So is a generic function of a stdlib module object written in Iron
     * (`Json.encode_list[T: JsonEncodable](xs: [T])`, #452); Box's
     * empty-bodied functions stay compiler builtins. */
    if (d->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (md->generic_param_count > 0 && md->body && md->body->kind == IRON_NODE_BLOCK &&
            ((Iron_Block *)md->body)->stmt_count > 0)
            return true;
    }
    return d->span.filename &&
           iron_stdlib_origin_classify(d->span.filename) != 1;
}

bool iron_generics_is_template(const Iron_ObjectIndex *index, Iron_Node *decl) {
    if (!decl || !is_user_decl(decl)) return false;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
        return fd->generic_param_count > 0 && !fd->is_extern;
    }
    if (decl->kind == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        if (od->generic_param_count > 0 && !od->is_patch) return true;
        if (od->is_patch && od->target_type_name) {
            Iron_ObjectDecl *t = iron_object_index_find(index, od->target_type_name);
            return t && t->generic_param_count > 0 && is_user_decl((Iron_Node *)t);
        }
        return false;
    }
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
        if (md->generic_param_count > 0 && !md->is_array_extension) return true;
        if (!md->type_name) return false;
        Iron_ObjectDecl *t = iron_object_index_find(index, md->type_name);
        return t && t->generic_param_count > 0 && is_user_decl((Iron_Node *)t);
    }
    return false;
}

/* Identifier-safe spelling of a type's source text. */
static void mangle_append(Iron_StrBuf *sb, const char *text) {
    for (const char *p = text; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c)) {
            char ch[2] = { (char)c, '\0' };
            iron_strbuf_appendf(sb, "%s", ch);
        } else if (c == '[') {
            iron_strbuf_appendf(sb, "L");
        } else if (c == '?') {
            iron_strbuf_appendf(sb, "N");
        } else if (c == ']' || c == ' ') {
            /* dropped */
        } else {
            iron_strbuf_appendf(sb, "_");
        }
    }
}

/* The printer spells a type it cannot name with angle brackets (`<error>`,
 * `<object>`); `<=` is the bound of a bounded vector (`[Int; <=3]`). */
static bool has_placeholder(const char *txt) {
    for (const char *p = strchr(txt, '<'); p; p = strchr(p + 1, '<'))
        if (p[1] != '=') return true;
    return false;
}

const char *iron_generics_request(Iron_Node *decl, Iron_Type **args, int argc,
                                  Iron_Span site, Iron_Arena *arena) {
    const char *name = decl_name(decl);
    if (!name || argc != decl_generic_count(decl) || argc <= 0) return NULL;
    const char **texts = NULL;
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "%s", name);
    for (int i = 0; i < argc; i++) {
        Iron_Type *t = args[i];
        if (!t || t->kind == IRON_TYPE_ERROR || t->kind == IRON_TYPE_GENERIC_PARAM ||
            t->kind == IRON_TYPE_NULL || t->kind == IRON_TYPE_VOID) {
            arrfree(texts);
            iron_strbuf_free(&sb);
            return NULL;
        }
        const char *txt = iron_type_for_instance(t, arena);
        /* A type not resolved yet inside the argument (`Opt[<error>]` for
         * `Opt.Some(Pair(s, p))` before Pair[String, Pt] exists) prints
         * with angle brackets: the clone would not parse. The next round
         * asks again with the type resolved. */
        if (!txt || has_placeholder(txt)) { arrfree(texts); iron_strbuf_free(&sb); return NULL; }
        arrput(texts, txt);
        iron_strbuf_appendf(&sb, "__");
        mangle_append(&sb, iron_type_for_mangling(t, arena));
    }
    const char *mangled = iron_arena_strdup(arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    if (!mangled) { arrfree(texts); return NULL; }
    for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) {
        if (g_insts[i].decl == decl && strcmp(g_insts[i].mangled, mangled) == 0) {
            arrfree(texts);
            return g_insts[i].mangled;
        }
    }
    Iron_Type **copy = (Iron_Type **)iron_arena_alloc(arena, sizeof(Iron_Type *) * (size_t)argc,
                                                      _Alignof(Iron_Type *));
    if (copy) memcpy(copy, args, sizeof(Iron_Type *) * (size_t)argc);
    GenInst gi = { decl, mangled, texts, copy, copy ? argc : 0, false, site };
    arrput(g_insts, gi);
    return mangled;
}

/* `text` with each instance's mangled name (`Bag__Int`) spelled as written
 * (`Bag[Int]`), for diagnostics; NULL when nothing changed. Longer names
 * first, so `Bag__Bag__Int` is not rewritten piecewise. */
const char *iron_generics_prettify(const char *text, Iron_Arena *arena) {
    if (!text || !strstr(text, "__")) return NULL;
    Iron_StrBuf cur = iron_strbuf_create(strlen(text) + 16);
    iron_strbuf_appendf(&cur, "%s", text);
    bool changed = false;
    for (;;) {
        ptrdiff_t pick = -1; size_t plen = 0;
        const char *hay = iron_strbuf_get(&cur);
        for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) {
            size_t l = strlen(g_insts[i].mangled);
            if (l > plen && strstr(hay, g_insts[i].mangled)) { pick = i; plen = l; }
        }
        if (pick < 0) break;
        GenInst *gi = &g_insts[pick];
        Iron_StrBuf disp = iron_strbuf_create(64);
        iron_strbuf_appendf(&disp, "%s[", decl_name(gi->decl));
        for (ptrdiff_t k = 0; k < arrlen(gi->arg_texts); k++)
            iron_strbuf_appendf(&disp, "%s%s", k ? ", " : "",
                                k < gi->arg_count ? iron_type_to_string(gi->arg_types[k], arena)
                                                  : gi->arg_texts[k]);
        iron_strbuf_appendf(&disp, "]");
        Iron_StrBuf next = iron_strbuf_create(cur.len + 16);
        const char *p = hay, *hit;
        while ((hit = strstr(p, gi->mangled)) != NULL) {
            iron_strbuf_appendf(&next, "%.*s%s", (int)(hit - p), p, iron_strbuf_get(&disp));
            p = hit + plen;
        }
        iron_strbuf_appendf(&next, "%s", p);
        iron_strbuf_free(&disp);
        iron_strbuf_free(&cur);
        cur = next;
        changed = true;
    }
    const char *r = changed ? iron_arena_strdup(arena, iron_strbuf_get(&cur), cur.len) : NULL;
    iron_strbuf_free(&cur);
    return r;
}

Iron_Node *iron_generics_instance_of(const char *mangled, Iron_Type ***out_args, int *out_argc) {
    if (!mangled) return NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) {
        if (strcmp(g_insts[i].mangled, mangled) != 0) continue;
        if (out_args) *out_args = g_insts[i].arg_types;
        if (out_argc) *out_argc = g_insts[i].arg_count;
        return g_insts[i].decl;
    }
    return NULL;
}

const char *const *iron_generics_argument_texts(const char *mangled, int *count) {
    *count = 0;
    if (!mangled || !strstr(mangled, "__")) return NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) {
        if (strcmp(g_insts[i].mangled, mangled) != 0) continue;
        *count = (int)arrlen(g_insts[i].arg_texts);
        return g_insts[i].arg_texts;
    }
    return NULL;
}

/* ── Cloning ────────────────────────────────────────────────────────────── */

static bool is_param_name(Iron_Node **gps, int n, const char *v, int *idx) {
    for (int i = 0; i < n; i++) {
        Iron_Ident *gp = (Iron_Ident *)gps[i];
        if (gp && gp->name && v && strcmp(gp->name, v) == 0) { *idx = i; return true; }
    }
    return false;
}

/* Rewrite the printed template: the declaration's own name (the first
 * identifier after `object` / `func`) becomes the mangled name and loses
 * its `[...]` parameter list; every other identifier token naming a type
 * parameter becomes that argument's source text. */
static char *rewrite_template(const char *src, GenInst *gi, Iron_Arena *arena,
                              Iron_DiagList *diags) {
    Iron_DiagList scratch = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(src, "<generic>", arena, &scratch);
    Iron_Token *toks = iron_lex_all(&lexer);
    int nt = (int)arrlen(toks);

    size_t srclen = strlen(src);
    size_t *line_start = NULL;
    arrput(line_start, 0);
    for (size_t i = 0; i < srclen; i++)
        if (src[i] == '\n') arrput(line_start, i + 1);

    const char *name = decl_name(gi->decl);
    Iron_Node **gps = decl_generic_params(gi->decl);
    int ngp = decl_generic_count(gi->decl);
    bool header_done = false;

    bool invalid = false;
    Iron_StrBuf out = iron_strbuf_create(srclen + 256);
    size_t cursor = 0;
    for (int i = 0; i < nt; i++) {
        Iron_Token *t = &toks[i];
        if (t->kind == IRON_TOK_INTERP_STRING && t->line > 0 &&
            (ptrdiff_t)t->line <= arrlen(line_start) && t->len > 0) {
            /* `"{T.name()}"`: a type parameter inside an interpolation is
             * part of the string token, and was left as `T` (#455). */
            size_t off = line_start[t->line - 1] + (t->col > 0 ? t->col - 1 : 0);
            size_t end = off + t->len;
            if (end > srclen) end = srclen;
            int depth = 0;
            for (size_t k = off; k < end; k++) {
                char ch = src[k];
                if (ch == '\\') { k++; continue; }
                if (ch == '{') { depth++; continue; }
                if (ch == '}') { if (depth > 0) depth--; continue; }
                if (depth == 0) continue;
                if (!(isalpha((unsigned char)ch) || ch == '_')) continue;
                if (k > 0 && (isalnum((unsigned char)src[k - 1]) || src[k - 1] == '_' ||
                              src[k - 1] == '.'))
                    continue;
                size_t e = k;
                while (e < end && (isalnum((unsigned char)src[e]) || src[e] == '_')) e++;
                char word[128];
                size_t wl = e - k;
                if (wl < sizeof(word)) {
                    memcpy(word, src + k, wl);
                    word[wl] = '\0';
                    int pidx = -1;
                    if (is_param_name(gps, ngp, word, &pidx)) {
                        iron_strbuf_appendf(&out, "%.*s%s", (int)(k - cursor), src + cursor,
                                            gi->arg_texts[pidx]);
                        cursor = e;
                    }
                }
                k = e - 1;
            }
            continue;
        }
        if (t->kind != IRON_TOK_IDENTIFIER || !t->value) continue;
        if (t->line == 0 || (ptrdiff_t)t->line > arrlen(line_start)) continue;
        size_t off = line_start[t->line - 1] + (t->col > 0 ? t->col - 1 : 0);
        size_t vlen = strlen(t->value);
        if (off + vlen > srclen || strncmp(src + off, t->value, vlen) != 0) continue;

        int pidx = -1;
        /* The header: `object Name[` or `func name[`. */
        bool header = !header_done && strcmp(t->value, name) == 0 && i > 0 &&
            (toks[i - 1].kind == IRON_TOK_OBJECT || toks[i - 1].kind == IRON_TOK_FUNC);
        if (header) {
            header_done = true;
            iron_strbuf_appendf(&out, "%.*s%s", (int)(off - cursor), src + cursor, gi->mangled);
            cursor = off + vlen;
            if (i + 1 < nt && toks[i + 1].kind == IRON_TOK_LBRACKET) {
                int depth = 0, j = i + 1;
                for (; j < nt; j++) {
                    if (toks[j].kind == IRON_TOK_LBRACKET) depth++;
                    else if (toks[j].kind == IRON_TOK_RBRACKET && --depth == 0) break;
                }
                if (j < nt && toks[j].line > 0 && (ptrdiff_t)toks[j].line <= arrlen(line_start)) {
                    size_t rb = line_start[toks[j].line - 1] +
                                (toks[j].col > 0 ? toks[j].col - 1 : 0);
                    if (rb < srclen && src[rb] == ']') cursor = rb + 1;
                    i = j;
                }
            }
            continue;
        }
        if (is_param_name(gps, ngp, t->value, &pidx)) {
            /* The '?' in T? belongs to the whole substitution. Appending
             * it to a function changes the result type instead (#1643). */
            bool optional = src[off + vlen] == '?' && pidx < gi->arg_count;
            Iron_Type *arg = optional ? gi->arg_types[pidx] : NULL;
            if (arg && arg->kind == IRON_TYPE_NULLABLE) {
                Iron_StrBuf msg = iron_strbuf_create(128);
                iron_strbuf_appendf(&msg,
                    "cannot form %s? in '%s' because %s is already optional ('%s')",
                    t->value, name, t->value, iron_type_to_string(arg, arena));
                iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_TYPE_MISMATCH,
                               gi->site, iron_arena_strdup(arena, iron_strbuf_get(&msg), msg.len),
                               "use a non-optional type argument");
                iron_strbuf_free(&msg);
                invalid = true;
                break;
            }
            bool prefix = arg && (arg->kind == IRON_TYPE_FUNC || arg->kind == IRON_TYPE_PTR);
            iron_strbuf_appendf(&out, "%.*s%s%s", (int)(off - cursor), src + cursor,
                                prefix ? "?" : "", gi->arg_texts[pidx]);
            cursor = off + vlen + (prefix ? 1 : 0);
        }
    }
    iron_strbuf_appendf(&out, "%s", src + cursor);
    char *result = invalid ? NULL : iron_arena_strdup(arena, iron_strbuf_get(&out), out.len);
    iron_strbuf_free(&out);
    arrfree(line_start);
    arrfree(toks);
    iron_diaglist_free(&scratch);
    return result;
}

/* ── Instance spans (#594) ──────────────────────────────────────────────── */

/* The instance is parsed from the printed template, laid out unlike the
 * source, so its spans named lines of the template's file that hold other
 * code. The printed tree has the template's shape: walk both in the same
 * order and give each instance node its template node's span. Type
 * annotations are left out of the walk (an argument such as Pair[Int, T]
 * has more nodes than the parameter it replaces). */
typedef struct { Iron_Node **nodes; } SpanCollect;

static bool span_collect_visit(Iron_Visitor *v, Iron_Node *n) {
    if (!n || n->kind == IRON_NODE_TYPE_ANNOTATION) return false;
    SpanCollect *c = (SpanCollect *)v->ctx;
    arrput(c->nodes, n);
    return true;
}

static void collect_nodes(Iron_Node *root, SpanCollect *c) {
    Iron_Visitor v = { .ctx = c, .visit_node = span_collect_visit, .post_visit = NULL };
    iron_ast_walk(root, &v);
}

static void set_spans(Iron_Node *root, Iron_Span sp) {
    SpanCollect c = { NULL };
    collect_nodes(root, &c);
    for (ptrdiff_t i = 0; i < arrlen(c.nodes); i++) c.nodes[i]->span = sp;
    arrfree(c.nodes);
}

/* Takes a declaration's own generic parameters out of its collected nodes:
 * the instance of `func id[T](v: T)` is printed without `[T]`. */
static void drop_generic_params(SpanCollect *c, Iron_Node *decl) {
    Iron_Node **params = NULL;
    int count = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((Iron_FuncDecl *)decl)->generic_params;
        count = ((Iron_FuncDecl *)decl)->generic_param_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        params = ((Iron_MethodDecl *)decl)->generic_params;
        count = ((Iron_MethodDecl *)decl)->generic_param_count;
    } else if (decl->kind == IRON_NODE_OBJECT_DECL) {
        params = ((Iron_ObjectDecl *)decl)->generic_params;
        count = ((Iron_ObjectDecl *)decl)->generic_param_count;
    }
    for (int i = 0; i < count; i++) {
        for (ptrdiff_t k = 0; k < arrlen(c->nodes); k++) {
            if (c->nodes[k] == params[i]) { arrdel(c->nodes, k); break; }
        }
    }
}

/* A function whose value matches were rewritten into statements keeps its
 * body as written (source_body, match_value.c), and that is what the
 * instance was printed from: exchange the two for the walk, and back. */
static bool written_body_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    Iron_Node **body = NULL, **written = NULL;
    if (n->kind == IRON_NODE_FUNC_DECL) {
        body = &((Iron_FuncDecl *)n)->body;
        written = &((Iron_FuncDecl *)n)->source_body;
    } else if (n->kind == IRON_NODE_METHOD_DECL) {
        body = &((Iron_MethodDecl *)n)->body;
        written = &((Iron_MethodDecl *)n)->source_body;
    } else {
        return true;
    }
    if (*written) {
        Iron_Node *t = *body;
        *body = *written;
        *written = t;
    }
    return false;
}

static void exchange_written_bodies(Iron_Node *root) {
    Iron_Visitor v = { .ctx = NULL, .visit_node = written_body_visit, .post_visit = NULL };
    iron_ast_walk(root, &v);
}

static void copy_spans(Iron_Node *inst, Iron_Node *tmpl) {
    SpanCollect a = { NULL }, b = { NULL };
    collect_nodes(inst, &a);
    exchange_written_bodies(tmpl);
    collect_nodes(tmpl, &b);
    exchange_written_bodies(tmpl);
    /* The template's `[T]` has no node in the instance: without this every
     * statement of a generic function's instance took the declaration's
     * line, and a debugger stepped through it on one line (#722). */
    if (arrlen(a.nodes) != arrlen(b.nodes)) drop_generic_params(&b, tmpl);
    bool same = arrlen(a.nodes) == arrlen(b.nodes);
    for (ptrdiff_t i = 0; same && i < arrlen(a.nodes); i++)
        same = a.nodes[i]->kind == b.nodes[i]->kind;
    if (same) {
        for (ptrdiff_t i = 0; i < arrlen(a.nodes); i++) a.nodes[i]->span = b.nodes[i]->span;
    } else {
        /* the shapes differ: the declaration's own line is still right */
        for (ptrdiff_t i = 0; i < arrlen(a.nodes); i++) a.nodes[i]->span = tmpl->span;
    }
    arrfree(a.nodes);
    arrfree(b.nodes);
}

static bool same_member(Iron_MethodDecl *x, Iron_MethodDecl *y) {
    if (x->is_init != y->is_init || x->is_drop != y->is_drop || x->is_copy != y->is_copy ||
        x->is_synth_accessor != y->is_synth_accessor)
        return false;
    if (x->is_drop || x->is_copy) return true;
    return x->method_name && y->method_name && strcmp(x->method_name, y->method_name) == 0;
}

/* The template declaration an instance declaration was printed from. */
static Iron_Node *template_of(Iron_Program *program, GenInst *gi, Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL && gi->decl->kind == IRON_NODE_FUNC_DECL) return gi->decl;
    if (d->kind == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        return (!od->is_patch && gi->decl->kind == IRON_NODE_OBJECT_DECL) ? gi->decl : NULL;
    }
    if (d->kind != IRON_NODE_METHOD_DECL) return NULL;
    Iron_MethodDecl *md = (Iron_MethodDecl *)d;
    /* A generic method is printed alone (in its `patch object`), and its
     * instance is named after its type arguments: the one method there. */
    if (gi->decl->kind == IRON_NODE_METHOD_DECL) return gi->decl;
    if (gi->decl->kind != IRON_NODE_OBJECT_DECL) return NULL;
    const char *oname = ((Iron_ObjectDecl *)gi->decl)->name;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *t = program->decls[i];
        if (!t || t->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *tm = (Iron_MethodDecl *)t;
        if (tm->type_name && strcmp(tm->type_name, oname) == 0 && same_member(md, tm)) return t;
    }
    return NULL;
}

/* Is `name` an interface that the stub of a library declares? */
static bool names_library_interface(const Iron_Program *program, const char *name) {
    for (int i = 0; name && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_INTERFACE_DECL && ((const Iron_InterfaceDecl *)d)->name &&
            strcmp(((const Iron_InterfaceDecl *)d)->name, name) == 0)
            return iron_origin_is_library_stub(d->span.filename);
    }
    return false;
}

/* An instance the program makes of a generic object of a library is a type
 * the library's archive was built without, as a type the program declares
 * is (E0339, #1625): it does not implement the library's interfaces. It
 * keeps the methods. */
static void drop_library_interfaces(const Iron_Program *program, Iron_ObjectDecl *od) {
    int own = od->own_implements_count, w = 0;
    for (int i = 0; i < od->implements_count; i++) {
        if (names_library_interface(program, od->implements_names[i])) {
            if (i < own) od->own_implements_count--;
            continue;
        }
        od->implements_names[w] = od->implements_names[i];
        if (od->implements_spans && i < own) od->implements_spans[w] = od->implements_spans[i];
        w++;
    }
    od->implements_count = w;
}

bool iron_generics_library_implementor(const Iron_ObjectDecl *od, const char *iface) {
    if (!od || !iface || !iron_origin_is_library_stub(od->span.filename)) return false;
    const Iron_Node *t = iron_generics_instance_of(od->name, NULL, NULL);
    if (!t || t->kind != IRON_NODE_OBJECT_DECL) return false;
    const Iron_ObjectDecl *tod = (const Iron_ObjectDecl *)t;
    for (int i = 0; i < tod->implements_count; i++)
        if (tod->implements_names[i] && strcmp(tod->implements_names[i], iface) == 0) return true;
    return false;
}

static int materialize_one(Iron_Program *program, GenInst *gi, Iron_Arena *arena,
                           Iron_DiagList *diags) {
    /* An interface's tag set and an inferred global can require a concrete
     * object in the stub. Reuse only an instance from this very stub: a
     * user declaration with the same mangled name is still a duplicate. */
    if (gi->decl->kind == IRON_NODE_OBJECT_DECL &&
        iron_origin_is_library_stub(gi->decl->span.filename)) {
        for (int i = 0; i < program->decl_count; i++) {
            Iron_Node *d = program->decls[i];
            if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)d;
            if (o->is_generic_instance && !o->is_patch && o->name && o->span.filename &&
                !strcmp(o->span.filename, gi->decl->span.filename) && !strcmp(o->name, gi->mangled))
                return 0;
        }
    }
    /* Print the template (for an object, together with its methods and
     * patches, which the printer folds back into the object body). */
    Iron_Program tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.kind = IRON_NODE_PROGRAM;
    Iron_Node **decls = NULL;
    arrput(decls, gi->decl);
    if (gi->decl->kind == IRON_NODE_OBJECT_DECL) {
        const char *oname = ((Iron_ObjectDecl *)gi->decl)->name;
        for (int i = 0; i < program->decl_count; i++) {
            Iron_Node *d = program->decls[i];
            if (!d || d == gi->decl || d->kind != IRON_NODE_METHOD_DECL) continue;
            Iron_MethodDecl *md = (Iron_MethodDecl *)d;
            /* The accessors of pub fields are synthesized again when the
             * instance is parsed: printed, they collided with those
             * (E0237), and the getter's retrofitted tiers printed as
             * `readonly pure` (E0245). */
            if (md->is_synth_accessor) continue;
            if (md->type_name && strcmp(md->type_name, oname) == 0) arrput(decls, d);
        }
    }
    if (gi->decl->kind == IRON_NODE_METHOD_DECL &&
        ((Iron_MethodDecl *)gi->decl)->is_receiver_form) {
        /* A generic method or static function is printed inside
         * `patch object T { ... }` so the instance belongs to the same
         * type. */
        Iron_ObjectDecl *patch = ARENA_ALLOC(arena, Iron_ObjectDecl);
        if (!patch) { arrfree(decls); return 0; }
        memset(patch, 0, sizeof(*patch));
        patch->kind = IRON_NODE_OBJECT_DECL;
        patch->span = gi->decl->span;
        patch->is_patch = true;
        patch->name = ((Iron_MethodDecl *)gi->decl)->type_name;
        patch->target_type_name = patch->name;
        arrfree(decls);
        decls = NULL;
        arrput(decls, (Iron_Node *)patch);
        arrput(decls, gi->decl);
    }
    tmp.decls = decls;
    tmp.decl_count = (int)arrlen(decls);
    char *printed = iron_print_ast((Iron_Node *)&tmp, NULL, arena);
    arrfree(decls);
    if (!printed) return 0;

    char *body = rewrite_template(printed, gi, arena, diags);
    if (!body) return 0;

    /* Instances keep the template's file so visibility and stdlib
     * classification treat them as that file's code. */
    const char *file = gi->decl->span.filename ? gi->decl->span.filename : "<generic>";
    /* The printed template starts with its documentation and directive
     * lines: the declaration itself must still land on its own line. */
    uint32_t lead = 0;
    for (const char *c = body; c[0] == '/' && c[1] == '/'; lead++) {
        const char *nl = strchr(c, '\n');
        if (!nl) break;
        c = nl + 1;
    }
    uint32_t first_line = gi->decl->span.line > 0 ? gi->decl->span.line : 1;
    first_line = first_line > lead ? first_line - lead : 1;
    Iron_StrBuf sb = iron_strbuf_create(strlen(body) + 128);
    iron_strbuf_appendf(&sb, IRON_FILE_MARKER_OPEN "%s\" @line: %u\n%s\n", file,
                        first_line, body);
    char *snippet = iron_arena_strdup(arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    if (!snippet) return 0;

    Iron_Lexer lexer = iron_lexer_create(snippet, file, arena, diags);
    /* Line 1 is the marker written above; the instance starts on line 2. */
    iron_lexer_set_user_start_line(&lexer, 2);
    Iron_Token *tokens = iron_lex_all(&lexer);
    int token_count = (int)arrlen(tokens);
    Iron_Parser parser = iron_parser_create(tokens, token_count, snippet, file,
                                            arena, diags);
    parser.quiet_hints = true;  /* reported on the original */
    parser.generic_instance = true;
    parser.want_text = program->texts != NULL;
    Iron_Node *ast = iron_parse(&parser);
    arrfree(tokens);
    if (!ast || ast->kind != IRON_NODE_PROGRAM) return 0;
    Iron_Program *sub = (Iron_Program *)ast;
    if (sub->texts) {
        const char *of = gi->decl->kind == IRON_NODE_OBJECT_DECL ? ((Iron_ObjectDecl *)gi->decl)->name
                       : gi->decl->kind == IRON_NODE_METHOD_DECL
                             ? ((Iron_MethodDecl *)gi->decl)->method_name
                       : gi->decl->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)gi->decl)->name
                       : gi->decl->kind == IRON_NODE_ENUM_DECL ? ((Iron_EnumDecl *)gi->decl)->name
                                                               : NULL;
        for (Iron_DeclText *x = sub->texts; of && x; x = x->next)
            x->of = iron_name_hash(of, strlen(of));
        program->last_text->next = sub->texts;
        program->last_text = sub->last_text;
    }
    for (int i = 0; i < sub->decl_count; i++) {
        Iron_Node *d = sub->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) ((Iron_ObjectDecl *)d)->is_generic_instance = true;
        if (d->kind == IRON_NODE_FUNC_DECL) ((Iron_FuncDecl *)d)->is_generic_instance = true;
        if (d->kind == IRON_NODE_METHOD_DECL) ((Iron_MethodDecl *)d)->is_generic_instance = true;
        Iron_Node *t = template_of(program, gi, d);
        if (t) copy_spans(d, t);
        else set_spans(d, gi->decl->span);
        if (d->kind == IRON_NODE_OBJECT_DECL && !((Iron_ObjectDecl *)d)->is_patch &&
            iron_origin_is_library_stub(d->span.filename))
            drop_library_interfaces(program, (Iron_ObjectDecl *)d);
        /* An instance of a template whose body was set aside has an empty
         * body too: it is elided as well (stdlib_reach.h). */
        if (iron_decl_body_elided(t ? t : gi->decl)) iron_decl_set_body_elided(d);
        arrput(program->decls, d);
        program->decl_count++;
    }
    return 1;
}

int iron_generics_materialize(Iron_Program *program, Iron_Arena *arena,
                              Iron_DiagList *diags) {
    int added = 0;
    for (ptrdiff_t i = 0; i < arrlen(g_insts); i++) {
        if (g_insts[i].materialized) continue;
        g_insts[i].materialized = true;
        added += materialize_one(program, &g_insts[i], arena, diags);
    }
    return added;
}

void iron_generics_drop_templates(Iron_Program *program, Iron_Scope *scope, Iron_Arena *arena) {
    /* Mark first: a method is a template through its object, which must
     * still be in the program when the method is classified. */
    bool *drop = (bool *)calloc((size_t)(program->decl_count > 0 ? program->decl_count : 1),
                                sizeof(bool));
    if (!drop) return;
    Iron_ObjectIndex *index = iron_object_index_new(program->decls, program->decl_count);
    for (int i = 0; i < program->decl_count; i++)
        drop[i] = program->decls[i] && iron_generics_is_template(index, program->decls[i]);
    iron_object_index_free(index);
    int count = 0;
    for (int i = 0; i < program->decl_count; i++) count += drop[i];
    program->generic_templates = count ? iron_arena_alloc(arena, (size_t)count * sizeof(Iron_Node *),
                                                           _Alignof(Iron_Node *)) : NULL;
    if (count && !program->generic_templates) iron_oom_abort("generic templates");
    program->generic_template_count = 0;
    int w = 0;
    for (int i = 0; i < program->decl_count; i++) {
        if (drop[i]) {
            Iron_Node *d = program->decls[i];
            program->generic_templates[program->generic_template_count++] = d;
            if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL)
                iron_resolve_template_bindings(d, scope, arena);
            continue;
        }
        program->decls[w++] = program->decls[i];
    }
    free(drop);
    if (program->generic_template_count) {
        /* The template's capture set is symbolic. Concrete capture diagnostics
         * come from the ordinary analysis of each materialized instance. */
        Iron_Program templates = { .decls = program->generic_templates,
                                   .decl_count = program->generic_template_count };
        Iron_DiagList deferred = iron_diaglist_create();
        iron_capture_analyze(&templates, scope, arena, &deferred, NULL);
        iron_diaglist_free(&deferred);
    }
    program->decl_count = w;
    if (program->decls) arrsetlen(program->decls, w);
}

/* ── The name of a generic function used as a value (#1936) ───────────────
 *
 * A function value is one function, and nothing instantiates a generic one
 * from the place its name is used in: where the type is written out
 * (`val f: func([String]) -> Int = count`) the type checker refuses it.
 * Where the place takes its type from the value (`val f = count`, `[count]`)
 * or from other arguments (`via_any(count, ys)`, `xs.map(id)`) the name was
 * accepted and the C named a function that was never made. */
typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    const Iron_Node *callee;   /* the name the last call visited calls */
} GenericValueWalk;

static bool error_reported_at(const Iron_DiagList *diags, Iron_Span at) {
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        if (d->level == IRON_DIAG_ERROR && d->span.line == at.line && d->span.col == at.col &&
            d->span.filename && at.filename && strcmp(d->span.filename, at.filename) == 0)
            return true;
    }
    return false;
}

static bool generic_value_visit(Iron_Visitor *v, Iron_Node *n) {
    GenericValueWalk *w = (GenericValueWalk *)v->ctx;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((Iron_CallExpr *)n)->callee;
        while (callee && callee->kind == IRON_NODE_INDEX)   /* f[Int](x) */
            callee = ((const Iron_IndexExpr *)callee)->object;
        w->callee = callee;
        return true;
    }
    if (n->kind != IRON_NODE_IDENT || n == w->callee) return true;
    const Iron_Ident *id = (const Iron_Ident *)n;
    const Iron_Symbol *sym = id->resolved_sym;
    if (!id->name || !sym || sym->sym_kind != IRON_SYM_FUNCTION || !sym->decl_node ||
        sym->decl_node->kind != IRON_NODE_FUNC_DECL)
        return true;
    const Iron_FuncDecl *fd = (const Iron_FuncDecl *)sym->decl_node;
    if (fd->generic_param_count <= 0 || error_reported_at(w->diags, n->span)) return true;
    Iron_StrBuf msg = iron_strbuf_create(128), help = iron_strbuf_create(160);
    Iron_StrBuf typed = iron_strbuf_create(32), names = iron_strbuf_create(32);
    for (int i = 0; i < fd->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)fd->params[i];
        const char *pn = p && p->name ? p->name : "x";
        iron_strbuf_appendf(&typed, "%s%s: ...", i ? ", " : "", pn);
        iron_strbuf_appendf(&names, "%s%s", i ? ", " : "", pn);
    }
    iron_strbuf_appendf(&msg, "'%s' is a generic function and has no value: a function value has one type, "
                              "and nothing chooses the type arguments here", id->name);
    iron_strbuf_appendf(&help, "call it in a lambda whose parameters have written types: "
                               "`func(%s) -> ... { return %s(%s) }`",
                        iron_strbuf_get(&typed), id->name,
                        iron_strbuf_get(&names));
    iron_diag_emit(w->diags, w->arena, IRON_DIAG_ERROR, IRON_ERR_TYPE_MISMATCH, n->span,
                   iron_arena_strdup(w->arena, iron_strbuf_get(&msg), msg.len),
                   iron_arena_strdup(w->arena, iron_strbuf_get(&help), help.len));
    iron_strbuf_free(&msg);
    iron_strbuf_free(&help);
    iron_strbuf_free(&typed);
    iron_strbuf_free(&names);
    return true;
}

void iron_generics_check_values(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program || !diags) return;
    GenericValueWalk w = { arena, diags, NULL };
    Iron_Visitor v = { .ctx = &w, .visit_node = generic_value_visit, .post_visit = NULL };
    for (int i = 0; i < program->decl_count; i++)
        if (!iron_check_reuse_skip(program->decls[i], diags)) iron_ast_walk(program->decls[i], &v);
    (void)iron_check_reuse_skip(NULL, diags);
}
