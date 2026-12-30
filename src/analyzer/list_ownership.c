/* list_ownership.c — no implicit duplication of dynamic lists (#174).
 *
 * A list value is a header {items, count, capacity} owning its buffer.
 * Copying the header into a second owner (a binding, field, element or a
 * returned value) used to share the buffer: growing either copy freed the
 * buffer under the other. Every new owner must therefore receive a fresh
 * list; `a.copy()` and `a.take()` spell out the two ways to get one from an
 * existing list. See list_ownership.h.
 *
 * An interface value is never duplicated implicitly either (#1376), for a
 * different reason: the copy is safe (the `_copied` glue clones what the
 * implementor holds) but its cost is hidden, so the program writes it. The
 * same visitor reports both. */

#include "analyzer/list_ownership.h"
#include "analyzer/check_reuse.h"
#include "analyzer/channel_methods.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/method_index.h"
#include "analyzer/generics.h"
#include "analyzer/scope.h"
#include "parser/printer.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    Iron_Program  *program;
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    Iron_MethodIndex *methods;  /* the program's methods by name */
    Iron_Node *explicit_getter;
    /* the value E0286 was last reported for: the list rule adds no E0328 */
    const Iron_Node *nocopy_reported;
    /* `return x` of a local a deferred block names (#2743), below */
    Iron_Node **pending;   /* deferred statements registered so far, innermost last */
    int        *marks;     /* length of `pending` at each open block */
    int        *bases;     /* saved `base` of each enclosing function */
    int         base;      /* first entry that belongs to the function being walked */
    struct { Iron_Node *key; bool value; } *top_level;  /* the program's declarations, once asked for */
    bool into_field;   /* the value being checked is stored in an object's field */
} ListOwnCtx;

/* A Map or Set owns its table exactly like a list owns its buffer (#193):
 * the same rules apply, and `holds a list` below covers both. */
static bool is_hash_container(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           t->object.elem &&
           (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0);
}

static bool is_dynamic_list(const Iron_Type *t) {
    if (is_hash_container(t)) return true;
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 &&
           !t->array.is_bounded;
}

/* An object that owns a list, directly or through object fields (rc, heap
 * and pointer fields are handles and do not count): copying it copies the
 * list, so it is never duplicated implicitly either. */
static bool object_holds_list(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, object_holds_list(t, &start));
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl ||
        !iron_type_enter(seen, t))
        return false;
    Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (!ft) continue;
        if (is_dynamic_list(ft)) return true;
        if (object_holds_list(ft, seen)) return true;
    }
    return false;
}

static bool tuple_owns_list(const Iron_Type *t);

/* A nullable list or object (`[T]?`, #452) owns its payload the same way. */
static const Iron_Type *strip_nullable(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
}

/* (A tuple holding a list is copied by copying the list too.) */
static bool owns_list(const Iron_Type *t) {
    t = strip_nullable(t);
    return is_dynamic_list(t) || object_holds_list(t, 0) || tuple_owns_list(t);
}

bool iron_type_owns_list(const Iron_Type *t) { return owns_list(t); }

/* A tuple with a component that owns a list (also through an optional). */
static bool tuple_owns_list(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_TUPLE) return false;
    for (int i = 0; i < t->tuple.elem_count; i++) {
        const Iron_Type *e = t->tuple.elem_types[i];
        if (e && e->kind == IRON_TYPE_NULLABLE) e = e->nullable.inner;
        if (owns_list(e) || tuple_owns_list(e)) return true;
    }
    return false;
}

/* A memberwise init stores a borrowed parameter into each owned field.
 * Return NULL when a mechanical assignment cannot initialize that field. */
const char *iron_init_copy_suffix(const Iron_Field *field) {
    const Iron_Type *t = field ? field->resolved_type : NULL;
    if (!t || t->kind == IRON_TYPE_ERROR || iron_type_kept_nocopy_part(t)) return NULL;
    if (t->kind == IRON_TYPE_NULLABLE && is_dynamic_list(t->nullable.inner)) return NULL;
    return owns_list(t) || iron_type_holds_interface(t) ? ".copy()" : "";
}

static bool tuple_holds_interface(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_TUPLE && iron_type_holds_interface(t);
}

/* A tuple that would copy an interface value with it, also one inside a
 * list or a table: what a getter lends (#1523). */
static bool tuple_held_interface(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_TUPLE && iron_type_held_interface(t);
}

static bool declared_primitive(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                 t->kind == IRON_TYPE_STRING);
}

static Iron_Type *node_type(Iron_Node *n) {
    if (!n) return NULL;
    switch ((int)n->kind) {  /* only the ownership-relevant kinds */
        case IRON_NODE_IDENT:        return ((Iron_Ident *)n)->resolved_type;
        case IRON_NODE_FIELD_ACCESS: return ((Iron_FieldAccess *)n)->resolved_type;
        case IRON_NODE_METHOD_CALL:  return iron_is_lending_getter(n) ? ((Iron_MethodCallExpr *)n)->resolved_type : NULL;
        case IRON_NODE_INDEX:        return ((Iron_IndexExpr *)n)->resolved_type;
        default:                     return NULL;
    }
}

/* `rows.get(i)` and `rows.get_unchecked(i)` where the element is a list:
 * the header is handed out as it lies in `rows`, so it is the place
 * `rows[i]`, and a binding, an element or a field that keeps it would own
 * the buffer a second time (#1982). Any other element that owns a list (an
 * object, a map, a set, an optional) and the value of a map's `get` are
 * copied for the caller, unless an interface value or a nocopy part is in
 * them (iron_type_map_value_lends). */
static bool getter_lends_row(Iron_Node *n) {
    if (!iron_is_lending_getter(n)) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *receiver = ((const Iron_ExprNode *)mc->object)->resolved_type;
    const Iron_Type *t = mc->resolved_type;
    return receiver->kind == IRON_TYPE_ARRAY && t && t->kind == IRON_TYPE_ARRAY &&
           is_dynamic_list(t);
}

/* A list that already has an owner: a variable, parameter, field or
 * element, also one a list getter lends. Literals, calls and other method
 * calls (copy / take included) produce fresh lists and are not places. */
static bool is_list_place(Iron_Node *n) {
    const Iron_Type *type = node_type(n);
    /* What a getter lends stays its container's, whatever holds the
     * interface value in it: a list or a table as well (#1523). */
    if (n && n->kind == IRON_NODE_METHOD_CALL && iron_type_held_interface(type)) return true;
    if (getter_lends_row(n)) return true;
    if (!owns_list(type) && !iron_type_holds_interface(type)) return false;
    if (n->kind == IRON_NODE_IDENT) {
        Iron_Symbol *sym = ((Iron_Ident *)n)->resolved_sym;
        return sym && (sym->sym_kind == IRON_SYM_VARIABLE ||
                       sym->sym_kind == IRON_SYM_PARAM ||
                       sym->sym_kind == IRON_SYM_FIELD);
    }
    return n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX ||
           (n->kind == IRON_NODE_METHOD_CALL && iron_type_held_interface(type));
}

const char *iron_ownership_expr(Iron_Node *expr, Iron_Arena *arena) {
    if (expr->kind == IRON_NODE_IDENT) return ((Iron_Ident *)expr)->name;
    char *text = iron_print_ast(expr, NULL, arena);
    size_t len = strlen(text);
    while (len && (text[len - 1] == '\n' || text[len - 1] == ' ')) text[--len] = 0;
    return len && len < 160 && !strchr(text, '\n') ? text : "this expression";
}

const char *iron_nocopy_message(Iron_Arena *arena, const char *source, bool direct,
                                const Iron_Type *nocopy, const char *operation, const char *effect) {
    char msg[512];
    const Iron_ObjectDecl *impl = iron_type_iface_nocopy_impl(nocopy);
    bool keeps = false;
    if (!impl && (impl = iron_type_iface_keeping_impl(nocopy)) != NULL) keeps = true;
    if (impl) {
        /* An interface whose implementor is nocopy (#1341). */
        const char *iface = iron_type_to_string(nocopy, arena);
        const char *file = impl->span.filename ? impl->span.filename : "?";
        const char *slash = strrchr(file, '/');
        snprintf(msg, sizeof(msg),
                 "'%s' %s a %s value, which cannot be copied: '%s' implements %s and %s "
                 "(declared at %s:%u); %s would %s it",
                 source, direct ? "is" : "holds", iface, impl->name, iface,
                 impl->is_nocopy ? "is nocopy"
                 : keeps ? "keeps a nocopy part in a list, a map or a set" : "holds a nocopy part",
                 slash ? slash + 1 : file, (unsigned)impl->span.line, operation, effect);
        const char *pretty = iron_generics_prettify(msg, arena);
        return pretty ? pretty : iron_arena_strdup(arena, msg, strlen(msg));
    }
    snprintf(msg, sizeof(msg), "'%s' %s a nocopy %s; %s would %s it", source,
             direct ? "is" : "holds", iron_type_to_string(nocopy, arena), operation, effect);
    const char *pretty = iron_generics_prettify(msg, arena);
    return pretty ? pretty : iron_arena_strdup(arena, msg, strlen(msg));
}

