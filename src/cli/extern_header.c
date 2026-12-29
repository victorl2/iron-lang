/* `check --extern-header=FILE` (#2448): see extern_header.h. */
#include "cli/extern_header.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "analyzer/stdlib_private.h"
#include "analyzer/types.h"
#include "util/strbuf.h"
#include "vendor/stb_ds.h"
#include "util/io_record.h"   /* last: what is read here is recorded */

/* Where a type is written: the two positions spell `String` differently
 * (manual 5.8). */
typedef enum {
    AT_EXTERN,   /* a parameter or the result of an `extern func` */
    AT_VALUE     /* a field, or a parameter or the result of a function type */
} Position;

typedef enum { REC_UNKNOWN, REC_VISITING, REC_MIRRORED, REC_OPAQUE } RecordState;

typedef struct {
    const Iron_ObjectDecl *decl;
    RecordState            state;
    const char            *why;      /* REC_OPAQUE: why it has no layout here */
} Record;

typedef struct {
    const Iron_ObjectDecl *decl;
    const char            *why;
    bool                   done;
} Judged;

typedef struct {
    const Iron_Program *program;
    int                 user_start_line;
    Iron_Arena         *arena;
    Record             *records;      /* stb_ds, in the order they are written */
    Iron_StrBuf         types;        /* the records, dependencies first */
    bool                needs_runtime;
    /* Set while a record is only being judged: nothing is visited or
     * written, so a record held by an object that turns out to have no C
     * layout is not asked of the C side. */
    bool                dry;
    Judged             *judged;
    /* Records a pointer or a function type leads to. They are written
     * after the record or the function that reaches them is complete: a
     * record may hold by value the very record that points to it. */
    const Iron_ObjectDecl **reached;
    IronExternHeaderStats stats;
} Header;

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static const char *fmt(Header *h, const char *format, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    const char *s = iron_arena_strdup(h->arena, buf, (size_t)n);
    return s ? s : "";
}

/* A name C can use as it is written in Iron. */
static bool c_identifier(const char *s) {
    static const char *const keywords[] = {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while", "bool", "true", "false",
        "alignas", "alignof", "constexpr", "nullptr", "static_assert",
        "thread_local", "typeof", "typeof_unqual", "asm", "offsetof", NULL
    };
    if (!s || !*s || (*s >= '0' && *s <= '9')) return false;
    for (const char *c = s; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '_')) return false;
    /* Reserved to the implementation, and to this header. */
    if (s[0] == '_' && (s[1] == '_' || (s[1] >= 'A' && s[1] <= 'Z'))) return false;
    if (strncmp(s, "IronExtern", 10) == 0 || strncmp(s, "IRON_EXTERN", 11) == 0) return false;
    for (int i = 0; keywords[i]; i++)
        if (strcmp(s, keywords[i]) == 0) return false;
    return true;
}

static bool in_library(const Header *h, Iron_Span span) {
    return iron_stdlib_private_in_library(span, h->user_start_line);
}

static bool has_subtype(const Header *h, const char *name) {
    for (int i = 0; i < h->program->decl_count; i++) {
        const Iron_Node *d = h->program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!od->is_patch && od->extends_name && strcmp(od->extends_name, name) == 0) return true;
    }
    return false;
}

static const char *type_text(Header *h, const Iron_Type *t) {
    const char *s = t ? iron_type_to_string(t, h->arena) : NULL;
    return s ? s : "?";
}

/* The C scalar an Iron scalar is, and the kind the assertion asks of the
 * C field (IRON_EXTERN_KIND in the header); NULL for another type. */
