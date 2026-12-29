/* web_main_loop_split.c: see web_main_loop_split.h for what the pass does.
 *
 * The dominator and natural-loop helpers are copied (with `ws_` prefix) from
 * src/lir/lir_optimize.c where they are static.
 */

#include "lir/web_main_loop_split.h"
#include "lir/lir_optimize.h"  /* IronLIR_DomEntry, IronLIR_LoopInfo, IronLIR_LoopMemberEntry types */
#include "vendor/stb_ds.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>

/* ── Internal block lookup ────────────────────────────────────────────────── */

static IronLIR_Block *ws_find_block(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++) {
        if (fn->blocks[i]->id == id) return fn->blocks[i];
    }
    return NULL;
}

/* ── Reverse post-order (RPO) ─────────────────────────────────────────────── */

/* Build reverse post-order (RPO) of blocks by DFS from entry (fn->blocks[0]).
 * Returns a stb_ds array of BlockIds in RPO order. Caller must arrfree(). */
static IronLIR_BlockId *ws_build_rpo(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    /* Visited set: BlockId -> bool */
    struct { IronLIR_BlockId key; bool value; } *visited = NULL;
    /* Post-order accumulator (we'll reverse it) */
    IronLIR_BlockId *postorder = NULL;

    /* Iterative DFS using an explicit stack */
    typedef struct { IronLIR_BlockId bid; int succ_idx; } ws_StackFrame;
    ws_StackFrame *stack = NULL;

    IronLIR_BlockId entry_id = fn->blocks[0]->id;
    ws_StackFrame sf; sf.bid = entry_id; sf.succ_idx = 0;
    arrput(stack, sf);
    hmput(visited, entry_id, true);

    while (arrlen(stack) > 0) {
        ws_StackFrame *top = &stack[arrlen(stack) - 1];
        IronLIR_Block *blk = ws_find_block(fn, top->bid);
        if (!blk || top->succ_idx >= (int)arrlen(blk->succs)) {
            /* All successors visited — emit this block to post-order */
            arrput(postorder, top->bid);
            arrpop(stack);
        } else {
            IronLIR_BlockId succ_id = blk->succs[top->succ_idx++];
            if (hmgeti(visited, succ_id) < 0) {
                hmput(visited, succ_id, true);
                ws_StackFrame nsf; nsf.bid = succ_id; nsf.succ_idx = 0;
                arrput(stack, nsf);
            }
        }
    }

    /* Reverse post-order = reverse of postorder array */
    IronLIR_BlockId *rpo = NULL;
    for (int i = (int)arrlen(postorder) - 1; i >= 0; i--) {
        arrput(rpo, postorder[i]);
    }

    hmfree(visited);
    arrfree(postorder);
    arrfree(stack);
    return rpo;
}

/* ── Dominator tree (copied from lir_optimize.c with ws_ prefix) ──────────── */

/* Build dominator tree using the iterative algorithm.
 * Returns a stb_ds hashmap: BlockId -> idom BlockId.
 * Caller must hmfree() the result. */
static IronLIR_DomEntry *ws_build_domtree(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    IronLIR_DomEntry *idom = NULL;
    IronLIR_BlockId entry_id = fn->blocks[0]->id;

    /* Build RPO for traversal order */
    IronLIR_BlockId *rpo = ws_build_rpo(fn);
    int rpo_len = (int)arrlen(rpo);
    if (rpo_len == 0) { arrfree(rpo); return NULL; }

    /* Build RPO index map: BlockId -> position in RPO (for intersection walk) */
    struct { IronLIR_BlockId key; int value; } *rpo_idx = NULL;
    for (int i = 0; i < rpo_len; i++) {
        hmput(rpo_idx, rpo[i], i);
    }

    /* Initialize: idom[entry] = entry, all others undefined */
    hmput(idom, entry_id, entry_id);

    bool changed = true;
    while (changed) {
        changed = false;
        /* Process blocks in RPO order (skip entry) */
        for (int ri = 1; ri < rpo_len; ri++) {
            IronLIR_BlockId bid = rpo[ri];
            IronLIR_Block *blk  = ws_find_block(fn, bid);
            if (!blk) continue;

            /* Find first processed predecessor */
            IronLIR_BlockId new_idom = 0;
            bool found_first = false;

            for (int pi = 0; pi < (int)arrlen(blk->preds); pi++) {
                IronLIR_BlockId pred = blk->preds[pi];
                if (hmgeti(idom, pred) >= 0) {
                    /* This predecessor has been processed */
                    if (!found_first) {
                        new_idom = pred;
                        found_first = true;
                    } else {
                        /* Intersection: walk up from both until they meet */
                        IronLIR_BlockId a = new_idom;
                        IronLIR_BlockId b = pred;
                        while (a != b) {
                            /* Walk the one with higher RPO index (further from entry) up */
                            ptrdiff_t ai = hmgeti(rpo_idx, a);
                            ptrdiff_t bi = hmgeti(rpo_idx, b);
                            int a_pos = (ai >= 0) ? rpo_idx[ai].value : rpo_len;
                            int b_pos = (bi >= 0) ? rpo_idx[bi].value : rpo_len;
                            while (a_pos > b_pos) {
                                ptrdiff_t idom_idx = hmgeti(idom, a);
                                if (idom_idx < 0) break;
                                a = idom[idom_idx].value;
                                ptrdiff_t ai2 = hmgeti(rpo_idx, a);
                                a_pos = (ai2 >= 0) ? rpo_idx[ai2].value : rpo_len;
                            }
                            while (b_pos > a_pos) {
                                ptrdiff_t idom_idx = hmgeti(idom, b);
                                if (idom_idx < 0) break;
                                b = idom[idom_idx].value;
                                ptrdiff_t bi2 = hmgeti(rpo_idx, b);
                                b_pos = (bi2 >= 0) ? rpo_idx[bi2].value : rpo_len;
                            }
                        }
                        new_idom = a;
                    }
                }
            }

            if (found_first) {
                ptrdiff_t cur_idx = hmgeti(idom, bid);
                if (cur_idx < 0 || idom[cur_idx].value != new_idom) {
                    hmput(idom, bid, new_idom);
                    changed = true;
                }
            }
        }
    }

    hmfree(rpo_idx);
    arrfree(rpo);
    return idom;
}