void iron_report_nocopy(Iron_DiagList *diags, Iron_Arena *arena, Iron_Node *source,
                        Iron_Span at, bool direct, const Iron_Type *nocopy,
                        const char *operation, const char *help) {
    const char *msg = iron_nocopy_message(arena, iron_ownership_expr(source, arena),
                                          direct, nocopy, operation, "copy");
    if (direct && nocopy->kind == IRON_TYPE_OBJECT && nocopy->object.decl &&
        nocopy->object.decl->name &&
        strcmp(nocopy->object.decl->name, "IronTaskHandle") == 0)
        help = "use take() to transfer the task handle, then await the new owner once";
    if (nocopy->kind == IRON_TYPE_INTERFACE)
        help = "move the value to its new owner, lend it to a call, or use the concrete type";
    iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, IRON_ERR_COPY_OF_NOCOPY_TYPE,
                           at, msg, NULL, (Iron_Span){0}, NULL,
                           "a nocopy value has a single owner. A second owner could drop the same value twice",
                           help);
}

bool iron_is_lending_getter(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return false;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
    const Iron_Type *receiver = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!receiver || !mc->method) return false;
    if (receiver->kind == IRON_TYPE_ARRAY)
        return strcmp(mc->method, "get") == 0 || strcmp(mc->method, "get_unchecked") == 0;
    if (receiver->kind == IRON_TYPE_RC) receiver = receiver->rc.inner;
    return receiver && receiver->kind == IRON_TYPE_OBJECT && receiver->object.decl &&
           receiver->object.decl->name && strcmp(receiver->object.decl->name, "Map") == 0 &&
           strcmp(mc->method, "get") == 0 && receiver->object.elem2 &&
           iron_type_map_value_lends(receiver->object.elem2);
}

/* These accessors own their result even when the caller only reads it.
 * A following explicit copy requests the copy already made by the getter. */
bool iron_is_owned_element_getter(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return false;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
    if (!mc->object || !mc->method || !iron_type_held_interface(mc->resolved_type)) return false;
    const Iron_Type *t = ((Iron_ExprNode *)mc->object)->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.elem) return false;
    const char *name = t->object.decl->name;
    if (!name) return false;
    if (strcmp(name, "Map") == 0) return strcmp(mc->method, "get_or") == 0;
    return strcmp(mc->method, "get") == 0 && (strcmp(name, "MutexGuard") == 0 ||
           strcmp(name, "RWReadGuard") == 0 || strcmp(name, "RWWriteGuard") == 0);
}

/* `m.get_or(k, d).copy()`, `g.get().copy()`: the copy the program asks of
 * an owned getter, whose own result it is. `copy()` of an object, a tuple
 * or an interface value is the builtin; of a list, a map or a set it is
 * the collection's method (#1523). */
bool iron_is_getter_copy_request(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return false;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
    if (!iron_is_owned_element_getter(mc->object)) return false;
    if (mc->is_builtin_copy) return true;
    return mc->method && strcmp(mc->method, "copy") == 0 && mc->arg_count == 0 &&
           is_dynamic_list(((Iron_MethodCallExpr *)mc->object)->resolved_type);
}

static Iron_Symbol *place_root_symbol(Iron_Node *n) {
    while (n && (n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX)) {
        if (n->kind == IRON_NODE_FIELD_ACCESS) n = ((Iron_FieldAccess *)n)->object;
        else n = ((Iron_IndexExpr *)n)->object;
    }
    return n && n->kind == IRON_NODE_IDENT ? ((Iron_Ident *)n)->resolved_sym : NULL;
}

static bool place_is_inside_dynamic_list(Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_INDEX) {
        Iron_Node *object = ((Iron_IndexExpr *)n)->object;
        if (is_dynamic_list(node_type(object))) return true;
        return place_is_inside_dynamic_list(object);
    }
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        Iron_Node *base = ((Iron_FieldAccess *)n)->object;
        const Iron_Type *t = node_type(base);
        if (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC)) return false;
        return place_is_inside_dynamic_list(base);
    }
    return false;
}

static Iron_Node *addressed_list_place(Iron_Node *n) {
    if (!n) return NULL;
    Iron_Node *place = n;
    if (n->kind == IRON_NODE_UNARY && ((Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((Iron_UnaryExpr *)n)->operand;
    else
        return NULL;
    return place_is_inside_dynamic_list(place) ? place : NULL;
}

static void report_reallocating_list_borrow(ListOwnCtx *c, Iron_Node *address,
                                             const char *owner) {
    char msg[768];
    const char *reason = address->kind == IRON_NODE_UNARY ? ((Iron_UnaryExpr *)address)->address_reason : NULL;
    snprintf(msg, sizeof(msg),
             "cannot borrow an address inside '%s' while the same call may grow it%s%s",
             owner ? owner : "a list", reason ? ": " : "", reason ? reason : "");
    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                   IRON_ERR_PTR_INTO_LIST, address->span,
                   iron_arena_strdup(c->arena, msg, strlen(msg)),
                   "growing a list can move its buffer and invalidate the pointer; "
                   "pass a copy of the list or copy the element into a binding first");
}

bool iron_narrowed_optional_local(Iron_Node *value) {
    if (!value || value->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)value;
    const Iron_Symbol *sym = id->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !d || !id->resolved_type) return false;
    /* (the declaration holds the type the binding was declared with; a
     * part of a destructuring `val` is a local as well, of the type of
     * its place in the tuple) */
    const Iron_Type *declared = NULL;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (!vd->is_global) declared = vd->declared_type;
        if (declared && vd->binding_count > 0) {
            const Iron_Type *whole = declared;
            declared = NULL;
            for (int i = 0; i < vd->binding_count && id->name; i++) {
                if (!vd->binding_names[i] || strcmp(vd->binding_names[i], id->name) != 0) continue;
                if (whole->kind == IRON_TYPE_TUPLE && i < whole->tuple.elem_count)
                    declared = whole->tuple.elem_types[i];
                break;
            }
        }
    } else if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (!vd->is_global) declared = vd->declared_type;
    }
    return declared && declared->kind == IRON_TYPE_NULLABLE &&
           iron_type_equals(declared->nullable.inner, id->resolved_type);
}

Iron_Param *iron_lent_parameter(Iron_Node *value) {
    if (!iron_type_lent_part(node_type(value))) return NULL;
    Iron_Node *root = value;
    while (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX) {
        root = root->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)root)->object
                                                    : ((Iron_IndexExpr *)root)->object;
        if (!iron_type_lent_part(node_type(root))) return NULL;
    }
    if (root->kind != IRON_NODE_IDENT) return NULL;
    Iron_Symbol *sym = ((Iron_Ident *)root)->resolved_sym;
    if (!sym || sym->sym_kind != IRON_SYM_PARAM || !sym->decl_node ||
        sym->decl_node->kind != IRON_NODE_PARAM) return NULL;
    Iron_Param *p = (Iron_Param *)sym->decl_node;
    return !p->is_var && !p->is_mut_receiver && iron_type_lent_part(p->resolved_type) ? p : NULL;
}

bool iron_params_lend_source(Iron_Node **params, int count, const Iron_Type *result, int i) {
    if (!params || i < 0 || i >= count || !params[i] || params[i]->kind != IRON_NODE_PARAM) return false;
    const Iron_Param *p = (const Iron_Param *)params[i];
    if (p->is_var || p->is_mut_receiver || !iron_type_keeps_bytes_inline(p->resolved_type)) return false;
    if (result && result->kind == IRON_TYPE_VIEW) return true;
    for (int j = 0; j < count; j++) {
        const Iron_Param *q = (const Iron_Param *)params[j];
        if (q && ((const Iron_Node *)q)->kind == IRON_NODE_PARAM && q->is_var && q->resolved_type &&
            q->resolved_type->kind == IRON_TYPE_VIEW)
            return true;
    }
    return false;
}

