/* borrow_stub.c — stamps and summaries in library stubs (#965). */
#include "analyzer/borrow_stub.h"

#include "analyzer/types.h"
#include "analyzer/scope.h"
#include "analyzer/borrow_lent.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/caps.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool iron_borrow_is_library_stub(const char *filename) {
    return iron_origin_is_library_stub(filename);
}

bool iron_borrow_stub_unreadable(const char *filename) {
    return iron_borrow_is_library_stub(filename) &&
           iron_stub_borrow_version(filename) > IRON_STUB_BORROW_VERSION;
}

/* ── The closures of a library (#3712) ──────────────────────────────────────── */

static bool names_function(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 16) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:     return true;
        case IRON_TYPE_NULLABLE: return names_function(t->nullable.inner, depth + 1);
        case IRON_TYPE_RC:       return names_function(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return names_function(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:      return names_function(t->ptr.pointee, depth + 1);
        case IRON_TYPE_ARRAY:    return names_function(t->array.elem, depth + 1);
        case IRON_TYPE_VIEW:     return names_function(t->view.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (names_function(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT:
            return names_function(t->object.elem, depth + 1) || names_function(t->object.elem2, depth + 1);
        default: return false;
    }
}

/* Does the declaration name a function type, in its signature or in what it
 * holds? (The types it names are declared too.) */
static bool decl_names_function(const Iron_Node *d) {
    Iron_Node *const *params = NULL;
    int count = 0;
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL: {
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
            if (names_function(fd->resolved_return_type, 0)) return true;
            params = fd->params; count = fd->param_count;
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
            if (names_function(md->resolved_return_type, 0)) return true;
            params = md->params; count = md->param_count;
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int i = 0; i < id->method_count; i++)
                if (id->method_sigs[i] && decl_names_function(id->method_sigs[i])) return true;
            return false;
        }
        case IRON_NODE_OBJECT_DECL: {
            const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
            for (int i = 0; i < od->field_count; i++)
                if (od->fields[i] && names_function(((const Iron_Field *)od->fields[i])->resolved_type, 0)) return true;
            return false;
        }
        case IRON_NODE_ENUM_DECL: {
            /* (A payload is known by its annotation: any may hold one.) */
            const Iron_EnumDecl *ed = (const Iron_EnumDecl *)d;
            for (int i = 0; i < ed->variant_count; i++)
                if (ed->variants[i] && ((const Iron_EnumVariant *)ed->variants[i])->payload_count > 0) return true;
            return false;
        }
        case IRON_NODE_VAL_DECL: return names_function(((const Iron_ValDecl *)d)->declared_type, 0);
        case IRON_NODE_VAR_DECL: return names_function(((const Iron_VarDecl *)d)->declared_type, 0);
        default: return false;
    }
    for (int i = 0; i < count; i++)
        if (params[i] && names_function(((const Iron_Param *)params[i])->resolved_type, 0)) return true;
    return false;
}

Iron_StubClosure iron_borrow_stub_closure(const Iron_Node *d) {
    if (!d || !d->span.filename || !iron_borrow_is_library_stub(d->span.filename)) return IRON_STUB_NO_CLOSURE;
    int version = iron_stub_borrow_version(d->span.filename);
    if (version < IRON_STUB_CLOSURES_FORMAT || version > IRON_STUB_BORROW_VERSION)
        return decl_names_function(d) ? IRON_STUB_ANY_CLOSURE : IRON_STUB_NO_CLOSURE;
    const Iron_FuncDecl *fd = d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
    if (!fd || !fd->name || strncmp(fd->name, IRON_STUB_CLOSURE, sizeof(IRON_STUB_CLOSURE) - 1) != 0)
        return IRON_STUB_NO_CLOSURE;
    for (int i = 0; i < fd->param_count; i++) {
        const Iron_Type *t = fd->params[i] ? ((const Iron_Param *)fd->params[i])->resolved_type : NULL;
        if (!t || t->kind == IRON_TYPE_ERROR || (i == 0 && t->kind != IRON_TYPE_FUNC)) return IRON_STUB_ANY_CLOSURE;
    }
    return fd->param_count > 1 ? IRON_STUB_ONE_CLOSURE : IRON_STUB_ANY_CLOSURE;
}

const Iron_Type *iron_borrow_stub_capture(const Iron_Node *d, int i, bool *var, bool *heap) {
    const Iron_Param *p = (const Iron_Param *)((const Iron_FuncDecl *)d)->params[i + 1];
    *var = p->is_var;
    *heap = p->name && strncmp(p->name, "heap", 4) == 0;
    return p->resolved_type;
}

int iron_borrow_stub_held(const Iron_Program *program, const char *name, int at, const Iron_Type **out) {
    static const size_t len = sizeof(IRON_STUB_HELD) - 1;
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = at; name && i < total; i++) {
        const Iron_Node *d = program->decls[i];
        const Iron_FuncDecl *fd = d && d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
        if (!fd || !fd->name || strncmp(fd->name, IRON_STUB_HELD, len) != 0 ||
            !iron_origin_is_stub_changes_types(d->span.filename, fd->name))
            continue;
        const Iron_Param *p = fd->param_count > 0 ? (const Iron_Param *)fd->params[0] : NULL;
        if (!p || !p->name || strcmp(p->name + 1, name) != 0) continue;
        const Iron_Type *t = fd->param_count == 1 ? p->resolved_type : NULL;
        *out = t && t->kind != IRON_TYPE_ERROR ? t : NULL;
        return i + 1;
    }
    return -1;
}