/* Returns true if block 'a' dominates block 'b' in the given idom tree. */
static bool ws_dominates(IronLIR_DomEntry *idom, IronLIR_BlockId a, IronLIR_BlockId b) {
    IronLIR_BlockId cur = b;
    int limit = 1000; /* cycle guard */
    while (limit-- > 0) {
        if (cur == a) return true;
        ptrdiff_t idx = hmgeti(idom, cur);
        if (idx < 0) return false;
        IronLIR_BlockId parent = idom[idx].value;
        if (parent == cur) return (cur == a); /* reached root */
        cur = parent;
    }
    return false;
}

/* ── Natural loop builder (copied from lir_optimize.c with ws_ prefix) ────── */

/* Build loop info for all natural loops in a function.
 * Returns a stb_ds array of IronLIR_LoopInfo structs.
 * Caller must free: for each loop, hmfree(loop.body_blocks); then arrfree(loops). */
static IronLIR_LoopInfo *ws_build_loop_info(IronLIR_Func *fn, IronLIR_DomEntry *idom,
                                             int *loop_count_out) {
    IronLIR_LoopInfo *loops = NULL;
    *loop_count_out = 0;
    if (!idom || fn->block_count == 0) return NULL;

    /* Find all back edges: b -> s where s dominates b */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int si = 0; si < (int)arrlen(blk->succs); si++) {
            IronLIR_BlockId succ_id = blk->succs[si];
            /* Check if succ dominates blk -> back edge */
            if (!ws_dominates(idom, succ_id, blk->id)) continue;

            /* Found back edge: blk is latch, succ_id is header */
            IronLIR_LoopInfo loop;
            memset(&loop, 0, sizeof(loop));
            loop.header    = succ_id;
            loop.latch     = blk->id;
            loop.preheader = 0;
            loop.body_blocks = NULL;
            loop.indvar_alloca = IRON_LIR_VALUE_INVALID;
            loop.indvar_step   = IRON_LIR_VALUE_INVALID;
            loop.indvar_init   = IRON_LIR_VALUE_INVALID;
            loop.parent = NULL;

            /* Collect loop body: all blocks from which latch is reachable
             * without going through the header. Start from latch, walk preds. */
            hmput(loop.body_blocks, succ_id, true);   /* header is in the loop */
            hmput(loop.body_blocks, blk->id, true);   /* latch is in the loop */

            /* Worklist: blocks to process */
            IronLIR_BlockId *worklist = NULL;
            arrput(worklist, blk->id);

            while (arrlen(worklist) > 0) {
                IronLIR_BlockId cur = worklist[arrlen(worklist) - 1];
                arrpop(worklist);
                IronLIR_Block *cur_blk = ws_find_block(fn, cur);
                if (!cur_blk) continue;

                for (int pi = 0; pi < (int)arrlen(cur_blk->preds); pi++) {
                    IronLIR_BlockId pred_id = cur_blk->preds[pi];
                    if (hmgeti(loop.body_blocks, pred_id) < 0) {
                        hmput(loop.body_blocks, pred_id, true);
                        if (pred_id != succ_id) { /* don't go above header */
                            arrput(worklist, pred_id);
                        }
                    }
                }
            }
            arrfree(worklist);

            arrput(loops, loop);
            (*loop_count_out)++;
        }
    }

    /* Build nested loop tree: if header H1 of loop L1 is in body of loop L2,
     * then L1.parent = &L2 */
    for (int i = 0; i < *loop_count_out; i++) {
        for (int j = 0; j < *loop_count_out; j++) {
            if (i == j) continue;
            /* Is loops[i].header in loops[j].body_blocks? */
            if (hmgeti(loops[j].body_blocks, loops[i].header) >= 0 &&
                loops[i].header != loops[j].header) {
                /* loops[i] is nested inside loops[j] */
                if (!loops[i].parent) {
                    loops[i].parent = &loops[j];
                }
            }
        }
    }

    return loops;
}

