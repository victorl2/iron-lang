#include "parser/ast.h"
#include "vendor/stb_ds.h"
#include <stddef.h>
#include <string.h>

/* ── Node kind names ─────────────────────────────────────────────────────── */

static const char *s_node_kind_names[IRON_NODE_COUNT] = {
    [IRON_NODE_PROGRAM]         = "Program",
    [IRON_NODE_IMPORT_DECL]     = "ImportDecl",
    [IRON_NODE_OBJECT_DECL]     = "ObjectDecl",
    [IRON_NODE_INTERFACE_DECL]  = "InterfaceDecl",
    [IRON_NODE_ENUM_DECL]       = "EnumDecl",
    [IRON_NODE_FUNC_DECL]       = "FuncDecl",
    [IRON_NODE_METHOD_DECL]     = "MethodDecl",
    [IRON_NODE_VAL_DECL]        = "ValDecl",
    [IRON_NODE_VAR_DECL]        = "VarDecl",
    [IRON_NODE_ASSIGN]          = "AssignStmt",
    [IRON_NODE_RETURN]          = "ReturnStmt",
    [IRON_NODE_IF]              = "IfStmt",
    [IRON_NODE_WHILE]           = "WhileStmt",
    [IRON_NODE_FOR]             = "ForStmt",
    [IRON_NODE_MATCH]           = "MatchStmt",
    [IRON_NODE_DEFER]           = "DeferStmt",
    [IRON_NODE_BREAK]           = "BreakStmt",
    [IRON_NODE_CONTINUE]        = "ContinueStmt",
    [IRON_NODE_FREE]            = "FreeStmt",
    [IRON_NODE_LEAK]            = "LeakStmt",
    [IRON_NODE_SPAWN]           = "SpawnStmt",
    [IRON_NODE_BLOCK]           = "Block",
    [IRON_NODE_IN_ARENA]        = "InArenaBlock",  /* Phase 28 ARENA-02 */
    [IRON_NODE_INT_LIT]         = "IntLit",
    [IRON_NODE_FLOAT_LIT]       = "FloatLit",
    [IRON_NODE_STRING_LIT]      = "StringLit",
    [IRON_NODE_INTERP_STRING]   = "InterpString",
    [IRON_NODE_BOOL_LIT]        = "BoolLit",
    [IRON_NODE_NULL_LIT]        = "NullLit",
    [IRON_NODE_IDENT]           = "Ident",
    [IRON_NODE_BINARY]          = "BinaryExpr",
    [IRON_NODE_UNARY]           = "UnaryExpr",
    [IRON_NODE_CALL]            = "CallExpr",
    [IRON_NODE_METHOD_CALL]     = "MethodCallExpr",
    [IRON_NODE_FIELD_ACCESS]    = "FieldAccess",
    [IRON_NODE_INDEX]           = "IndexExpr",
    [IRON_NODE_SLICE]           = "SliceExpr",
    [IRON_NODE_LAMBDA]          = "LambdaExpr",
    [IRON_NODE_HEAP]            = "HeapExpr",
    [IRON_NODE_RC]              = "RcExpr",
    [IRON_NODE_WEAK_RC_NULL]    = "WeakRcNullExpr",  /* Phase 27 POL-08 */
    [IRON_NODE_COMPTIME]        = "ComptimeExpr",
    [IRON_NODE_IS]              = "IsExpr",
    [IRON_NODE_CONSTRUCT]       = "ConstructExpr",
    [IRON_NODE_ARRAY_LIT]       = "ArrayLit",
    [IRON_NODE_AWAIT]           = "AwaitExpr",
    [IRON_NODE_MATCH_EXPR]      = "MatchExpr",
    [IRON_NODE_ERROR]           = "ErrorNode",
    [IRON_NODE_PARAM]           = "Param",
    [IRON_NODE_FIELD]           = "Field",
    [IRON_NODE_MATCH_CASE]      = "MatchCase",
    [IRON_NODE_ENUM_VARIANT]    = "EnumVariant",
    [IRON_NODE_TYPE_ANNOTATION] = "TypeAnnotation",
    [IRON_NODE_PATTERN]         = "Pattern",
    [IRON_NODE_ENUM_CONSTRUCT]  = "EnumConstruct",
};

