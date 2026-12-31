/* overflow_ranges.c: the overflow checks that cannot fail (#3613).
 *
 * In a build with --check-overflow the operators written in the source carry
 * `overflow_checked`. This pass computes, for each integer of a function, the
 * values it can hold, and
 *   - takes the check off an operator whose result always fits its type;
 *   - notes on the comparisons which side is never negative
 *     (`never_negative`): the emitter tells the C compiler so where a loop
 *     tests it. The C compiler knows the upper bound of `i` from `i < n` but
 *     not that `i`, a signed number, started at 0 and only grew, and without
 *     that it proves nothing about the arithmetic of the loop's body.
 *
 * A checked operator either gives the exact result or stops the program, so
 * "never negative" is inductive: a variable that starts at 0 and has only
 * non-negative values added to it stays so. Variables begin with the
 * assumption that they are never negative; one whose stores do not keep it
 * loses it, until nothing changes. A variable something other than a load
 * and a store uses (its address, a capture) holds any value of its type.
 */

#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

/* The values from min to max, as mathematical integers. `any`: a 64-bit
 * unsigned value nothing is known of, which has no place in an int64_t. */
typedef struct { int64_t min, max; bool any; } Range;

typedef struct {
    IronLIR_Func *fn;
    size_t count;        /* of value ids */
    Range *slots;        /* of a tracked variable, by the id of its ALLOCA */
    bool *tracked;
    int *stores;         /* to each variable */
    Range *values;       /* memo of one round */
    int *round_of;
    int round;
} RangeCtx;

enum { MAX_DEPTH = 64, MAX_ROUNDS = 24 };

static const Range ANY = { 0, 0, true };

/* Every value of a type; ANY for a type that is not an integer. */
static Range type_range(const Iron_Type *t) {
    if (!t) return ANY;
    switch ((int)t->kind) {
    case IRON_TYPE_INT8:   return (Range){ INT8_MIN, INT8_MAX, false };
    case IRON_TYPE_INT16:  return (Range){ INT16_MIN, INT16_MAX, false };
    case IRON_TYPE_INT32:  return (Range){ INT32_MIN, INT32_MAX, false };
    case IRON_TYPE_INT:
    case IRON_TYPE_INT64:  return (Range){ INT64_MIN, INT64_MAX, false };
    case IRON_TYPE_UINT8:  return (Range){ 0, UINT8_MAX, false };
    case IRON_TYPE_UINT16: return (Range){ 0, UINT16_MAX, false };
    case IRON_TYPE_UINT32: return (Range){ 0, UINT32_MAX, false };
    default:               return ANY;
    }
}

static bool within(Range r, Range outer) {
    return !r.any && !outer.any && r.min >= outer.min && r.max <= outer.max;
}

/* The exact result of `l op r`; *fits is false when an end of it is outside
 * an int64_t, and that end is then the nearest int64_t. */
static Range exact(IronLIR_InstrKind op, Range l, Range r, bool *fits) {
    int64_t c[4];
    bool over[4];
    int n = 0;
    *fits = true;
#define CORNER(builtin, a, b, up) do { \
    over[n] = builtin((a), (b), &c[n]); \
    if (over[n]) { c[n] = (up) ? INT64_MAX : INT64_MIN; *fits = false; } \
    n++; \
} while (0)
    if (op == IRON_LIR_ADD) {
        CORNER(__builtin_add_overflow, l.min, r.min, l.min > 0);
        CORNER(__builtin_add_overflow, l.max, r.max, l.max > 0);
    } else if (op == IRON_LIR_SUB) {
        CORNER(__builtin_sub_overflow, l.min, r.max, l.min > 0);
        CORNER(__builtin_sub_overflow, l.max, r.min, l.max > 0);
    } else {
        CORNER(__builtin_mul_overflow, l.min, r.min, (l.min < 0) == (r.min < 0));
        CORNER(__builtin_mul_overflow, l.min, r.max, (l.min < 0) == (r.max < 0));
        CORNER(__builtin_mul_overflow, l.max, r.min, (l.max < 0) == (r.min < 0));
        CORNER(__builtin_mul_overflow, l.max, r.max, (l.max < 0) == (r.max < 0));
    }