/* Free loop array and all body_block maps. */
static void ws_free_loops(IronLIR_LoopInfo *loops, int count) {
    for (int i = 0; i < count; i++) {
        hmfree(loops[i].body_blocks);
    }
    arrfree(loops);
}

/* ── What a loop asks ─────────────────────────────────────────────────────── */

static IronLIR_Instr *ws_value_def(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    if ((ptrdiff_t)vid >= arrlen(fn->value_table)) return NULL;
    return fn->value_table[vid];
}

/* The function a call names, NULL for a call through a value. */
static const char *ws_callee(IronLIR_Func *fn, const IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CALL) return NULL;
    if (in->call.func_decl) return in->call.func_decl->name;
    IronLIR_Instr *ref = ws_value_def(fn, in->call.func_ptr);
    return ref && ref->kind == IRON_LIR_FUNC_REF ? ref->func_ref.func_name : NULL;
}

/* raylib's question whether the window should close: `Window.should_close()`
 * of the binding, or the C function a program declares itself. */
static bool ws_is_should_close(IronLIR_Func *fn, const IronLIR_Instr *in) {
    const char *name = ws_callee(fn, in);
    return name && in->call.arg_count == 0 &&
           (strcmp(name, "window_should_close") == 0 || strcmp(name, "WindowShouldClose") == 0);
}

typedef struct { char *key; bool value; } ws_NameSet;

/* True iff the block asks whether the window should close, itself or through
 * a function of the program that does. */
static bool ws_block_asks(IronLIR_Func *fn, IronLIR_Block *blk, ws_NameSet *asking) {
    for (int ii = 0; ii < blk->instr_count; ii++) {
        const char *name = ws_callee(fn, blk->instrs[ii]);
        if (name && (ws_is_should_close(fn, blk->instrs[ii]) || shgeti(asking, name) >= 0))
            return true;
    }
    return false;
}

/* The functions with a body that ask, directly or through each other. */
static ws_NameSet *ws_asking_functions(IronLIR_Module *module) {
    ws_NameSet *asking = NULL;
    for (bool changed = true; changed;) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (!fn || fn->is_extern || !fn->name || shgeti(asking, fn->name) >= 0) continue;
            for (int bi = 0; bi < fn->block_count; bi++) {
                if (!ws_block_asks(fn, fn->blocks[bi], asking)) continue;
                shput(asking, (char *)fn->name, true);
                changed = true;
                break;
            }
        }
    }
    return asking;
}

/* True iff the loop's header ends in `branch (not should_close())`: the
 * condition of `while not Window.should_close()`. */
static bool ws_header_is_canonical(IronLIR_Func *fn, IronLIR_Block *header) {
    if (!header || header->instr_count == 0) return false;
    IronLIR_Instr *term = header->instrs[header->instr_count - 1];
    if (!term || term->kind != IRON_LIR_BRANCH) return false;
    IronLIR_Instr *cond = ws_value_def(fn, term->branch.cond);
    if (!cond || cond->kind != IRON_LIR_NOT) return false;
    IronLIR_Instr *inner = ws_value_def(fn, cond->unop.operand);
    return inner && ws_is_should_close(fn, inner);
}

/* ── Errors ───────────────────────────────────────────────────────────────── */

#define WS_FORM "    while not Window.should_close() { ... }"

static void ws_error(Iron_DiagList *diags, Iron_Arena *arena, int code,
                     IronLIR_Block *at, const char *text) {
    Iron_Span span;
    memset(&span, 0, sizeof(span));
    for (int ii = 0; at && ii < at->instr_count; ii++) {
        if (!at->instrs[ii]->span.filename) continue;
        span = at->instrs[ii]->span;
        break;
    }
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, code, span, text, NULL);
}

/* ── The split ────────────────────────────────────────────────────────────── */