const char *iron_node_kind_str(Iron_NodeKind kind) {
    if (kind < 0 || kind >= IRON_NODE_COUNT) return "<unknown>";
    const char *s = s_node_kind_names[kind];
    return s ? s : "<unknown>";
}

/* ── Walk helpers ────────────────────────────────────────────────────────── */

static void walk_children(Iron_Node **children, int count, Iron_VisitSlot visit, void *ctx) {
    for (int i = 0; i < count; i++) {
        if (children[i]) visit(&children[i], ctx);
    }
}

void iron_ast_visit_children(Iron_Node *root, Iron_VisitSlot visit, void *ctx) {
    if (!root || !visit) return;
    switch (root->kind) {
        case IRON_NODE_PROGRAM: {
            Iron_Program *n = (Iron_Program *)root;
            walk_children(n->decls, n->decl_count, visit, ctx);
            break;
        }
        case IRON_NODE_IMPORT_DECL:
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            /* leaf — no child nodes */
            break;
        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *n = (Iron_ObjectDecl *)root;
            walk_children(n->generic_params, n->generic_param_count, visit, ctx);
            walk_children(n->fields, n->field_count, visit, ctx);
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            Iron_InterfaceDecl *n = (Iron_InterfaceDecl *)root;
            walk_children(n->method_sigs, n->method_count, visit, ctx);
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            Iron_EnumDecl *n = (Iron_EnumDecl *)root;
            walk_children(n->variants, n->variant_count, visit, ctx);
            break;
        }
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *n = (Iron_FuncDecl *)root;
            walk_children(n->generic_params, n->generic_param_count, visit, ctx);
            walk_children(n->params, n->param_count, visit, ctx);
            if (n->return_type) visit(&n->return_type, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *n = (Iron_MethodDecl *)root;
            walk_children(n->generic_params, n->generic_param_count, visit, ctx);
            walk_children(n->params, n->param_count, visit, ctx);
            if (n->return_type) visit(&n->return_type, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_PARAM: {
            Iron_Param *n = (Iron_Param *)root;
            if (n->type_ann) visit(&n->type_ann, ctx);
            break;
        }
        case IRON_NODE_FIELD: {
            Iron_Field *n = (Iron_Field *)root;
            if (n->type_ann) visit(&n->type_ann, ctx);
            break;
        }
        case IRON_NODE_ENUM_VARIANT: {
            Iron_EnumVariant *n = (Iron_EnumVariant *)root;
            walk_children(n->payload_type_anns, n->payload_count, visit, ctx);
            break;
        }
        case IRON_NODE_TYPE_ANNOTATION: {
            Iron_TypeAnnotation *n = (Iron_TypeAnnotation *)root;
            walk_children(n->generic_args, n->generic_arg_count, visit, ctx);
            if (n->array_size) visit(&n->array_size, ctx);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *n = (Iron_ValDecl *)root;
            if (n->type_ann) visit(&n->type_ann, ctx);
            if (n->init) visit(&n->init, ctx);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *n = (Iron_VarDecl *)root;
            if (n->type_ann) visit(&n->type_ann, ctx);
            if (n->init) visit(&n->init, ctx);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *n = (Iron_AssignStmt *)root;
            if (n->target) visit(&n->target, ctx);
            if (n->value) visit(&n->value, ctx);
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *n = (Iron_ReturnStmt *)root;
            if (n->value) visit(&n->value, ctx);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *n = (Iron_IfStmt *)root;
            if (n->condition) visit(&n->condition, ctx);
            if (n->body) visit(&n->body, ctx);
            walk_children(n->elif_conds, n->elif_count, visit, ctx);
            walk_children(n->elif_bodies, n->elif_count, visit, ctx);
            if (n->else_body) visit(&n->else_body, ctx);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *n = (Iron_WhileStmt *)root;
            if (n->condition) visit(&n->condition, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *n = (Iron_ForStmt *)root;
            if (n->iterable) visit(&n->iterable, ctx);
            if (n->pool_expr) visit(&n->pool_expr, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_IN_ARENA: {  /* Phase 28 ARENA-02 (Plan 28-03) */
            Iron_InArenaBlock *n = (Iron_InArenaBlock *)root;
            if (n->arena_expr) visit(&n->arena_expr, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *n = (Iron_MatchStmt *)root;
            if (n->subject) visit(&n->subject, ctx);
            walk_children(n->cases, n->case_count, visit, ctx);
            if (n->else_body) visit(&n->else_body, ctx);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *n = (Iron_MatchCase *)root;
            if (n->pattern) visit(&n->pattern, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *n = (Iron_DeferStmt *)root;
            if (n->expr) visit(&n->expr, ctx);
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *n = (Iron_FreeStmt *)root;
            if (n->expr) visit(&n->expr, ctx);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *n = (Iron_LeakStmt *)root;
            if (n->expr) visit(&n->expr, ctx);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *n = (Iron_SpawnStmt *)root;
            if (n->pool_expr) visit(&n->pool_expr, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *n = (Iron_Block *)root;
            walk_children(n->stmts, n->stmt_count, visit, ctx);
            break;
        }
        /* Literal leaves */
        case IRON_NODE_INT_LIT:
        case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT:
        case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT:
        case IRON_NODE_ERROR:
            break;
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *n = (Iron_InterpString *)root;
            walk_children(n->parts, n->part_count, visit, ctx);
            break;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *n = (Iron_BinaryExpr *)root;
            if (n->left) visit(&n->left, ctx);
            if (n->right) visit(&n->right, ctx);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *n = (Iron_UnaryExpr *)root;
            if (n->operand) visit(&n->operand, ctx);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *n = (Iron_CallExpr *)root;
            if (n->callee) visit(&n->callee, ctx);
            walk_children(n->args, n->arg_count, visit, ctx);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *n = (Iron_MethodCallExpr *)root;
            if (n->object) visit(&n->object, ctx);
            walk_children(n->args, n->arg_count, visit, ctx);
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *n = (Iron_FieldAccess *)root;
            if (n->object) visit(&n->object, ctx);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *n = (Iron_IndexExpr *)root;
            if (n->object) visit(&n->object, ctx);
            if (n->index) visit(&n->index, ctx);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *n = (Iron_SliceExpr *)root;
            if (n->object) visit(&n->object, ctx);
            if (n->start) visit(&n->start, ctx);
            if (n->end) visit(&n->end, ctx);
            break;
        }
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *n = (Iron_LambdaExpr *)root;
            walk_children(n->params, n->param_count, visit, ctx);
            if (n->return_type) visit(&n->return_type, ctx);
            if (n->body) visit(&n->body, ctx);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *n = (Iron_HeapExpr *)root;
            /* the arena of `heap(in: EXPR) T()` */
            if (n->arena_expr) visit(&n->arena_expr, ctx);
            if (n->inner) visit(&n->inner, ctx);
            break;
        }
        case IRON_NODE_RC: {
            Iron_RcExpr *n = (Iron_RcExpr *)root;
            if (n->inner) visit(&n->inner, ctx);
            break;
        }
        case IRON_NODE_WEAK_RC_NULL:
            /* Phase 27 POL-08: leaf node — no children to walk. */
            break;
        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *n = (Iron_ComptimeExpr *)root;
            if (n->inner) visit(&n->inner, ctx);
            break;
        }
        case IRON_NODE_IS: {
            Iron_IsExpr *n = (Iron_IsExpr *)root;
            if (n->expr) visit(&n->expr, ctx);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *n = (Iron_AwaitExpr *)root;
            if (n->handle) visit(&n->handle, ctx);
            break;
        }
        case IRON_NODE_MATCH_EXPR: {
            Iron_MatchExpr *n = (Iron_MatchExpr *)root;
            if (n->match) visit(&n->match, ctx);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *n = (Iron_ConstructExpr *)root;
            walk_children(n->args, n->arg_count, visit, ctx);
            walk_children(n->generic_args, n->generic_arg_count, visit, ctx);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *n = (Iron_ArrayLit *)root;
            if (n->type_ann) visit(&n->type_ann, ctx);
            if (n->size) visit(&n->size, ctx);
            walk_children(n->elements, n->element_count, visit, ctx);
            break;
        }
        case IRON_NODE_PATTERN: {
            Iron_Pattern *n = (Iron_Pattern *)root;
            walk_children(n->nested_patterns, n->binding_count, visit, ctx);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *n = (Iron_EnumConstruct *)root;
            walk_children(n->args, n->arg_count, visit, ctx);
            break;
        }
        case IRON_NODE_COUNT:
            break;
    }
}

static void walk_child(Iron_Node **slot, void *ctx) {
    iron_ast_walk(*slot, ctx);
}

void iron_ast_walk(Iron_Node *root, Iron_Visitor *v) {
    if (!root || !v || !v->visit_node) return;
    if (!v->visit_node(v, root)) return;
    iron_ast_visit_children(root, walk_child, v);
    if (v->post_visit) v->post_visit(v, root);
}

bool iron_node_doc(const Iron_Node *n, const char **doc,
                   const Iron_Directive **dirs, int *count) {
    const char *d = NULL;
    const Iron_Directive *x = NULL;
    int c = 0;
    bool ok = true;
    switch (n ? (int)n->kind : -1) {
#define TAKE(T) { const T *p = (const T *)n; d = p->doc_comment; \
                  x = p->directives; c = p->directive_count; break; }
        case IRON_NODE_IMPORT_DECL:    TAKE(Iron_ImportDecl)
        case IRON_NODE_OBJECT_DECL:    TAKE(Iron_ObjectDecl)
        case IRON_NODE_INTERFACE_DECL: TAKE(Iron_InterfaceDecl)
        case IRON_NODE_ENUM_DECL:      TAKE(Iron_EnumDecl)
        case IRON_NODE_FUNC_DECL:      TAKE(Iron_FuncDecl)
        case IRON_NODE_METHOD_DECL:    TAKE(Iron_MethodDecl)
        case IRON_NODE_VAL_DECL:       TAKE(Iron_ValDecl)
        case IRON_NODE_VAR_DECL:       TAKE(Iron_VarDecl)
        case IRON_NODE_FIELD:          TAKE(Iron_Field)
        case IRON_NODE_ENUM_VARIANT:   TAKE(Iron_EnumVariant)
#undef TAKE
        default: ok = false; break;
    }
    if (doc) *doc = d;
    if (dirs) *dirs = x;
    if (count) *count = c;
    return ok;
}

typedef struct {
    const struct Iron_Symbol *sym;
    const char *name;
    bool found;
} NamesBindingWalk;

static bool names_binding_visit(Iron_Visitor *v, Iron_Node *n) {
    NamesBindingWalk *w = (NamesBindingWalk *)v->ctx;
    if (w->found) return false;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)n;
        if (id->resolved_sym ? id->resolved_sym == w->sym
                             : (id->name && w->name && strcmp(id->name, w->name) == 0))
            w->found = true;
    }
    return !w->found;
}

bool iron_ast_names_binding(Iron_Node *root, const struct Iron_Symbol *sym, const char *name) {
    if (!root || (!sym && !name)) return false;
    NamesBindingWalk w = { sym, name, false };
    Iron_Visitor v = { &w, names_binding_visit, NULL };
    iron_ast_walk(root, &v);
    return w.found;
}

bool iron_type_ann_mentions_self(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION) return false;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)n;
    if (ta->is_self_type || (ta->name && strcmp(ta->name, "Self") == 0)) return true;
    for (int i = 0; i < ta->generic_arg_count; i++)
        if (iron_type_ann_mentions_self(ta->generic_args[i])) return true;
    for (int i = 0; i < ta->func_param_count; i++)
        if (iron_type_ann_mentions_self(ta->func_params[i])) return true;
    for (int i = 0; i < ta->tuple_elem_count; i++)
        if (iron_type_ann_mentions_self(ta->tuple_elems[i])) return true;
    return iron_type_ann_mentions_self(ta->func_return) ||
           iron_type_ann_mentions_self(ta->pointer_pointee) ||
           iron_type_ann_mentions_self(ta->weak_rc_inner) ||
           iron_type_ann_mentions_self(ta->rc_inner) ||
           iron_type_ann_mentions_self(ta->array_elem_ann);
}

