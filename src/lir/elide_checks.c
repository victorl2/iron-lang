/* elide_checks.c — drop run-time checks in fully verified code (#1133).
 *
 * Runs at the end of the optimizer of a release build whose `elide_checks`
 * is on (manual 6.9.16). For each LIR function lowered from a declaration
 * (IronLIR_Func.source_decl) it looks up the borrow checker's result for
 * that declaration and drops a check when:
 *
 *   - the function meets the function conditions (Iron_BorrowFunc.elidable,
 *     borrow_reach.c), and its result was computed in this build
 *     (Iron_BorrowFunc.loaded is false);
 *   - every rule the check stands for is eligible (borrow_elide.c).
 *
 * The checks it knows, each removed the way the optimizer already removes
 * one it proves redundant (docs/dev/POINTER-SAFETY.md, I6):
 *
 *   - a GENCHECK, the generation check before a dereference: through a
 *     checked pointer, a heap handle or an arena handle;
 *   - the pin of a list a `for` loop iterates ($iter_pin / $iter_unpin,
 *     removed in pairs, as prune_iter_pins does);
 *   - the pin of a receiver's generation for a call that may free
 *     (call.pin_gen_recv) and of an interface receiver while its method
 *     runs (call.pin_iface_recv).
 *
 * Everything else stays: bounds checks and the other panics, the pins of a
 * list element or a `var` argument lent to a call (they also make the
 * generation the element pointer carries), the retains of `shared`
 * receivers, the pointer layout. Lambdas, spawn bodies and glue have no
 * source declaration and keep every check. */

#include "lir/lir_optimize.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_elide.h"
#include "lir/emit_helpers.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

static const Iron_BorrowResult *g_borrow;
static FILE *g_report;
static bool g_requested;

void iron_lir_set_verified_elision(bool on, const Iron_BorrowResult *borrow, FILE *report) {
    g_requested = on;
    g_borrow = borrow;
    g_report = report;
}

bool iron_lir_verified_elision_requested(void) { return g_requested; }

static Iron_Type *value_type(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID) return NULL;
    if (v < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[v])
        return fn->value_table[v]->type;
    if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) return fn->params[v - 1].type;
    return NULL;
}

/* Which check a GENCHECK is. A handle is the value of a heap or arena
 * binding (not typed as a pointer); everything else, an arena-tagged
 * pointer included, is a pointer, whose rules include the others'. */
static Iron_ElideCheck gencheck_kind(IronLIR_Func *fn, IronLIR_Instr *in) {
    Iron_Type *t = value_type(fn, in->gencheck.ptr);
    if (t && t->kind == IRON_TYPE_PTR) return IRON_ELIDE_CHECK_POINTER;
    if (in->gencheck.gen_source == IRON_LIR_GEN_HEAP) return IRON_ELIDE_CHECK_HEAP;
    if (in->gencheck.gen_source == IRON_LIR_GEN_ARENA) return IRON_ELIDE_CHECK_ARENA;
    return IRON_ELIDE_CHECK_POINTER;
}

/* Whether the C emitter turns a call's pin_gen_recv into a pin (emit_c.c,
 * the CALL arm): only for a receiver held through a heap or arena handle or
 * a checked pointer, and not when the receiver is a list element whose list
 * is pinned instead. A flag the emitter ignores is not a check. */
static bool receiver_pin_emitted(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->call.arg_count < 1 || in->call.pin_recv) return false;
    IronLIR_ValueId recv = in->call.args[0];
    if (emit_val_is_any_fat_ptr(fn, recv)) return true;
    Iron_Type *t = value_type(fn, recv);
    return t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked;
}

static bool is_loop_pin(IronLIR_Func *fn, IronLIR_Instr *in, bool *is_pin) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 1) return false;
    IronLIR_ValueId fptr = in->call.func_ptr;
    if (fptr == IRON_LIR_VALUE_INVALID || fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fptr] || fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *n = fn->value_table[fptr]->func_ref.func_name;
    if (!n) return false;
    if (strcmp(n, "$iter_pin") == 0) { *is_pin = true; return true; }
    if (strcmp(n, "$iter_unpin") == 0) { *is_pin = false; return true; }
    return false;
}

typedef struct {
    const Iron_BorrowFunc *bf;   /* NULL under the measurement switch's ALL */
    const char *name, *file;
    unsigned line;
    bool user, dropped;
    int counts[IRON_ELIDE_CHECK_COUNT];
} ElideRow;

/* Counts the checks of `fn` by kind and, when `drop` says a kind may go,
 * removes them. */
static void visit(IronLIR_Func *fn, const bool drop[IRON_ELIDE_CHECK_COUNT],
                  int counts[IRON_ELIDE_CHECK_COUNT]) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int n = 0;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            bool pin = false;
            if (in->kind == IRON_LIR_GENCHECK) {
                Iron_ElideCheck k = gencheck_kind(fn, in);
                counts[k]++;
                if (drop[k]) continue;
            } else if (is_loop_pin(fn, in, &pin)) {
                /* The pins and unpins of one function go together. */
                if (pin) counts[IRON_ELIDE_CHECK_LOOP_PIN]++;
                if (drop[IRON_ELIDE_CHECK_LOOP_PIN]) continue;
            } else if (in->kind == IRON_LIR_CALL && in->call.self_by_addr) {
                if (in->call.pin_gen_recv && receiver_pin_emitted(fn, in)) {
                    counts[IRON_ELIDE_CHECK_RECEIVER_PIN]++;
                    if (drop[IRON_ELIDE_CHECK_RECEIVER_PIN]) in->call.pin_gen_recv = false;
                }
                if (in->call.pin_iface_recv && in->call.arg_count > 0) {
                    counts[IRON_ELIDE_CHECK_IFACE_PIN]++;
                    if (drop[IRON_ELIDE_CHECK_IFACE_PIN]) in->call.pin_iface_recv = false;
                }
            }
            blk->instrs[n++] = in;
        }
        if (n != blk->instr_count) {
            arrsetlen(blk->instrs, n);
            blk->instr_count = n;
        }
    }
}