bool iron_borrow_stub_held_unsaid(const Iron_Program *program) {
    for (int i = 0; program && i < program->decl_count + program->prelude_decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->span.filename && iron_borrow_is_library_stub(d->span.filename) &&
            (iron_stub_borrow_version(d->span.filename) < IRON_STUB_HELD_FORMAT ||
             iron_stub_borrow_version(d->span.filename) > IRON_STUB_BORROW_VERSION))
            return true;
    }
    return false;
}

/* ── Reading ─────────────────────────────────────────────────────────────── */

static const Iron_Directive *decl_directives(const Iron_Node *d, int *count) {
    if (d && d->kind == IRON_NODE_FUNC_DECL) {
        *count = ((const Iron_FuncDecl *)d)->directive_count;
        return ((const Iron_FuncDecl *)d)->directives;
    }
    if (d && d->kind == IRON_NODE_METHOD_DECL) {
        *count = ((const Iron_MethodDecl *)d)->directive_count;
        return ((const Iron_MethodDecl *)d)->directives;
    }
    if (d && d->kind == IRON_NODE_OBJECT_DECL) {
        *count = ((const Iron_ObjectDecl *)d)->directive_count;
        return ((const Iron_ObjectDecl *)d)->directives;
    }
    if (d && d->kind == IRON_NODE_VAL_DECL) {
        *count = ((const Iron_ValDecl *)d)->directive_count;
        return ((const Iron_ValDecl *)d)->directives;
    }
    if (d && d->kind == IRON_NODE_VAR_DECL) {
        *count = ((const Iron_VarDecl *)d)->directive_count;
        return ((const Iron_VarDecl *)d)->directives;
    }
    *count = 0;
    return NULL;
}

/* The text after `stamp` of an `//iron:` directive, or NULL when the
 * directive is another one. */
static const char *stamp_text(const Iron_Directive *d) {
    if (!d->key || strcmp(d->key, "iron") != 0 || !d->value) return NULL;
    const char *v = d->value;
    if (strncmp(v, "stamp", 5) != 0) return NULL;
    if (v[5] != '\0' && v[5] != ' ' && v[5] != '\t') return NULL;
    return v + 5;
}

static bool is_blank(char c) { return c == ' ' || c == '\t'; }

/* `verified`, `vouched` or `unverified`, then ` full` on one that is not
 * `unverified`. */
static bool parse_stamp(const char *text, Iron_BorrowStamp *stamp, bool *full) {
    static const struct { const char *word; Iron_BorrowStamp stamp; } k_words[] = {
        { "verified",   IRON_BORROW_STAMP_VERIFIED },
        { "vouched",    IRON_BORROW_STAMP_VOUCHED },
        { "unverified", IRON_BORROW_STAMP_UNVERIFIED },
    };
    while (is_blank(*text)) text++;
    size_t len = 0;
    while (text[len] && !is_blank(text[len])) len++;
    bool found = false;
    for (size_t i = 0; i < sizeof(k_words) / sizeof(k_words[0]); i++) {
        if (strlen(k_words[i].word) == len && memcmp(text, k_words[i].word, len) == 0) {
            *stamp = k_words[i].stamp;
            found = true;
        }
    }
    if (!found) return false;
    text += len;
    while (is_blank(*text)) text++;
    *full = false;
    if (*text == '\0') return true;
    if (strncmp(text, "full", 4) != 0 || *stamp == IRON_BORROW_STAMP_UNVERIFIED) return false;
    text += 4;
    while (is_blank(*text)) text++;
    if (*text != '\0') return false;
    *full = true;
    return true;
}

static const char *const k_blocks[IRON_BORROW_STUB_BLOCKS] = { "drop", "copy", "hash", "equals" };

/* `drop verified full`: the block a stamp above an object is for, then the
 * stamp. The index into k_blocks, or -1. */
static int parse_block_stamp(const char *text, Iron_BorrowStamp *stamp, bool *full) {
    while (is_blank(*text)) text++;
    size_t len = 0;
    while (text[len] && !is_blank(text[len])) len++;
    for (int i = 0; i < IRON_BORROW_STUB_BLOCKS; i++) {
        if (strlen(k_blocks[i]) != len || memcmp(text, k_blocks[i], len) != 0) continue;
        return parse_stamp(text + len, stamp, full) ? i : -1;
    }
    return -1;
}

int iron_borrow_stub_blocks(const Iron_Node *decl,
                            Iron_BorrowStubBlock out[IRON_BORROW_STUB_BLOCKS]) {
    if (!decl || decl->kind != IRON_NODE_OBJECT_DECL || !iron_borrow_is_library_stub(decl->span.filename))
        return 0;
    if (iron_borrow_stub_unreadable(decl->span.filename)) return 0;
    int version = iron_stub_borrow_version(decl->span.filename);
    if (version == 1) return -1;
    if (version < 1) return 0;
    int count = 0, n = 0;
    bool seen[IRON_BORROW_STUB_BLOCKS] = { false };
    const Iron_Directive *dirs = decl_directives(decl, &count);
    for (int i = 0; i < count; i++) {
        const char *text = stamp_text(&dirs[i]);
        if (!text || dirs[i].trailing) continue;
        Iron_BorrowStamp stamp;
        bool full;
        int b = parse_block_stamp(text, &stamp, &full);
        if (b < 0 || seen[b]) continue;   /* reported by iron_borrow_stub_check */
        seen[b] = true;
        out[n].block = k_blocks[b];
        out[n].stamp = stamp;
        out[n].full = full;
        n++;
    }
    return n;
}