bool iron_iface_sig_dispatchable(const Iron_FuncDecl *sig) {
    if (!sig || sig->is_static) return false;
    for (int i = 0; i < sig->param_count; i++) {
        Iron_Param *p = (Iron_Param *)sig->params[i];
        if (p && p->kind == IRON_NODE_PARAM && iron_type_ann_mentions_self(p->type_ann))
            return false;
    }
    Iron_Node *rt = sig->return_type;
    if (rt && rt->kind == IRON_NODE_TYPE_ANNOTATION && iron_type_ann_mentions_self(rt)) {
        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)rt;
        bool plain = (ta->is_self_type || (ta->name && strcmp(ta->name, "Self") == 0)) &&
                     !ta->is_nullable && !ta->is_array && !ta->is_pointer && !ta->is_rc &&
                     !ta->is_weak_rc && ta->generic_arg_count == 0;
        if (!plain) return false;
    }
    return true;
}

/* ── Deep copy ───────────────────────────────────────────────────────────── */

/* Every node and node array met once: a subtree or array the parser shares
 * between two places (a function type's parameters, a desugared call's
 * arguments) is shared the same way in the copy. */
typedef struct {
    Iron_Arena *arena;
    struct { const void *key; void *value; } *seen;
    bool generated;
} Cloner;