bool iron_report_lent_use(Iron_Arena *arena, Iron_DiagList *diags, Iron_Node *value,
                          const char *operation, const char *effect) {
    Iron_Param *p = iron_lent_parameter(value);
    if (!p) return false;
    const Iron_Type *t = node_type(value);
    const Iron_Type *nc = iron_type_lent_part(t);
    const char *msg = iron_nocopy_message(arena, iron_ownership_expr(value, arena), t == nc,
                                          nc, operation, effect);
    const Iron_Type *part = iron_type_nocopy_part(p->resolved_type);
    const char *help = "read the parameter or lend it to another call; create a fresh value for a new owner";
    if (part) {
        char buf[512];
        snprintf(buf, sizeof(buf), "read the parameter or lend it to another call; to keep it, %s",
                 iron_keep_through_shared_help(arena, p->name, p->resolved_type, part));
        help = iron_arena_strdup(arena, buf, strlen(buf));
    }
    iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, IRON_ERR_COPY_OF_NOCOPY_TYPE,
                           value->span, msg, NULL, p->span, "parameter lent by the caller", NULL, help);
    return true;
}

/* A nocopy value has one owner, and a parameter only borrows it: what a
 * function keeps is a `shared` handle the caller hands in (#2299). The
 * parameter of exactly the nocopy type is named with its new type; one
 * that holds the part (an optional, a list, a tuple) names the part. */
const char *iron_keep_through_shared_help(Iron_Arena *arena, const char *name,
                                          const Iron_Type *param_type, const Iron_Type *part) {
    char buf[384];
    const char *tn = iron_type_to_string(part, arena);
    const char *pretty = tn ? iron_generics_prettify(tn, arena) : NULL;
    if (pretty) tn = pretty;
    if (!tn) tn = "T";
    if (param_type == part)
        snprintf(buf, sizeof(buf), "declare the parameter `%s: shared %s` and hand in a `shared` "
                 "handle, which drops the value when its last holder ends", name ? name : "x", tn);
    else
        snprintf(buf, sizeof(buf), "hold each %s behind a `shared` handle (`shared %s`) in the "
                 "parameter's type and hand those in", tn, tn);
    return iron_arena_strdup(arena, buf, strlen(buf));
}

/* A nocopy value (or one holding a nocopy field) that already has an
 * owner, given a second one: its drop would run for each (#512). `val b =
 * a` and `return a` of a nocopy object itself are reported by the type
 * checker; `tc_covers` skips those. */
static void require_fresh_nocopy_part(ListOwnCtx *c, Iron_Node *value, bool tc_covers,
                                      const char *operation, const char *help, bool kept) {
    if (!value) return;
    const Iron_Type *t = node_type(value);
    const Iron_Type *nc = NULL;
    /* A list getter lends its element just like a subscript, and a map's
     * getter lends a value that holds a nocopy part. Other method results
     * can transfer a fresh value, including list.take(). */
    if (value->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)value;
        t = mc->resolved_type;
        /* (the arena a map holds stays with the map, #1872) */
        bool map_arena = c->into_field && iron_type_arena(t) && mc->method &&
                         strncmp(mc->method, "get", 3) == 0 && is_hash_container(node_type(mc->object));
        if (!map_arena && !iron_is_lending_getter(value)) return;
        nc = iron_type_kept_nocopy_part(t);
    } else {
        nc = iron_type_nocopy_part(t);
        /* A value that keeps the part in a list, a map or a set it owns is
         * copied element by element. One the list rule sees (a list, an
         * object or a tuple that owns one) is E0328 there, with take() as
         * the way out; an enum payload, a fixed array or an interface
         * value with such an implementor is seen by no other rule (#2612).
         * `kept`: the caller's place copies a list owner as well. */
        if (!nc && (kept || !owns_list(t))) nc = iron_type_kept_nocopy_part(t);
    }
    /* The object that holds an arena destroys it (#1872): the arena of a
     * binding or a parameter is not stored in a field, and the arena of a
     * field is not given to another owner. */
    if (!nc && (c->into_field || value->kind == IRON_NODE_FIELD_ACCESS)) nc = iron_type_arena(t);
    if (iron_report_lent_use(c->arena, c->diags, value, operation, "copy")) return;
    if (!nc) return;
    if (value->kind == IRON_NODE_IDENT) {
        /* (the checker reports a nocopy object itself, not an interface) */
        if (tc_covers && t == nc && nc->kind == IRON_TYPE_OBJECT) return;
        Iron_Symbol *sym = ((Iron_Ident *)value)->resolved_sym;
        if (!sym || !(sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM ||
                      sym->sym_kind == IRON_SYM_FIELD))
            return;
    } else if (value->kind != IRON_NODE_FIELD_ACCESS && value->kind != IRON_NODE_INDEX &&
               value->kind != IRON_NODE_METHOD_CALL) {
        /* constructor and factory results are fresh; the method calls left
         * here are the borrowing list getters */
        return;
    }
    iron_report_nocopy(c->diags, c->arena, value, value->span, t == nc, nc, operation, help);
    c->nocopy_reported = value;
}

static void require_fresh_nocopy(ListOwnCtx *c, Iron_Node *value, bool tc_covers,
                                 const char *operation, const char *help) {
    require_fresh_nocopy_part(c, value, tc_covers, operation, help, false);
}

/* Does the element a getter lends lie in a list no binding holds, as in
 * `make().get(0)` and `[[1], [2]].get(0)`? That list ends with the
 * expression. */
static bool lent_by_temporary(Iron_Node *n) {
    while (n) {
        if (iron_is_lending_getter(n)) n = ((Iron_MethodCallExpr *)n)->object;
        else if (n->kind == IRON_NODE_FIELD_ACCESS) n = ((Iron_FieldAccess *)n)->object;
        else if (n->kind == IRON_NODE_INDEX) n = ((Iron_IndexExpr *)n)->object;
        else break;
    }
    return n && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_CONSTRUCT ||
                 n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_ARRAY_LIT);
}

static void require_fresh_list_only(ListOwnCtx *c, Iron_Node *value) {
    if (!is_list_place(value)) return;
    const char *name = iron_ownership_expr(value, c->arena);
    char msg[320], help[640];
    const Iron_Type *t = node_type(value);
    const Iron_Type *vt = strip_nullable(t);
    bool collection = is_dynamic_list(vt);
    bool nullable = vt != t;
    if (!owns_list(t) || (value->kind == IRON_NODE_METHOD_CALL && iron_type_held_interface(t))) {
        /* An interface value, or a value holding one (#1376), and what a
         * getter lends with one inside it (#1523). With a
         * nocopy implementor the copy is E0286, reported above, and
         * `copy()` is no way out. */
        if (iron_type_nocopy_part(t) || iron_type_held_nocopy_part(t) ||
            c->nocopy_reported == value)
            return;
        bool direct = vt->kind == IRON_TYPE_INTERFACE;
        if (direct)
            snprintf(msg, sizeof(msg), "'%s' is %s value of interface type %s and cannot be copied implicitly",
                     name, nullable ? "an optional" : "a", iron_type_to_string(vt, c->arena));
        else
            snprintf(msg, sizeof(msg), "'%s' holds an interface value and cannot be copied implicitly", name);
        snprintf(help, sizeof(help),
                 "write %s.copy() for a copy; a fresh value or a call's result moves, and a "
                 "parameter or a method call lends", name);
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_LIST_IMPLICIT_COPY,
                       value->span, iron_arena_strdup(c->arena, msg, strlen(msg)),
                       iron_arena_strdup(c->arena, help, strlen(help)));
        return;
    }
    if (!collection && !nullable)
        snprintf(msg, sizeof(msg), "'%s' holds a list and cannot be duplicated implicitly", name);
    else {
        const char *kind = nullable ? (collection ? "nullable collection" : "nullable value")
                         : is_hash_container(vt) ? (strcmp(vt->object.decl->name, "Map") == 0 ? "map" : "set")
                         : "list";
        snprintf(msg, sizeof(msg), "%s '%s' cannot be duplicated implicitly", kind, name);
    }
    if (value->kind == IRON_NODE_METHOD_CALL && lent_by_temporary(value))
        snprintf(help, sizeof(help), "bind the list first (`val rows = ...`) and write "
                 "rows.%s(...).copy() to keep an independent copy of the element",
                 ((Iron_MethodCallExpr *)value)->method);
    else if (value->kind == IRON_NODE_METHOD_CALL)
        /* (what `get` lends is read, not changed: no take() of it) */
        snprintf(help, sizeof(help), "write %s.copy() to keep an independent copy, or read the "
                 "element where it is: a method call, a parameter and a `for` loop lend it", name);
    else
        snprintf(help, sizeof(help), "%suse %s.copy() for an independent copy, %s%s, or use a shared handle",
                 nullable ? "check for null, then " : "", name,
                 collection ? name : "move the contents of a mutable collection field with ",
                 collection ? ".take() to move its contents out" : "take()");
    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_LIST_IMPLICIT_COPY,
                   value->span, msg, help);
}