bool iron_borrow_stub_stamp(const Iron_Node *decl, Iron_BorrowStamp *stamp, bool *full) {
    if (!decl || !iron_borrow_is_library_stub(decl->span.filename)) return false;
    if (decl->kind == IRON_NODE_OBJECT_DECL) return false;
    if (iron_borrow_stub_unreadable(decl->span.filename)) return false;
    int count = 0, stated = 0;
    const Iron_Directive *dirs = decl_directives(decl, &count);
    Iron_BorrowStamp found = IRON_BORROW_STAMP_FOREIGN;
    bool found_full = false;
    for (int i = 0; i < count; i++) {
        const char *text = stamp_text(&dirs[i]);
        if (!text || dirs[i].trailing) continue;
        if (!parse_stamp(text, &found, &found_full)) return false;
        stated++;
    }
    if (stated != 1) return false;
    *stamp = found;
    *full = found_full;
    return true;
}

bool iron_borrow_stub_states(const Iron_Node *decl) {
    return decl && iron_borrow_is_library_stub(decl->span.filename) &&
           !iron_borrow_stub_unreadable(decl->span.filename) &&
           iron_stub_borrow_version(decl->span.filename) >= 1;
}

static void stamp_error(Iron_Arena *arena, Iron_DiagList *diags, const Iron_Node *d,
                        uint32_t line, const char *message, const char *hint) {
    Iron_Span span = iron_span_make(d->span.filename, line, 1, line, 1);
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, span,
                   iron_arena_strdup(arena, message, strlen(message)), hint);
}

void iron_borrow_stub_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    int total = program->decl_count + program->prelude_decl_count;
    const char *warned[16];
    int warned_count = 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        const char *file = d->span.filename;
        if (iron_borrow_stub_unreadable(file)) {
            bool seen = false;
            for (int w = 0; w < warned_count; w++)
                if (strcmp(warned[w], file) == 0) seen = true;
            if (!seen) {
                if (warned_count < 16) warned[warned_count++] = file;
                char msg[512];
                snprintf(msg, sizeof(msg),
                         "`%s` states borrow format %d and this compiler reads up to %d: "
                         "the stamps and summaries of the library are not used",
                         file, iron_stub_borrow_version(file), IRON_STUB_BORROW_VERSION);
                Iron_Span span = iron_span_make(file, 1, 1, 1, 1);
                iron_diag_emit(diags, arena, IRON_DIAG_WARNING, IRON_WARN_UNKNOWN_IRON_HINT,
                               span, iron_arena_strdup(arena, msg, strlen(msg)),
                               "its functions are treated as foreign code; build with the "
                               "compiler that built the library to check calls into it");
            }
            continue;
        }
        int count = 0, stated = 0;
        bool block_seen[IRON_BORROW_STUB_BLOCKS] = { false };
        const Iron_Directive *dirs = decl_directives(d, &count);
        for (int k = 0; k < count; k++) {
            const char *text = stamp_text(&dirs[k]);
            if (!text || dirs[k].trailing) continue;
            if (!iron_borrow_is_library_stub(file)) {
                stamp_error(arena, diags, d, dirs[k].line,
                            "`//iron:stamp` outside a library stub",
                            "the compiler writes it in the `.iron-stub` of a library; a "
                            "function's stamp comes from checking its body");
                break;
            }
            Iron_BorrowStamp stamp;
            bool full;
            if (d->kind == IRON_NODE_OBJECT_DECL) {
                int b = parse_block_stamp(text, &stamp, &full);
                if (b < 0) {
                    char msg[256];
                    while (is_blank(*text)) text++;
                    snprintf(msg, sizeof(msg), "`//iron:stamp %.*s` is not the stamp of a block",
                             (int)(strlen(text) > 80 ? 80 : strlen(text)), text);
                    stamp_error(arena, diags, d, dirs[k].line, msg,
                                "above an object it is `drop`, `copy`, `hash` or `equals`, "
                                "then `verified`, `vouched` or `unverified`");
                    break;
                }
                if (block_seen[b]) {
                    stamp_error(arena, diags, d, dirs[k].line,
                                "`//iron:stamp` is stated twice for one block",
                                "keep one of them");
                    break;
                }
                block_seen[b] = true;
                continue;
            }
            if (!parse_stamp(text, &stamp, &full)) {
                char msg[256];
                while (is_blank(*text)) text++;
                snprintf(msg, sizeof(msg), "`//iron:stamp %.*s` is not a stamp",
                         (int)(strlen(text) > 80 ? 80 : strlen(text)), text);
                stamp_error(arena, diags, d, dirs[k].line, msg,
                            "a stamp is `verified`, `vouched` or `unverified`, with ` full` "
                            "after one of the first two");
                break;
            }
            if (++stated > 1) {
                stamp_error(arena, diags, d, dirs[k].line,
                            "`//iron:stamp` is stated twice for one declaration",
                            "keep one of them");
                break;
            }
        }
    }
}

/* ── Writing ─────────────────────────────────────────────────────────────── */

/* Whether everything the function can reach is verified too: the reach
 * pass decides it at the end of the borrow check (borrow_reach.c). */
static bool stub_fully_verified(const Iron_BorrowFunc *fn) {
    return fn->full;
}

/* The worst of the blocks joined so far. */
typedef struct {
    bool has, unverified, vouched, full;
} BlockJoin;

static void block_join(BlockJoin *j, const Iron_BorrowFunc *fn) {
    if (!j->has) { j->has = true; j->full = true; }
    if (fn->stamp == IRON_BORROW_STAMP_UNVERIFIED) j->unverified = true;
    if (fn->stamp == IRON_BORROW_STAMP_VOUCHED) j->vouched = true;
    if (!fn->full) j->full = false;
}