typedef struct { IronLIR_BlockId key; bool value; } ws_BlockSet;
typedef struct { IronLIR_ValueId key; bool value; } ws_ValueSet;
typedef struct { IronLIR_ValueId key; IronLIR_BlockId value; } ws_DefBlock;

static bool ws_in(ws_BlockSet *set, IronLIR_BlockId id) { return hmgeti(set, id) >= 0; }

/* The blocks reached from `from`, without going on from `stop`. */
static ws_BlockSet *ws_reachable(IronLIR_Func *fn, IronLIR_BlockId from, IronLIR_BlockId stop) {
    ws_BlockSet *set = NULL;
    IronLIR_BlockId *work = NULL;
    if (from != stop) arrput(work, from);
    while (arrlen(work) > 0) {
        IronLIR_BlockId id = arrpop(work);
        if (id == stop || ws_in(set, id)) continue;
        hmput(set, id, true);
        IronLIR_Block *blk = ws_find_block(fn, id);
        for (ptrdiff_t s = 0; blk && s < arrlen(blk->succs); s++) arrput(work, blk->succs[s]);
    }
    arrfree(work);
    return set;
}

/* An instruction both functions need: a copy with arrays of its own, since
 * each function frees its instructions'. */
static IronLIR_Instr *ws_copy_instr(Iron_Arena *arena, const IronLIR_Instr *in) {
    IronLIR_Instr *copy = ARENA_ALLOC(arena, IronLIR_Instr);
    if (!copy) iron_oom_abort("web_main_loop_split.c:ws_copy_instr");
    memcpy(copy, in, sizeof(*in));
#define WS_OWN(array) do { \
        copy->array = NULL; \
        for (ptrdiff_t i = 0; i < arrlen(in->array); i++) arrput(copy->array, in->array[i]); \
    } while (0)
    switch ((int)in->kind) {
    case IRON_LIR_CALL:          WS_OWN(call.args); break;
    case IRON_LIR_SWITCH:        WS_OWN(sw.case_values); WS_OWN(sw.case_blocks); break;
    case IRON_LIR_CONSTRUCT:     WS_OWN(construct.field_vals); break;
    case IRON_LIR_ARRAY_LIT:     WS_OWN(array_lit.elements); break;
    case IRON_LIR_INTERP_STRING: WS_OWN(interp_string.parts); break;
    case IRON_LIR_MAKE_CLOSURE:  WS_OWN(make_closure.captures); break;
    case IRON_LIR_PARALLEL_FOR:  WS_OWN(parallel_for.captures); break;
    case IRON_LIR_PHI:           WS_OWN(phi.values); WS_OWN(phi.pred_blocks); break;
    default: break;
    }
#undef WS_OWN
    return copy;
}

static void ws_insert(IronLIR_Block *blk, int at, IronLIR_Instr *in) {
    arrins(blk->instrs, at, in);
    blk->instr_count = (int)arrlen(blk->instrs);
}

/* Move the last instruction, which its constructor appended, to `at`. */
static void ws_move_last_to(IronLIR_Block *blk, int at) {
    IronLIR_Instr *in = arrpop(blk->instrs);
    ws_insert(blk, at, in);
}

/* Drop the PHIs nothing but other PHIs reads: hir_to_lir leaves one per
 * variable of a loop beside the variable's slot. */
static void ws_drop_dead_phis(IronLIR_Func *fn) {
    ws_ValueSet *live = NULL;
    for (bool changed = true; changed;) {
        changed = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_PHI && hmgeti(live, in->id) < 0) continue;
                IronLIR_Operands ops = iron_lir_operands(in);
                IronLIR_ValueId v;
                while (iron_lir_next_operand(&ops, &v)) {
                    IronLIR_Instr *def = ws_value_def(fn, v);
                    if (!def || def->kind != IRON_LIR_PHI || hmgeti(live, v) >= 0) continue;
                    hmput(live, v, true);
                    changed = true;
                }
            }
        }
    }
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int kept = 0;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_PHI && hmgeti(live, in->id) < 0) {
                fn->value_table[in->id] = NULL;
                arrfree(in->phi.values);
                arrfree(in->phi.pred_blocks);
                continue;
            }
            blk->instrs[kept++] = in;
        }
        arrsetlen(blk->instrs, kept);
        blk->instr_count = kept;
    }
    hmfree(live);
}

/* Give a slot storage that outlives the function: a static both functions
 * name. It is a global slot to every pass of the optimizer. */
static void ws_make_static(IronLIR_Module *module, IronLIR_Instr *slot, int *count) {
    char name[48];
    snprintf(name, sizeof(name), "iron_web_local_%d", (*count)++);
    slot->alloca.global_name = iron_arena_strdup(module->arena, name, strlen(name));
    if (!slot->alloca.global_name) iron_oom_abort("web_main_loop_split.c:ws_make_static");
    slot->alloca.frame_static = true;
}

