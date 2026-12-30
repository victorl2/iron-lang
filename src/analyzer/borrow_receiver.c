/* borrow_receiver.c: does this call change the value it is called on
 * (#2453). See borrow_receiver.h. */
#include "analyzer/borrow_receiver.h"
#include "analyzer/scope.h"

#include "analyzer/borrow.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"

#include <string.h>

const Iron_Node *iron_call_receiver(const Iron_Node *call, const Iron_Node *target) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Node *object = mc->object;
    const Iron_Symbol *sym = object && object->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)object)->resolved_sym : NULL;
    if (!sym || sym->sym_kind != IRON_SYM_TYPE) return object;
    if (!target || target->kind != IRON_NODE_METHOD_DECL ||
        iron_method_recv_count((const Iron_MethodDecl *)target) == 0 || mc->arg_count < 1 ||
        ((const Iron_MethodDecl *)target)->is_init)   /* `T.of(x)`: it is the new object */
        return NULL;
    return mc->args[0];
}

const Iron_Type *iron_receiver_type(const Iron_Type *t) {
    while (t) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_WEAK_RC) t = t->weak_rc.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else break;
    }
    return t;
}

Iron_ReceiverUse iron_builtin_receiver_use(const Iron_Type *recv, const char *method) {
    const Iron_Type *t = iron_receiver_type(recv);
    if (!t) return IRON_RECEIVER_UNKNOWN;
    if (t->kind == IRON_TYPE_ARRAY) return iron_builtin_method_use(IRON_BORROW_BUILTIN_LIST, method);
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name)
        return IRON_RECEIVER_UNKNOWN;
    const char *name = t->object.decl->name;
    if (strcmp(name, "Map") == 0) return iron_builtin_method_use(IRON_BORROW_BUILTIN_MAP, method);
    if (strcmp(name, "Set") == 0) return iron_builtin_method_use(IRON_BORROW_BUILTIN_SET, method);
    if (strcmp(name, "StringBuilder") == 0)
        return iron_builtin_method_use(IRON_BORROW_BUILTIN_STRING_BUILDER, method);
    return IRON_RECEIVER_UNKNOWN;
}

Iron_ReceiverUse iron_iface_receiver_use(const Iron_MethodIndex *methods,
                                         const Iron_InterfaceDecl *iface, const char *name) {
    for (int i = 0; iface && name && i < iface->method_count; i++) {
        const Iron_Node *m = iface->method_sigs[i];
        if (!m || m->kind != IRON_NODE_FUNC_DECL) continue;
        const Iron_FuncDecl *sig = (const Iron_FuncDecl *)m;
        if (!sig->name || strcmp(sig->name, name) != 0) continue;
        if (sig->is_readonly || sig->is_pure) return IRON_RECEIVER_READ;
        if (!methods || !iface->name) return IRON_RECEIVER_CHANGED;
        return iron_method_index_iface_may_mutate(methods, iface->name, sig->name)
                   ? IRON_RECEIVER_CHANGED : IRON_RECEIVER_READ;
    }
    return IRON_RECEIVER_UNKNOWN;
}

static const Iron_Type *receiver_type_of(const Iron_Node *call, const Iron_Node *target) {
    const Iron_Node *recv = iron_call_receiver(call, target);
    return recv ? iron_receiver_type(((const Iron_ExprNode *)recv)->resolved_type) : NULL;
}

bool iron_call_changes_receiver(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                const Iron_Node *target) {
    const Iron_Type *t = receiver_type_of(call, target);
    if (!t) return false;
    Iron_ReceiverUse use = iron_builtin_receiver_use(t, ((const Iron_MethodCallExpr *)call)->method);
    if (use != IRON_RECEIVER_UNKNOWN) return use == IRON_RECEIVER_CHANGED;
    /* A signature of an interface is a function declaration with a slot
     * for the receiver; a static method has none. */
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(table, target) : NULL;
    int self = s ? iron_borrow_summary_self_slot(s) : -1;
    return self >= 0 && (iron_borrow_summary_writes_slot(s, self) ||
                         iron_borrow_summary_param(s, self)->changes);
}

bool iron_call_may_change_receiver(const Iron_MethodIndex *methods, const Iron_Node *call,
                                   const Iron_Node *target) {
    const Iron_Type *t = receiver_type_of(call, target);
    const char *method = t ? ((const Iron_MethodCallExpr *)call)->method : NULL;
    if (!method) return false;
    Iron_ReceiverUse use = iron_builtin_receiver_use(t, method);
    if (use == IRON_RECEIVER_UNKNOWN && t->kind == IRON_TYPE_INTERFACE) {
        use = iron_iface_receiver_use(methods, t->interface.decl, method);
        /* A built-in of every interface value: `take()` leaves it empty. */
        if (use == IRON_RECEIVER_UNKNOWN) return strcmp(method, "copy") != 0;
    }
    if (use != IRON_RECEIVER_UNKNOWN) return use == IRON_RECEIVER_CHANGED;
    if (!target || target->kind != IRON_NODE_METHOD_DECL) return false;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)target;
    return !md->is_static && !md->is_readonly && !md->is_pure;
}

/* A method of the library that may change its object, by its tier. */
static bool library_changer(const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_METHOD_DECL) return false;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
    /* (the methods of a list are built in: the table has them) */
    return !md->is_static && !md->is_readonly && !md->is_pure && !md->is_init && !md->is_drop &&
           !md->is_copy && !md->is_array_extension &&
           iron_stdlib_origin_classify(d->span.filename) == 1;
}

bool iron_native_method_changes_self(const Iron_Node *method) {
    return library_changer(method) && iron_borrow_decl_is_foreign(method);
}

bool iron_native_call_changes_self(const Iron_BorrowSummaries *table, const Iron_Node *method,
                                   const Iron_Node *callee) {
    if (!callee || !library_changer(method) || !iron_borrow_decl_is_foreign(callee) ||
        iron_stdlib_origin_classify(callee->span.filename) != 1)
        return false;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, callee);
    return s && !s->declared;
}