#undef CORNER
    Range out = { c[0], c[0], false };
    for (int i = 1; i < n; i++) {
        if (c[i] < out.min) out.min = c[i];
        if (c[i] > out.max) out.max = c[i];
    }
    return out;
}

static IronLIR_Instr *made_by(const IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table)) return NULL;
    return fn->value_table[v];
}

static Range range_of(RangeCtx *c, IronLIR_ValueId v, int depth);

/* The range of an operand that has the type of the result (a parameter has
 * no instruction, and so no type of its own here). */
static Range operand_range(RangeCtx *c, IronLIR_ValueId v, const IronLIR_Instr *in, int depth) {
    Range r = range_of(c, v, depth + 1);
    return r.any ? type_range(in->type) : r;
}

/* The step of a loop's counter, `i + 1` where `i` is below the end of the
 * loop. That holds of a counter nothing else writes: the start and the step
 * are its two stores. */
static bool step_fits(const RangeCtx *c, const IronLIR_Instr *in) {
    if (!in->never_wraps) return false;
    const IronLIR_Instr *i = made_by(c->fn, in->binop.left);
    return i && i->kind == IRON_LIR_LOAD && i->load.ptr < c->count &&
           c->tracked[i->load.ptr] && c->stores[i->load.ptr] <= 2;
}

/* The ranges of the operands of ADD, SUB or MUL and of their exact result. */
static Range arith_range(RangeCtx *c, const IronLIR_Instr *in, int depth, bool *always_fits) {
    Range t = type_range(in->type);
    Range l = operand_range(c, in->binop.left, in, depth);
    Range r = operand_range(c, in->binop.right, in, depth);
    *always_fits = false;
    if (l.any || r.any) return t;
    bool in64;
    Range e = exact(in->kind, l, r, &in64);
    /* A 64-bit unsigned result: known when it is within the non-negative
     * int64_t, which is where both sides count the same. */
    if (t.any && in->type && (in->type->kind == IRON_TYPE_UINT || in->type->kind == IRON_TYPE_UINT64))
        t = (Range){ 0, INT64_MAX, false };
    else if (t.any) return ANY;
    if (in64 && within(e, t)) { *always_fits = true; return e; }
    if (type_range(in->type).any) return ANY;
    if (!in->overflow_checked && !step_fits(c, in)) return t;
    /* What does not fit stops the program. */
    if (e.min < t.min) e.min = t.min;
    if (e.max > t.max) e.max = t.max;
    return e.min <= e.max ? e : t;
}