/* `shared a` and `heap a` of an interface value that has an owner would
 * copy it into the allocation, as `shared xs` would a list (#1376). */
static void require_fresh_interface(ListOwnCtx *c, Iron_Node *value) {
    const Iron_Type *t = strip_nullable(node_type(value));
    if (t && t->kind == IRON_TYPE_INTERFACE) require_fresh_list_only(c, value);
}

/* A new owner receives `value`: it must be a fresh value. */
static void require_fresh(ListOwnCtx *c, Iron_Node *value, const char *operation) {
    require_fresh_nocopy(c, value, false, operation,
                         "construct a fresh value for this owner, or store a shared reference to share the original");
    require_fresh_list_only(c, value);
}

/* The same for a value that becomes the field of an object. */
static void require_fresh_field(ListOwnCtx *c, Iron_Node *value) {
    c->into_field = true;
    require_fresh(c, value, "storing it in a field");
    c->into_field = false;
}

/* A binding initializer: the type checker reports `val b = a` of a nocopy
 * object itself, but only when the binding has that object type. One
 * declared with another type that holds it (`val o: Token? = t`) is
 * reported here (#1828). */
static void require_fresh_list(ListOwnCtx *c, Iron_Node *value, const Iron_Type *declared) {
    bool tc_covers = !declared || declared->kind == IRON_TYPE_OBJECT;
    require_fresh_nocopy(c, value, tc_covers, "assignment",
                         "read the original value through a pointer (`*T`), or allocate it with `shared`");
    require_fresh_list_only(c, value);
}

/* A top-level declaration (module global) is not an owned local. */
static bool is_top_level_decl(ListOwnCtx *c, Iron_Node *decl) {
    if (!c->top_level)
        for (int i = 0; i < c->program->decl_count; i++)
            hmput(c->top_level, c->program->decls[i], true);
    return hmgeti(c->top_level, decl) >= 0;
}

/* Has the type checker reported E0286 at `value`? It does for a nocopy
 * object returned where the function returns that type; not where the
 * result is an optional or an interface, nor in the body of a spawn. */
static bool nocopy_already_reported(ListOwnCtx *c, const Iron_Node *value) {
    for (int i = 0; i < c->diags->count; i++) {
        const Iron_Diagnostic *o = &c->diags->items[i];
        if (o->code == IRON_ERR_COPY_OF_NOCOPY_TYPE &&
            o->span.line == value->span.line && o->span.col == value->span.col &&
            o->span.filename && value->span.filename &&
            strcmp(o->span.filename, value->span.filename) == 0)
            return true;
    }
    return false;
}

/* `return x` of a `var` local that a lambda or a spawn captures (#2735).
 * The local lives in a cell the function shares with the closures, and
 * the cell drops what it holds when the last of them lets go. A list is
 * taken out of the cell, which keeps an empty list (hir_to_lir.c), and
 * anything that can be copied is copied for the caller. A value that
 * holds or keeps a nocopy part is neither: the copy shared the part, and
 * the cell and the caller each dropped it. It cannot move out of a local
 * a closure mentions (`x.take()` is E0338 for the same reason), so the
 * return is E0286. A map or a set can be emptied: `return x.take()`. */
static bool returns_cell_nocopy(ListOwnCtx *c, Iron_Node *value) {
    if (!value || value->kind != IRON_NODE_IDENT) return false;
    Iron_Symbol *sym = ((Iron_Ident *)value)->resolved_sym;
    Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !d || d->kind != IRON_NODE_VAR_DECL ||
        !((Iron_VarDecl *)d)->is_boxed || is_top_level_decl(c, d))
        return false;
    const Iron_Type *t = node_type(value);
    /* (a list moves; a map and a set are copied as the table they are) */
    if (!t || (is_dynamic_list(t) && !is_hash_container(t))) return false;
    const Iron_Type *nc = iron_type_nocopy_part(t);
    if (!nc) nc = iron_type_kept_nocopy_part(t);
    if (!nc) return false;
    if (t == nc && nc->kind == IRON_TYPE_OBJECT && nocopy_already_reported(c, value)) return true;
    /* (a copy of an optional lock or channel takes a count of its own,
     * #1871: nothing is dropped twice) */
    if (t->kind == IRON_TYPE_NULLABLE && iron_type_is_shared_handle(strip_nullable(t)))
        return false;
    const char *name = iron_ownership_expr(value, c->arena);
    char help[512];
    if (is_hash_container(t))
        snprintf(help, sizeof(help),
                 "a lambda or a spawn mentions '%s', so it cannot move out of this function: "
                 "write `return %s.take()`, which leaves it empty", name, name);
    else
        snprintf(help, sizeof(help),
                 "a lambda or a spawn mentions '%s', so it cannot move out of this function: "
                 "fill it without one (a `for` loop), or return a fresh value", name);
    iron_report_nocopy(c->diags, c->arena, value, value->span, t == nc, nc, "return",
                       iron_arena_strdup(c->arena, help, strlen(help)));
    return true;
}

/* Is `value` the name of a binding the function being walked owns: a `val`
 * or `var` local, a part of a destructuring `val` included? Such a binding
 * moves out with `return x`. */
static bool names_owned_local(ListOwnCtx *c, Iron_Node *value) {
    if (!value || value->kind != IRON_NODE_IDENT) return false;
    Iron_Symbol *sym = ((Iron_Ident *)value)->resolved_sym;
    Iron_Node *d = sym ? sym->decl_node : NULL;
    return sym && sym->sym_kind == IRON_SYM_VARIABLE && d &&
           (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL) &&
           !is_top_level_decl(c, d);
}

/* Is the local `value` names a `heap` binding? The value it reads is in the
 * allocation, which `free` drops: naming it copies the value out. */
static bool names_heap_local(Iron_Node *value) {
    const Iron_Node *d = ((Iron_Ident *)value)->resolved_sym->decl_node;
    const Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                                                          : ((const Iron_VarDecl *)d)->init;
    return init && init->kind == IRON_NODE_HEAP;
}

/* `return x` moves a local the function owns to the caller. Any other
 * binding is still owned elsewhere: a parameter by the caller, a global by
 * the module, a loop variable by the collection, a pattern binding by the
 * value the match looks at, the value behind a `heap` local by its
 * allocation. Returning one copies it, so a list or an
 * interface value is E0328, and a value that is, holds or keeps a nocopy
 * part is E0286 whatever the type of the result: the copy shared the part,
 * and both owners dropped it (#2784). The payload a value match gives
 * moves where nothing else owns the subject, and is a `take()` by now
 * (typecheck.c, move_payload_into_arm_value). */
static void check_return(ListOwnCtx *c, Iron_Node *value) {
    if (iron_report_lent_use(c->arena, c->diags, value, "return", "copy")) return;
    if (returns_cell_nocopy(c, value)) return;
    if (!value) return;
    bool heap = false;
    if (names_owned_local(c, value)) {
        if (!names_heap_local(value)) return;
        heap = true;
    }
    const Iron_Type *t = node_type(value);
    /* (a copy of an optional lock or channel takes a count of its own,
     * #1871: nothing is dropped twice, and the return stays accepted) */
    if (value->kind == IRON_NODE_IDENT && t && t->kind == IRON_TYPE_NULLABLE &&
        iron_type_is_shared_handle(strip_nullable(t)))
        return;
    if (value->kind != IRON_NODE_IDENT || !nocopy_already_reported(c, value))
        require_fresh_nocopy_part(c, value, false, "return",
                                  "return a fresh value, or return a shared reference to share ownership",
                                  heap);
    if (!heap) require_fresh_list_only(c, value);
}

/* ── `return x` of a captured binding (#2592) ─────────────────────────────
 *
 * `return xs` moves a local out of the function that owns it. In the body
 * of a lambda or a spawn a binding of the enclosing function is not such a
 * local: the closure or the task reads it where it is (a list, a value
 * with a nocopy part, which it borrows) and the binding keeps owning it.
 * Returning it handed the binding's buffer or nocopy part to the caller,
 * and both owners then freed it. A list is E0328 and a value that is,
 * holds or keeps a nocopy part is E0286, as for a parameter. A captured
 * value the env owns a copy of (an object owning a list of plain values, a
 * map, an optional list, an interface value without a nocopy implementor)
 * is copied out and stays accepted; a global is check_return's. */
typedef struct {
    ListOwnCtx *c;
    const Iron_CaptureEntry *caps;
    int count;
    bool in_lambda;
} CapturedReturnWalk;

static const Iron_CaptureEntry *captured_entry(const CapturedReturnWalk *w, const Iron_Ident *id) {
    for (int i = 0; i < w->count; i++) {
        const Iron_CaptureEntry *e = &w->caps[i];
        if (e->sym ? e->sym == id->resolved_sym
                   : (e->name && id->name && strcmp(e->name, id->name) == 0))
            return e;
    }
    return NULL;
}