_Static_assert(IRON_NODE_COUNT == 55, "iron_ast_clone: a new node kind needs a case");

static size_t node_size(Iron_NodeKind k) {
    switch (k) {
        case IRON_NODE_PROGRAM:         return sizeof(Iron_Program);
        case IRON_NODE_IMPORT_DECL:     return sizeof(Iron_ImportDecl);
        case IRON_NODE_OBJECT_DECL:     return sizeof(Iron_ObjectDecl);
        case IRON_NODE_INTERFACE_DECL:  return sizeof(Iron_InterfaceDecl);
        case IRON_NODE_ENUM_DECL:       return sizeof(Iron_EnumDecl);
        case IRON_NODE_FUNC_DECL:       return sizeof(Iron_FuncDecl);
        case IRON_NODE_METHOD_DECL:     return sizeof(Iron_MethodDecl);
        case IRON_NODE_VAL_DECL:        return sizeof(Iron_ValDecl);
        case IRON_NODE_VAR_DECL:        return sizeof(Iron_VarDecl);
        case IRON_NODE_ASSIGN:          return sizeof(Iron_AssignStmt);
        case IRON_NODE_RETURN:          return sizeof(Iron_ReturnStmt);
        case IRON_NODE_IF:              return sizeof(Iron_IfStmt);
        case IRON_NODE_WHILE:           return sizeof(Iron_WhileStmt);
        case IRON_NODE_FOR:             return sizeof(Iron_ForStmt);
        case IRON_NODE_MATCH:           return sizeof(Iron_MatchStmt);
        case IRON_NODE_DEFER:           return sizeof(Iron_DeferStmt);
        case IRON_NODE_FREE:            return sizeof(Iron_FreeStmt);
        case IRON_NODE_LEAK:            return sizeof(Iron_LeakStmt);
        case IRON_NODE_SPAWN:           return sizeof(Iron_SpawnStmt);
        case IRON_NODE_BLOCK:           return sizeof(Iron_Block);
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:        return sizeof(Iron_LoopJumpStmt);
        case IRON_NODE_IN_ARENA:        return sizeof(Iron_InArenaBlock);
        case IRON_NODE_INT_LIT:         return sizeof(Iron_IntLit);
        case IRON_NODE_FLOAT_LIT:       return sizeof(Iron_FloatLit);
        case IRON_NODE_STRING_LIT:      return sizeof(Iron_StringLit);
        case IRON_NODE_INTERP_STRING:   return sizeof(Iron_InterpString);
        case IRON_NODE_BOOL_LIT:        return sizeof(Iron_BoolLit);
        case IRON_NODE_NULL_LIT:        return sizeof(Iron_NullLit);
        case IRON_NODE_IDENT:           return sizeof(Iron_Ident);
        case IRON_NODE_BINARY:          return sizeof(Iron_BinaryExpr);
        case IRON_NODE_UNARY:           return sizeof(Iron_UnaryExpr);
        case IRON_NODE_CALL:            return sizeof(Iron_CallExpr);
        case IRON_NODE_METHOD_CALL:     return sizeof(Iron_MethodCallExpr);
        case IRON_NODE_FIELD_ACCESS:    return sizeof(Iron_FieldAccess);
        case IRON_NODE_INDEX:           return sizeof(Iron_IndexExpr);
        case IRON_NODE_SLICE:           return sizeof(Iron_SliceExpr);
        case IRON_NODE_LAMBDA:          return sizeof(Iron_LambdaExpr);
        case IRON_NODE_HEAP:            return sizeof(Iron_HeapExpr);
        case IRON_NODE_RC:              return sizeof(Iron_RcExpr);
        case IRON_NODE_WEAK_RC_NULL:    return sizeof(Iron_WeakRcNullExpr);
        case IRON_NODE_COMPTIME:        return sizeof(Iron_ComptimeExpr);
        case IRON_NODE_IS:              return sizeof(Iron_IsExpr);
        case IRON_NODE_CONSTRUCT:       return sizeof(Iron_ConstructExpr);
        case IRON_NODE_ARRAY_LIT:       return sizeof(Iron_ArrayLit);
        case IRON_NODE_AWAIT:           return sizeof(Iron_AwaitExpr);
        case IRON_NODE_MATCH_EXPR:      return sizeof(Iron_MatchExpr);
        case IRON_NODE_ERROR:           return sizeof(Iron_ErrorNode);
        case IRON_NODE_PARAM:           return sizeof(Iron_Param);
        case IRON_NODE_FIELD:           return sizeof(Iron_Field);
        case IRON_NODE_MATCH_CASE:      return sizeof(Iron_MatchCase);
        case IRON_NODE_ENUM_VARIANT:    return sizeof(Iron_EnumVariant);
        case IRON_NODE_TYPE_ANNOTATION: return sizeof(Iron_TypeAnnotation);
        case IRON_NODE_PATTERN:         return sizeof(Iron_Pattern);
        case IRON_NODE_ENUM_CONSTRUCT:  return sizeof(Iron_EnumConstruct);
        case IRON_NODE_COUNT:           break;
    }
    return 0;
}