static Range compute(RangeCtx *c, const IronLIR_Instr *in, int depth) {
    Range t = type_range(in->type);
    switch ((int)in->kind) {
    case IRON_LIR_CONST_INT: {
        Range k = { in->const_int.value, in->const_int.value, false };
        if (t.any) return in->const_int.value >= 0 ? k : ANY;
        return within(k, t) ? k : t;
    }
    case IRON_LIR_LOAD:
        if (in->load.ptr < c->count && c->tracked[in->load.ptr]) return c->slots[in->load.ptr];
        return t;
    case IRON_LIR_ADD:
    case IRON_LIR_SUB:
    case IRON_LIR_MUL: {
        bool fits;
        return arith_range(c, in, depth, &fits);
    }
    case IRON_LIR_CAST: {
        if (!iron_type_is_integer(in->type)) return ANY;
        Range r = range_of(c, in->cast.value, depth + 1);
        if (r.any) return t;
        if (t.any) return r.min >= 0 ? r : ANY;
        return within(r, t) ? r : t;
    }
    case IRON_LIR_BAND: {
        Range l = operand_range(c, in->binop.left, in, depth);
        Range r = operand_range(c, in->binop.right, in, depth);
        bool l_ok = !l.any && l.min >= 0, r_ok = !r.any && r.min >= 0;
        if (!l_ok && !r_ok) return t;
        return (Range){ 0, !l_ok ? r.max : !r_ok || l.max < r.max ? l.max : r.max, false };
    }
    case IRON_LIR_SHR: {
        Range l = operand_range(c, in->binop.left, in, depth);
        Range r = operand_range(c, in->binop.right, in, depth);
        /* A shift out of range stops the program or gives a value of the
         * type; only the constant shifts are followed. */
        if (l.any || r.any || l.min < 0 || r.min != r.max || r.min < 0 || r.min > 63) return t;
        return (Range){ 0, l.max >> r.min, false };
    }
    case IRON_LIR_DIV:
    case IRON_LIR_MOD: {
        Range l = operand_range(c, in->binop.left, in, depth);
        Range r = operand_range(c, in->binop.right, in, depth);
        if (l.any || r.any || r.min <= 0) return t;
        if (in->kind == IRON_LIR_DIV)
            return (Range){ l.min >= 0 ? l.min / r.max : l.min / r.min,
                            l.max >= 0 ? l.max / r.min : l.max / r.max, false };
        return (Range){ l.min >= 0 ? 0 : l.min > -(r.max - 1) ? l.min : -(r.max - 1),
                        l.max <= 0 ? 0 : l.max < r.max - 1 ? l.max : r.max - 1, false };
    }
    case IRON_LIR_GET_FIELD: {
        /* The number of elements of a list or an array. */
        const IronLIR_Instr *of = made_by(c->fn, in->field.object);
        if (of && of->type && of->type->kind == IRON_TYPE_ARRAY && in->field.field &&
            !strcmp(in->field.field, "count") && !t.any)
            return (Range){ 0, t.max, false };
        return t;
    }
    default:
        return t;
    }
}

static Range range_of(RangeCtx *c, IronLIR_ValueId v, int depth) {
    const IronLIR_Instr *in = made_by(c->fn, v);
    if (!in || v >= c->count) return ANY;
    if (in->kind == IRON_LIR_ALLOCA) return c->tracked[v] ? c->slots[v] : ANY;
    if (c->round_of[v] == c->round) return c->values[v];
    if (depth > MAX_DEPTH) return type_range(in->type);
    Range r = compute(c, in, depth);
    c->values[v] = r;
    c->round_of[v] = c->round;
    return r;
}

/* The variables whose every use is a load or a store of the whole value. */
static void find_tracked(RangeCtx *c) {
    IronLIR_Func *fn = c->fn;
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            const IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind == IRON_LIR_ALLOCA && in->id < c->count &&
                !type_range(in->alloca.alloc_type).any && !in->alloca.global_name &&
                !in->alloca.reference_param && !iron_lir_slot_capture(fn, in))
                c->tracked[in->id] = true;
        }
    }
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            const IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind == IRON_LIR_LOAD) {
                /* `&x` reads the variable and takes the address of what was
                 * read: found below, at the use of the load. */
                continue;
            }
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId v;
            bool address = in->kind == IRON_LIR_ADDR_OF;
            while (iron_lir_next_operand(&ops, &v)) {
                if (v == IRON_LIR_VALUE_INVALID || v >= c->count) continue;
                if (in->kind == IRON_LIR_STORE && v == in->store.ptr && v != in->store.value) {
                    c->stores[v]++;
                    continue;
                }
                c->tracked[v] = false;
                const IronLIR_Instr *read = made_by(fn, v);
                bool by_address = address || in->kind == IRON_LIR_CALL ||
                                  in->kind == IRON_LIR_MAKE_CLOSURE || in->kind == IRON_LIR_SPAWN ||
                                  in->kind == IRON_LIR_PARALLEL_FOR;
                /* A call may take the address of the variable an argument
                 * was read from (args_by_addr, self_by_addr). */
                if (in->kind == IRON_LIR_CALL && !in->call.args_by_addr && !in->call.self_by_addr)
                    by_address = false;
                for (int i = 0; i < 32 && read && read->kind == IRON_LIR_CAST; i++)
                    read = made_by(fn, read->cast.value);
                if (by_address && read && read->kind == IRON_LIR_LOAD && read->load.ptr < c->count)
                    c->tracked[read->load.ptr] = false;
            }
        }
    }
}