static void block_write(const BlockJoin *j, const char *block, const char *indent, FILE *out) {
    if (!j->has) return;
    fprintf(out, "%s//iron:stamp %s %s%s\n", indent, block,
            j->unverified ? "unverified" : j->vouched ? "vouched" : "verified",
            !j->unverified && j->full ? " full" : "");
}

typedef struct { const Iron_Type *key; int value; } TypeSeen;

/* The `drop` and `copy` blocks a value of type `t` may run that a consumer
 * of the stub cannot see for itself: those of `root`, and those of the
 * types reached from it, up to another public object, which states its
 * own. Blocks of other packages are units of the consumer's build too.
 * A pointer is not followed: a value that holds one does not run the
 * blocks of what it points to (`type_units` in borrow_reach.c). */
static void type_blocks(const Iron_BorrowResult *r, const Iron_Type *first,
                        const Iron_ObjectDecl *root, BlockJoin *drop, BlockJoin *copy,
                        TypeSeen **seen) {
    /* A list of types still to look at, not recursion, and a set that
     * grows: a type with many fields or a long chain of them is looked at
     * to the end. A stamp that left a block out would be a claim nobody
     * checked. */
    const Iron_Type **todo = NULL;
    #define INTO(x) do { const Iron_Type *x_ = (x);                          \
                         if (x_ && hmgeti(*seen, x_) < 0) {                  \
                             hmput(*seen, x_, 1);                            \
                             arrput(todo, x_);                               \
                         } } while (0)
    INTO(first);
    while (arrlen(todo) > 0) {
        const Iron_Type *t = arrpop(todo);
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: INTO(t->nullable.inner); break;
            case IRON_TYPE_RC:       INTO(t->rc.inner); break;
            case IRON_TYPE_WEAK_RC:  INTO(t->weak_rc.inner); break;
            case IRON_TYPE_ARRAY:    INTO(t->array.elem); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++) INTO(t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_ENUM:
                for (int i = 0; i < t->enu.type_arg_count; i++) INTO(t->enu.type_args[i]);
                if (t->enu.decl && t->enu.variant_payload_types) {
                    for (int i = 0; i < t->enu.decl->variant_count; i++) {
                        const Iron_EnumVariant *ev =
                            (const Iron_EnumVariant *)t->enu.decl->variants[i];
                        for (int k = 0; ev && t->enu.variant_payload_types[i] &&
                                        k < ev->payload_count; k++)
                            INTO(t->enu.variant_payload_types[i][k]);
                    }
                }
                break;
            case IRON_TYPE_OBJECT: {
                const Iron_ObjectDecl *od = t->object.decl;
                if (!od || !od->name) break;
                INTO(t->object.elem);
                INTO(t->object.elem2);
                if (od != root && od->is_pub) break;
                for (int i = 0; i < r->count; i++) {
                    const Iron_BorrowFunc *fn = &r->funcs[i];
                    if (fn->group != IRON_BORROW_GROUP_PACKAGE || !fn->decl ||
                        fn->decl->kind != IRON_NODE_METHOD_DECL)
                        continue;
                    const Iron_MethodDecl *md = (const Iron_MethodDecl *)fn->decl;
                    if (!md->type_name || strcmp(md->type_name, od->name) != 0) continue;
                    if (md->is_drop) block_join(drop, fn);
                    if (md->is_copy) block_join(copy, fn);
                }
                for (int i = 0; i < od->field_count; i++) {
                    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                    if (fd) INTO(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
                }
                break;
            }
            default: break;
        }
    }
    #undef INTO
    arrfree(todo);
}

static void writer_emit_object(const Iron_BorrowResult *r, const Iron_ObjectDecl *od,
                               const char *indent, FILE *out) {
    if (!od->name) return;
    BlockJoin drop = { 0 }, copy = { 0 }, hash = { 0 }, equals = { 0 };
    TypeSeen *seen = NULL;
    /* The object's own blocks and fields: the same walk as for a field of
     * its type, started inside it. */
    for (int i = 0; i < r->count; i++) {
        const Iron_BorrowFunc *fn = &r->funcs[i];
        if (fn->group != IRON_BORROW_GROUP_PACKAGE || !fn->decl ||
            fn->decl->kind != IRON_NODE_METHOD_DECL)
            continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)fn->decl;
        if (!md->type_name || strcmp(md->type_name, od->name) != 0) continue;
        if (md->is_drop) block_join(&drop, fn);
        else if (md->is_copy) block_join(&copy, fn);
        else if (!md->is_pub && !md->is_static && md->method_name) {
            if (strcmp(md->method_name, "hash") == 0) block_join(&hash, fn);
            if (strcmp(md->method_name, "equals") == 0) block_join(&equals, fn);
        }
    }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (fd)
            type_blocks(r, fd->resolved_type ? fd->resolved_type : fd->field_type_cached, od,
                        &drop, &copy, &seen);
    }
    hmfree(seen);
    block_write(&drop, "drop", indent, out);
    block_write(&copy, "copy", indent, out);
    block_write(&hash, "hash", indent, out);
    block_write(&equals, "equals", indent, out);
}

/* The capabilities the effects pass inferred (analyzer/caps.h), from
 * format 5: of a function, and of the blocks a value of an object runs.
 * A function of a stub that states none has every capability. */
