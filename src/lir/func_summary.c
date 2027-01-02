/* func_summary.c — Phase 29 OPT-02: conservative function-summary table.
 *
 * Implements the contract declared in src/lir/func_summary.h: a reusable,
 * default-pessimistic { may_spawn, may_free, escapes_rc_args, ends_payload } table keyed by
 * function name. The Plan 03 rc-pair-elision pass (run_rc_pair_elimination)
 * and the Phase 30 pointer-check elimination pass both consume it as the
 * "is this call a barrier?" oracle, so it lives in its own TU rather than
 * being pinned pass-private to lir_optimize.c (CONTEXT GA3 / STATE OQ-12).
 *
 * Structure mirrors compute_func_purity (lir_optimize.c:1775): a two-phase
 * bottom-up seed + module fixpoint. Every bit is an over-approximation — a
 * `true` means the property MAY hold; `false` means it provably does NOT hold
 * for that function. Any callee that is extern, indirect (func_decl == NULL
 * with an unresolvable func_ptr), or simply absent from the map is folded in
 * as the conservative pessimistic summary (every bit true).
 *
 * Soundness invariants:
 *   - Monotone OR over a finite 3-bit lattice → the fixpoint converges. The
 *     loop is additionally bounded by func_count + 1 iterations as a
 *     recursion-safety belt so a self- or mutually-recursive call graph can
 *     never spin forever (Test D).
 *   - The seeding switch is EXHAUSTIVE over IronLIR_InstrKind so the parent
 *     build's -Werror=switch-enum stays clean and any future opcode forces a
 *     deliberate barrier-classification decision here.
 */

#include "lir/func_summary.h"
#include "vendor/stb_ds.h"

#include <string.h>

/* ── Pessimistic default ──────────────────────────────────────────────────── */

IronLIR_FuncSummary iron_lir_func_summary_pessimistic(void) {
    IronLIR_FuncSummary p = { true, true, true, true, true };
    return p;
}

/* ── Lookup (string keyed; pessimistic when absent) ───────────────────────── */

IronLIR_FuncSummary iron_lir_func_summary_lookup(IronLIR_FuncSummaryEntry *map,
                                                 const char *name) {
    if (!map || !name) return iron_lir_func_summary_pessimistic();
    IronLIR_FuncSummaryEntry *e = shgetp_null(map, name);
    if (!e) return iron_lir_func_summary_pessimistic();
    return e->value;
}

/* ── Free ─────────────────────────────────────────────────────────────────── */

void iron_lir_func_summaries_free(IronLIR_FuncSummaryEntry *map) {
    if (!map) return;
    shfree(map);
}

/* ── Helpers ──────────────────────────────────────────────────────────────── */

/* Resolve the callee name of a CALL instruction within `fn`.
 * Returns NULL for an indirect call whose func_ptr does not resolve to a
 * FUNC_REF — the caller must treat NULL as the pessimistic default. */
static const char *resolve_callee_name(IronLIR_Func *fn, IronLIR_Instr *call) {
    if (call->call.func_decl) {
        /* Direct call. An extern target has no module body to summarize. */
        if (call->call.func_decl->is_extern) return NULL;
        return call->call.func_decl->name;
    }
    IronLIR_ValueId fptr = call->call.func_ptr;
    if (fptr != IRON_LIR_VALUE_INVALID &&
        fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
        fn->value_table[fptr] != NULL &&
        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
        return fn->value_table[fptr]->func_ref.func_name;
    }
    return NULL;
}

/* Whether `in` (a SET_INDEX) assigns an element of a growable list of
 * interface values: the condition under which emit_c.c calls the list's
 * set instead of storing into its buffer. */
static bool set_index_is_iface_list(IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_ValueId a = in->index.array;
    Iron_Type *t = NULL;
    if (a == IRON_LIR_VALUE_INVALID) return false;
    if (a < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[a])
        t = fn->value_table[a]->type;
    else if (a >= 1 && a <= (IronLIR_ValueId)fn->param_count)
        t = fn->params[a - 1].type;
    return t && t->kind == IRON_TYPE_ARRAY && !t->array.is_bounded && t->array.elem &&
           t->array.elem->kind == IRON_TYPE_INTERFACE;
}

/* Whether a value of this type can have a checked pointer in it, or a
 * view: itself, in a field, a tuple part, an optional, an element, an enum
 * payload or the object of a shared handle. A function value and an
 * interface value count (a closure captures one, an implementor has one in
 * a field), and so does a type that is not looked into. */