/* What the stores of each tracked variable give it, joined; `seen` marks
 * the ones with a store. */
static void join_stores(RangeCtx *c, Range *joined, bool *seen) {
    IronLIR_Func *fn = c->fn;
    memset(seen, 0, c->count * sizeof(bool));
    c->round++;
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            const IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind != IRON_LIR_STORE || in->store.ptr >= c->count ||
                !c->tracked[in->store.ptr]) continue;
            IronLIR_ValueId s = in->store.ptr;
            Range t = type_range(made_by(fn, s)->alloca.alloc_type);
            Range r = range_of(c, in->store.value, 0);
            if (!within(r, t)) r = t;
            if (!seen[s]) { joined[s] = r; seen[s] = true; continue; }
            if (r.min < joined[s].min) joined[s].min = r.min;
            if (r.max > joined[s].max) joined[s].max = r.max;
        }
    }
}

static IronLIR_Block *block_by_id(const IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++)
        if (fn->blocks[i]->id == id) return fn->blocks[i];
    return NULL;
}

/* A range counter has exactly two stores: its zero and the compiler's
 * step. The step only runs after the header found i < n, and nobody can
 * write i in between. Thus 0 <= i <= max(n, 0) even after the last step.
 * Only use an immutable Int parameter as n. It names the same value at
 * every operation and survives the later passes that replace locals. */
static IronLIR_ValueId counter_end(RangeCtx *c, const IronLIR_Block *step, IronLIR_ValueId slot) {
    IronLIR_Func *fn = c->fn;
    const IronLIR_Instr *back = step->instrs[step->instr_count - 1];
    if (back->kind != IRON_LIR_JUMP) return 0;
    const IronLIR_Block *head = block_by_id(fn, back->jump.target);
    if (!head || !head->instr_count) return 0;
    const IronLIR_Instr *br = head->instrs[head->instr_count - 1];
    if (br->kind != IRON_LIR_BRANCH) return 0;
    const IronLIR_Instr *test = made_by(fn, br->branch.cond);
    if (!test || test->kind != IRON_LIR_LT) return 0;
    const IronLIR_Instr *i = made_by(fn, test->binop.left);
    if (!i || i->kind != IRON_LIR_LOAD || i->load.ptr != slot) return 0;
    IronLIR_ValueId n = test->binop.right;
    const IronLIR_Instr *end = made_by(fn, n);
    if (end && end->kind == IRON_LIR_CALL && end->call.arg_count == 1) {
        /* The builtin Iron_range is the identity. */
        const IronLIR_Instr *f = made_by(fn, end->call.func_ptr);
        if (!f || f->kind != IRON_LIR_FUNC_REF || !f->func_ref.func_name ||
            strcmp(f->func_ref.func_name, "range")) return 0;
        n = end->call.args[0];
    }
    if (!n || n > (IronLIR_ValueId)fn->param_count || made_by(fn, n) ||
        (fn->param_is_var && fn->param_is_var[n - 1]) ||
        !fn->params[n - 1].type || fn->params[n - 1].type->kind != IRON_TYPE_INT) return 0;
    return n;
}

/* Reuse the exact arithmetic of the unconditional proof. A check still
 * stands where its result may overflow, so a later use can rely on the
 * operation having returned a value of its type, just as before. */
static int guarded_ops(RangeCtx *c, IronLIR_ValueId *counters, IronLIR_Instr **ops,
                       int power, IronLIR_ValueId mark) {
    for (ptrdiff_t j = 0; j < arrlen(counters); j++)
        c->slots[counters[j]] = (Range){ 0, INT64_C(1) << power, false };
    c->round++;
    int count = 0;
    for (ptrdiff_t j = 0; j < arrlen(ops); j++) {
        IronLIR_Instr *op = ops[j];
        bool fits;
        (void)arith_range(c, op, 0, &fits);
        if (!fits) continue;
        count++;
        if (mark) {
            op->binop.overflow_power = (uint8_t)power;
            op->binop.overflow_param = mark;
        }
    }
    return count;
}