static void *cl_seen(Cloner *c, const void *p) {
    ptrdiff_t i = hmgeti(c->seen, p);
    return i >= 0 ? c->seen[i].value : NULL;
}

static Iron_Node *cl_node(Cloner *c, const Iron_Node *n);

/* A copy of the node array `arr` of `count` elements (an arena array, so
 * arrlen() works on it). An empty array is kept as it is. */
static Iron_Node **cl_nodes(Cloner *c, Iron_Node *const *arr, int count) {
    if (!arr || count <= 0) return (Iron_Node **)arr;
    Iron_Node **done = (Iron_Node **)cl_seen(c, arr);
    if (done) return done;
    Iron_Node **out = (Iron_Node **)iron_arena_arr_new(c->arena, (size_t)count,
                                                        sizeof(Iron_Node *));
    if (!out) iron_oom_abort("ast.c:iron_ast_clone array");
    hmput(c->seen, (const void *)arr, (void *)out);
    for (int i = 0; i < count; i++) out[i] = cl_node(c, arr[i]);
    return out;
}

/* Arrays of plain values (names, flags) are copied too: a pass may edit
 * one in place. */
static void *cl_plain(Cloner *c, const void *arr, int count, size_t elem) {
    if (!arr || count <= 0) return (void *)arr;
    void *done = cl_seen(c, arr);
    if (done) return done;
    void *out = iron_arena_arr_new(c->arena, (size_t)count, elem);
    if (!out) iron_oom_abort("ast.c:iron_ast_clone values");
    memcpy(out, arr, (size_t)count * elem);
    hmput(c->seen, arr, out);
    return out;
}