static const char *scalar_c(const Iron_Type *t, const char **kind) {
    const char *k = NULL, *c = NULL;
    switch ((int)t->kind) {
    case IRON_TYPE_INT: case IRON_TYPE_INT64: c = "int64_t"; k = "SIGNED"; break;
    case IRON_TYPE_INT8:   c = "int8_t";   k = "SIGNED"; break;
    case IRON_TYPE_INT16:  c = "int16_t";  k = "SIGNED"; break;
    case IRON_TYPE_INT32:  c = "int32_t";  k = "SIGNED"; break;
    case IRON_TYPE_UINT: case IRON_TYPE_UINT64: c = "uint64_t"; k = "UNSIGNED"; break;
    case IRON_TYPE_UINT8:  c = "uint8_t";  k = "UNSIGNED"; break;
    case IRON_TYPE_UINT16: c = "uint16_t"; k = "UNSIGNED"; break;
    case IRON_TYPE_UINT32: c = "uint32_t"; k = "UNSIGNED"; break;
    case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT64: c = "double"; k = "FLOATING"; break;
    case IRON_TYPE_FLOAT32: c = "float"; k = "FLOATING"; break;
    case IRON_TYPE_BOOL: c = "bool"; k = "BOOL"; break;
    default: break;
    }
    if (kind) *kind = k;
    return c;
}

static Record *record_of(Header *h, const Iron_ObjectDecl *od) {
    for (int i = 0; i < (int)arrlen(h->records); i++)
        if (h->records[i].decl == od) return &h->records[i];
    return NULL;
}

static RecordState visit_record(Header *h, const Iron_ObjectDecl *od, const char **why);
static const char *record_reason(Header *h, const Iron_ObjectDecl *od);

/* A user object C can name: not the library's, not generic. */
static const Iron_ObjectDecl *user_object(const Header *h, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || t->object.elem) return NULL;
    const Iron_ObjectDecl *od = t->object.decl;
    if (in_library(h, od->span) || !c_identifier(od->name) || od->generic_param_count > 0)
        return NULL;
    return od;
}

/* Notes the records `t` hands to C without making them part of a layout:
 * behind a pointer, or in the signature of a function value. */
static void reach(Header *h, const Iron_Type *t) {
    if (!t || h->dry) return;
    if (t->kind == IRON_TYPE_PTR && t->ptr.is_unchecked) {
        reach(h, t->ptr.pointee);
    } else if (t->kind == IRON_TYPE_FUNC) {
        for (int i = 0; i < t->func.param_count; i++) reach(h, t->func.param_types[i]);
        reach(h, t->func.return_type);
    } else if (user_object(h, t)) {
        arrput(h->reached, t->object.decl);
    }
}

/* Writes every record noted by `reach`, and those they lead to. Called
 * when no record is half written. */
static void write_reached(Header *h) {
    while (arrlen(h->reached) > 0) {
        const Iron_ObjectDecl *od = arrpop(h->reached);
        const char *ignored = NULL;
        (void)visit_record(h, od, &ignored);
    }
}

/* The C spelling of `t` at `at`, or NULL with `*why` set when the type has
 * no C declaration this header can write. `layout` asks for the spelling
 * inside the struct that stands for the Iron layout: a pointer is a
 * `void *` there and an object the struct of its own Iron layout. Every
 * object the type hands to C is visited. */