static bool type_holds_pointer(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return true;
    if (t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING ||
        t->kind == IRON_TYPE_NULL || iron_type_is_numeric(t))
        return false;
    if (t->kind == IRON_TYPE_NULLABLE) return type_holds_pointer(t->nullable.inner, depth + 1);
    if (t->kind == IRON_TYPE_ARRAY) return type_holds_pointer(t->array.elem, depth + 1);
    if (t->kind == IRON_TYPE_RC) return type_holds_pointer(t->rc.inner, depth + 1);
    if (t->kind == IRON_TYPE_TUPLE) {
        if (!t->tuple.elem_types) return true;
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (type_holds_pointer(t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) return !t->enu.decl || t->enu.decl->has_payloads;
    if (t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *od = t->object.decl;
        if (!od || od->generic_param_count > 0 || od->extends_name || t->object.elem || t->object.elem2)
            return true;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
            if (type_holds_pointer(ft, depth + 1)) return true;
        }
        return false;
    }
    return true;
}

static Iron_Type *summary_value_type(IronLIR_Func *fn, IronLIR_ValueId v, bool *known) {
    *known = true;
    if (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[v]) {
        IronLIR_Instr *d = fn->value_table[v];
        if (d->kind == IRON_LIR_ALLOCA && d->alloca.alloc_type) return d->alloca.alloc_type;
        return d->type;
    }
    if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) return fn->params[v - 1].type;
    *known = false;
    return NULL;
}

/* Whether value `v` may be, or hold, a checked pointer. */
static bool value_holds_pointer(IronLIR_Func *fn, IronLIR_ValueId v) {
    bool known = false;
    Iron_Type *t = summary_value_type(fn, v, &known);
    return !known || type_holds_pointer(t, 0);
}

/* Whether `call` gives its callee a value that may be or hold a checked
 * pointer, or a place by address (a receiver, a `var` argument): a callee
 * that is not known may keep the pointer, or one it makes into the place.
 * A function of the runtime (`Iron_...`, glue) and a foreign function make
 * no checked pointer, which needs a generation: they keep one only when
 * they are given one in a value (`ps.push(p)`). A function of an Iron
 * library has no body here either and is code like the program's. A method dispatched on an
 * interface value and a function value run code of the program. */
static bool call_hands_pointer(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *call) {
    const char *name = call->call.func_decl ? call->call.func_decl->name : NULL;
    if (!name) {
        IronLIR_ValueId fptr = call->call.func_ptr;
        if (fptr != IRON_LIR_VALUE_INVALID && fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
            fn->value_table[fptr] && fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF)
            name = fn->value_table[fptr]->func_ref.func_name;
    }
    bool runtime = name && (strncmp(name, "Iron_", 5) == 0 || name[0] == '$');
    if (name && !runtime) {
        const IronLIR_Func *f = iron_lir_module_find_func(module, name);
        runtime = f && (f->is_extern || f->block_count == 0) && !f->is_library_decl;
    }
    if (runtime && call->call.arg_count > 0) {
        bool known = false;
        Iron_Type *rt = summary_value_type(fn, call->call.args[0], &known);
        if (rt && rt->kind == IRON_TYPE_PTR) rt = rt->ptr.pointee;
        if (!known || !rt || rt->kind == IRON_TYPE_INTERFACE) runtime = false;
    }
    for (int i = 0; i < call->call.arg_count; i++) {
        if (!runtime && ((call->call.self_by_addr && i == 0) || call->call.self_through_handle ||
                         (call->call.args_by_addr && call->call.args_by_addr[i])))
            return true;
        if (value_holds_pointer(fn, call->call.args[i])) return true;
    }
    return false;
}

/* OR-fold `src` into `*dst`, returning true if any bit was newly set. */
static bool summary_or_into(IronLIR_FuncSummary *dst, IronLIR_FuncSummary src) {
    bool changed = false;
    if (src.may_spawn && !dst->may_spawn)             { dst->may_spawn = true; changed = true; }
    if (src.may_free && !dst->may_free)               { dst->may_free = true; changed = true; }
    if (src.ends_payload && !dst->ends_payload)       { dst->ends_payload = true; changed = true; }
    if (src.escapes_rc_args && !dst->escapes_rc_args) { dst->escapes_rc_args = true; changed = true; }
    if (src.keeps_pointer && !dst->keeps_pointer)     { dst->keeps_pointer = true; changed = true; }
    return changed;
}

