/* unseen_code.c — see unseen_code.h. */
#include "analyzer/unseen_code.h"

#include <stddef.h>

const char *iron_unseen_code_name(Iron_NodeKind kind) {
    switch ((int)kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_AWAIT:
            return "this call";
        case IRON_NODE_LAMBDA:        return "this closure";
        case IRON_NODE_BINARY:        return "this comparison";
        case IRON_NODE_INDEX:         return "this subscript";
        case IRON_NODE_INTERP_STRING: return "this interpolation";
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL:
            return "this binding";
        case IRON_NODE_ASSIGN:        return "this assignment";
        case IRON_NODE_MATCH:         return "this match";
        case IRON_NODE_WHILE: case IRON_NODE_FOR:
            return "this loop";
        case IRON_NODE_DEFER:         return "this `defer`, whose body runs when the block ends,";
        case IRON_NODE_FREE: case IRON_NODE_SPAWN:
            return "this statement";
        default:
            break;
    }
    /* Statements come before IRON_NODE_INT_LIT in Iron_NodeKind. */
    return (int)kind < (int)IRON_NODE_INT_LIT ? "this statement" : "this expression";
}

static bool runs_no_user_code(const Iron_Type *t, int depth) {
    if (!t || depth > 8) return false;
    /* Every number type, Bool and String. */
    if (t->kind <= IRON_TYPE_STRING) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULL: case IRON_TYPE_VOID: case IRON_TYPE_SIMD:
        case IRON_TYPE_ERROR:   /* reported where it was made */
            return true;
        case IRON_TYPE_ENUM:
            /* An enum of plain variants is a number. */
            return t->enu.decl && !t->enu.decl->has_payloads &&
                   t->enu.type_arg_count == 0;
        case IRON_TYPE_NULLABLE:
            return runs_no_user_code(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return runs_no_user_code(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!runs_no_user_code(t->tuple.elem_types[i], depth + 1)) return false;
            return true;
        default:
            /* An object, an interface value, an enum with payloads, a
             * handle, a pointer, a view, a function value, a type
             * parameter: may have a block, or holds something that has. */
            return false;
    }
}

bool iron_type_runs_no_user_code(const Iron_Type *t) {
    return runs_no_user_code(t, 0);
}