static const char *spell(Header *h, const Iron_Type *t, Position at, bool layout,
                         const char **why) {
    if (!t) { *why = "its type is unknown"; return NULL; }
    const char *c = scalar_c(t, NULL);
    if (c) return c;
    switch ((int)t->kind) {
    case IRON_TYPE_STRING:
        if (at == AT_EXTERN) return "const char *";
        if (!h->dry) h->needs_runtime = true;
        return "Iron_String";
    case IRON_TYPE_NULLABLE:
        if (at == AT_EXTERN && iron_type_is_void_pointer(t->nullable.inner)) return "void *";
        break;
    case IRON_TYPE_FUNC: {
        /* The value is an Iron_Closure whatever the signature; the records
         * the signature names are still handed to C. */
        if (h->dry) return "Iron_Closure";
        for (int i = 0; i < t->func.param_count; i++)
            reach(h, t->func.param_types[i]);
        reach(h, t->func.return_type);
        h->needs_runtime = true;
        return "Iron_Closure";
    }
    case IRON_TYPE_PTR: {
        if (!t->ptr.is_unchecked) break;
        const Iron_Type *p = t->ptr.pointee;
        if (!p || p->kind == IRON_TYPE_VOID) return "void *";
        if (user_object(h, p)) {
            if (!h->dry) arrput(h->reached, p->object.decl);
            return layout ? "void *" : fmt(h, "%s *", p->object.decl->name);
        }
        /* A pointer to a scalar, a String, a function value or another
         * pointer. (An object is not visited at once through any of
         * them: it waits in `reached`.) */
        const char *inner_why = NULL;
        const char *inner = spell(h, p, AT_VALUE, false, &inner_why);
        if (!inner) break;
        return layout ? "void *" : fmt(h, "%s *", inner);
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = user_object(h, t);
        if (!od) break;
        const char *rec_why = record_reason(h, od);
        if (rec_why) {
            *why = fmt(h, "the object %s has no C layout here (%s)", od->name, rec_why);
            return NULL;
        }
        /* By value: its struct comes before whatever holds it. (It
         * cannot be half written here: an object does not hold itself by
         * value, and what a pointer leads to waits in `reached`.) */
        if (!h->dry) (void)visit_record(h, od, &rec_why);
        return layout ? fmt(h, "struct IronExtern_%s", od->name) : od->name;
    }
    default:
        break;
    }
    *why = fmt(h, "the type %s has no C declaration", type_text(h, t));
    return NULL;
}

/* Why the object has no layout a C record can have, or NULL when it has
 * one: every field is a scalar, an unchecked pointer, a String, a function
 * value or such an object, and nothing but the fields is in the struct. */
static const char *record_reason(Header *h, const Iron_ObjectDecl *od) {
    for (int i = 0; i < (int)arrlen(h->judged); i++)
        if (h->judged[i].decl == od)
            return h->judged[i].done ? h->judged[i].why : "it holds itself";
    Judged fresh = { od, NULL, false };
    arrput(h->judged, fresh);
    int at = (int)arrlen(h->judged) - 1;
    bool was_dry = h->dry;
    h->dry = true;
    const char *reason = NULL;
    if (od->extends_name) reason = fmt(h, "it extends %s", od->extends_name);
    else if (has_subtype(h, od->name)) reason = "another object extends it";
    else if (od->align) reason = "it is declared with //iron:align";
    else if (od->field_count == 0) reason = "it has no field";
    for (int i = 0; !reason && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const char *field_why = NULL;
        if (!f || !f->name)
            reason = "a field is unknown";
        else if (!c_identifier(f->name))
            reason = fmt(h, "the field name `%s` is not a name C can use", f->name);
        else if (f->align)
            reason = fmt(h, "the field `%s` is declared with //iron:align", f->name);
        else if (!spell(h, f->resolved_type, AT_VALUE, true, &field_why))
            reason = fmt(h, "the field `%s`: %s", f->name, field_why ? field_why : "?");
    }
    h->dry = was_dry;
    h->judged[at].why = reason;
    h->judged[at].done = true;
    return reason;
}

/* Writes the record's part of the header, after the records it holds by
 * value, and visits what its fields hand to C. */
