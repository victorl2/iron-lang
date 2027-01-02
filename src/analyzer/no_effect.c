/* W0621: a statement that is an expression with no effect (#1858).
 *
 * `pos == target` written for `pos = target` is evaluated and thrown away.
 * A comparison is reported whatever its operands are, since its answer is
 * lost even when an operand calls a function. Any other expression is
 * reported when nothing in it calls, constructs, allocates or waits.
 *
 * What is not reported: an element, a slice, a read through a pointer and
 * a division that stand alone. Each can stop the program, which is an
 * effect, and a test of such a stop is written that way. */
#include "analyzer/no_effect.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "parser/printer.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    Iron_Visitor base;
    bool         acts;
} Acts;

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Acts *a = (Acts *)v;
    switch ((int)n->kind) {
        case IRON_NODE_CALL:
            /* `Int(x)` and the like only convert. */
            if (((const Iron_CallExpr *)n)->is_primitive_cast) return true;
            a->acts = true;
            return false;
        case IRON_NODE_METHOD_CALL:
            if (((const Iron_MethodCallExpr *)n)->is_builtin_len) return true;
            a->acts = true;
            return false;
        case IRON_NODE_CONSTRUCT:
        case IRON_NODE_AWAIT:
        case IRON_NODE_HEAP:
        case IRON_NODE_RC:
        case IRON_NODE_COMPTIME:
        case IRON_NODE_MATCH_EXPR:
        case IRON_NODE_SPAWN:
        case IRON_NODE_ERROR:
            a->acts = true;
            return false;
        case IRON_NODE_LAMBDA:
            return false;   /* made, not run */
        case IRON_NODE_UNARY:
            if ((int)((const Iron_UnaryExpr *)n)->op == IRON_TOK_TRY) a->acts = true;
            return !a->acts;
        default:
            return true;
    }
}

static bool acts(const Iron_Node *expr) {
    Acts a;
    memset(&a, 0, sizeof a);
    a.base.visit_node = visit;
    iron_ast_walk((Iron_Node *)expr, &a.base);
    return a.acts;
}

/* Can the operation at the root of `expr` stop the program? */
static bool can_stop(const Iron_Node *expr) {
    switch ((int)expr->kind) {
        case IRON_NODE_INDEX:
        case IRON_NODE_SLICE:
            return true;
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)expr;
            return fa->is_auto_deref || (fa->object && can_stop(fa->object));
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)expr;
            return (int)u->op == IRON_TOK_STAR || (u->operand && can_stop(u->operand));
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)expr;
            return (int)b->op == IRON_TOK_SLASH || (int)b->op == IRON_TOK_PERCENT;
        }
        default:
            return false;
    }
}

static bool is_comparison(const Iron_Node *expr) {
    if (expr->kind != IRON_NODE_BINARY) return false;
    switch ((int)((const Iron_BinaryExpr *)expr)->op) {
        case IRON_TOK_EQUALS:
        case IRON_TOK_NOT_EQUALS:
        case IRON_TOK_LESS:
        case IRON_TOK_LESS_EQ:
        case IRON_TOK_GREATER:
        case IRON_TOK_GREATER_EQ:
            return true;
        default:
            return false;
    }
}

static const char *keep(Iron_Arena *arena, const char *text) {
    return iron_arena_strdup(arena, text, strlen(text));
}

const char *iron_no_effect_message(const Iron_Node *expr, Iron_Arena *arena, const char **help) {
    *help = "use the value, or remove the statement";
    char text[256];
    if (is_comparison(expr)) {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)expr;
        if ((int)b->op == IRON_TOK_EQUALS && b->left && b->right &&
            (b->left->kind == IRON_NODE_IDENT || b->left->kind == IRON_NODE_FIELD_ACCESS ||
             b->left->kind == IRON_NODE_INDEX)) {
            const char *l = iron_print_ast(b->left, NULL, arena);
            const char *r = iron_print_ast(b->right, NULL, arena);
            if (l && r && strlen(l) + strlen(r) < 80 && !strchr(l, '\n') && !strchr(r, '\n')) {
                snprintf(text, sizeof text, "`=` assigns: did you mean `%s = %s`?", l, r);
                *help = keep(arena, text);
            } else {
                *help = "`==` compares and `=` assigns: did you mean an assignment?";
            }
        }
        return "this comparison has no effect: its answer is not used";
    }
    if (acts(expr) || can_stop(expr)) return NULL;
    const Iron_Type *t = ((const Iron_ExprNode *)expr)->resolved_type;
    if (t && t->kind == IRON_TYPE_FUNC &&
        (expr->kind == IRON_NODE_IDENT || expr->kind == IRON_NODE_FIELD_ACCESS)) {
        const char *f = iron_print_ast((Iron_Node *)expr, NULL, arena);
        if (f && strlen(f) < 80) {
            snprintf(text, sizeof text, "a function runs when it is called: `%s(...)`", f);
            *help = keep(arena, text);
        }
    }
    return "this expression has no effect: its value is not used";
}