/* A new static slot for a value, declared at the head of `entry`. */
static IronLIR_Instr *ws_value_slot(IronLIR_Module *module, IronLIR_Func *fn,
                                    IronLIR_Block *entry, const IronLIR_Instr *value, int *count) {
    IronLIR_Instr *slot = iron_lir_alloca(fn, entry, value->type, "web_value", value->span);
    ws_move_last_to(entry, 0);
    ws_make_static(module, slot, count);
    return slot;
}

/* The slot in the second function, and at its start a load of it that has
 * the number `id`: every reader of the value finds it there. */
static void ws_reload(IronLIR_Func *frame, IronLIR_Block *start, const IronLIR_Instr *slot,
                      IronLIR_ValueId id, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *twin = ws_copy_instr(frame->arena, slot);
    IronLIR_Instr *load = ARENA_ALLOC(frame->arena, IronLIR_Instr);
    if (!load) iron_oom_abort("web_main_loop_split.c:ws_reload");
    memset(load, 0, sizeof(*load));
    load->kind     = IRON_LIR_LOAD;
    load->id       = id;
    load->type     = type;
    load->span     = span;
    load->load.ptr = twin->id;
    while (arrlen(frame->value_table) <= (ptrdiff_t)twin->id) arrput(frame->value_table, NULL);
    frame->value_table[twin->id] = twin;
    frame->value_table[id]       = load;
    ws_insert(start, 0, twin);
    ws_insert(start, start->instr_count, load);
}

/* Name the instructions of the function in its value table, and no others. */
static void ws_index_values(IronLIR_Func *fn) {
    for (ptrdiff_t v = 0; v < arrlen(fn->value_table); v++) fn->value_table[v] = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_ValueId id = blk->instrs[ii]->id;
            if (id != IRON_LIR_VALUE_INVALID) fn->value_table[id] = blk->instrs[ii];
        }
    }
}

static bool ws_is_constant(const IronLIR_Instr *in) {
    switch ((int)in->kind) {
    case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING: case IRON_LIR_CONST_NULL: case IRON_LIR_FUNC_REF:
    case IRON_LIR_POISON:
        return true;
    default:
        return false;
    }
}

/* Replace every way out of a block of one of the two functions: a `return`
 * gives false, and an edge to the loop's header gives true, through a block
 * of its own that first stores what the header's PHIs take along the edge. */
static void ws_end_blocks(IronLIR_Func *fn, IronLIR_BlockId header, IronLIR_BlockId keep_from,
                          IronLIR_Instr **phis, IronLIR_ValueId *phi_slots) {
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    int count = fn->block_count;
    for (int bi = 0; bi < count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (blk->instr_count == 0 || blk->id == keep_from) continue;
        IronLIR_Instr *term = blk->instrs[blk->instr_count - 1];
        if (term->kind == IRON_LIR_RETURN) {
            Iron_Span span = term->span;
            arrsetlen(blk->instrs, blk->instr_count - 1);
            blk->instr_count--;
            IronLIR_Instr *no = iron_lir_const_bool(fn, blk, false, bool_type, span);
            iron_lir_return(fn, blk, no->id, false, bool_type, span);
            continue;
        }
        bool enters = (term->kind == IRON_LIR_JUMP && term->jump.target == header) ||
                      (term->kind == IRON_LIR_BRANCH && (term->branch.then_block == header ||
                                                         term->branch.else_block == header)) ||
                      (term->kind == IRON_LIR_SWITCH && term->sw.default_block == header);
        for (int c = 0; term->kind == IRON_LIR_SWITCH && c < term->sw.case_count; c++)
            enters = enters || term->sw.case_blocks[c] == header;
        if (!enters) continue;

        IronLIR_Block *out = iron_lir_block_create(fn, "web_next_frame");
        for (ptrdiff_t p = 0; p < arrlen(phis); p++) {
            for (int k = 0; k < phis[p]->phi.count; k++) {
                if (phis[p]->phi.pred_blocks[k] != blk->id) continue;
                iron_lir_store(fn, out, phi_slots[p], phis[p]->phi.values[k], term->span);
                break;
            }
        }
        IronLIR_Instr *yes = iron_lir_const_bool(fn, out, true, bool_type, term->span);
        iron_lir_return(fn, out, yes->id, false, bool_type, term->span);

        if (term->kind == IRON_LIR_JUMP) {
            term->jump.target = out->id;
        } else if (term->kind == IRON_LIR_BRANCH) {
            if (term->branch.then_block == header) term->branch.then_block = out->id;
            if (term->branch.else_block == header) term->branch.else_block = out->id;
        } else {
            if (term->sw.default_block == header) term->sw.default_block = out->id;
            for (int c = 0; c < term->sw.case_count; c++)
                if (term->sw.case_blocks[c] == header) term->sw.case_blocks[c] = out->id;
        }
    }
}