static RecordState visit_record(Header *h, const Iron_ObjectDecl *od, const char **why) {
    Record *known = record_of(h, od);
    if (known) {
        *why = known->why;
        return known->state;
    }
    Record fresh = { od, REC_VISITING, NULL };
    arrput(h->records, fresh);
    int at = (int)arrlen(h->records) - 1;

    const char *reason = record_reason(h, od);
    Iron_StrBuf body = iron_strbuf_create(256);
    Iron_StrBuf asserts = iron_strbuf_create(256);
    for (int i = 0; !reason && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *ft = f->resolved_type;
        const char *field_why = NULL;
        const char *c = spell(h, ft, AT_VALUE, true, &field_why);
        if (!c) {
            /* record_reason accepted the field: this is not reached. */
            reason = fmt(h, "the field `%s`: %s", f->name, field_why ? field_why : "?");
            break;
        }
        iron_strbuf_appendf(&body, "    %s%s%s;\n", c, c[strlen(c) - 1] == '*' ? "" : " ", f->name);
        const char *kind = NULL;
        (void)scalar_c(ft, &kind);
        /* (An object without a C layout is declared by this header,
         * possibly further down: its name is not used here.) */
        const Iron_ObjectDecl *pointee = ft->kind == IRON_TYPE_PTR ? user_object(h, ft->ptr.pointee) : NULL;
        if (pointee && record_reason(h, pointee)) pointee = NULL;
        if (kind)
            iron_strbuf_appendf(&asserts, "IRON_EXTERN_FIELD(%s, %s, IRON_EXTERN_%s);\n",
                                od->name, f->name, kind);
        else if (pointee)
            iron_strbuf_appendf(&asserts, "IRON_EXTERN_FIELD_TO(%s, %s, %s);\n",
                                od->name, f->name, pointee->name);
        else if (ft->kind == IRON_TYPE_PTR)
            iron_strbuf_appendf(&asserts, "IRON_EXTERN_FIELD_POINTER(%s, %s);\n", od->name, f->name);
        else
            /* A record, a String or a function value: the C field has
             * that very type. */
            iron_strbuf_appendf(&asserts, "IRON_EXTERN_FIELD_OF(%s, %s, %s);\n", od->name, f->name,
                                user_object(h, ft) ? ft->object.decl->name : c);
    }

    /* (The records the fields hold were added while this one waited.) */
    Record *rec = &h->records[at];
    if (reason) {
        rec->state = REC_OPAQUE;
        rec->why = reason;
        iron_strbuf_appendf(&h->types,
            "\n/* object %s: no layout is asserted, because %s.\n"
            " * C code may hold a pointer to it and nothing more. When the C side\n"
            " * declares a type of this name itself, define IRON_EXTERN_HAVE_%s\n"
            " * before this file is included: nothing then checks that type. */\n"
            "#ifndef IRON_EXTERN_HAVE_%s\n"
            "typedef struct IronExternOpaque_%s %s;\n"
            "#endif\n",
            od->name, reason, od->name, od->name, od->name, od->name);
        h->stats.unchecked++;
    } else {
        rec->state = REC_MIRRORED;
        iron_strbuf_appendf(&h->types, "\n/* object %s */\nstruct IronExtern_%s {\n%s};\n"
                            "IRON_EXTERN_RECORD(%s);\n%s",
                            od->name, od->name, iron_strbuf_get(&body), od->name,
                            iron_strbuf_get(&asserts));
        h->stats.records++;
    }
    iron_strbuf_free(&body);
    iron_strbuf_free(&asserts);
    *why = rec->why;
    return rec->state;
}

/* The declaration as Iron writes it, for the comment above the prototype.
 * (The prototype itself names no parameter: an Iron name may be a macro
 * or a type in the C file, `unix`, `NULL`, `near`.) */
static const char *iron_signature(Header *h, const Iron_FuncDecl *fd) {
    Iron_StrBuf sb = iron_strbuf_create(128);
    iron_strbuf_appendf(&sb, "extern func %s(", fd->name);
    for (int i = 0; i < fd->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)fd->params[i];
        const Iron_Type *pt = fd->resolved_param_types ? fd->resolved_param_types[i] : NULL;
        iron_strbuf_appendf(&sb, "%s%s%s: %s", i ? ", " : "", p && p->is_var ? "var " : "",
                            p && p->name ? p->name : "?", type_text(h, pt));
    }
    iron_strbuf_appendf(&sb, ")");
    const Iron_Type *rt = fd->resolved_return_type;
    if (rt && rt->kind != IRON_TYPE_VOID) iron_strbuf_appendf(&sb, " -> %s", type_text(h, rt));
    /* (No type is spelled with the two characters that end a C comment.) */
    const char *text = iron_arena_strdup(h->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    return text && !strstr(text, "*/") ? text : fd->name;
}