static void caps_write(const Iron_Node *decl, const char *indent, FILE *out) {
    char list[96];
    if (decl->kind == IRON_NODE_OBJECT_DECL) {
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)decl;
        if (od->block_caps_known && od->block_caps)
            fprintf(out, "%s//iron:caps blocks %s\n", indent,
                    iron_caps_text(od->block_caps, list, sizeof(list)));
        return;
    }
    if (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL) return;
    bool known = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->caps_known
                                                   : ((const Iron_MethodDecl *)decl)->caps_known;
    uint8_t caps = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->caps
                                                     : ((const Iron_MethodDecl *)decl)->caps;
    if (known) fprintf(out, "%s//iron:caps %s\n", indent, iron_caps_text(caps, list, sizeof(list)));
}

/* What the writer keeps while one stub is printed. */
typedef struct { const Iron_Node *key; char value; } DeclSet;
typedef struct { const Iron_Node *key; int value; } FuncAt;
typedef struct {
    const Iron_BorrowResult *result;
    DeclSet                 *decls;    /* the declarations the check saw */
    FuncAt                  *funcs;    /* and where a function is in `result` */
    const char             **types;    /* stb_ds: the types the lists name */
    Iron_BorrowReads        *reads;    /* what a function reads through a global */
    Iron_Arena               arena;
    bool                     no_stamps;
} StubWriter;

/* `//iron:clashes TEXT`, in parts of one line each when it is long: the
 * lexer keeps 8 KB of a comment. `1/3 TEXT`: the first of three. Cut at a
 * space that is in no type (`{shared Cell}`), so that each part names whole
 * types (stub_private_scan). */
#define CLASHES_PART 7000

static size_t clashes_cut(const char *s) {
    size_t cut = 0;
    int braces = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '{') braces++;
        else if (s[i] == '}') braces--;
        else if (s[i] == ' ' && braces == 0) {
            if (i > CLASHES_PART && cut) return cut;
            cut = i;
        }
    }
    return strlen(s) > CLASHES_PART && cut ? cut : strlen(s);
}

static void clashes_write(const char *text, const char *indent, FILE *out) {
    int parts = 0;
    for (const char *s = text; *s; parts++) {
        s += clashes_cut(s);
        while (*s == ' ') s++;
    }
    if (parts < 2) {
        fprintf(out, "%s//iron:clashes %s\n", indent, text);
        return;
    }
    int part = 0;
    for (const char *s = text; *s;) {
        size_t n = clashes_cut(s);
        fprintf(out, "%s//iron:clashes %d/%d %.*s\n", indent, ++part, parts, (int)n, s);
        s += n;
        while (*s == ' ') s++;
    }
}

/* What a block does that the thread rule asks (format 18): nothing of what
 * it does to the value it is run on, which is the value's holder's affair. */
static void block_facts(const StubWriter *w, const Iron_Node *block, Iron_BorrowSummary *into,
                        Iron_Arena *arena) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(w->result->summaries, block);
    uint8_t touches = iron_borrow_block_touches(w->result->summaries, block);
    if (!touches) return;
    if (s) (void)iron_borrow_summary_join(into, s, arena);
    if (touches > into->block_touches) into->block_touches = touches;
}

typedef struct {
    const StubWriter   *w;
    Iron_BorrowSummary *into;
    Iron_Arena         *arena;
} HiddenBlocks;

static void hidden_type(HiddenBlocks *h, const Iron_Type *t) {
    const Iron_Node **blocks = t ? iron_borrow_operand_blocks_of(t) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) block_facts(h->w, blocks[i], h->into, h->arena);
}

static bool hidden_capture_visit(Iron_Visitor *v, Iron_Node *n) {
    const Iron_LambdaExpr *l = n->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)n : NULL;
    for (int i = 0; l && i < l->capture_count; i++) hidden_type(v->ctx, l->captures[i].type);
    return true;
}

/* The blocks a consumer may run without seeing the type that has them: a
 * value of an interface may be of a private type, and a function value may
 * hold anything. Every other type is in the stub, with its blocks. */
static void hidden_blocks(HiddenBlocks *h, const Iron_Program *program) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || (d->span.filename && iron_borrow_is_library_stub(d->span.filename))) continue;
        Iron_Visitor v = { h, hidden_capture_visit, NULL };
        iron_ast_walk(d, &v);
        const Iron_ObjectDecl *od = d->kind == IRON_NODE_OBJECT_DECL ? (const Iron_ObjectDecl *)d : NULL;
        if (!od || od->is_pub || !od->name) continue;
        for (int k = 0; k < program->decl_count; k++) {
            const Iron_Node *b = program->decls[k];
            const Iron_MethodDecl *md = b && b->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)b : NULL;
            if (md && (md->is_drop || md->is_copy) && md->body && md->type_name &&
                strcmp(md->type_name, od->name) == 0)
                block_facts(h->w, b, h->into, h->arena);
        }
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[k];
            if (f && f->kind == IRON_NODE_FIELD) hidden_type(h, f->resolved_type);
        }
    }
}

static void facts_write(const Iron_BorrowSummary *s, const char *indent, FILE *out, Iron_Arena *arena) {
    if (!iron_borrow_summary_is_default(s))
        fprintf(out, "%s//iron:summary %s\n", indent, iron_borrow_summary_text(s, arena));
}

/* `//iron:changes`: what the function changes, for the operand rule of a
 * consumer (borrow_operands.c). A generic template is not among the
 * declarations that were checked, and a consumer reads the body the stub
 * prints for it. */
static void changes_write(StubWriter *w, const Iron_Node *decl, const char *indent, FILE *out) {
    if (hmgeti(w->decls, decl) < 0) return;
    const char *text = iron_borrow_operand_changes_text(decl, &w->arena, &w->types);
    const char *held = iron_borrow_structural_clashes_text(decl, &w->arena, &w->types);
    if (held) clashes_write(held, indent, out);
    if (text) fprintf(out, "%s//iron:changes %s\n", indent, text);
}