/* Seed a function's own (non-call) instruction bits. Exhaustive switch over
 * IronLIR_InstrKind so -Werror=switch-enum stays clean. CALL is intentionally
 * a no-op here — inter-procedural propagation happens in the fixpoint phase. */
static void seed_func(IronLIR_Func *fn, IronLIR_FuncSummary *out) {
    if (fn->return_type && type_holds_pointer(fn->return_type, 0)) out->keeps_pointer = true;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            switch (in->kind) {
                /* Concurrency → may_spawn */
                case IRON_LIR_SPAWN:
                case IRON_LIR_PARALLEL_FOR:
                    out->may_spawn = true;
                    /* A spawn/parallel_for captures bindings → potential escape. */
                    out->escapes_rc_args = true;
                    out->keeps_pointer = true;
                    break;

                /* Allocation / free / drop → may_free */
                case IRON_LIR_HEAP_ALLOC:
                case IRON_LIR_RC_ALLOC:
                case IRON_LIR_ARENA_ALLOC:
                case IRON_LIR_FREE:
                case IRON_LIR_RC_RELEASE:
                case IRON_LIR_WEAK_RC_RELEASE:
                    out->may_free = true;
                    break;

                /* Stores / returns / closures → coarse escape (v1). */
                case IRON_LIR_MAKE_CLOSURE:
                    out->escapes_rc_args = true;
                    out->keeps_pointer = true;
                    break;
                case IRON_LIR_STORE:
                    out->escapes_rc_args = true;
                    /* A pointer written anywhere but into a slot of this
                     * call is found after it (#2848). */
                    if (!out->keeps_pointer && value_holds_pointer(fn, in->store.value)) {
                        IronLIR_ValueId to = in->store.ptr;
                        IronLIR_Instr *slot = to != IRON_LIR_VALUE_INVALID &&
                                              to < (IronLIR_ValueId)arrlen(fn->value_table)
                                                  ? fn->value_table[to] : NULL;
                        if (!(slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.global_name &&
                              !slot->alloca.reference_param && !slot->alloca.is_boxed))
                            out->keeps_pointer = true;
                    }
                    /* The store ends the payload generations of an interface
                     * value it replaces (#2105); no release shows it when
                     * the old value owned nothing. */
                    if (iron_lir_store_replaces_iface(fn, in) || iron_lir_store_replaces_emptied(fn, in))
                        out->ends_payload = true;
                    break;
                case IRON_LIR_SET_FIELD:
                    out->escapes_rc_args = true;
                    if (value_holds_pointer(fn, in->field.value)) out->keeps_pointer = true;
                    /* The store ends the payload generations of an interface
                     * value it replaces (#2105); no release shows it when
                     * the old value owned nothing. */
                    if (iron_lir_store_replaces_iface(fn, in) || iron_lir_store_replaces_emptied(fn, in))
                        out->ends_payload = true;
                    break;
                case IRON_LIR_SET_INDEX:
                    out->escapes_rc_args = true;
                    if (value_holds_pointer(fn, in->index.value)) out->keeps_pointer = true;
                    /* The store ends the payload generations of an interface
                     * value it replaces (#2105); no release shows it when
                     * the old value owned nothing. */
                    if (iron_lir_store_replaces_iface(fn, in) || iron_lir_store_replaces_emptied(fn, in))
                        out->ends_payload = true;
                    /* An element of a list of interface values is replaced
                     * by the list's own set (emit_c.c, Iron_SplitList_<I>_set),
                     * which releases the old element there: no instruction
                     * of the function shows it, unlike the release of every
                     * other element, field or binding. What the element
                     * owned is released, or the element is parked for an
                     * arm that views it and the pointers made from that
                     * view end (#2024, #2082). */
                    if (set_index_is_iface_list(fn, in)) out->may_free = true;
                    break;
                case IRON_LIR_RETURN:
                    if (!in->ret.is_void) out->escapes_rc_args = true;
                    break;
                case IRON_LIR_PTR_STORE:
                    /* A bounded vector written through a pointer ends the
                     * pointers made to its elements (#2848). */
                    if (iron_lir_store_replaces_emptied(fn, in)) out->ends_payload = true;
                    if (value_holds_pointer(fn, in->ptr_store.value)) out->keeps_pointer = true;
                    break;

                /* CALL: handled in the fixpoint phase, not the seed. */
                case IRON_LIR_CALL:
                    break;

                /* Everything else has no first-order effect on these bits. */
                case IRON_LIR_CONST_INT:
                case IRON_LIR_CONST_FLOAT:
                case IRON_LIR_CONST_BOOL:
                case IRON_LIR_CONST_STRING:
                case IRON_LIR_CONST_NULL:
                case IRON_LIR_ADD:
                case IRON_LIR_SUB:
                case IRON_LIR_MUL:
                case IRON_LIR_DIV:
                case IRON_LIR_MOD:
                case IRON_LIR_EQ:
                case IRON_LIR_NEQ:
                case IRON_LIR_LT:
                case IRON_LIR_LTE:
                case IRON_LIR_GT:
                case IRON_LIR_GTE:
                case IRON_LIR_AND:
                case IRON_LIR_OR:
                case IRON_LIR_SHL:
                case IRON_LIR_SHR:
                case IRON_LIR_BAND:
                case IRON_LIR_BOR:
                case IRON_LIR_BXOR:
                case IRON_LIR_NEG:
                case IRON_LIR_NOT:
                case IRON_LIR_BNOT:
                case IRON_LIR_ALLOCA:
                case IRON_LIR_LOAD:
                case IRON_LIR_GET_FIELD:
                case IRON_LIR_GET_INDEX:
                case IRON_LIR_JUMP:
                case IRON_LIR_BRANCH:
                case IRON_LIR_SWITCH:
                case IRON_LIR_CAST:
                case IRON_LIR_CONSTRUCT:
                case IRON_LIR_ARRAY_LIT:
                case IRON_LIR_SLICE:
                case IRON_LIR_IS_NULL:
                case IRON_LIR_IS_NOT_NULL:
                case IRON_LIR_INTERP_STRING:
                case IRON_LIR_ARENA_PUSH:
                case IRON_LIR_ARENA_POP:
                case IRON_LIR_SCOPE_ENTER:
                case IRON_LIR_SCOPE_LEAVE:
                case IRON_LIR_RC_RETAIN:
                case IRON_LIR_WEAK_RC_RETAIN:
                case IRON_LIR_WEAK_RC_DOWNGRADE:
                case IRON_LIR_WEAK_RC_UPGRADE:
                case IRON_LIR_FUNC_REF:
                case IRON_LIR_AWAIT:
                case IRON_LIR_PHI:
                case IRON_LIR_POISON:
                case IRON_LIR_ADDR_OF:
                case IRON_LIR_PTR_LOAD:
                case IRON_LIR_PTR_OFFSET:
                case IRON_LIR_PTR_DIFF:
                /* Phase 30 OPT-03 (Plan 30-01): a gencheck is may-trap but NOT
                 * may-free / may-spawn / escapes-rc-args — it sets no summary
                 * bit. Neutral. */
                case IRON_LIR_GENCHECK:
                case IRON_LIR_INSTR_COUNT:
                    break;
            }
        }
    }
}