/* The C function type a function value is called through (manual 5.8):
 * the environment first, then the parameters. Only for the types the
 * manual specifies; for any other the convention is not fixed, and no
 * type is written. */
static bool handler_typedef(Header *h, Iron_StrBuf *out, const Iron_FuncDecl *fd, int i,
                            const Iron_Type *ft) {
    Iron_StrBuf sb = iron_strbuf_create(128);
    bool ok = true;
    const Iron_Type *rt = ft->func.return_type;
    const char *ret = "void";
    if (rt && rt->kind != IRON_TYPE_VOID) {
        ret = rt->kind == IRON_TYPE_STRING ? "Iron_String" : scalar_c(rt, NULL);
        if (!ret) ok = false;
    }
    const Iron_Param *p = (const Iron_Param *)fd->params[i];
    if (!p || !c_identifier(p->name)) ok = false;
    for (int k = 0; ok && k < ft->func.param_count; k++) {
        const Iron_Type *pt = ft->func.param_types[k];
        const char *c = !pt ? NULL
                      : pt->kind == IRON_TYPE_STRING ? "Iron_String" : scalar_c(pt, NULL);
        if (!c) { ok = false; break; }
        iron_strbuf_appendf(&sb, ", %s", c);
    }
    if (ok) {
        h->needs_runtime = true;
        iron_strbuf_appendf(out, "/* The parameter `%s`: call its `fn` through this type, its `env` first. */\n"
                            "typedef %s (*IronExtern_%s_%s)(void *env%s);\n",
                            p->name, ret, fd->extern_c_name, p->name, iron_strbuf_get(&sb));
    }
    iron_strbuf_free(&sb);
    return ok;
}

static void emit_func(Header *h, Iron_StrBuf *out, const Iron_FuncDecl *fd) {
    Iron_StrBuf sig = iron_strbuf_create(128);
    Iron_StrBuf handlers = iron_strbuf_create(128);
    const char *why = NULL;
    const char *bad = NULL;   /* what could not be written */
    const char *ret = "void";
    const Iron_Type *rt = fd->resolved_return_type;
    if (!c_identifier(fd->extern_c_name)) {
        bad = "its name";
        why = "it is not a name C can use";
    }
    if (!bad && rt && rt->kind != IRON_TYPE_VOID) {
        if (rt->kind == IRON_TYPE_NULLABLE && rt->nullable.inner &&
            rt->nullable.inner->kind == IRON_TYPE_STRING)
            ret = "const char *";
        else
            ret = spell(h, rt, AT_EXTERN, false, &why);
        if (!ret) bad = "the result";
    }
    for (int i = 0; !bad && i < fd->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)fd->params[i];
        const Iron_Type *pt = fd->resolved_param_types ? fd->resolved_param_types[i] : NULL;
        const char *c = p && p->is_var ? NULL : spell(h, pt, AT_EXTERN, false, &why);
        if (!c) {
            if (p && p->is_var) why = "a `var` parameter has no C declaration";
            bad = fmt(h, "the parameter `%s`", p && p->name ? p->name : "?");
            break;
        }
        if (pt->kind == IRON_TYPE_FUNC) (void)handler_typedef(h, &handlers, fd, i, pt);
        iron_strbuf_appendf(&sig, "%s%s%s_p%d", i ? ", " : "", c,
                            c[strlen(c) - 1] == '*' ? "" : " ", i);
    }
    if (bad) {
        iron_strbuf_appendf(out, "\n/* %s\n * No prototype is written, because of %s: %s. */\n",
                            iron_signature(h, fd), bad, why ? why : "?");
        h->stats.unchecked++;
    } else {
        bool star = ret[strlen(ret) - 1] == '*';
        iron_strbuf_appendf(out, "\n/* %s */\n%s%s%s%s(%s);\n", iron_signature(h, fd),
                            iron_strbuf_get(&handlers), ret, star ? "" : " ",
                            fd->extern_c_name, fd->param_count ? iron_strbuf_get(&sig) : "void");
        h->stats.funcs++;
    }
    iron_strbuf_free(&sig);
    iron_strbuf_free(&handlers);
}