/* The summary of a function that was checked, and each global that it reads
 * in a way only its body shows: `globals(t: g g.*)`, whatever `g` leads to. */
static void summary_write(StubWriter *w, const Iron_Node *decl, const char *text, const char *indent, FILE *out) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(w->result->summaries, decl);
    bool said = text && strcmp(text, "none") != 0;
    if (said) fprintf(out, "%s//iron:summary %s", indent, text);
    for (int i = 0; s && i < s->read_global_count; i++) {
        const char *name = s->read_globals[i].name;
        if (!iron_borrow_reads_unshown(w->reads, decl, &s->read_globals[i])) continue;
        if (!said) fprintf(out, "%s//iron:summary ", indent);
        fprintf(out, "%sglobals(t: %s %s.%s)", said ? ", " : "", name, name, IRON_BORROW_ANY_FIELD);
        said = true;
    }
    if (said) fputc('\n', out);
}

static void writer_emit_borrow(StubWriter *w, const Iron_Node *decl,
                               const char *indent, FILE *out) {
    const Iron_BorrowResult *result = w->result;
    if (decl->kind == IRON_NODE_OBJECT_DECL) {
        if (!w->no_stamps) writer_emit_object(result, (const Iron_ObjectDecl *)decl, indent, out);
        return;
    }
    ptrdiff_t at = hmgeti(w->funcs, decl);
    const Iron_BorrowFunc *fn = at >= 0 ? &result->funcs[w->funcs[at].value] : NULL;
    if (!fn) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(result->summaries, decl);
        if (s && !iron_borrow_summary_is_default(s)) {
            Iron_Arena scratch = iron_arena_create(1024);
            fprintf(out, "%s//iron:summary %s\n", indent, iron_borrow_summary_text(s, &scratch));
            iron_arena_free(&scratch);
        }
        changes_write(w, decl, indent, out);
        return;
    }
    if (fn->stamp != IRON_BORROW_STAMP_FOREIGN) {
        if (w->no_stamps) fprintf(out, "%s//iron:stamp unverified\n", indent);
        else fprintf(out, "%s//iron:stamp %s%s\n", indent, iron_borrow_stamp_name(fn->stamp),
                fn->stamp != IRON_BORROW_STAMP_UNVERIFIED && stub_fully_verified(fn) ? " full" : "");
        summary_write(w, decl, fn->summary, indent, out);
    }
    changes_write(w, decl, indent, out);
}

static void writer_emit(void *ctx, const Iron_Node *decl, const char *indent, FILE *out) {
    StubWriter *w = (StubWriter *)ctx;
    if (!w || !w->result || !decl) return;
    if (!w->no_stamps && decl->kind == IRON_NODE_METHOD_DECL &&
        (((const Iron_MethodDecl *)decl)->is_drop || ((const Iron_MethodDecl *)decl)->is_copy)) {
        /* The stamp and capabilities of a block stand above its object. */
        /* (A consumer reads the body the stub prints for a generic one.) */
        Iron_BorrowSummary facts = { 0 };
        if (hmgeti(w->decls, decl) >= 0) block_facts(w, decl, &facts, &w->arena);
        facts_write(&facts, indent, out, &w->arena);
        changes_write(w, decl, indent, out);
        return;
    }
    if (decl->kind == IRON_NODE_VAL_DECL || decl->kind == IRON_NODE_VAR_DECL) {
        /* A global: what is known of the functions it holds, if any. */
        for (int i = 0; i < w->result->held_count; i++) {
            const Iron_BorrowHeld *h = &w->result->held[i];
            if (h->decl == decl)
                fprintf(out, "%s//iron:stamp %s%s\n", indent, iron_borrow_stamp_name(h->stamp),
                        h->full && h->stamp != IRON_BORROW_STAMP_UNVERIFIED ? " full" : "");
        }
        return;
    }
    caps_write(decl, indent, out);
    writer_emit_borrow(w, decl, indent, out);
}

static void package_word(FILE *out, const char *package) {
    for (const char *c = package ? package : ""; *c; c++)
        fputc((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')
                  ? *c : '_', out);
}

typedef struct {
    StubWriter  *w;
    const char **seen;   /* stb_ds: the parameter lists written */
    const char **held;   /* stb_ds: those of the private globals */
    bool         any;
} ClosureWriter;

static void line_add(const char ***lines, const char *line, Iron_Arena *arena) {
    for (ptrdiff_t i = 0; i < arrlen(*lines); i++)
        if (strcmp((*lines)[i], line) == 0) return;
    arrput(*lines, iron_arena_strdup(arena, line, strlen(line)));
}

/* What a closure captures. By the time a stub is written, lowering has taken
 * the globals out of its list, and they are read off the body again. */
typedef struct { const Iron_Type *type; bool var, heap; const Iron_Symbol *sym; } Captured;

static void captured_add(Captured **out, const Iron_Symbol *sym, const Iron_Type *type, bool var) {
    for (ptrdiff_t i = 0; sym && i < arrlen(*out); i++)
        if ((*out)[i].sym == sym) return;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                          : d && d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    arrput(*out, ((Captured){ type ? type : sym ? sym->type : NULL, var,
                              init && init->kind == IRON_NODE_HEAP, sym }));
}

static bool captured_global(Iron_Visitor *v, Iron_Node *n) {
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
              (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)))
        captured_add(v->ctx, sym, sym->type, sym->is_mutable);
    return true;
}