static void print_counts(FILE *out, const int counts[IRON_ELIDE_CHECK_COUNT]) {
    bool first = true;
    for (int k = 0; k < IRON_ELIDE_CHECK_COUNT; k++) {
        if (!counts[k]) continue;
        fprintf(out, "%s%s [%s] %d", first ? "" : ", ", iron_elide_check_name((Iron_ElideCheck)k),
                iron_elide_check_rules_text((Iron_ElideCheck)k), counts[k]);
        first = false;
    }
}

int iron_lir_elide_verified_checks(IronLIR_Module *module, const Iron_BorrowResult *borrow,
                                   FILE *report) {
    if (!module) return 0;
    Iron_ElideForce force = iron_elide_force();
    struct { const Iron_Node *key; const Iron_BorrowFunc *value; } *by_decl = NULL;
    for (int i = 0; borrow && i < borrow->count; i++)
        hmput(by_decl, borrow->funcs[i].decl, &borrow->funcs[i]);

    ElideRow *rows = NULL;
    struct { const void *key; int value; } *row_of = NULL;
    int dropped_total = 0, kept_total = 0;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->source_decl) continue;
        ptrdiff_t at = hmgeti(by_decl, fn->source_decl);
        const Iron_BorrowFunc *bf = at >= 0 ? by_decl[at].value : NULL;
        bool function_ok = force == IRON_ELIDE_FORCE_ALL ||
                           (bf && bf->elidable && !bf->loaded);
        bool drop[IRON_ELIDE_CHECK_COUNT];
        for (int k = 0; k < IRON_ELIDE_CHECK_COUNT; k++)
            drop[k] = function_ok && iron_elide_check_eligible((Iron_ElideCheck)k);
        int counts[IRON_ELIDE_CHECK_COUNT] = { 0 };
        visit(fn, drop, counts);

        /* One row per declaration: the instances of a generic function
         * share it. */
        const void *key = bf ? (const void *)bf : (const void *)fn;
        ptrdiff_t ri = hmgeti(row_of, key);
        if (ri < 0) {
            ElideRow r;
            memset(&r, 0, sizeof(r));
            r.bf = bf;
            r.name = bf ? bf->name : fn->name;
            r.file = bf ? bf->file : "";
            r.line = bf ? bf->line : 0;
            r.user = fn->is_user_func;
            arrput(rows, r);
            hmput(row_of, key, (int)arrlen(rows) - 1);
            ri = hmgeti(row_of, key);
        }
        ElideRow *row = &rows[row_of[ri].value];
        for (int k = 0; k < IRON_ELIDE_CHECK_COUNT; k++) {
            row->counts[k] += counts[k];
            if (drop[k]) dropped_total += counts[k];
            else kept_total += counts[k];
            if (drop[k] && counts[k]) row->dropped = true;
        }
    }

    if (report) {
        int dropped_funcs = 0, kept_funcs = 0;
        for (int i = 0; i < (int)arrlen(rows); i++) {
            const ElideRow *r = &rows[i];
            int sum = 0;
            for (int k = 0; k < IRON_ELIDE_CHECK_COUNT; k++) sum += r->counts[k];
            if (sum == 0) continue;
            if (r->dropped) {
                dropped_funcs++;
                fprintf(report, "elided  %s  %s:%u  ", r->name, r->file, r->line);
                print_counts(report, r->counts);
                fputc('\n', report);
            } else {
                kept_funcs++;
                /* The package's own code: what keeps its checks. */
                if (!r->user) continue;
                fprintf(report, "kept    %s  %s:%u  ", r->name, r->file, r->line);
                print_counts(report, r->counts);
                const char *why = !r->bf                ? "no borrow result for it"
                                  : r->bf->loaded        ? "its result was read from the stored results"
                                  : !r->bf->elidable     ? r->bf->elide_blocker
                                                         : "no rule its checks stand for is eligible";
                fprintf(report, ": %s\n", why ? why : "not elidable");
            }
        }
        fprintf(report, "note: --report-elided: %d check%s dropped in %d function%s, %d kept in %d "
                        "function%s",
                dropped_total, dropped_total == 1 ? "" : "s", dropped_funcs,
                dropped_funcs == 1 ? "" : "s", kept_total, kept_funcs, kept_funcs == 1 ? "" : "s");
        if (force == IRON_ELIDE_FORCE_RULES)
            fprintf(report, "; every rule taken as eligible (IRON_ELIDE_FORCE=rules, measurement only)");
        else if (force == IRON_ELIDE_FORCE_ALL)
            fprintf(report, "; every check dropped (IRON_ELIDE_FORCE=all, measurement only)");
        else if (!iron_elide_any_check_eligible())
            fprintf(report, "; no rule is eligible (iron check --report-borrow)");
        fputc('\n', report);
    }
    arrfree(rows);
    hmfree(row_of);
    hmfree(by_decl);
    return dropped_total;
}

int iron_lir_run_requested_elision(IronLIR_Module *module) {
    if (!g_requested) return 0;
    int n = iron_lir_elide_verified_checks(module, g_borrow, g_report);
    g_requested = false;
    g_borrow = NULL;
    g_report = NULL;
    return n;
}