/* How a file this option wrote begins. */
static const char *const k_first_line =
    "/* The extern funcs of an Iron program, written by `check --extern-header`.\n";

static const char *const k_intro =
    " *\n"
    " * Include it in the C file that defines these functions, after the header\n"
    " * of the foreign library. The C compiler then refuses a function whose\n"
    " * definition does not match its `extern func`, and a record whose size,\n"
    " * alignment or fields do not match the Iron object of the same name.\n"
    " *\n"
    " * Each object below must be a C type of the same name before this file is\n"
    " * included, with fields of the same names. For a record the library\n"
    " * declares under another name, write `typedef LibraryName Name;`. For a\n"
    " * record only the Iron program declares, write\n"
    " * `typedef struct IronExtern_Name Name;`, which this file completes.\n"
    " *\n"
    " * Not seen by these assertions: a field the C record has where the Iron\n"
    " * object has padding, and what a `void *` or a pointer to a scalar points\n"
    " * to. */\n";

static const char *const k_macros =
    "\n"
    "#ifdef __cplusplus\n"
    "#error \"this header is C (C11): include it in the C file that defines the extern funcs\"\n"
    "#endif\n"
    "\n"
    "#ifndef IRON_EXTERN_RECORD\n"
    "#define IRON_EXTERN_SIGNED 1\n"
    "#define IRON_EXTERN_UNSIGNED 2\n"
    "#define IRON_EXTERN_FLOATING 3\n"
    "#define IRON_EXTERN_BOOL 4\n"
    "/* `char` is whichever of the two the platform makes it. */\n"
    "#define IRON_EXTERN_KIND(x, want) _Generic((x), \\\n"
    "    signed char: 1, short: 1, int: 1, long: 1, long long: 1, \\\n"
    "    unsigned char: 2, unsigned short: 2, unsigned int: 2, unsigned long: 2, \\\n"
    "    unsigned long long: 2, char: ((want) == 1 || (want) == 2 ? (want) : -1), \\\n"
    "    float: 3, double: 3, _Bool: 4, default: -1)\n"
    "#define IRON_EXTERN_RECORD(T) \\\n"
    "    _Static_assert(sizeof(T) == sizeof(struct IronExtern_##T), \\\n"
    "        \"the C type \" #T \" does not have the size of the Iron object \" #T); \\\n"
    "    _Static_assert(_Alignof(T) == _Alignof(struct IronExtern_##T), \\\n"
    "        \"the C type \" #T \" does not have the alignment of the Iron object \" #T)\n"
    "#define IRON_EXTERN_PLACE(T, f) \\\n"
    "    _Static_assert(offsetof(T, f) == offsetof(struct IronExtern_##T, f), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" is not at the offset of the Iron field\"); \\\n"
    "    _Static_assert(sizeof(((T *)0)->f) == sizeof(((struct IronExtern_##T *)0)->f), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" does not have the size of the Iron field\")\n"
    "/* A scalar: signed, unsigned, floating or bool, as the Iron field is. */\n"
    "#define IRON_EXTERN_FIELD(T, f, kind) \\\n"
    "    IRON_EXTERN_PLACE(T, f); \\\n"
    "    _Static_assert(IRON_EXTERN_KIND(((T *)0)->f, (kind)) == (kind), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" is not \" #kind \" as the Iron field is\")\n"
    "/* A record, a String or a function value: the C field has the type F. */\n"
    "#define IRON_EXTERN_FIELD_OF(T, f, F) \\\n"
    "    IRON_EXTERN_PLACE(T, f); \\\n"
    "    _Static_assert(_Generic((((T *)0)->f), F: 1, default: 0), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" is not a \" #F \" as the Iron field is\")\n"
    "/* An array of the size of a pointer is not one: its type is not the\n"
    " * type it has as a value. (Told apart by clang and gcc only.) */\n"
    "#if defined(__clang__) || defined(__GNUC__)\n"
    "#define IRON_EXTERN_NOT_ARRAY(x) \\\n"
    "    __builtin_types_compatible_p(__typeof__(x), __typeof__(0 ? (x) : (x)))\n"
    "#else\n"
    "#define IRON_EXTERN_NOT_ARRAY(x) 1\n"
    "#endif\n"
    "/* A pointer to the object F: the C field points to F, or to void. */\n"
    "#define IRON_EXTERN_FIELD_TO(T, f, F) \\\n"
    "    IRON_EXTERN_PLACE(T, f); \\\n"
    "    _Static_assert(IRON_EXTERN_NOT_ARRAY(((T *)0)->f) && \\\n"
    "                   _Generic((((T *)0)->f), F *: 1, const F *: 1, volatile F *: 1, \\\n"
    "                            const volatile F *: 1, void *: 1, const void *: 1, \\\n"
    "                            volatile void *: 1, const volatile void *: 1, default: 0), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" is not a pointer to \" #F \" as the Iron field is\")\n"
    "/* Any other pointer: the C field is a pointer. A floating number or a\n"
    " * record there does not compile (`incompatible operand types`); an\n"
    " * integer of the size of a pointer, a handle, gets the compiler's\n"
    " * warning about a pointer and an integer and no error. */\n"
    "#define IRON_EXTERN_FIELD_POINTER(T, f) \\\n"
    "    IRON_EXTERN_PLACE(T, f); \\\n"
    "    _Static_assert(IRON_EXTERN_NOT_ARRAY(((T *)0)->f) && \\\n"
    "                   sizeof(0 ? (((T *)0)->f) : (void *)0) == sizeof(void *), \\\n"
    "        \"the field \" #f \" of the C type \" #T \" is not a pointer as the Iron field is\")\n"
    "#endif\n";