#define CL(f)         (n->f = cl_node(c, n->f))
#define CLN(f, count) (n->f = cl_nodes(c, n->f, n->count))
#define CLV(f, count) (n->f = cl_plain(c, n->f, n->count, sizeof *n->f))

static Iron_Node *cl_node(Cloner *c, const Iron_Node *src) {
    if (!src) return NULL;
    Iron_Node *done = (Iron_Node *)cl_seen(c, src);
    if (done) return done;
    size_t size = node_size(src->kind);
    if (!size) iron_ice("iron_ast_clone: node kind %d", (int)src->kind);
    Iron_Node *copy = (Iron_Node *)iron_arena_alloc(c->arena, size, _Alignof(max_align_t));
    if (!copy) iron_oom_abort("ast.c:iron_ast_clone node");
    memcpy(copy, src, size);
    hmput(c->seen, (const void *)src, (void *)copy);
    switch (copy->kind) {
        case IRON_NODE_PROGRAM: {
            Iron_Program *n = (Iron_Program *)copy;
            CLN(decls, decl_count);
            break;
        }
        case IRON_NODE_IMPORT_DECL:
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
        case IRON_NODE_INT_LIT:
        case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT:
        case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT:
        case IRON_NODE_ERROR:
            break;
        case IRON_NODE_OBJECT_DECL: {
            Iron_ObjectDecl *n = (Iron_ObjectDecl *)copy;
            CLN(fields, field_count);
            CLN(generic_params, generic_param_count);
            CLV(implements_names, implements_count);
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            Iron_InterfaceDecl *n = (Iron_InterfaceDecl *)copy;
            CLN(method_sigs, method_count);
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            Iron_EnumDecl *n = (Iron_EnumDecl *)copy;
            CLN(variants, variant_count);
            CLN(generic_params, generic_param_count);
            break;
        }
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *n = (Iron_FuncDecl *)copy;
            CLN(params, param_count);
            CL(return_type);
            CL(body);
            CLN(generic_params, generic_param_count);
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *n = (Iron_MethodDecl *)copy;
            CLN(params, param_count);
            CL(return_type);
            CL(body);
            CLN(generic_params, generic_param_count);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *n = (Iron_ValDecl *)copy;
            CL(type_ann);
            CL(init);
            CLV(binding_names, binding_count);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *n = (Iron_VarDecl *)copy;
            CL(type_ann);
            CL(init);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *n = (Iron_AssignStmt *)copy;
            CL(target);
            CL(value);
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *n = (Iron_ReturnStmt *)copy;
            CL(value);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *n = (Iron_IfStmt *)copy;
            CL(condition);
            CL(body);
            CLN(elif_conds, elif_count);
            CLN(elif_bodies, elif_count);
            CL(else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *n = (Iron_WhileStmt *)copy;
            CL(condition);
            CL(body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *n = (Iron_ForStmt *)copy;
            CL(iterable);
            CL(body);
            CL(pool_expr);
            n->pfor_captures = NULL;
            n->pfor_capture_count = 0;
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *n = (Iron_MatchStmt *)copy;
            CL(subject);
            CLN(cases, case_count);
            CL(else_body);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *n = (Iron_DeferStmt *)copy;
            CL(expr);
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *n = (Iron_FreeStmt *)copy;
            CL(expr);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *n = (Iron_LeakStmt *)copy;
            CL(expr);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *n = (Iron_SpawnStmt *)copy;
            CL(pool_expr);
            CL(body);
            n->captures = NULL;
            n->capture_count = 0;
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *n = (Iron_Block *)copy;
            CLN(stmts, stmt_count);
            break;
        }
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *n = (Iron_InArenaBlock *)copy;
            CL(arena_expr);
            CL(body);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *n = (Iron_InterpString *)copy;
            CLN(parts, part_count);
            break;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *n = (Iron_BinaryExpr *)copy;
            CL(left);
            CL(right);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *n = (Iron_UnaryExpr *)copy;
            CL(operand);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *n = (Iron_CallExpr *)copy;
            CL(callee);
            CLN(args, arg_count);
            CL(desugared);
            CL(generic_callee);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *n = (Iron_MethodCallExpr *)copy;
            if (c->generated) n->is_generated = true;
            CL(object);
            CLN(args, arg_count);
            CLN(generic_args, generic_arg_count);
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *n = (Iron_FieldAccess *)copy;
            if (c->generated) n->is_generated = true;
            CL(object);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *n = (Iron_IndexExpr *)copy;
            CL(object);
            CL(index);
            CLN(type_args, type_arg_count);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *n = (Iron_SliceExpr *)copy;
            CL(object);
            CL(start);
            CL(end);
            break;
        }
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *n = (Iron_LambdaExpr *)copy;
            CLN(params, param_count);
            CL(return_type);
            CL(body);
            n->captures = NULL;
            n->capture_count = 0;
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *n = (Iron_HeapExpr *)copy;
            CL(inner);
            CL(arena_expr);
            break;
        }
        case IRON_NODE_RC: {
            Iron_RcExpr *n = (Iron_RcExpr *)copy;
            CL(inner);
            CL(list_literal);
            break;
        }
        case IRON_NODE_WEAK_RC_NULL: {
            Iron_WeakRcNullExpr *n = (Iron_WeakRcNullExpr *)copy;
            CL(alloc_inner);
            break;
        }
        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *n = (Iron_ComptimeExpr *)copy;
            CL(inner);
            break;
        }
        case IRON_NODE_IS: {
            Iron_IsExpr *n = (Iron_IsExpr *)copy;
            CL(expr);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *n = (Iron_AwaitExpr *)copy;
            CL(handle);
            break;
        }
        case IRON_NODE_MATCH_EXPR: {
            Iron_MatchExpr *n = (Iron_MatchExpr *)copy;
            CL(match);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *n = (Iron_ConstructExpr *)copy;
            CLN(args, arg_count);
            CLN(generic_args, generic_arg_count);
            CL(desugared);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *n = (Iron_ArrayLit *)copy;
            CL(type_ann);
            CL(size);
            CLN(elements, element_count);
            break;
        }
        case IRON_NODE_PARAM: {
            Iron_Param *n = (Iron_Param *)copy;
            CL(type_ann);
            break;
        }
        case IRON_NODE_FIELD: {
            Iron_Field *n = (Iron_Field *)copy;
            CL(type_ann);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *n = (Iron_MatchCase *)copy;
            CL(pattern);
            CL(body);
            break;
        }
        case IRON_NODE_ENUM_VARIANT: {
            Iron_EnumVariant *n = (Iron_EnumVariant *)copy;
            CLN(payload_type_anns, payload_count);
            CLV(payload_is_boxed, payload_count);
            break;
        }
        case IRON_NODE_TYPE_ANNOTATION: {
            Iron_TypeAnnotation *n = (Iron_TypeAnnotation *)copy;
            CLN(generic_args, generic_arg_count);
            CL(array_size);
            CLN(func_params, func_param_count);
            CL(func_return);
            CLN(tuple_elems, tuple_elem_count);
            CL(pointer_pointee);
            CL(weak_rc_inner);
            CL(rc_inner);
            CL(array_elem_ann);
            break;
        }
        case IRON_NODE_PATTERN: {
            Iron_Pattern *n = (Iron_Pattern *)copy;
            CLN(nested_patterns, binding_count);
            CLV(binding_names, binding_count);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *n = (Iron_EnumConstruct *)copy;
            if (c->generated) n->reserved_flags[1] = true;  /* written in generated code */
            CLN(args, arg_count);
            CLN(reserved_generic_args, reserved_generic_arg_count);
            break;
        }
        case IRON_NODE_COUNT:
            break;
    }
    return copy;
}

#undef CL
#undef CLN
#undef CLV

Iron_Node *iron_ast_clone(Iron_Arena *arena, const Iron_Node *node, bool generated) {
    Cloner c = { arena, NULL, generated };
    Iron_Node *copy = cl_node(&c, node);
    hmfree(c.seen);
    return copy;
}