/* Keep of each PHI what comes from a block of this function. */
static void ws_trim_phis(IronLIR_Func *fn) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_PHI) continue;
            int kept = 0;
            for (int k = 0; k < in->phi.count; k++) {
                if (!ws_find_block(fn, in->phi.pred_blocks[k])) continue;
                in->phi.values[kept] = in->phi.values[k];
                in->phi.pred_blocks[kept++] = in->phi.pred_blocks[k];
            }
            arrsetlen(in->phi.values, kept);
            arrsetlen(in->phi.pred_blocks, kept);
            in->phi.count = kept;
        }
    }
}

/* Split `main` at the header of its frame loop. `main` keeps what runs
 * before the loop, and the new function gets the loop and what runs after
 * it: one call of it is one round of the loop. Both return whether there is
 * another round. A local both use is a static. */
static void ws_split(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_BlockId header,
                     Iron_Arena *arena, Iron_DiagList *diags) {
    IronLIR_BlockId entry_id = fn->blocks[0]->id;
    ws_BlockSet *before = ws_reachable(fn, entry_id, header);
    ws_BlockSet *after  = ws_reachable(fn, header, IRON_LIR_BLOCK_INVALID);

    /* A block of the program that is open around the loop keeps its state in
     * locals of the C function. */
    struct { int key; bool value; } *open = NULL;
    IronLIR_Block *crossed = NULL;
    int arenas = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!ws_in(before, blk->id) || ws_in(after, blk->id)) continue;
            if (in->kind == IRON_LIR_SCOPE_ENTER) hmput(open, in->scope.id, true);
            if (in->kind == IRON_LIR_ARENA_PUSH) arenas++;
            if (in->kind == IRON_LIR_ARENA_POP) arenas--;
        }
    }
    for (int bi = 0; bi < fn->block_count && !crossed; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count && ws_in(after, blk->id); ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_SCOPE_LEAVE && hmgeti(open, in->scope.id) >= 0) crossed = blk;
        }
    }
    hmfree(open);
    if (crossed || arenas > 0) {
        ws_error(diags, arena, IRON_ERR_WEB_NESTED_MAIN_LOOP, ws_find_block(fn, header),
                 "--target=web runs one round of the frame loop at a time, and this loop is inside "
                 "a block of `main` that has to stay open between rounds (`in arena`, or a block "
                 "with a local whose address is taken)\n"
                 "  move the loop to the top level of `main`");
        hmfree(before);
        hmfree(after);
        return;
    }

    /* Where each value is made, and which the loop and what follows read. */
    ws_DefBlock *def_block = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++)
            if (blk->instrs[ii]->id != IRON_LIR_VALUE_INVALID)
                hmput(def_block, blk->instrs[ii]->id, blk->id);
    }
    ws_ValueSet *read_after = NULL, *used_before = NULL;
    IronLIR_ValueId *carried = NULL;   /* in order, for a stable output */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Operands ops = iron_lir_operands(blk->instrs[ii]);
            IronLIR_ValueId v;
            while (iron_lir_next_operand(&ops, &v)) {
                ptrdiff_t di = hmgeti(def_block, v);
                if (di < 0) continue;
                if (ws_in(before, blk->id)) hmput(used_before, v, true);
                if (!ws_in(after, blk->id) || ws_in(after, def_block[di].value) ||
                    hmgeti(read_after, v) >= 0) continue;
                /* (What a PHI of the header takes from before the loop is
                 * stored there, on the edge.) */
                if (blk->id == header && blk->instrs[ii]->kind == IRON_LIR_PHI) continue;
                hmput(read_after, v, true);
                arrput(carried, v);
            }
        }
    }

    /* The second function, with the numbering of the first. */
    IronLIR_Func *frame = iron_lir_func_create(module, IRON_WEB_FRAME_FUNC, NULL, 0,
                                               iron_type_make_primitive(IRON_TYPE_BOOL));
    IronLIR_Func fresh = *frame;
    *frame = *fn;
    frame->name          = fresh.name;
    frame->return_type   = fresh.return_type;
    frame->is_user_func  = false;
    frame->blocks        = NULL;
    frame->block_count   = 0;
    frame->value_table   = fresh.value_table;
    frame->value_names   = NULL;
    frame->val_scopes    = NULL;
    frame->flat_scopes   = NULL;
    for (ptrdiff_t v = 1; v < arrlen(fn->value_table); v++) arrput(frame->value_table, NULL);
    for (ptrdiff_t n = 0; n < hmlen(fn->value_names); n++)
        hmput(frame->value_names, fn->value_names[n].key, fn->value_names[n].value);
    for (ptrdiff_t n = 0; n < hmlen(fn->val_scopes); n++)
        hmput(frame->val_scopes, fn->val_scopes[n].key, fn->val_scopes[n].value);
    for (ptrdiff_t n = 0; n < hmlen(fn->flat_scopes); n++)
        hmput(frame->flat_scopes, fn->flat_scopes[n].key, fn->flat_scopes[n].value);
    fn->return_type = fresh.return_type;

    /* Deal the blocks out; one both reach is copied. */
    IronLIR_Block *start = iron_lir_block_create(frame, "web_frame");
    IronLIR_Block **own = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        bool first = ws_in(before, blk->id), second = ws_in(after, blk->id);
        if (first && second) {
            IronLIR_Block *copy = ARENA_ALLOC(module->arena, IronLIR_Block);
            if (!copy) iron_oom_abort("web_main_loop_split.c:ws_split block");
            memset(copy, 0, sizeof(*copy));
            copy->id    = blk->id;
            copy->label = blk->label;
            for (int ii = 0; ii < blk->instr_count; ii++)
                arrput(copy->instrs, ws_copy_instr(module->arena, blk->instrs[ii]));
            copy->instr_count = blk->instr_count;
            arrput(frame->blocks, copy);
        } else if (second) {
            arrput(frame->blocks, blk);
        }
        if (first) {
            arrput(own, blk);
        } else if (!second) {          /* nothing reaches it */
            blk->instr_count = 0;
            arrsetlen(blk->instrs, 0);
        }
    }
    arrfree(fn->blocks);
    fn->blocks         = own;
    fn->block_count    = (int)arrlen(own);
    frame->block_count = (int)arrlen(frame->blocks);
    ws_index_values(fn);
    ws_index_values(frame);

    /* What was made before the loop and is read in it or after it. */
    IronLIR_Block *entry = ws_find_block(fn, entry_id);
    int statics = 0;
    for (ptrdiff_t c = 0; c < arrlen(carried); c++) {
        IronLIR_ValueId v = carried[c];
        IronLIR_Instr *def = ws_value_def(fn, v);
        if (!def) continue;
        if (def->kind == IRON_LIR_ALLOCA) {
            /* (The slot of a local of the loop is declared at the head of
             * the function: nothing before the loop names it, and each
             * round has its own.) */
            if (hmgeti(used_before, v) >= 0 && !def->alloca.global_name)
                ws_make_static(module, def, &statics);
            IronLIR_Instr *copy = ws_copy_instr(module->arena, def);
            frame->value_table[v] = copy;
            ws_insert(start, 0, copy);
        } else if (ws_is_constant(def)) {
            IronLIR_Instr *copy = ws_copy_instr(module->arena, def);
            frame->value_table[v] = copy;
            ws_insert(start, start->instr_count, copy);
        } else if (def->type && def->type->kind != IRON_TYPE_VOID) {
            IronLIR_Instr *slot = ws_value_slot(module, fn, entry, def, &statics);
            IronLIR_Block *at = ws_find_block(fn, hmget(def_block, v));
            iron_lir_store(fn, at, slot->id, v, def->span);
            int where = 0;
            while (at->instrs[where] != def) where++;
            while (at->instrs[where + 1]->kind == IRON_LIR_PHI) where++;
            ws_move_last_to(at, where + 1);
            ws_reload(frame, start, slot, v, def->type, def->span);
        }
    }

    /* The PHIs of the header: a static each, written on the way in and at
     * the end of each round. */
    IronLIR_Block *head = ws_find_block(frame, header);
    IronLIR_Instr **phis = NULL;
    IronLIR_ValueId *phi_slots = NULL;
    while (head->instr_count > 0 && head->instrs[0]->kind == IRON_LIR_PHI) {
        IronLIR_Instr *phi = head->instrs[0];
        arrdel(head->instrs, 0);
        head->instr_count--;
        IronLIR_Instr *slot = ws_value_slot(module, fn, entry, phi, &statics);
        ws_reload(frame, start, slot, phi->id, phi->type, phi->span);
        arrput(phis, phi);
        arrput(phi_slots, slot->id);
    }

    while (arrlen(frame->value_table) < arrlen(fn->value_table)) arrput(frame->value_table, NULL);
    frame->next_value_id = fn->next_value_id;
    iron_lir_jump(frame, start, header, head->instrs[0]->span);
    ws_trim_phis(fn);
    ws_trim_phis(frame);
    ws_end_blocks(fn, header, IRON_LIR_BLOCK_INVALID, phis, phi_slots);
    ws_end_blocks(frame, header, start->id, phis, phi_slots);
    iron_lir_rebuild_cfg_edges(fn);
    iron_lir_rebuild_cfg_edges(frame);
    for (ptrdiff_t p = 0; p < arrlen(phis); p++) {
        arrfree(phis[p]->phi.values);
        arrfree(phis[p]->phi.pred_blocks);
    }
    module->web_frame = frame;

    arrfree(phis);
    arrfree(phi_slots);
    arrfree(carried);
    hmfree(read_after);
    hmfree(used_before);
    hmfree(def_block);
    hmfree(before);
    hmfree(after);
}