/* The Iron layout is the natural one. Under `#pragma pack` or
 * `-fpack-struct` the structs of this header would be packed with the C
 * records they are compared with, and every assertion would hold for a
 * layout the Iron program does not have. */
static const char *const k_packing =
    "\n"
    "struct IronExternPacking_%s { char c; int64_t x; };\n"
    "_Static_assert(offsetof(struct IronExternPacking_%s, x) == _Alignof(int64_t),\n"
    "    \"this header is included while #pragma pack or -fpack-struct is in force: \"\n"
    "    \"an Iron object has the natural layout, so restore the packing before the include\");\n";

void iron_extern_header_emit(const Iron_Program *program, int user_start_line,
                             const char *source_name, const char *guard_name,
                             Iron_Arena *arena, FILE *out,
                             IronExternHeaderStats *stats) {
    Header h = { .program = program, .user_start_line = user_start_line, .arena = arena };
    h.types = iron_strbuf_create(1024);
    Iron_StrBuf funcs = iron_strbuf_create(1024);

    struct { const char *key; int value; } *seen = NULL;
    for (int i = 0; program && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        if (!fd->is_extern || !fd->extern_c_name || in_library(&h, fd->span)) continue;
        if (shgeti(seen, fd->extern_c_name) >= 0) {
            /* One C function has one prototype. Whether the declarations
             * agree is the compiler's to say when the program is built. */
            iron_strbuf_appendf(&funcs, "\n/* extern func %s: the C function %s is declared above; "
                                "this declaration of it is not written. */\n",
                                fd->name, fd->extern_c_name);
            h.stats.unchecked++;
            continue;
        }
        shput(seen, fd->extern_c_name, 1);
        emit_func(&h, &funcs, fd);
        write_reached(&h);
    }
    shfree(seen);

    Iron_StrBuf guard = iron_strbuf_create(64);
    iron_strbuf_appendf(&guard, "IRON_EXTERN_HEADER_");
    for (const char *c = guard_name ? guard_name : ""; *c; c++) {
        bool keep = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9');
        iron_strbuf_append_char(&guard, keep ? (*c >= 'a' && *c <= 'z' ? (char)(*c - 32) : *c) : '_');
    }

    (void)source_name;   /* a package is checked as one packed source: no file names it */
    fprintf(out, "%s * Do not edit: write it again when a declaration changes.\n%s",
            k_first_line, k_intro);
    fprintf(out, "#ifndef %s\n#define %s\n\n", iron_strbuf_get(&guard), iron_strbuf_get(&guard));
    fputs("#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n", out);
    if (h.needs_runtime) fputs("#include \"runtime/iron_runtime.h\"\n", out);
    fputs(k_macros, out);
    fprintf(out, k_packing, iron_strbuf_get(&guard) + strlen("IRON_EXTERN_HEADER_"),
            iron_strbuf_get(&guard) + strlen("IRON_EXTERN_HEADER_"));
    fputs(iron_strbuf_get(&h.types), out);
    fputs(iron_strbuf_get(&funcs), out);
    fprintf(out, "\n#endif /* %s */\n", iron_strbuf_get(&guard));

    if (stats) *stats = h.stats;
    iron_strbuf_free(&guard);
    iron_strbuf_free(&funcs);
    iron_strbuf_free(&h.types);
    arrfree(h.records);
    arrfree(h.judged);
    arrfree(h.reached);
}