static bool captured_return_visit(Iron_Visitor *v, Iron_Node *n) {
    CapturedReturnWalk *w = (CapturedReturnWalk *)v->ctx;
    /* (a nested lambda or spawn answers for its own returns) */
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_RETURN) return true;
    Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
    if (!value || value->kind != IRON_NODE_IDENT) return true;
    const Iron_Ident *id = (const Iron_Ident *)value;
    const Iron_CaptureEntry *e = id->resolved_sym ? captured_entry(w, id) : NULL;
    if (!e) return true;
    const Iron_Node *d = id->resolved_sym->decl_node;
    /* (a parameter, a loop variable or a pattern binding of the enclosing
     * function is not a local check_return lets move) */
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return true;
    if (d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->is_global
                                      : ((const Iron_VarDecl *)d)->is_global)
        return true;   /* not in the env */
    const Iron_Type *t = node_type(value);
    if (!t) return true;
    /* A lock or a channel counts like any other nocopy part: the env holds
     * a reference of its own, and the result would be one more owner with
     * no reference. So does the value behind a `heap` binding. */
    const Iron_Type *nc = iron_type_nocopy_part(t);
    if (!nc) nc = iron_type_kept_nocopy_part(t);
    /* (a copy of an optional lock or channel takes a count of its own,
     * #1871, so nothing is freed twice) */
    if (nc && t->kind == IRON_TYPE_NULLABLE && iron_type_is_shared_handle(strip_nullable(t)))
        return true;
    if (nc) {
        /* (the type checker reports a nocopy object itself in a lambda,
         * but not a narrowed optional local, which moves where it is the
         * function's own) */
        if (w->in_lambda && t == nc && nc->kind == IRON_TYPE_OBJECT &&
            !iron_narrowed_optional_local(value))
            return true;
        iron_report_nocopy(w->c->diags, w->c->arena, value, value->span, t == nc, nc, "return",
                           "return a fresh value, or return a shared reference to share ownership");
        return true;
    }
    /* (a `heap` list is read through its handle, as on the binding) */
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->init &&
        ((const Iron_ValDecl *)d)->init->kind == IRON_NODE_HEAP)
        return true;
    if (t->kind == IRON_TYPE_ARRAY && is_dynamic_list(t))
        require_fresh_list_only(w->c, value);
    return true;
}

static void check_captured_returns(ListOwnCtx *c, Iron_Node *body, const Iron_CaptureEntry *caps,
                                   int count, bool in_lambda) {
    if (!body || !caps || count <= 0) return;
    CapturedReturnWalk w = { c, caps, count, in_lambda };
    Iron_Visitor v = { &w, captured_return_visit, NULL };
    iron_ast_walk(body, &v);
}

/* ── `return x` of a local a deferred block names (#2743) ────────────────
 *
 * A deferred statement of an enclosing block runs after `return x` has
 * read its value. A local that owns memory moved to the caller there and
 * was not dropped, so a deferred block that grew or replaced it freed what
 * the caller was given. Such a `var` is no longer moved: a list is taken
 * (the block finds it empty) and any other value is copied for the caller
 * while the local stays alive (hir_to_lir.c). A value that holds or keeps
 * a nocopy part is neither, and two owners would drop the part twice: the
 * return is E0286. A `val` cannot be changed by the block and moves. */
static bool opens_function(const Iron_Node *n) {
    return n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL ||
           n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN;
}

static void check_deferred_return(ListOwnCtx *c, Iron_Node *value) {
    ListOwnCtx *w = c;
    if (!value || value->kind != IRON_NODE_IDENT) return;
    const Iron_Ident *id = (const Iron_Ident *)value;
    Iron_Symbol *sym = id->resolved_sym;
    Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !d || d->kind != IRON_NODE_VAR_DECL ||
        ((Iron_VarDecl *)d)->is_boxed || is_top_level_decl(c, d))
        return;
    const Iron_Type *t = node_type(value);
    /* (a list is taken; a map and a set are tables that are copied) */
    if (!t || (is_dynamic_list(t) && !is_hash_container(t))) return;
    const Iron_Type *nc = iron_type_nocopy_part(t);
    if (!nc) nc = iron_type_kept_nocopy_part(t);
    if (!nc) return;
    /* (the type checker reports a nocopy object itself, but not a narrowed
     * optional local, which moves where no deferred block names it) */
    if (t == nc && nc->kind == IRON_TYPE_OBJECT && !iron_narrowed_optional_local(value)) return;
    /* (a copy of an optional lock or channel takes a count of its own,
     * #1871: the caller gets one, and the local is dropped after the
     * deferred block) */
    if (t->kind == IRON_TYPE_NULLABLE && iron_type_is_shared_handle(strip_nullable(t))) return;
    bool named = false;
    for (int i = w->base; i < (int)arrlen(w->pending) && !named; i++)
        named = iron_ast_names_binding(w->pending[i], sym, id->name);
    if (!named) return;
    const char *name = iron_ownership_expr(value, c->arena);
    char help[512];
    if (is_hash_container(t))
        snprintf(help, sizeof(help),
                 "a deferred block that runs after this return mentions '%s', so it cannot move "
                 "out here: write `return %s.take()`, which leaves it empty for the block",
                 name, name);
    else
        snprintf(help, sizeof(help),
                 "a deferred block that runs after this return mentions '%s', so it cannot move "
                 "out here: do that work before the return, or return a fresh value", name);
    iron_report_nocopy(c->diags, c->arena, value, value->span, t == nc, nc, "return",
                       iron_arena_strdup(c->arena, help, strlen(help)));
}

static void deferred_return_enter(ListOwnCtx *w, Iron_Node *n) {
    if (opens_function(n)) {
        /* (the deferred statements of the enclosing function are not
         * pending for a return of this one) */
        arrput(w->bases, w->base);
        w->base = (int)arrlen(w->pending);
    } else if (n->kind == IRON_NODE_BLOCK) {
        arrput(w->marks, (int)arrlen(w->pending));
    } else if (n->kind == IRON_NODE_DEFER) {
        if (((Iron_DeferStmt *)n)->expr) arrput(w->pending, ((Iron_DeferStmt *)n)->expr);
    } else if (n->kind == IRON_NODE_RETURN) {
        check_deferred_return(w, ((Iron_ReturnStmt *)n)->value);
    }
}

static void deferred_return_leave(Iron_Visitor *v, Iron_Node *n) {
    ListOwnCtx *w = (ListOwnCtx *)v->ctx;
    if (opens_function(n)) {
        if (arrlen(w->bases) > 0) {
            int base = arrpop(w->bases);
            w->base = base;
        }
    } else if (n->kind == IRON_NODE_BLOCK) {
        if (arrlen(w->marks) > 0) {
            int mark = arrpop(w->marks);
            arrsetlen(w->pending, mark);
        }
    }
}

/* Does `type_name` have a user init? Its arguments are then ordinary
 * (borrowed) parameters; without one they become the fields directly. */
static bool type_has_user_init(ListOwnCtx *c, const char *type_name) {
    int n = 0;
    iron_method_index_inits(c->methods, type_name, &n);
    return n > 0;
}

static void check_field_args(ListOwnCtx *c, const char *type_name,
                             Iron_Node **args, int argc) {
    if (type_has_user_init(c, type_name)) return;
    for (int i = 0; i < argc; i++) require_fresh_field(c, args[i]);
}

/* "list", "map" or "set" for the owning collection `t`, for messages. */
static const char *list_kind_word(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name) {
        if (strcmp(t->object.decl->name, "Map") == 0) return "map";
        if (strcmp(t->object.decl->name, "Set") == 0) return "set";
    }
    return "list";
}

/* A list passed to a `var` parameter may be grown by the callee, which can
 * move its buffer; a second argument naming the same binding is a view of
 * the old buffer (use after free). The two are the same list, so the call
 * is rejected: pass a copy for the other parameter. */
