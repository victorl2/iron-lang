/* unseen_code.c — see unseen_code.h. */
#include "analyzer/unseen_code.h"

#include <stddef.h>

/* One line for each kind of node. The line of a kind that runs code names
 * what runs. */
static const unsigned char unseen_class[IRON_NODE_COUNT] = {
    /* Declarations. */
    [IRON_NODE_PROGRAM]         = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_IMPORT_DECL]     = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_OBJECT_DECL]     = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_INTERFACE_DECL]  = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_ENUM_DECL]       = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_FUNC_DECL]       = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_METHOD_DECL]     = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_PARAM]           = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_FIELD]           = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_MATCH_CASE]      = IRON_UNSEEN_NOT_CODE,   /* see IRON_NODE_MATCH */
    [IRON_NODE_ENUM_VARIANT]    = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_TYPE_ANNOTATION] = IRON_UNSEEN_NOT_CODE,
    [IRON_NODE_PATTERN]         = IRON_UNSEEN_NOT_CODE,   /* see IRON_NODE_MATCH */

    /* Statements. */
    [IRON_NODE_VAL_DECL]  = IRON_UNSEEN_BY_VALUE,   /* the binding takes a copy: `copy` */
    [IRON_NODE_VAR_DECL]  = IRON_UNSEEN_BY_VALUE,   /* the same */
    [IRON_NODE_ASSIGN]    = IRON_UNSEEN_BY_VALUE,   /* `drop` of the value replaced, `copy` of the new one */
    [IRON_NODE_MATCH]     = IRON_UNSEEN_BY_VALUE,   /* an arm binds a copy of a payload and destroys it: `copy`, `drop` */
    [IRON_NODE_FREE]      = IRON_UNSEEN_ALWAYS,     /* `drop` of what is freed */
    [IRON_NODE_SPAWN]     = IRON_UNSEEN_LATER,      /* the body runs on another thread, from here on */
    [IRON_NODE_DEFER]     = IRON_UNSEEN_LATER,      /* the body runs when the block ends */
    [IRON_NODE_WHILE]     = IRON_UNSEEN_AGAIN,
    [IRON_NODE_FOR]       = IRON_UNSEEN_AGAIN,      /* and each round binds a copy of an element */
    [IRON_NODE_RETURN]    = IRON_UNSEEN_NOTHING,    /* nothing of the function runs after it */
    [IRON_NODE_IF]        = IRON_UNSEEN_NOTHING,
    [IRON_NODE_BLOCK]     = IRON_UNSEEN_NOTHING,    /* its `defer` bodies: see IRON_NODE_DEFER */
    [IRON_NODE_BREAK]     = IRON_UNSEEN_NOTHING,
    [IRON_NODE_CONTINUE]  = IRON_UNSEEN_NOTHING,
    [IRON_NODE_LEAK]      = IRON_UNSEEN_NOTHING,    /* marks a binding: nothing runs */
    [IRON_NODE_IN_ARENA]  = IRON_UNSEEN_NOTHING,    /* what the block builds is built by its statements */

    /* Expressions. */
    [IRON_NODE_INT_LIT]       = IRON_UNSEEN_NOTHING,
    [IRON_NODE_FLOAT_LIT]     = IRON_UNSEEN_NOTHING,
    [IRON_NODE_STRING_LIT]    = IRON_UNSEEN_NOTHING,
    [IRON_NODE_BOOL_LIT]      = IRON_UNSEEN_NOTHING,
    [IRON_NODE_NULL_LIT]      = IRON_UNSEEN_NOTHING,
    [IRON_NODE_IDENT]         = IRON_UNSEEN_NOTHING,
    [IRON_NODE_UNARY]         = IRON_UNSEEN_NOTHING,
    [IRON_NODE_FIELD_ACCESS]  = IRON_UNSEEN_NOTHING,
    [IRON_NODE_IS]            = IRON_UNSEEN_NOTHING,
    [IRON_NODE_ERROR]         = IRON_UNSEEN_NOTHING,  /* reported where it was made */
    [IRON_NODE_INTERP_STRING] = IRON_UNSEEN_BY_VALUE, /* the text of an object: `to_string` */
    [IRON_NODE_BINARY]        = IRON_UNSEEN_BY_VALUE, /* `==` and `!=`: `equals` */
    [IRON_NODE_INDEX]         = IRON_UNSEEN_BY_VALUE, /* a map subscript: `hash`, `equals` */
    [IRON_NODE_CALL]          = IRON_UNSEEN_ALWAYS,
    [IRON_NODE_METHOD_CALL]   = IRON_UNSEEN_ALWAYS,
    [IRON_NODE_AWAIT]         = IRON_UNSEEN_ALWAYS,   /* other tasks run while this one waits */
    [IRON_NODE_SLICE]         = IRON_UNSEEN_ALWAYS,   /* copies the elements */
    [IRON_NODE_HEAP]          = IRON_UNSEEN_ALWAYS,   /* builds a value */
    [IRON_NODE_RC]            = IRON_UNSEEN_ALWAYS,
    [IRON_NODE_WEAK_RC_NULL]  = IRON_UNSEEN_ALWAYS,
    [IRON_NODE_COMPTIME]      = IRON_UNSEEN_ALWAYS,   /* stands for the value it computed */
    [IRON_NODE_CONSTRUCT]     = IRON_UNSEEN_ALWAYS,   /* `init`, and copies of the arguments */
    [IRON_NODE_ENUM_CONSTRUCT] = IRON_UNSEEN_ALWAYS,  /* copies of the payloads */
    [IRON_NODE_ARRAY_LIT]     = IRON_UNSEEN_ALWAYS,   /* copies of the elements */
    [IRON_NODE_MATCH_EXPR]    = IRON_UNSEEN_ALWAYS,   /* arms, and copies of what they bind and give */
    [IRON_NODE_LAMBDA]        = IRON_UNSEEN_LATER,    /* copies what it captures; the body runs when called */
};

Iron_UnseenCode iron_unseen_code_of(Iron_NodeKind kind) {
    if ((int)kind < 0 || (int)kind >= (int)IRON_NODE_COUNT) return IRON_UNSEEN_UNCLASSIFIED;
    return (Iron_UnseenCode)unseen_class[kind];
}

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