/* One loop-invariant question for operations on counters with a common
 * end. Pick a power of two large enough to cover as many iterations as
 * possible without losing a proof. Only the final pass marks operations.
 * This runs last: the trial ranges must never enter the ordinary proof. */
static void guard_counter_ops(RangeCtx *c, bool *zero) {
    IronLIR_Func *fn = c->fn;
    IronLIR_ValueId param = 0, *counters = NULL;
    IronLIR_Instr **ops = NULL;
    memset(zero, 0, c->count * sizeof(bool));
    for (int bi = 0; bi < fn->block_count; bi++) {
        const IronLIR_Block *b = fn->blocks[bi];
        for (int ii = 0; ii < b->instr_count; ii++) {
            IronLIR_Instr *in = b->instrs[ii];
            if (in->overflow_checked && in->type && in->type->kind == IRON_TYPE_INT &&
                (in->kind == IRON_LIR_ADD || in->kind == IRON_LIR_SUB || in->kind == IRON_LIR_MUL))
                arrput(ops, in);
            if (in->kind != IRON_LIR_STORE || in->store.ptr >= c->count) continue;
            const IronLIR_Instr *v = made_by(fn, in->store.value);
            if (v && v->kind == IRON_LIR_CONST_INT && v->const_int.value == 0)
                zero[in->store.ptr] = true;
        }
    }
    for (int bi = 0; ops && bi < fn->block_count; bi++) {
        const IronLIR_Block *b = fn->blocks[bi];
        for (int ii = 0; ii < b->instr_count; ii++) {
            const IronLIR_Instr *in = b->instrs[ii];
            if (in->kind != IRON_LIR_STORE) continue;
            IronLIR_ValueId slot = in->store.ptr;
            if (slot >= c->count || !zero[slot] || !c->tracked[slot] || c->stores[slot] != 2) continue;
            const IronLIR_Instr *add = made_by(fn, in->store.value);
            if (!add || add->kind != IRON_LIR_ADD || !step_fits(c, add) ||
                made_by(fn, add->binop.left)->load.ptr != slot) continue;
            IronLIR_ValueId n = counter_end(c, b, slot);
            if (!n || (param && param != n)) continue;
            param = n;
            arrput(counters, slot);
        }
    }
    if (param) {
        int lo = 1, hi = 63;
        int want = guarded_ops(c, counters, ops, lo, 0);
        if (want) {
            while (lo + 1 < hi) {
                int mid = (lo + hi) / 2;
                if (guarded_ops(c, counters, ops, mid, 0) >= want) lo = mid;
                else hi = mid;
            }
            guarded_ops(c, counters, ops, lo, param);
        }
    }
    arrfree(ops);
    arrfree(counters);
}