static void check_var_list_alias(ListOwnCtx *c, Iron_FuncDecl *fd, Iron_CallExpr *ce) {
    for (int i = 0; i < ce->arg_count && i < fd->param_count; i++) {
        Iron_Param *p = (Iron_Param *)fd->params[i];
        Iron_Node *a = ce->args[i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->is_var || !a ||
            a->kind != IRON_NODE_IDENT || !owns_list(node_type(a)))
            continue;
        Iron_Symbol *sym = ((Iron_Ident *)a)->resolved_sym;
        if (!sym) continue;
        for (int j = 0; j < ce->arg_count; j++) {
            Iron_Node *b = ce->args[j];
            Iron_Node *borrowed = addressed_list_place(b);
            if (j != i && borrowed && place_root_symbol(borrowed) == sym) {
                report_reallocating_list_borrow(c, b, ((Iron_Ident *)a)->name);
                return;
            }
            if (j == i || !b || b->kind != IRON_NODE_IDENT ||
                ((Iron_Ident *)b)->resolved_sym != sym)
                continue;
            const char *name = ((Iron_Ident *)a)->name;
            const char *fname = fd->name ? fd->name : "the function";
            const char *pa = p->name ? p->name : "?";
            Iron_Param *q = j < fd->param_count ? (Iron_Param *)fd->params[j] : NULL;
            bool q_param = q && q->kind == IRON_NODE_PARAM;
            const char *pb = q_param && q->name ? q->name : "?";
            bool both_var = q_param && q->is_var;
            const char *what = list_kind_word(node_type(a));
            const char *ops = strcmp(what, "map") == 0 ? "put, remove, clear, assignment"
                            : strcmp(what, "set") == 0 ? "add, remove, clear, assignment"
                            : "push, insert, remove, assignment";
            const char *items = strcmp(what, "list") == 0 ? "elements" : "entries";
            /* The call as it should be written, when every argument is a
             * plain name: the second use of the list becomes a copy. */
            char fixed[200];
            fixed[0] = '\0';
            bool simple = true;
            for (int k = 0; k < ce->arg_count && simple; k++)
                simple = ce->args[k] && ce->args[k]->kind == IRON_NODE_IDENT;
            if (simple) {
                size_t off = (size_t)snprintf(fixed, sizeof(fixed), "%s(", fname);
                for (int k = 0; k < ce->arg_count && off < sizeof(fixed); k++)
                    off += (size_t)snprintf(fixed + off, sizeof(fixed) - off, "%s%s%s",
                                            k ? ", " : "", ((Iron_Ident *)ce->args[k])->name,
                                            k == j ? ".copy()" : "");
                if (off < sizeof(fixed))
                    snprintf(fixed + off, sizeof(fixed) - off, ")");
                if (off >= sizeof(fixed)) fixed[0] = '\0';
            }
            /* The fix, as a whole call when it can be written out. */
            char fix[260];
            if (fixed[0])
                snprintf(fix, sizeof(fix), "%s: %s", both_var ? "Give one parameter its own copy"
                         : "Give it its own copy", fixed);
            else if (both_var)
                snprintf(fix, sizeof(fix), "Pass %s.copy() to one of them instead", name);
            else
                snprintf(fix, sizeof(fix), "Pass %s.copy() as '%s' instead", name, pb);
            char msg[400], help[640];
            snprintf(msg, sizeof(msg),
                     "'%s' is passed twice to %s(): as the var parameter '%s' (argument %d) "
                     "and as %s'%s' (argument %d)",
                     name, fname, pa, i + 1, both_var ? "the var parameter " : "", pb, j + 1);
            if (both_var)
                snprintf(help, sizeof(help),
                         "%s() can change '%s' through both '%s' and '%s'; each change works on "
                         "the same %s, so growing it through one can move the %s the "
                         "other still uses (a use after free). %s, or pass two different %ss. "
                         "To transfer ownership, take() into a separate binding before the call. "
                         "For shared ownership, change the callee to accept one shared owner",
                         fname, name, pa, pb, what, items, fix, what);
            else
                snprintf(help, sizeof(help),
                         "%s() can change '%s' through its var parameter '%s' (%s). Growing a "
                         "%s can move its %s, so '%s' would then read freed memory. %s, or "
                         "pass two different %ss. To transfer ownership, take() into a separate binding before the call. "
                         "For shared ownership, change the callee to accept one shared owner",
                         fname, name, pa, ops, what, items, pb, fix, what);
            iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                           IRON_ERR_LIST_IMPLICIT_COPY, b->span,
                           iron_arena_strdup(c->arena, msg, strlen(msg)),
                           iron_arena_strdup(c->arena, help, strlen(help)));
            return;
        }
    }
}

static bool method_may_mutate_receiver(ListOwnCtx *c, Iron_MethodCallExpr *mc) {
    Iron_Type *t = mc->object ? node_type(mc->object) : NULL;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !mc->method)
        return false;
    Iron_MethodDecl *md = iron_method_index_find(c->methods, t->object.decl->name, mc->method, NULL);
    return md && !md->is_readonly && !md->is_pure;
}

/* A call of an accessor of a `pub` field: the getter named after the
 * field (no argument) or the setter `set_<field>` of a `pub var` field
 * (one argument), written on a value (`o.set_f(v)`) or on the type
 * (`T.set_f(o, v)`). The accessor is known by the field it is named
 * after, not by the declaration the parser made: a library's stub
 * declares the accessors of its objects as plain methods, and no other
 * method can have one of these names (E0237). Returns the field, with
 * *value the argument of a setter (NULL for a getter) and *recv the
 * receiver; NULL for any other call. */
static const Iron_Field *accessor_call_field(Iron_MethodCallExpr *mc, Iron_Node **recv,
                                             Iron_Node **value) {
    if (!mc->method || !mc->object) return NULL;
    Iron_Node *r = mc->object;
    Iron_Node **args = mc->args;
    int argc = mc->arg_count;
    const char *on_type = NULL;
    if (r->kind == IRON_NODE_IDENT && ((Iron_Ident *)r)->resolved_sym &&
        ((Iron_Ident *)r)->resolved_sym->sym_kind == IRON_SYM_TYPE) {
        if (argc < 1 || !args[0]) return NULL;
        on_type = ((Iron_Ident *)r)->name;
        r = args[0];
        args++;
        argc--;
    }
    if (argc > 1) return NULL;
    const Iron_Type *t = ((Iron_ExprNode *)r)->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return NULL;
    const Iron_ObjectDecl *od = t->object.decl;
    /* `T.f(o)` is `o.f()` only for the type of `o` itself: a static
     * function or a named init of another type takes `o` as an argument. */
    if (on_type && (!od->name || strcmp(od->name, on_type) != 0)) return NULL;
    bool setter = argc == 1;
    const char *name = mc->method;
    if (setter) {
        if (strncmp(name, "set_", 4) != 0) return NULL;
        name += 4;
    }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !f->is_pub || !f->name || strcmp(f->name, name) != 0) continue;
        if (setter && !f->is_var) return NULL;
        *recv = r;
        *value = setter ? args[0] : NULL;
        return f;
    }
    return NULL;
}

/* A field of a value nothing else owns: `mk().t`, `H(...).t`, `mk().h.t`,
 * each step a by-value object reached from a call's or a construction's
 * result. Taking it apart moves its elements out (the lowering does not
 * treat it as a place, see iron_hir_expr_is_place). A field reached
 * through a pointer or a shared handle, or an element a list getter lends,
 * belongs to its owner. */
static bool field_of_temporary(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_FIELD_ACCESS) return false;
    while (n && n->kind == IRON_NODE_FIELD_ACCESS) {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)n;
        const Iron_Type *ot = fa->object ? ((Iron_ExprNode *)fa->object)->resolved_type : NULL;
        if (fa->is_auto_deref || !ot || ot->kind != IRON_TYPE_OBJECT ||
            iron_type_is_shared_handle(ot))
            return false;
        n = fa->object;
    }
    if (!n) return false;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_CONSTRUCT) return true;
    if (n->kind == IRON_NODE_METHOD_CALL) return !iron_is_lending_getter(n);
    return false;
}

/* Is every nocopy part of `t` a counted handle (a Mutex, an RWLock, a
 * Channel, an Arena) that `t` holds directly: as the value itself, a part
 * of a tuple, an optional or an enum payload? Taking apart a tuple of
 * such parts shares each handle by its count. A handle in a field of an
 * object or in a list, a map, a set or an array is copied with what holds
 * it, without a count. */