/* The line of a closure of type `fn` that captures `all`, which it frees. */
static void closure_add(ClosureWriter *k, const Iron_Type *fn, Captured *all) {
    const char *text = fn ? iron_borrow_operand_type_text(fn, &k->w->arena) : NULL;
    Iron_StrBuf sb = iron_strbuf_create(128);
    if (text) iron_strbuf_appendf(&sb, "_0: %s", text);
    for (ptrdiff_t i = 0; text && i < arrlen(all); i++) {
        text = all[i].type ? iron_borrow_operand_type_text(all[i].type, &k->w->arena) : NULL;
        /* What shares nothing is one plain value like another. */
        if (!text && all[i].type && iron_borrow_operand_is_plain(all[i].type)) text = "Int";
        if (text)
            iron_strbuf_appendf(&sb, ", %s%s_%d: %s", all[i].var ? "var " : "", all[i].heap ? "heap" : "",
                                (int)i + 1, text);
    }
    if (text) line_add(&k->seen, iron_strbuf_get(&sb), &k->w->arena);
    else k->any = true;
    iron_strbuf_free(&sb);
    arrfree(all);
}

static bool closure_visit(Iron_Visitor *v, Iron_Node *n) {
    const Iron_LambdaExpr *l = n->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)n : NULL;
    if (!l) return true;
    Captured *all = NULL;
    for (int i = 0; i < l->capture_count; i++)
        captured_add(&all, l->captures[i].sym, l->captures[i].type, l->captures[i].is_mutable);
    Iron_Visitor globals = { &all, captured_global, NULL };
    if (l->body) iron_ast_walk(l->body, &globals);
    if (arrlen(all)) closure_add(v->ctx, l->resolved_type, all);
    return true;
}

/* Does a value of the type lead to an object another name may lead to as well:
 * by a handle, or by what a function or an interface value hides? */
static bool leads_out(const Iron_Type *t, const void ***seen, int depth) {
    if (!t || depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC: return true;
        case IRON_TYPE_NULLABLE: return leads_out(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_PTR:      return leads_out(t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return leads_out(t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (leads_out(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
        case IRON_TYPE_OBJECT: break;
        default: return false;
    }
    bool object = t->kind == IRON_TYPE_OBJECT;
    if (object && ((t->object.elem && leads_out(t->object.elem, seen, depth + 1)) ||
                   (t->object.elem2 && leads_out(t->object.elem2, seen, depth + 1))))
        return true;
    /* (Each instance of a generic enum has payload types of its own.) */
    const void *key = object ? (const void *)t->object.decl
                    : t->enu.type_arg_count > 0 ? (const void *)t->enu.variant_payload_types : (const void *)t->enu.decl;
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == key) return false;
    arrput(*seen, key);
    for (int i = 0; object && t->object.decl && i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && leads_out(f->resolved_type, seen, depth + 1)) return true;
    }
    for (int v = 0; !object && t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
        for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
            if (leads_out(t->enu.variant_payload_types[v][k], seen, depth + 1)) return true;
    }
    return false;
}

static bool global_leads_out(const Iron_Type *t) {
    const void **seen = NULL;
    bool out = leads_out(t, &seen, 0);
    arrfree(seen);
    return out;
}

/* A private global that leads to an object, by its name and type (NULL: not
 * known). */
static void held_add(ClosureWriter *k, const char *name, const Iron_Type *t) {
    const char *text = t ? iron_borrow_operand_type_text(t, &k->w->arena) : NULL;
    Iron_StrBuf sb = iron_strbuf_create(128);
    iron_strbuf_appendf(&sb, text ? "_%s: %s" : "_%s: Int, _: Int", name, text);
    line_add(&k->held, iron_strbuf_get(&sb), &k->w->arena);
    iron_strbuf_free(&sb);
}

static void lines_write(FILE *out, const char *prefix, const char *package, const char *const *lines, bool any) {
    char word[256];
    iron_origin_package_word(package, word, sizeof(word));
    for (ptrdiff_t i = 0; i < arrlen(lines) + (any ? 1 : 0); i++)
        fprintf(out, "func %s%s_%d(%s) {\n}\n\n", prefix, word, (int)i, i < arrlen(lines) ? lines[i] : "");
}

/* What each closure of the library captures, and the private globals that
 * lead to an object: a consumer has no other way to know what a function value
 * it is given may reach, or a function of the library that names the global. The body of a generic function or method is in the
 * stub, with the lambdas in it; its instances are here, those of a library
 * below too. (What else that one has is in its own stub, #3074.) */
static void writer_late(void *ctx, FILE *out, const char *package) {
    StubWriter *w = (StubWriter *)ctx;
    const Iron_Program *program = iron_borrow_structural_program();
    if (!w || !w->result || !program) return;
    ClosureWriter k = { w, NULL, NULL, false };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)d)->generic_param_count > 0) continue;
        Iron_Visitor v = { &k, closure_visit, NULL };
        iron_ast_walk(d, &v);
        const Iron_ValDecl *vd = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        const Iron_VarDecl *rd = d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
        if ((!vd && !rd) || (vd ? vd->is_pub : rd->is_pub)) continue;
        if (d->span.filename && iron_borrow_is_library_stub(d->span.filename)) continue;
        for (int b = 0; b < (vd && vd->binding_count ? vd->binding_count : 1); b++) {
            const char *name = rd ? rd->name : vd->binding_count ? vd->binding_names[b] : vd->name;
            const Iron_Type *t = name ? iron_borrow_type_of_global(d, name) : NULL;
            if (name && global_leads_out(t)) held_add(&k, name, t);
        }
    }
    lines_write(out, IRON_STUB_CLOSURE, package, k.seen, k.any);
    lines_write(out, IRON_STUB_HELD, package, k.held, false);
    arrfree(k.seen);
    arrfree(k.held);
}