static const char *base_name(const char *path) {
    const char *b = path;
    for (const char *c = path; c && *c; c++)
        if (*c == '/' || *c == '\\') b = c + 1;
    return b;
}

bool iron_extern_header_write(const Iron_Program *program, int user_start_line,
                              const char *source_path, const char *path,
                              Iron_Arena *arena, IronExternHeaderStats *stats) {
    FILE *mem = tmpfile();
    if (!mem) {
        fprintf(stderr, "error: --extern-header: cannot make a temporary file\n");
        return false;
    }
    iron_extern_header_emit(program, user_start_line, base_name(source_path), base_name(path),
                            arena, mem, stats);
    long size = ftell(mem);
    char *text = size >= 0 ? (char *)malloc((size_t)size + 1) : NULL;
    rewind(mem);
    bool ok = text && fread(text, 1, (size_t)size, mem) == (size_t)size;
    fclose(mem);
    if (!ok) {
        free(text);
        fprintf(stderr, "error: --extern-header: cannot make the text of %s\n", path);
        return false;
    }

    /* The same text already there: leave the file and its time alone.
     * Any other file that is there is written over only if this option
     * wrote it: a mistyped path must not cost a source file. */
    FILE *old = fopen(path, "rb");
    if (old) {
        char *have = (char *)malloc((size_t)size + 2);
        size_t n = have ? fread(have, 1, (size_t)size + 1, old) : 0;
        bool same = have && n == (size_t)size && memcmp(have, text, n) == 0;
        size_t mark = strlen(k_first_line);
        bool ours = have && (n == 0 || (n >= mark && memcmp(have, k_first_line, mark) == 0));
        free(have);
        fclose(old);
        if (same) {
            free(text);
            return true;
        }
        if (!ours) {
            free(text);
            fprintf(stderr, "error: --extern-header: %s exists and was not written by this option; "
                            "name another file or delete it\n", path);
            return false;
        }
    }
    FILE *f = fopen(path, "wb");
    ok = f && fwrite(text, 1, (size_t)size, f) == (size_t)size;
    if (f && fclose(f) != 0) ok = false;
    free(text);
    if (!ok) fprintf(stderr, "error: --extern-header: cannot write %s\n", path);
    return ok;
}