/* ── Driver: two-phase seed + module fixpoint ─────────────────────────────── */

IronLIR_FuncSummaryEntry *iron_lir_compute_func_summaries(IronLIR_Module *module) {
    IronLIR_FuncSummaryEntry *map = NULL;
    if (!module || module->func_count == 0) return map;

    /* Phase 1: seed each non-extern function from its own instructions, starting
     * optimistic-false (so recursion/fixpoint can only OR bits up monotonically). */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        IronLIR_FuncSummary s = { false, false, false, false, false };
        seed_func(fn, &s);
        shput(map, (char *)fn->name, s);
    }

    /* Phase 2: fixpoint propagation of callee bits into callers.
     * Monotone OR over a finite lattice converges; bound by func_count + 1 as a
     * recursion-safety belt (self- and mutually-recursive graphs terminate). */
    int max_iters = module->func_count + 1;
    bool changed = true;
    for (int iter = 0; iter < max_iters && changed; iter++) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;

            IronLIR_FuncSummaryEntry *self = shgetp_null(map, fn->name);
            if (!self) continue;
            IronLIR_FuncSummary cur = self->value;

            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->kind != IRON_LIR_CALL) continue;

                    const char *callee = resolve_callee_name(fn, in);
                    /* A for loop's pin on its list (#734) frees nothing. */
                    if (callee && (strcmp(callee, "$iter_pin") == 0 ||
                                   strcmp(callee, "$iter_unpin") == 0 ||
                                   strcmp(callee, "$hold_pin") == 0 ||
                                   strcmp(callee, "$hold_unpin") == 0 ||
                                   strcmp(callee, "$hold_elem") == 0 ||
                                   strcmp(callee, "$hold_elem_end") == 0))
                        continue;
                    /* The keep of what a lent value owns (#2027) retains
                     * and pins, and lets go what it took: a part is freed
                     * at its end only when something else released the
                     * place's own count in between, and that is counted
                     * where it happens. */
                    if (callee && (strcmp(callee, "$lent_pin") == 0 ||
                                   strcmp(callee, "$lent_unpin") == 0 ||
                                   strcmp(callee, "$lent_guard") == 0 ||
                                   /* (what ends is a value the operation
                                    * itself replaced, #2974) */
                                   strcmp(callee, "$lent_hold") == 0 ||
                                   strcmp(callee, "$lent_unhold") == 0 ||
                                   strcmp(callee, "$lent_unguard") == 0 ||
                                   strncmp(callee, "$lent_changed", 13) == 0 ||
                                   strcmp(callee, "$lent_pin_round") == 0 ||
                                   strcmp(callee, "$lent_unpin_round") == 0 ||
                                   strcmp(callee, "$loop_pin") == 0 ||
                                   strcmp(callee, "$loop_unpin_at") == 0 ||
                                   strcmp(callee, "$loop_unpin_rest") == 0 ||
                                   strcmp(callee, "$group_order") == 0))
                        continue;
                    /* Taking the hold of a match subject, and moving one
                     * along with a replaced element, frees nothing (#1994);
                     * its end may release what was parked and stays
                     * pessimistic like any other glue. */
                    if (callee && (strcmp(callee, "$match_hold") == 0 ||
                                   strcmp(callee, "$parts_hold") == 0 ||
                                   strcmp(callee, "$match_view") == 0 ||
                                   strcmp(callee, "$match_alias") == 0 ||
                                   strcmp(callee, "$match_unalias") == 0 ||
                                   strcmp(callee, "$match_moved") == 0))
                        continue;
                    /* The hold of a round of a `for` loop and its end
                     * (#2218). The end releases a value only when it was
                     * parked, and a value is parked by an assignment of
                     * the held element while the round runs: that
                     * assignment is an instruction of this function or of
                     * what it calls, and is counted where it happens. */
                    if (callee && (strcmp(callee, "$round_hold") == 0 ||
                                   strcmp(callee, "$round_unhold") == 0))
                        continue;
                    /* The guard a round has on its element, and its end
                     * (#2382): a note of an address, taken back. Nothing
                     * is released by either. */
                    if (callee && (strcmp(callee, "$round_guard") == 0 ||
                                   strcmp(callee, "$round_unguard") == 0))
                        continue;
                    /* The keep of what a view of a part of a `for`
                     * variable points into, and its end (#2505): as the
                     * keep of what a lent value owns, above. */
                    if (callee && (strcmp(callee, "$view_keep") == 0 ||
                                   strcmp(callee, "$view_unkeep") == 0 ||
                                   strcmp(callee, "$view_pin") == 0 ||
                                   strcmp(callee, "$view_unpin") == 0))
                        continue;
                    /* The keep of the arena a view operand lies in, and
                     * its end (#3157). */
                    if (callee && (strcmp(callee, "$arena_keep") == 0 ||
                                   strcmp(callee, "$arena_unkeep") == 0))
                        continue;
                    /* As for `$round_guard`, for the guard of a loop over
                     * an array of fixed size or a bounded vector (#2398). */
                    if (callee && (strncmp(callee, "$loop_guard", 11) == 0 ||
                                   strcmp(callee, "$loop_unguard") == 0))
                        continue;
                    /* A callee that is not known keeps a pointer only
                     * when it is given one, or a place to make one into:
                     * printing a number keeps nothing (#2848). */
                    if (!callee || !shgetp_null(map, callee)) {
                        /* extern / indirect-unresolved / a builtin not in
                         * the table → fully pessimistic. */
                        IronLIR_FuncSummary unknown = iron_lir_func_summary_pessimistic();
                        unknown.keeps_pointer = call_hands_pointer(module, fn, in);
                        summary_or_into(&cur, unknown);
                        continue;
                    }
                    /* Known module callee → OR its current summary. */
                    summary_or_into(&cur, iron_lir_func_summary_lookup(map, callee));
                }
            }

            /* Re-fetch the slot (shput may rehash) and commit if anything grew. */
            IronLIR_FuncSummaryEntry *slot = shgetp_null(map, fn->name);
            if (slot && summary_or_into(&slot->value, cur)) {
                changed = true;
            }
        }
    }

    return map;
}