/* What the `drop` and `copy` blocks of the library change, as the line of
 * a function nothing calls: a consumer that ends a value of an interface,
 * a function type or a type parameter may run a block of a type the stub
 * does not declare. The printer may ask more than once (a text it reads
 * back, then the stub): the same each time. */
static void writer_begin(void *ctx, FILE *out, const char *package) {
    StubWriter *w = (StubWriter *)ctx;
    if (!w || !out) return;
    const Iron_Program *program = iron_borrow_structural_program();
    const char *text = iron_borrow_operand_blocks_text(&w->arena, &w->types);
    Iron_BorrowSummary facts = { 0 };
    HiddenBlocks hidden = { w, &facts, &w->arena };
    if (w->result && program) hidden_blocks(&hidden, program);
    if (text || !iron_borrow_summary_is_default(&facts)) {
        facts_write(&facts, "", out, &w->arena);
        /* (Without the line it would change anything.) */
        fprintf(out, "//iron:changes %s\n", text ? text : "none");
        fprintf(out, "func %s", IRON_STUB_CHANGES_BLOCKS);
        package_word(out, package);
        fprintf(out, "() {\n}\n\n");
    }
    /* The tasks that the functions of a public global start. */
    for (int i = 0; w->result && program && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        const Iron_ValDecl *vd = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        const Iron_VarDecl *rd = d && d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
        const char *name = vd && vd->is_pub ? vd->name : rd && rd->is_pub ? rd->name : NULL;
        const Iron_Node *code = name ? iron_borrow_code_of_global(w->result->summaries, d) : NULL;
        if (!code || iron_borrow_is_library_stub(d->span.filename)) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(w->result->summaries, code);
        if (!s || !s->task_fact_count) continue;
        Iron_BorrowSummary tasks = { 0 };
        for (int k = 0; k < s->task_fact_count; k++)
            (void)iron_borrow_add_task_fact(&tasks, s->task_facts[k].kind, s->task_facts[k].name, false,
                                            s->task_facts[k].at, &w->arena);
        tasks.detaches = s->detaches;
        facts_write(&tasks, "", out, &w->arena);
        fprintf(out, "//iron:changes none\nfunc %s%s() {\n}\n\n", IRON_STUB_GLOBAL_CODE, name);
    }
}

/* The types the lists of the stub name, as the parameters of a function
 * nothing calls: the consumer's front end resolves them, and the reader
 * of a list finds each by its spelling. Then the writer is done. */
static void writer_finish(void *ctx, FILE *out, const char *package) {
    StubWriter *w = (StubWriter *)ctx;
    if (!w) return;
    const char *fresh = iron_borrow_structural_fresh_text(&w->arena);
    if (out && (fresh || arrlen(w->types) > 0)) {
        if (fresh) clashes_write(fresh, "", out);
        /* One name for each library a program uses. */
        fprintf(out, "func %s", IRON_STUB_CHANGES_TYPES);
        package_word(out, package);
        fputc('(', out);
        for (int i = 0; i < (int)arrlen(w->types); i++)
            fprintf(out, "%s_%d: %s", i ? ", " : "", i, w->types[i]);
        fprintf(out, ") {\n}\n\n");
    }
    iron_borrow_reads_close(w->reads);
    iron_borrow_operand_far_markers(false);
    iron_borrow_structural_end();
    hmfree(w->decls);
    hmfree(w->funcs);
    arrfree(w->types);
    iron_arena_free(&w->arena);
    free(w);
}

void iron_borrow_stub_no_stamps(const Iron_StubBorrow *sb) {
    if (sb->ctx) ((StubWriter *)sb->ctx)->no_stamps = true;
}

const char **iron_borrow_stub_types_taken(const Iron_StubBorrow *sb, int *count) {
    StubWriter *w = (StubWriter *)sb->ctx;
    *count = w ? (int)arrlen(w->types) : 0;
    if (w) arrsetlen(w->types, 0);
    return w ? w->types : NULL;
}

Iron_StubBorrow iron_borrow_stub_writer(const Iron_BorrowResult *result,
                                        const Iron_Program *program) {
    Iron_StubBorrow sb;
    memset(&sb, 0, sizeof(sb));
    sb.version = IRON_STUB_BORROW_VERSION;
    sb.emit = writer_emit;
    sb.begin = writer_begin;
    sb.late = writer_late;
    sb.finish = writer_finish;
    if (!result || !program) return sb;
    StubWriter *w = (StubWriter *)calloc(1, sizeof(*w));
    if (!w) return sb;
    w->result = result;
    w->arena = iron_arena_create(4096);
    for (int i = result->count - 1; i >= 0; i--) hmput(w->funcs, result->funcs[i].decl, i);
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        hmput(w->decls, d, 1);
        if (d->kind != IRON_NODE_INTERFACE_DECL) continue;
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
        for (int m = 0; m < id->method_count; m++)
            if (id->method_sigs[m]) hmput(w->decls, (const Iron_Node *)id->method_sigs[m], 1);
    }
    /* The table of what each function changes went with the check: the
     * same summaries give the same table, built again here. */
    iron_borrow_structural_begin(result->summaries);
    iron_borrow_structural_set_program(program);
    /* And what a consumer's program may add to a list (`calls`, `blocks`). */
    iron_borrow_operand_far_markers(true);
    w->reads = iron_borrow_reads_open(program, result->summaries, &w->arena);
    sb.ctx = w;
    return sb;
}