static void func_ranges(IronLIR_Func *fn) {
    size_t count = (size_t)fn->next_value_id;
    if ((size_t)arrlen(fn->value_table) > count) count = (size_t)arrlen(fn->value_table);
    bool any_checked = false;
    for (int bi = 0; bi < fn->block_count && !any_checked; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count && !any_checked; ii++)
            any_checked = fn->blocks[bi]->instrs[ii]->overflow_checked;
    if (!any_checked || count == 0) return;

    RangeCtx c = { .fn = fn, .count = count };
    c.slots = (Range *)calloc(count, sizeof(Range));
    c.tracked = (bool *)calloc(count, sizeof(bool));
    c.stores = (int *)calloc(count, sizeof(int));
    c.values = (Range *)calloc(count, sizeof(Range));
    c.round_of = (int *)calloc(count, sizeof(int));
    Range *joined = (Range *)calloc(count, sizeof(Range));
    bool *seen = (bool *)calloc(count, sizeof(bool));
    if (!c.slots || !c.tracked || !c.stores || !c.values || !c.round_of || !joined || !seen)
        iron_oom_abort("overflow_ranges.c:func_ranges");

    find_tracked(&c);
    for (size_t v = 0; v < count; v++) {
        if (!c.tracked[v]) continue;
        c.slots[v] = type_range(made_by(fn, (IronLIR_ValueId)v)->alloca.alloc_type);
        if (c.slots[v].min < 0) c.slots[v].min = 0;
    }
    bool settled = false;
    for (int round = 0; round < MAX_ROUNDS && !settled; round++) {
        join_stores(&c, joined, seen);
        settled = true;
        for (size_t v = 0; v < count; v++) {
            if (!c.tracked[v] || c.slots[v].min < 0 || (seen[v] && joined[v].min >= 0)) continue;
            Range t = type_range(made_by(fn, (IronLIR_ValueId)v)->alloca.alloc_type);
            if (t.min == 0) continue;
            c.slots[v] = t;
            settled = false;
        }
    }
    if (!settled) {
        for (size_t v = 0; v < count; v++)
            if (c.tracked[v])
                c.slots[v] = type_range(made_by(fn, (IronLIR_ValueId)v)->alloca.alloc_type);
    }
    /* What holds of every store holds of the variable: twice, for the
     * values that pass through a second variable. (One with no store is
     * left with its type's.) */
    for (int round = 0; round < 2; round++) {
        join_stores(&c, joined, seen);
        for (size_t v = 0; v < count; v++) {
            if (!c.tracked[v] || !seen[v]) continue;
            if (joined[v].min > c.slots[v].min) c.slots[v].min = joined[v].min;
            if (joined[v].max < c.slots[v].max) c.slots[v].max = joined[v].max;
        }
    }

    c.round++;
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind >= IRON_LIR_LT && in->kind <= IRON_LIR_GTE) {
                Range l = range_of(&c, in->binop.left, 0), r = range_of(&c, in->binop.right, 0);
                in->never_negative = (uint8_t)((!l.any && l.min >= 0 ? 1 : 0) |
                                               (!r.any && r.min >= 0 ? 2 : 0));
            }
            if (!in->overflow_checked) continue;
            if (in->kind == IRON_LIR_ADD || in->kind == IRON_LIR_SUB || in->kind == IRON_LIR_MUL) {
                bool fits;
                (void)arith_range(&c, in, 0, &fits);
                if (fits) in->overflow_checked = false;
            } else if (in->kind == IRON_LIR_DIV) {
                /* Only the smallest value by -1 does not fit. */
                Range t = type_range(in->type);
                Range l = range_of(&c, in->binop.left, 0), r = range_of(&c, in->binop.right, 0);
                if (!t.any && ((!l.any && l.min > t.min) || (!r.any && (r.min > -1 || r.max < -1))))
                    in->overflow_checked = false;
            } else if (in->kind == IRON_LIR_NEG) {
                Range t = type_range(in->type), o = range_of(&c, in->unop.operand, 0);
                if (!t.any && !o.any && t.min < 0 && o.min > t.min) in->overflow_checked = false;
            }
        }
    }
    guard_counter_ops(&c, seen);
    free(c.slots); free(c.tracked); free(c.stores); free(c.values); free(c.round_of); free(joined); free(seen);
}

/* ── Conditions as branches ───────────────────────────────────────────────
 *
 * `if a or b { return }` is lowered to a block that merges the two truth
 * values into one and branches on it. After it the C compiler no longer
 * knows that `a` is false when it proves the arithmetic below: with
 * `if n > 1000 or n > xs.len() { return }` it does not see that n is at most
 * 1000. Each side then branches to where the merged value would lead. */

static bool begins_with_phi(const IronLIR_Func *fn, IronLIR_BlockId id) {
    const IronLIR_Block *b = block_by_id(fn, id);
    if (!b) return true;
    for (int i = 0; i < b->instr_count; i++)
        if (b->instrs[i]->kind == IRON_LIR_PHI) return true;
    return false;
}

/* Whether block `m` is a phi of two or more truth values, each from a block
 * that ends in a jump or a branch to `m`, and a branch on it. */