static bool only_direct_handles(const Iron_Type *t, int depth) {
    if (!t || !iron_type_kept_nocopy_part(t)) return true;
    if (depth > 8) return false;
    t = strip_nullable(t);
    if (iron_type_is_shared_handle(t)) return true;
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!only_direct_handles(t->tuple.elem_types[i], depth + 1)) return false;
        return true;
    }
    if (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.variant_payload_types) {
        for (int v = 0; v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            if (!ev || ev->payload_count == 0) continue;
            if (!t->enu.variant_payload_types[v]) return false;
            for (int k = 0; k < ev->payload_count; k++)
                if (!only_direct_handles(t->enu.variant_payload_types[v][k], depth + 1))
                    return false;
        }
        return true;
    }
    return false;
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    ListOwnCtx *c = (ListOwnCtx *)v->ctx;
    if (!n) return false;
    switch ((int)n->kind) {  /* only the ownership-relevant kinds */
        case IRON_NODE_METHOD_DECL:
            /* A synthesized pub-field getter returns a view of the field,
             * exactly like reading `o.items`; callers see a place. */
            return !((Iron_MethodDecl *)n)->is_synth_accessor;
        /* A binding declared with a primitive type (`val s: String = b`)
         * cannot receive a list: that is a type error already, and the
         * ownership error only repeated it. (An interface or nullable
         * binding can hold an object with a list, so it is still checked.) */
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            if (declared_primitive(vd->declared_type)) break;
            if (vd->binding_count == 0) require_fresh_list(c, vd->init, vd->declared_type);
            else if (iron_report_lent_use(c->arena, c->diags, vd->init, "destructuring", "copy")) break;
            /* `val (a, b) = t` copies each element of a tuple that has an
             * owner: a nocopy element would get a second one (#1313), and
             * so would one the tuple keeps in a list, a map or a set, whose
             * copy is made element by element (#2611). A tuple that nothing
             * else owns (`= f()`) moves. A field of a call's result
             * (`= mk().t`) is copied out of the result, which then drops
             * what it holds: the same error, also for an interface value
             * whose implementor keeps the nocopy part. Only a tuple whose
             * nocopy parts are handles shared by their count is taken
             * apart there (#2612). */
            else if (vd->init &&
                     (vd->init->kind == IRON_NODE_IDENT || vd->init->kind == IRON_NODE_FIELD_ACCESS ||
                      vd->init->kind == IRON_NODE_INDEX || iron_is_lending_getter(vd->init)) &&
                     (field_of_temporary(vd->init)
                          ? (iron_type_kept_nocopy_part(((Iron_ExprNode *)vd->init)->resolved_type) &&
                             !only_direct_handles(((Iron_ExprNode *)vd->init)->resolved_type, 0))
                          : iron_type_held_nocopy_part(((Iron_ExprNode *)vd->init)->resolved_type) != NULL)) {
                const Iron_Type *tt = ((Iron_ExprNode *)vd->init)->resolved_type;
                const Iron_Type *nc = iron_type_held_nocopy_part(tt);
                if (!nc) nc = iron_type_kept_nocopy_part(tt);
                iron_report_nocopy(c->diags, c->arena, vd->init, vd->init->span, false, nc,
                                   "destructuring",
                                   field_of_temporary(vd->init)
                                       ? "bind the call's result first and read its parts in place"
                                       : "take the tuple apart where it is made (`val (a, b) = f()`)");
            }
            /* `val (a, b) = t` with t a binding, parameter, field or element
             * holding a list: the bindings would own the list t owns (a
             * parameter's list was freed by the callee, #670). A field of a
             * temporary (`mk().t`) has no other owner (#1190). */
            else if (vd->init && (vd->init->kind == IRON_NODE_IDENT ||
                                  vd->init->kind == IRON_NODE_FIELD_ACCESS ||
                                  vd->init->kind == IRON_NODE_INDEX ||
                                  (iron_is_lending_getter(vd->init) && tuple_held_interface(node_type(vd->init)))) &&
                     !field_of_temporary(vd->init) &&
                     (tuple_owns_list(((Iron_ExprNode *)vd->init)->resolved_type) ||
                      tuple_holds_interface(((Iron_ExprNode *)vd->init)->resolved_type))) {
                const char *name = iron_ownership_expr(vd->init, c->arena);
                char msg[320];
                snprintf(msg, sizeof(msg),
                         tuple_owns_list(((Iron_ExprNode *)vd->init)->resolved_type) &&
                         !tuple_held_interface(((Iron_ExprNode *)vd->init)->resolved_type)
                             ? "destructuring '%s' would duplicate the list it holds"
                             : "destructuring '%s' would copy the interface value it holds",
                         name ? name : "the tuple");
                iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                               IRON_ERR_LIST_IMPLICIT_COPY, vd->span,
                               iron_arena_strdup(c->arena, msg, strlen(msg)),
                               iron_is_lending_getter(vd->init) ? "write .copy() on the tuple before destructuring it" :
                               "take the tuple apart where it is made (`val (a, b) = f()`), "
                               "or pass the list separately using copy(), take() on a mutable list, or a shared handle");
            }
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)n;
            if (declared_primitive(vd->declared_type)) break;
            require_fresh_list(c, vd->init, vd->declared_type);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->op != IRON_TOK_ASSIGN) break;
            if (as->target && as->target->kind == IRON_NODE_FIELD_ACCESS)
                require_fresh_field(c, as->value);
            else
                require_fresh(c, as->value, as->target && as->target->kind == IRON_NODE_INDEX
                                                ? "storing it in an element" : "assignment");
            break;
        }
        case IRON_NODE_RETURN:
            check_return(c, ((Iron_ReturnStmt *)n)->value);
            break;
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
            check_captured_returns(c, le->body, le->captures, le->capture_count, true);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)n;
            check_captured_returns(c, ss->body, ss->captures, ss->capture_count, false);
            break;
        }
        /* `try r` takes the value or the error out of r: of a Result that
         * has an owner (a binding, a field, an element) it takes them out
         * of a copy, which is refused like any other implicit copy. */
        case IRON_NODE_UNARY:
            if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY)
                require_fresh(c, ((Iron_UnaryExpr *)n)->operand, "try");
            break;
        /* `heap v` copies a value read from a place into the allocation,
         * as `shared v` does (6.3): a nocopy part cannot be copied, and a
         * list or an interface value is copied or moved explicitly
         * (`heap xs.copy()`, `heap xs.take()`, #2934). */
        case IRON_NODE_HEAP: {
            Iron_Node *inner = ((Iron_HeapExpr *)n)->inner;
            if (!iron_report_lent_use(c->arena, c->diags, inner, "storing it on the heap", "copy"))
                /* (a part kept in a list, a map or a set is copied with
                 * its owner too: `kept`, as for `shared`, #2612) */
                require_fresh_nocopy_part(c, inner, false, "heap allocation",
                                          "construct the value inside the heap allocation, or move a local with take()",
                                          true);
            const Iron_Type *it = strip_nullable(node_type(inner));
            /* (a list of nocopy values is reported above, once: copy()
             * is no way out of it) */
            if (it && it->kind == IRON_TYPE_ARRAY && is_dynamic_list(it)) {
                if (c->nocopy_reported != inner) require_fresh_list_only(c, inner);
            } else {
                require_fresh_interface(c, inner);
            }
            break;
        }
        case IRON_NODE_RC:
            /* a lent parameter is reported as such; any other second owner
             * of a nocopy value is a refused copy */
            if (!iron_report_lent_use(c->arena, c->diags, ((Iron_RcExpr *)n)->inner, "storing it in a shared handle", "copy"))
                /* (`shared v` copies a value that owns a list or a map,
                 * element by element: one that keeps a nocopy part there
                 * has no copy, and no other rule sees it, #2612) */
                require_fresh_nocopy_part(c, ((Iron_RcExpr *)n)->inner, false, "shared allocation",
                                          "construct the value inside the shared allocation, or use the existing shared handle",
                                          true);
            require_fresh_interface(c, ((Iron_RcExpr *)n)->inner);
            break;
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)n;
            for (int i = 0; i < al->element_count; i++)
                require_fresh(c, al->elements[i], "storing it in a list");
            break;
        }
        /* An enum payload is owned by the enum like a field by its object:
         * a list place in it is a duplicate (the payload kept the borrowed
         * parameter's buffer, freed by the caller, #618). */
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)n;
            for (int i = 0; i < ec->arg_count; i++) require_fresh(c, ec->args[i], "storing it in an enum payload");
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)n;
            check_field_args(c, ce->type_name, ce->args, ce->arg_count);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            /* `Box(v)`, `Mutex(v)`, `RWLock(v)`, with type arguments or
             * without: the container keeps the value it is built from.
             * With type arguments the callee is not a name, and a list,
             * an interface value or a nocopy value that had an owner was
             * kept by both (#2869). */
            if (ce->desugared && ce->desugared->kind == IRON_NODE_METHOD_CALL &&
                ((Iron_MethodCallExpr *)ce->desugared)->is_ctor_desugar) {
                Iron_MethodCallExpr *dm = (Iron_MethodCallExpr *)ce->desugared;
                const char *tn = dm->object && dm->object->kind == IRON_NODE_IDENT
                                 ? ((Iron_Ident *)dm->object)->name : NULL;
                bool box = tn && strcmp(tn, "Box") == 0;
                bool lock = tn && (strcmp(tn, "Mutex") == 0 || strcmp(tn, "RWLock") == 0);
                if (box || lock) {
                    for (int i = 0; i < ce->arg_count; i++)
                        require_fresh(c, ce->args[i], box ? "storing it in a box" : "storing it in a lock");
                    break;
                }
            }
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *id = (Iron_Ident *)ce->callee;
                if (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE)
                    check_field_args(c, id->name, ce->args, ce->arg_count);
                if (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_FUNCTION &&
                    id->resolved_sym->decl_node &&
                    id->resolved_sym->decl_node->kind == IRON_NODE_FUNC_DECL)
                    check_var_list_alias(c, (Iron_FuncDecl *)id->resolved_sym->decl_node, ce);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            /* push / insert / set store their last argument in the list. */
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            if (iron_is_getter_copy_request(n)) c->explicit_getter = mc->object;
            if (iron_is_owned_element_getter(n) && !iron_type_kept_nocopy_part(mc->resolved_type)) {
                if (c->explicit_getter == n) c->explicit_getter = NULL;
                else {
                    const char *expr = iron_ownership_expr(n, c->arena);
                    char help[256];
                    snprintf(help, sizeof(help), "write %s.copy() to request the owned result", expr);
                    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_LIST_IMPLICIT_COPY,
                                   n->span, "this accessor copies an interface value from a kept element", help);
                }
            }
            /* Generated `T.__fields(...)` stores its arguments in the new
             * value, as positional construction does. */
            if (mc->is_memberwise && mc->object && mc->object->kind == IRON_NODE_IDENT) {
                for (int i = 0; i < mc->arg_count; i++) require_fresh_field(c, mc->args[i]);
                break;
            }
            Iron_Type *rt = mc->object ? node_type(mc->object) : NULL;
            /* The accessors of a `pub` field copy: the setter is lent its
             * argument, as every method is, and keeps a copy of it, and
             * the caller drops what it passed; the getter returns a copy
             * of the field. A value that cannot be copied (a nocopy
             * object, or one with a nocopy part) would be dropped once
             * for each of the two (#2880). The assignment `o.f = v`
             * stores in place and `o.f` reads in place. */
            Iron_Node *acc_recv = NULL, *acc_value = NULL;
            const Iron_Field *acc = accessor_call_field(mc, &acc_recv, &acc_value);
            if (acc) {
                bool setter = acc_value != NULL;
                const Iron_Type *vt = setter ? ((Iron_ExprNode *)acc_value)->resolved_type
                                             : mc->resolved_type;
                const Iron_Type *nc = iron_type_held_nocopy_part(vt);
                if (!nc) nc = iron_type_arena(vt);
                if (nc) {
                    const char *recv = iron_ownership_expr(acc_recv, c->arena);
                    const char *field = acc->name;
                    char msg[320], help[320];
                    if (setter) {
                        snprintf(msg, sizeof(msg),
                                 "'%s' would keep a copy of the nocopy %s it is lent",
                                 mc->method, iron_type_to_string(nc, c->arena));
                        snprintf(help, sizeof(help),
                                 "assign the field, `%s.%s = ...`, which stores the value in place",
                                 recv ? recv : "o", field);
                    } else {
                        snprintf(msg, sizeof(msg),
                                 "'%s()' would return a copy of the nocopy %s in the field",
                                 mc->method, iron_type_to_string(nc, c->arena));
                        snprintf(help, sizeof(help),
                                 "read the field, `%s.%s`, which reads the value in place",
                                 recv ? recv : "o", field);
                    }
                    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_COPY_OF_NOCOPY_TYPE, n->span,
                                   iron_arena_strdup(c->arena, msg, strlen(msg)),
                                   iron_arena_strdup(c->arena, help, strlen(help)));
                }
            }
            if (method_may_mutate_receiver(c, mc)) {
                Iron_Symbol *receiver = place_root_symbol(mc->object);
                for (int i = 0; receiver && i < mc->arg_count; i++) {
                    Iron_Node *borrowed = addressed_list_place(mc->args[i]);
                    if (borrowed && place_root_symbol(borrowed) == receiver) {
                        report_reallocating_list_borrow(c, mc->args[i],
                                                       receiver->name);
                        break;
                    }
                }
            }
            if (!rt && mc->object)
                rt = ((Iron_ExprNode *)mc->object)->resolved_type;
            /* The list owns what it is given to store. Asked of the one
             * table of list methods: a list kept here had `set` and not
             * `set_unchecked` (#2782). */
            if (rt && rt->kind == IRON_TYPE_ARRAY && mc->arg_count > 0 &&
                iron_list_method_stores(mc->method))
                require_fresh(c, mc->args[mc->arg_count - 1], "storing it in a list");
            /* A map stores the key and the value of put and get_or's
             * default; a set stores what it adds (#193). The key of a read
             * (get, get_or, has, remove) is lent and needs nothing (#1485).
             * A table behind a `shared` handle stores them the same way. */
            const Iron_Type *ht = rt && rt->kind == IRON_TYPE_RC ? rt->rc.inner : rt;
            if (ht && is_hash_container(ht) && mc->method && mc->arg_count > 0) {
                bool put = strcmp(mc->method, "put") == 0, add = strcmp(mc->method, "add") == 0;
                const char *op = add ? "storing it in a set" : "storing it in a map";
                if (put && mc->arg_count > 1) require_fresh(c, mc->args[0], op);
                if (put || add || strcmp(mc->method, "get_or") == 0)
                    require_fresh(c, mc->args[mc->arg_count - 1], op);
            }
            /* A lock keeps what `set` gives it and a channel what `send`
             * gives it, as a map keeps what `put` gives it (#431). */
            if (rt && rt->kind == IRON_TYPE_OBJECT && rt->object.decl &&
                rt->object.decl->name && mc->method && mc->arg_count > 0) {
                const char *on = rt->object.decl->name;
                if (((strcmp(on, "MutexGuard") == 0 || strcmp(on, "RWWriteGuard") == 0) &&
                     strcmp(mc->method, "set") == 0) ||
                    (strcmp(on, "Channel") == 0 && iron_channel_sends(mc->method)))
                    require_fresh(c, mc->args[mc->arg_count - 1], iron_channel_sends(mc->method) ? "sending it on a channel" : "storing it in a lock");
            }
            break;
        }
        default:
            break;
    }
    return true;
}

