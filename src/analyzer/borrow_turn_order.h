/* borrow_turn_order.h: which uses in the turns of a parallel `for` are never
 * at once, by the text of the function (#4029). */
#ifndef IRON_BORROW_TURN_ORDER_H
#define IRON_BORROW_TURN_ORDER_H

#include "analyzer/borrow_summary.h"
#include "parser/ast.h"

typedef struct Iron_TurnOrder Iron_TurnOrder;

/* `fn`: the function that has the loop. */
Iron_TurnOrder *iron_turn_order_new(const Iron_Program *program, const Iron_BorrowSummaries *table, const Iron_Node *fn, const Iron_ForStmt *loop);
void iron_turn_order_free(Iron_TurnOrder *o);

/* Can no two turns be at the uses `a` and `b` at the same time? Both are made by
 * one turn alone, or one of them is over when the other turn has its message.
 * `a_late`: `a` is made by a block that ends a value which `a` declares, so later
 * than what stands behind it. No for a function that two threads may run. */
bool iron_turn_order_apart(Iron_TurnOrder *o, Iron_Span a, bool a_late, Iron_Span b, bool b_late);

/* Is the use over before anything is put on the channel `channel`, a local? What
 * comes out of it is then used later. */
bool iron_turn_order_sent_after(Iron_TurnOrder *o, const Iron_Node *channel, Iron_Span use);

/* Is what the turns take out of the channel `channel`, a local, always an object
 * that was made for it and has no other name? What was taken out again before
 * the loop is none of it. */
bool iron_turn_order_own_messages(Iron_TurnOrder *o, const Iron_Node *channel);

#endif /* IRON_BORROW_TURN_ORDER_H */