/* ── Which loop ───────────────────────────────────────────────────────────── */

/* Check the loops of one function that ask whether the window should close.
 * The header of the frame loop of `main` goes to `*header_out`. */
static void ws_check_function(IronLIR_Func *fn, ws_NameSet *asking, Iron_Arena *arena,
                              Iron_DiagList *diags, IronLIR_BlockId *header_out) {
    if (shgeti(asking, fn->name) < 0) return;
    iron_lir_rebuild_cfg_edges(fn);
    IronLIR_DomEntry *idom = ws_build_domtree(fn);
    int loop_count = 0;
    IronLIR_LoopInfo *loops = ws_build_loop_info(fn, idom, &loop_count);

    bool is_main = strcmp(fn->name, "main") == 0 || strcmp(fn->name, "Iron_main") == 0;
    IronLIR_Block *found = NULL;
    /* (A `continue` is a second edge back to the header, and so a second
     * loop of the same header.) */
    for (int li = 0; li < loop_count && diags->error_count == 0; li++) {
        IronLIR_Block *header = ws_find_block(fn, loops[li].header);
        if (!ws_header_is_canonical(fn, header)) continue;
        if (loops[li].parent) {
            ws_error(diags, arena, IRON_ERR_WEB_NESTED_MAIN_LOOP, header,
                     "--target=web runs one round of the frame loop at a time, and this loop is "
                     "inside another loop\n"
                     "  move the loop to the top level of `main`, and keep what the outer loop "
                     "repeats in a variable");
        } else if (found && found != header) {
            ws_error(diags, arena, IRON_ERR_WEB_MULTIPLE_MAIN_LOOPS, header,
                     "--target=web supports one frame loop in a program, and this is a second one\n"
                     "  use one loop and an enum that says which screen it shows");
        } else if (!is_main) {
            ws_error(diags, arena, IRON_ERR_WEB_MAIN_LOOP_WRONG_FUNCTION, header,
                     "--target=web needs the frame loop in `main`: the browser calls one round of "
                     "it at a time, and no other function can wait for it\n"
                     "  move the loop to `main`, and call a function for each round");
        } else {
            found = header;
        }
    }
    for (int li = 0; li < loop_count && diags->error_count == 0; li++) {
        if (found && loops[li].header == found->id) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (hmgeti(loops[li].body_blocks, blk->id) < 0 || !ws_block_asks(fn, blk, asking)) continue;
            ws_error(diags, arena, IRON_ERR_WEB_NON_CANONICAL_MAIN_LOOP, ws_find_block(fn, loops[li].header),
                     "--target=web cannot run this loop: it asks whether the window should close, "
                     "and a loop that does has to be written\n" WS_FORM "\n"
                     "  another condition goes into the body: `if done { break }`");
            break;
        }
    }
    if (found) *header_out = found->id;
    ws_free_loops(loops, loop_count);
    hmfree(idom);
}

/* ── Public entry point ───────────────────────────────────────────────────── */

void iron_lir_web_main_loop_split(IronLIR_Module *module,
                                  Iron_Arena      *arena,
                                  Iron_DiagList   *diags,
                                  IronBuildTarget  target) {
    if (target != IRON_TARGET_WEB) return;
    if (!module || !arena || !diags) return;

    ws_NameSet *asking = ws_asking_functions(module);
    IronLIR_Func *main_fn = NULL;
    IronLIR_BlockId header = IRON_LIR_BLOCK_INVALID;
    for (int fi = 0; fi < module->func_count && diags->error_count == 0; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern || !fn->name || fn->block_count == 0) continue;
        IronLIR_BlockId at = IRON_LIR_BLOCK_INVALID;
        ws_check_function(fn, asking, arena, diags, &at);
        if (at != IRON_LIR_BLOCK_INVALID) { main_fn = fn; header = at; }
    }
    shfree(asking);
    /* (`main` with arguments is refused by the emitter.) */
    if (!main_fn || main_fn->param_count > 0 || diags->error_count > 0) return;
    ws_drop_dead_phis(main_fn);
    ws_split(module, main_fn, header, arena, diags);
}