static bool is_condition_merge(const IronLIR_Func *fn, const IronLIR_Block *m) {
    if (m->instr_count != 2 || m->instrs[0]->kind != IRON_LIR_PHI ||
        m->instrs[1]->kind != IRON_LIR_BRANCH || m->instrs[1]->branch.cond != m->instrs[0]->id)
        return false;
    IronLIR_BlockId yes = m->instrs[1]->branch.then_block, no = m->instrs[1]->branch.else_block;
    if (yes == no || yes == m->id || no == m->id || begins_with_phi(fn, yes) ||
        begins_with_phi(fn, no)) return false;
    const IronLIR_Instr *phi = m->instrs[0];
    int edges = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        const IronLIR_Block *b = fn->blocks[bi];
        for (int ii = 0; ii < b->instr_count; ii++) {
            const IronLIR_Instr *in = b->instrs[ii];
            if (in->kind == IRON_LIR_SWITCH) {
                if (in->sw.default_block == m->id) return false;
                for (int k = 0; k < in->sw.case_count; k++)
                    if (in->sw.case_blocks[k] == m->id) return false;
            }
            if (in->kind == IRON_LIR_JUMP && in->jump.target == m->id) edges++;
            if (in->kind == IRON_LIR_BRANCH) {
                if (in->branch.then_block == m->id) edges++;
                if (in->branch.else_block == m->id) edges++;
            }
            if (in == m->instrs[1]) continue;
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId v;
            while (iron_lir_next_operand(&ops, &v))
                if (v == phi->id) return false;
        }
    }
    if (edges != phi->phi.count) return false;
    for (int k = 0; k < phi->phi.count; k++) {
        const IronLIR_Block *from = block_by_id(fn, phi->phi.pred_blocks[k]);
        if (!from || from->instr_count == 0) return false;
        const IronLIR_Instr *end = from->instrs[from->instr_count - 1];
        const IronLIR_Instr *v = made_by(fn, phi->phi.values[k]);
        if (end->kind == IRON_LIR_JUMP && end->jump.target == m->id) continue;
        /* A branch gives a truth value known here. */
        if (end->kind != IRON_LIR_BRANCH || !v || v->kind != IRON_LIR_CONST_BOOL ||
            (end->branch.then_block == m->id) == (end->branch.else_block == m->id)) return false;
    }
    return true;
}

static void branch_past(IronLIR_Func *fn, IronLIR_Block *m) {
    const IronLIR_Instr *phi = m->instrs[0];
    IronLIR_BlockId yes = m->instrs[1]->branch.then_block, no = m->instrs[1]->branch.else_block;
    for (int k = 0; k < phi->phi.count; k++) {
        IronLIR_Block *from = block_by_id(fn, phi->phi.pred_blocks[k]);
        IronLIR_Instr *end = from->instrs[from->instr_count - 1];
        const IronLIR_Instr *v = made_by(fn, phi->phi.values[k]);
        bool known = v && v->kind == IRON_LIR_CONST_BOOL;
        IronLIR_BlockId to = known && !v->const_bool.value ? no : yes;
        if (end->kind == IRON_LIR_BRANCH) {
            if (end->branch.then_block == m->id) end->branch.then_block = to;
            else end->branch.else_block = to;
        } else if (known) {
            end->jump.target = to;
        } else {
            end->kind = IRON_LIR_BRANCH;
            end->branch.cond = phi->phi.values[k];
            end->branch.then_block = yes;
            end->branch.else_block = no;
        }
    }
    fn->value_table[phi->id] = NULL;
    int at = 0;
    while (fn->blocks[at] != m) at++;
    arrdel(fn->blocks, at);
    fn->block_count--;
}

void iron_lir_conditions_as_branches(IronLIR_Module *module) {
    if (!module || !module->check_overflow) return;
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (!fn || fn->is_extern) continue;
        /* Taking one out can make another one ready: `a or b or c`. */
        for (bool changed = true; changed;) {
            changed = false;
            for (int bi = fn->block_count - 1; bi > 0; bi--) {
                if (bi >= fn->block_count || !is_condition_merge(fn, fn->blocks[bi])) continue;
                branch_past(fn, fn->blocks[bi]);
                changed = true;
            }
        }
    }
}

void iron_lir_overflow_ranges(IronLIR_Module *module) {
    if (!module || !module->check_overflow) return;
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (fn && !fn->is_extern && fn->block_count > 0) func_ranges(fn);
    }
}
