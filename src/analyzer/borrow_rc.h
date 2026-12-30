/* Strong handles held directly in locals. One column per allocation (or,
 * for a task, incoming parameter), one row per handle binding. */
#ifndef IRON_BORROW_RC_H
#define IRON_BORROW_RC_H

#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"

typedef struct Iron_RcLocals Iron_RcLocals;
struct Iron_LocalPlaces;
/* `places`: handles stored in these places are holders too (NULL: none). */
Iron_RcLocals *iron_rc_locals(Iron_Node *root, const Iron_Node *task,
                              const Iron_BorrowSummaries *summaries,
                              const struct Iron_LocalPlaces *places, Iron_Arena *arena);
/* The local handles of the body, numbered from 0: how many there are, the
 * declaration of one, and the number of a declaration (-1 for any other). */
int iron_rc_rows(const Iron_RcLocals *rc);
const Iron_Node *iron_rc_row_decl(const Iron_RcLocals *rc, int row);
int iron_rc_row(Iron_RcLocals *rc, const Iron_Node *d);
int iron_rc_sites(const Iron_RcLocals *rc);
const Iron_Node *iron_rc_owner(const Iron_RcLocals *rc, int site);
bool iron_rc_single(Iron_RcLocals *rc, int site);
int iron_rc_site(Iron_RcLocals *rc, const Iron_Node *value);
size_t iron_rc_bytes(const Iron_RcLocals *rc);
void iron_rc_init(const Iron_RcLocals *rc, void *state);
bool iron_rc_join(const Iron_RcLocals *rc, void *dst, const void *src);
void iron_rc_use(Iron_RcLocals *rc, void *state, const Iron_Node *ident);
const Iron_Node *iron_rc_release_arg(Iron_RcLocals *rc, const Iron_Node *arg);
bool iron_rc_copy(Iron_RcLocals *rc, const Iron_Node *ident);
bool iron_rc_access(Iron_RcLocals *rc, const Iron_Node *ident);
int iron_rc_identity(Iron_RcLocals *rc, void *state, const Iron_Node *decl);
/* Is the expression stored in a place a holder (its row is keyed by it)? */
bool iron_rc_holder(Iron_RcLocals *rc, const Iron_Node *store);
/* May the two local handles hold one object here? True only for an object
 * made at a site in view; a handle of unknown origin shows nothing. */
bool iron_rc_may_same(Iron_RcLocals *rc, void *state, const Iron_Node *a, const Iron_Node *b);
/* Replace (or drop, for NULL) the binding. Returns the site whose last
 * local handle this released, or -1. */
int iron_rc_bind(Iron_RcLocals *rc, void *state, const Iron_Node *decl, const Iron_Node *value);

#endif