/* The ownership checks of a node, and the deferred statements pending at
 * it. A node whose children are not walked is not left either. */
static bool visit_tracking_deferred(Iron_Visitor *v, Iron_Node *n) {
    if (!visit(v, n)) return false;
    deferred_return_enter((ListOwnCtx *)v->ctx, n);
    return true;
}

void iron_list_ownership_check(Iron_Program *program, Iron_Arena *arena,
                               Iron_DiagList *diags,
                               const _Atomic bool *cancel_flag) {
    if (!program || !diags) return;
    ListOwnCtx c = { program, arena, diags, iron_method_index_new(program->decls, program->decl_count), NULL,
                     NULL, NULL, NULL, NULL, 0, NULL, false };
    Iron_Visitor v = { &c, visit_tracking_deferred, deferred_return_leave };
    for (int i = 0; i < program->decl_count; i++) {
        if (cancel_flag && atomic_load(cancel_flag)) break;
        if (iron_check_reuse_skip(program->decls[i], diags)) continue;
        arrsetlen(c.pending, 0);
        arrsetlen(c.marks, 0);
        arrsetlen(c.bases, 0);
        c.base = 0;
        iron_ast_walk(program->decls[i], &v);
    }
    (void)iron_check_reuse_skip(NULL, diags);
    arrfree(c.pending);
    arrfree(c.marks);
    arrfree(c.bases);
    hmfree(c.top_level);
    iron_method_index_free(c.methods);
}

/* Is `node` a `get` or a `get_unchecked` of a list, or a `get` of a map,
 * that lends its result where the collection keeps it: a value with an
 * interface value or a `nocopy` part in it (manual 6.8, 9.10)? */
bool iron_ast_get_lends(const Iron_Node *node) {
    if (!node || node->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
    if (!mc->method || !mc->object) return false;
    bool get = strcmp(mc->method, "get") == 0;
    if (!get && strcmp(mc->method, "get_unchecked") != 0) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!t) return false;
    if (t->kind == IRON_TYPE_ARRAY) return iron_type_map_value_lends(t->array.elem);
    return get && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Map") == 0 && t->object.elem2 &&
           iron_type_map_value_lends(t->object.elem2);
}

/* iron_ast_get_lends for a list: `xs.get(k)` or `xs.get_unchecked(k)`
 * that is the element `xs[k]` in place. Returns `k`, NULL for any other
 * node. */
Iron_Node *iron_ast_lent_item_index(const Iron_Node *node) {
    if (!iron_ast_get_lends(node)) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return t && t->kind == IRON_TYPE_ARRAY && mc->arg_count == 1 ? mc->args[0] : NULL;
}
