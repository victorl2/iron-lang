#ifndef IRON_LIR_H
#define IRON_LIR_H

#include "diagnostics/diagnostics.h"
#include "analyzer/types.h"
#include "util/arena.h"
#include "util/name_index.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"
#include <stdbool.h>
#include <stdint.h>

/* ── ID types ─────────────────────────────────────────────────────────────── */

typedef uint32_t IronLIR_ValueId;
typedef uint32_t IronLIR_BlockId;

#define IRON_LIR_VALUE_INVALID 0
#define IRON_LIR_BLOCK_INVALID 0

/* ── Forward declarations ─────────────────────────────────────────────────── */

typedef struct IronLIR_Instr  IronLIR_Instr;
typedef struct IronLIR_Block  IronLIR_Block;
typedef struct IronLIR_Func   IronLIR_Func;
typedef struct IronLIR_Module IronLIR_Module;

/* ── Instruction kind enum ────────────────────────────────────────────────── */

typedef enum {
    /* Constants */
    IRON_LIR_CONST_INT,
    IRON_LIR_CONST_FLOAT,
    IRON_LIR_CONST_BOOL,
    IRON_LIR_CONST_STRING,
    IRON_LIR_CONST_NULL,

    /* Arithmetic */
    IRON_LIR_ADD,
    IRON_LIR_SUB,
    IRON_LIR_MUL,
    IRON_LIR_DIV,
    IRON_LIR_MOD,

    /* Comparison */
    IRON_LIR_EQ,
    IRON_LIR_NEQ,
    IRON_LIR_LT,
    IRON_LIR_LTE,
    IRON_LIR_GT,
    IRON_LIR_GTE,

    /* Logical */
    IRON_LIR_AND,
    IRON_LIR_OR,

    /* Bitwise binary */
    IRON_LIR_SHL,   /* int64 <<  */
    IRON_LIR_SHR,   /* int64 >> (arithmetic) */
    IRON_LIR_BAND,  /* int64 &   */
    IRON_LIR_BOR,   /* int64 |   */
    IRON_LIR_BXOR,  /* int64 ^   */

    /* Unary */
    IRON_LIR_NEG,
    IRON_LIR_NOT,
    IRON_LIR_BNOT,  /* int64 ~   */

    /* Memory */
    IRON_LIR_ALLOCA,
    IRON_LIR_LOAD,
    IRON_LIR_STORE,

    /* Field / Index */
    IRON_LIR_GET_FIELD,
    IRON_LIR_SET_FIELD,
    IRON_LIR_GET_INDEX,
    IRON_LIR_SET_INDEX,

    /* Control flow (terminators) */
    IRON_LIR_JUMP,
    IRON_LIR_BRANCH,
    IRON_LIR_SWITCH,
    IRON_LIR_RETURN,

    /* High-level */
    IRON_LIR_CALL,
    IRON_LIR_CAST,
    IRON_LIR_CONSTRUCT,
    IRON_LIR_ARRAY_LIT,
    IRON_LIR_SLICE,
    IRON_LIR_IS_NULL,
    IRON_LIR_IS_NOT_NULL,
    IRON_LIR_INTERP_STRING,

    /* Memory management */
    IRON_LIR_HEAP_ALLOC,
    IRON_LIR_RC_ALLOC,
    /* Phase 28 ARENA-03/04/05 (Plan 28-04): arena opcodes.
     * IRON_LIR_ARENA_ALLOC: bump-allocate from a named arena (arena_val) or,
     *   when arena_val == IRON_LIR_VALUE_INVALID, the TLS-current arena via
     *   iron_arena_rt_current(). Produces an Iron_FatPtr whose .gen snapshots
     *   the arena's live generation; deref routes to iron_check_arena_pointer_gen
     *   via the IRON_LIR_GEN_ARENA tag. A NEW opcode (not HEAP_ALLOC reuse) so
     *   the Phase 29/30 optimizers pattern-match on opcode identity (Open Q1).
     * IRON_LIR_ARENA_PUSH / IRON_LIR_ARENA_POP: lower `in arena {}` — push the
     *   arena onto the runtime TLS active-arena stack on entry, pop on EVERY
     *   exit edge (emitted through the scope-exit drop-stack pump). */
    IRON_LIR_ARENA_ALLOC,
    IRON_LIR_ARENA_PUSH,
    IRON_LIR_ARENA_POP,
    /* Stack scopes (#537): entry to and exit from an inner block whose
     * locals have their address taken. SCOPE_ENTER gives the block a scope
     * id of its own (iron_stack_enter) and SCOPE_LEAVE, emitted on every
     * exit edge by the scope-exit drop-stack pump, ends it, so a pointer to
     * one of its locals is dangling afterwards. The function's own scope is
     * the prologue/epilogue pair, not these. */
    IRON_LIR_SCOPE_ENTER,
    IRON_LIR_SCOPE_LEAVE,
    /* Phase 26 POL-06 (Plan 26-02): rc retain/release opcodes — emitted at
     * HIR-to-LIR copy sites (STORE / CALL arg / RETURN with IRON_TYPE_RC
     * target) and at scope-exit drop entries. emit_c.c lowers these to
     * iron_rc_retain / iron_rc_release calls; the Plan 26-01 substrate
     * (Iron_RcHeader + atomic discipline) does the heavy lifting. */
    IRON_LIR_RC_RETAIN,
    IRON_LIR_RC_RELEASE,
    /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc opcodes.
     * Distinct from the Phase 26 IRON_LIR_RC_* opcodes so the Phase 29
     * atomic refcount elision optimizer can pattern-match cleanly without
     * additional discriminator flags. emit_c.c lowers these to the Plan
     * 27-01 runtime helpers (iron_weak_rc_retain/release + iron_rc_downgrade/
     * upgrade). */
    IRON_LIR_WEAK_RC_RETAIN,
    IRON_LIR_WEAK_RC_RELEASE,
    IRON_LIR_WEAK_RC_DOWNGRADE,    /* operand: strong rc val; result: weak rc val (same ptr) */
    IRON_LIR_WEAK_RC_UPGRADE,      /* operand: weak rc val; result: nullable rc val (T?) */
    IRON_LIR_FREE,

    /* Concurrency */
    IRON_LIR_MAKE_CLOSURE,
    IRON_LIR_FUNC_REF,
    IRON_LIR_SPAWN,
    IRON_LIR_PARALLEL_FOR,
    IRON_LIR_AWAIT,

    /* SSA */
    IRON_LIR_PHI,

    /* Error placeholder */
    IRON_LIR_POISON,

    /* Sentinel */
    /* Phase 20 PTR-04/06/08/09 (Plan 20-02b): pointer ops.
     * IRON_LIR_ADDR_OF       — produces an Iron_FatPtr value from an lvalue
     *                          + a generation source (HEAP recovers from
     *                          IronAllocHdr, STACK reads iron_stack_gen).
     * IRON_LIR_PTR_LOAD/STORE — call iron_check_pointer_gen (HEAP) or
     *                          iron_check_stack_pointer_gen (STACK) and
     *                          then load/store through fp.addr.
     * Plan 20-02b's emit_c.c is the only consumer; verifier default-break
     * covers structural emission until full e2e codegen lands. */
    IRON_LIR_ADDR_OF,
    IRON_LIR_PTR_LOAD,
    IRON_LIR_PTR_STORE,
    /* Phase 25 UNCK-06 (Plan 25-02): pointer arithmetic on *unchecked T.
     * OQ-1 RESOLVED: new opcodes (not flag-on-Iron_CallExpr) for Phase 30
     * optimizer pattern-match visibility.
     * IRON_LIR_PTR_OFFSET: (p: *unchecked T, n: Int) -> *unchecked T
     *   C codegen: `T *r = p + n;`  (C arith scales by sizeof(T) intrinsically)
     * IRON_LIR_PTR_DIFF: (p: *unchecked T, q: *unchecked T) -> Int
     *   C codegen: `int64_t r = (int64_t)((p) - (q));`  (element count) */
    IRON_LIR_PTR_OFFSET,
    IRON_LIR_PTR_DIFF,
    /* Phase 30 OPT-03 (Plan 30-01): first-class generation-check intrinsic.
     * "May trap, otherwise no side effect, deterministic." A void-result
     * instruction (id == IRON_LIR_VALUE_INVALID, like RC_RETAIN/RC_RELEASE)
     * inserted before each deref of a checked *T. A SURVIVING gencheck expands
     * (late in emit_c, Plan 30-02) to the byte-identical 3-way
     * iron_check_{heap,stack,arena}_pointer_gen string the inline path emits
     * today; the elision pass (Plan 30-03) DELETES provably-redundant ones.
     * In THIS plan (30-01) the opcode merely exists + compiles; lower_genchecks
     * does not yet run, so zero GENCHECKs are produced and behavior is
     * byte-identical to today. New opcode (not a flag on PTR_LOAD/PTR_STORE) so
     * stock CSE/LICM/DCE can pattern-match it and so the check can move
     * independently of the load (LICM hoists the check, not the deref). */
    IRON_LIR_GENCHECK,

    IRON_LIR_INSTR_COUNT
} IronLIR_InstrKind;

/* Phase 20 PTR-04/06/08/09/10 (Plan 20-02b OQ-B Option C lock):
 * source-tag carried by IRON_LIR_ADDR_OF / PTR_LOAD / PTR_STORE so emit_c.c
 * can dispatch between iron_check_pointer_gen (heap) and
 * iron_check_stack_pointer_gen (stack) and so ADDR_OF picks between
 * IronAllocHdr-recovered gen vs iron_stack_gen TLS-counter gen.
 *
 * Derived during HIR lowering by walking the lvalue chain to its outermost
 * binding (per OQ-C field-pointer rule: parent gen = outermost-allocation
 * gen, not field-of-field intermediate). HEAP when the root binding's
 * symbol is heap-tracked; STACK otherwise (locals / params). */
typedef enum IronLIR_GenSource {
    IRON_LIR_GEN_HEAP,
    IRON_LIR_GEN_STACK,
    /* Phase 28 ARENA-03/06 (Plan 28-04): the third deref-routing member.
     * An arena-sourced fat pointer's generation lives in the arena's live
     * counter (reached via the per-alloc prefix header's back-ref). emit_c
     * routes ADDR_OF / FIELD_ACCESS / PTR_LOAD / PTR_STORE through this tag
     * to iron_check_arena_pointer_gen (the third isomorphic deref-check
     * sibling). Pitfall 1: an untagged arena ptr would be checked by the heap
     * helper and read garbage. */
    IRON_LIR_GEN_ARENA,
    /* A pointer whose producer does not say where it points (a field, a
     * list element, a parameter, a call result, a capture): the check reads
     * the regime off the generation itself (iron_check_ptr, #539). */
    IRON_LIR_GEN_ANY
} IronLIR_GenSource;

/* ── Instruction (tagged union) ───────────────────────────────────────────── */

struct IronLIR_Instr {
    IronLIR_InstrKind   kind;
    IronLIR_ValueId     id;       /* 0 = instruction produces no value (store, jump, etc.) */
    Iron_Type         *type;     /* result type; NULL for void-result instructions */
    Iron_Span          span;     /* source location -- carried from AST node */
    /* The keep of a `for` variable for the round this instruction belongs
     * to (hir_to_lir.c, keep_for_round): its number in the function,
     * positive on what starts the keep and negative on what ends it. 0 on
     * every other instruction. Read by iron_lir_prune_round_keeps only. */
    int                round_keep;
    /* On an instruction that ends a keep (negative round_keep): 1 when it
     * is written on a way out of the round, and minus the number of its
     * group when it is an end offered inside the round (hir_to_lir.c,
     * round_offer_end). On an IRON_LIR_ALLOCA: -1 for the slot of a
     * declared local that owns its value. On any other instruction
     * without a round_keep: -1 when it is the value such a local was bound
     * to (round_mark_owned). Read by iron_lir_settle_round_ends only. */
    int                round_at;
    /* On an instruction with a positive round_keep: it is no part of the
     * start of the keep. It reads what the keep made (the element a round
     * of a loop over an array reads out of the copy the loop owns,
     * hir_to_lir.c, loop_copy_kind) and goes with the keep when
     * iron_lir_prune_round_keeps takes the keep out. On an instruction
     * with a negative round_keep: it ends the share of one round alone
     * (`$loop_unpin_at`), and the keep, which is that of the whole loop,
     * goes on. */
    bool               round_aux;
    /* The `shared` handle a view operand was read through, kept until the
     * operation on the view is done (hir_to_lir.c, view_handle_keep,
     * #2982): the number of the keep in the module, positive on the
     * IRON_LIR_RC_RETAIN that starts it and negative on every
     * IRON_LIR_RC_RELEASE that ends it. 0 on every other instruction. */
    int                view_handle;
    /* On an IRON_LIR_ADD, SUB, MUL, DIV or NEG of integers in a build with
     * --check-overflow (#3613): a result that does not fit in the type
     * stops the program. Set on the operators written in the source only;
     * arithmetic the compiler adds, and wrapping_add and the like, leave it
     * false. */
    bool               overflow_checked;
    /* On an ADD the compiler wrote for the counter of a loop, which is below
     * the loop's end when 1 is added to it: the sum fits. */
    bool               never_wraps;
    /* On a comparison: 1 when the left operand is never negative, 2 when
     * the right one is (overflow_ranges.c). 0 where nothing is known. */
    uint8_t            never_negative;

    union {
        /* IRON_LIR_CONST_INT */
        struct { int64_t value; } const_int;
        /* IRON_LIR_CONST_FLOAT */
        struct { double value; } const_float;
        /* IRON_LIR_CONST_BOOL */
        struct { bool value; } const_bool;
        /* IRON_LIR_CONST_STRING */
        struct { const char *value; size_t len; } const_str;   /* len 0: strlen(value) */
        /* IRON_LIR_CONST_NULL */
        struct { bool synthetic_receiver; } const_null;

        /* IRON_LIR_ADD, IRON_LIR_SUB, IRON_LIR_MUL, IRON_LIR_DIV, IRON_LIR_MOD */
        /* IRON_LIR_EQ, IRON_LIR_NEQ, IRON_LIR_LT, IRON_LIR_LTE, IRON_LIR_GT, IRON_LIR_GTE */
        /* IRON_LIR_AND, IRON_LIR_OR */
        /* IRON_LIR_SHL, IRON_LIR_SHR, IRON_LIR_BAND, IRON_LIR_BOR, IRON_LIR_BXOR */
        struct { IronLIR_ValueId left; IronLIR_ValueId right; } binop;

        /* IRON_LIR_NEG, IRON_LIR_NOT, IRON_LIR_BNOT */
        struct { IronLIR_ValueId operand; } unop;

        /* IRON_LIR_ALLOCA */
        struct {
            Iron_Type  *alloc_type;
            const char *name_hint;
            /* 2026-07 remediation (module globals): when non-NULL this
             * "alloca" is a per-function GLOBAL SLOT — a pointer alias to the
             * file-scope C static backing the named module-level binding.
             * emit_c.c renders it as `<ctype> *_vN = &Iron_g_<name>;` in the
             * entry block; LOAD/STORE through it become `*_vN` reads/writes,
             * and self_by_addr call args pass `_vN` directly (it already IS
             * the address). lir_optimize.c treats such slots as opaque
             * memory: no copy-propagation through them (a call may mutate
             * the global), no dead-alloca elimination (a store IS the
             * global write), and no stack-array taint. Deliberately a
             * payload field, NOT a new opcode: verify.c / print.c /
             * func_summary.c switch exhaustively over IronLIR_InstrKind
             * under -Werror=switch-enum and stay untouched. Default NULL
             * via alloc_instr's memset. */
            const char *global_name;
            /* With global_name: a local of `main` that the frame loop of a
             * web build goes on using (web_main_loop_split.c), and not a
             * module-level binding. The static is declared by the first
             * function that names it, and `_vN` is a macro for it, so the
             * emitter reads and writes it as it does a local. */
            bool        frame_static;
            IronLIR_ValueId reference_param; /* slot aliases this incoming var parameter, or zero */
            /* The slot is the caller's place of the parameter
             * reference_param names (IronLIR_Func.param_lends_source): it
             * is read, never stored to. */
            bool            source_param;
            /* The variable is given, by its address, to a callee that takes a
             * view of it (#2781): it stays a variable in memory, so the view is
             * of the variable and not of the place its value was read from. */
            bool        source_lent;
            /* The variable of a `for` loop. A part of it that is lent to a
             * callee by its address is a part of the variable, the bytes
             * the element had when the round started, so the variable
             * stays in memory where such a part is lent (#2388): made a
             * value, its address was that of the value stored in it, which
             * is the read of the element where it lies. */
            bool        for_variable;
            /* Set by hir_to_lir's SSA construction when the slot's address
             * leaves the function's load/store discipline (pointer-receiver
             * call, var-param by-addr arg, closure capture, stored/returned).
             * Such a slot is never promoted: its LOADs stay real and the
             * slot is the live storage — emit_c must free/drop the slot,
             * not the value that initialised it. */
            bool        addr_taken;
            /* The slot of a temporary that owns something: it is dropped
             * where the statement or the call that made it is done with it,
             * before the function's scope ends. temp_gen: a pointer may be
             * made into it, so it has a generation of its own that ends
             * with the drop (#2125, iron_lir_prune_stack_scopes). */
            bool        owned_temp;
            bool        temp_gen;
            /* A slot nothing but this function's own instructions can
             * reach (never addressed, not shared with a closure, not a
             * global): no call pins an optional in it, so a store to it
             * needs no look at the pins (#2336, set by
             * iron_lir_prune_stack_scopes or the inliner). */
            bool        opt_private;
            /* No instruction of the function as it is emitted takes an
             * address in the slot or shares it: no pointer is made into
             * it, so a store to it ends none (#2995, emit_c.c). */
            bool        never_addressed;
            /* A var a closure writes (#210): the slot is a counted cell
             * shared with every env that captured it. emit_c renders the
             * alloca as `T *_vN_box = iron_cell_alloc(...)` with `_vN`
             * standing for `(*_vN_box)`; the scope-exit release goes
             * through iron_cell_release. */
            bool        is_boxed;
            /* The stack scope that owns the slot (#537): 0 for the
             * function's own scope, otherwise the id of the inner block
             * scope (IRON_LIR_SCOPE_ENTER) a `&` of it names. */
            int         scope_id;
            /* `//iron:align=N` on the binding (IRON_ALIGN_CACHELINE =
             * cacheline); emitted as _Alignas. 0 = natural alignment. */
            uint16_t    align;
            /* The slot of the variable of a lifted body that stands for
             * entry `capture - 1` of the function's capture_metadata: its
             * loads and stores are those of the environment's field. 0 for
             * every other slot. Ask iron_lir_slot_capture. A slot is a
             * capture of the function it was made in only, so inlining
             * clears it (#3149). */
            int         capture;
            /* The slot a value is moved into by `take()` (#3830). A read of
             * the variable it was moved from names that variable wherever an
             * address is taken, and the variable is zeroed and may be
             * assigned again: no read of this slot is replaced by it. */
            bool        holds_moved;
        } alloca;

        /* IRON_LIR_LOAD */
        struct { IronLIR_ValueId ptr; } load;

        /* IRON_LIR_STORE */
        struct { IronLIR_ValueId ptr; IronLIR_ValueId value; } store;

        /* IRON_LIR_GET_FIELD, IRON_LIR_SET_FIELD */
        struct {
            IronLIR_ValueId  object;
            const char     *field;
            IronLIR_ValueId  value;   /* SET_FIELD only; ignored for GET_FIELD */
        } field;

        /* IRON_LIR_GET_INDEX, IRON_LIR_SET_INDEX */
        struct {
            IronLIR_ValueId array;
            IronLIR_ValueId index;
            IronLIR_ValueId value;   /* SET_INDEX only */
            /* 2026-07 remediation (bounds-check elision): when true, emit_c
             * omits the LIST-01 bounds guard at this access (raw indexing).
             * Set ONLY by run_bounds_check_elimination (lir_optimize.c) after
             * proving the access dominated by an equivalent check with no
             * may-shrink/may-mutate barrier between (Tier 1), or covered by a
             * loop-invariant check hoisted to the preheader (Tier 3). Default
             * false via alloc_instr's memset — un-analyzed IR (and -O0 /
             * --no-optimize / --debug builds, where the elision pass never
             * runs) keeps every check. The Iron_List_* _get/_set/_pop macro
             * guards in iron_runtime.h are unaffected (fallback call path =
             * last line of defense). Deliberately a payload field, NOT a new
             * opcode: files outside this remediation's ownership (verify.c,
             * print.c, func_summary.c) switch exhaustively over
             * IronLIR_InstrKind under -Werror=switch-enum. */
            bool            bounds_elide;
            /* With bounds_elide: the index is in range for a reason that is
             * no check of another access in the same block (the condition of
             * the loop or of the branch the access is in, or a check made
             * before the loop). Where it is false, the access relies on a
             * check that runs before it, and the emitter does not move a
             * check past it (iron_lir_compute_inline_eligible, #2958). */
            bool            bounds_in_range;
            /* 2026-07 UNCHK-IDX (per-site unchecked indexing): when true, the
             * AUTHOR opted this exact site out of the LIST-01 bounds guard via
             * the `xs.get_unchecked(i)` / `xs.set_unchecked(i, v)` intrinsic
             * spelling (typecheck by-name interception, the Box.new/unwrap
             * precedent). Set ONLY by hir_to_lir's array-receiver method arm —
             * never by any optimizer pass. Emission (emit_c.c) routes the site
             * through the IRON_UNCHECKED_IDX macro (iron_runtime.h): raw index
             * in normal builds, full guard + distinct "unchecked site" panic
             * under --debug-build (-DIRON_DEBUG_ALLOCATOR) — the build-mode
             * decision therefore lives in the C preprocessor, NOT here, so one
             * LIR/one generated TU serves both modes. Disjoint from
             * bounds_elide: an unchecked site is not a "check" — the elision
             * pass must neither elide it (nothing to elide) nor use it as a
             * dominating guard nor clone it as a hoisted one
             * (bce_checked_shape excludes it). Out-of-bounds through such a
             * site in a non-debug build is UB, like C. Default false via
             * alloc_instr's memset. */
            bool            bounds_unchecked;
            /* A Bool computed before the loop this access is in, or
             * IRON_LIR_VALUE_INVALID: when it is true every index of the loop
             * is in range and the check of a round is not asked (#3479,
             * bce_ask_before_loop). Ignoring it is always correct. */
            IronLIR_ValueId bounds_ok;
            /* GET_INDEX of a bounded vector only (#2361): a slot with the
             * type of the element, or IRON_LIR_VALUE_INVALID. Where the
             * index is not below the length the vector has now, the element
             * read, and its address, are the slot's and nothing stops. Set
             * for the place in the list of a part of a `for` variable that
             * the round keeps: the round may have shortened the vector in
             * the list, and the variable still has the part. `gone_keep` is
             * the keep of that round (round_keep), without which nothing
             * changes the vector and the access is an ordinary one. */
            IronLIR_ValueId gone;
            int             gone_keep;
            /* GET_INDEX only: this is the element read of a `for` loop over
             * a list of interface values whose variable is kept for the
             * round (#2218, hir_to_lir.c): the C emitter copies an
             * implementor that is kept in its column into a slot of the
             * loop, so that an assignment of another element, which may
             * compact the column or reuse a slot of it, does not change
             * what the variable reads. Set by hir_to_lir together with the
             * round's hold (`$round_hold`); cleared with that hold where
             * nothing the round runs can change a place that is not a
             * local (prune_round_holds). Default false via alloc_instr's
             * memset. */
            bool            for_element_copy;
        } index;

        /* IRON_LIR_CALL */
        struct {
            Iron_FuncDecl  *func_decl;   /* for direct calls; NULL for indirect */
            IronLIR_ValueId  func_ptr;    /* for indirect calls (lambda/fn pointer) */
            IronLIR_ValueId *args;        /* stb_ds array */
            int             arg_count;
            /* Receiver ABI: when true, the emitter takes the address of args[0]
             * at the call site ("&args[0]") because the target C function takes
             * its first parameter by pointer while the LIR represents it by
             * value. Set by the HIR→LIR lowering layer for collection method
             * calls (Iron_List_<T>_*, Iron_Map_*, Iron_Set_*) and for the two
             * mutating Timer methods (Iron_timer_update, Iron_timer_reset).
             * Replaces a prefix-strncmp heuristic in emit_c.c — metadata on
             * the call is authoritative and doesn't produce silent miscompiles
             * if a future extern happens to share a prefix but takes its
             * receiver by value. */
            bool            self_by_addr;
            /* The first argument is a captured `heap` or arena binding whose
             * value is given up in its cell: the handle is checked before
             * the call, as the store that follows checks it (#2865). */
            bool            checks_cell;
            /* A `$copy` or `$drop` of an operand kept only because the
             * function named here may change the place it was read from
             * (#2050): iron_lir_hold_lent_params removes the pair when that
             * function changes no place that is not its own. NULL on every
             * other call. */
            const char     *hold_for;
            /* A `$hold_pin` or `$hold_unpin` of a list that an interface
             * value lent by value was read out of (#2310): the operation
             * reads a copy of the value, so the list may grow under the
             * pin and its other elements may be inserted and removed
             * (iron_list_grow_pin). False on every other call; a pass that
             * drops it leaves the pin of a list, which stops more. */
            bool            pin_grows;
            /* A `$hold_pin` or `$hold_unpin` of a list one of whose
             * elements, or a part of one, is an operand given where it is
             * (hold_address_place): a reverse and a sort stop under it
             * (iron_list_row_pin, #2884, #3153), and its second operand is
             * the index of the element. False on every other call. */
            bool            pin_row;
            /* The hold (`$match_hold`, by the slot of its key) such a pin
             * was taken for: it goes with a hold that gives the operation
             * a copy (#3098). The same for the pins and the `$lent_guard`
             * of an object converted at the call (the slot of its
             * `$lent_pin`), and for the pin of a map a getter lends a value
             * of (the call of the getter). 0 on every other call. */
            IronLIR_ValueId pin_for_key;
            /* A `$loop_unpin_at` or `$loop_unpin_rest` of a loop that also
             * holds the places of the parts of its elements (#2136,
             * LOOP_COPY_HOLDS in hir_to_lir.c): the holds of the same
             * elements end after their pins. The start says so by its
             * second operand, the read of the array; on a start this is the
             * loop of a list stage, whose holds let an element be handed
             * out (iron_match_hold_stage, #2670). */
            bool            loop_holds;
            /* A `$match_hold` that yields the value the operation is given
             * (#2088) takes the bytes of its key from that value
             * (args[2]) and not from the place it holds: the operand is a
             * part of a `for` variable that is kept for the round, which
             * reads the value its element had when the round started
             * whatever the element holds by now (#2326). The number of
             * that keep in the function (IronLIR_Instr.round_keep), -1
             * for a keep that is never taken out, 0 on every other call:
             * iron_lir_prune_round_keeps sets it back to 0 with the keep
             * it takes out, and the key takes the bytes of the place
             * again. */
            int             hold_key_round;
            /* On a `$match_hold` or a `$lent_guard` whose operand is the
             * variable of a `for` loop or a part of it (#2517): the slot
             * the keys of the holds of the round lie in (`$round_hold`,
             * `$parts_hold`, or the `$match_hold` of the round), whose
             * value may have left the element when the operation begins
             * (iron_lent_of_round). It is no operand: where the holds of
             * the round were taken out, the emitter finds no hold of this
             * slot and writes nothing (emit_lent_of_round). Invalid on
             * every other call. */
            IronLIR_ValueId round_slot;
            /* Of a `$match_hold` that no longer yields (its third operand
             * was taken back, emit_settle_lent_holds): the value the
             * operation is given all the same, for the key of a hold with
             * a `round_slot`. Written by the emitter; invalid elsewhere. */
            IronLIR_ValueId round_given;
            /* A `$match_hold` taken for a type match that is lent its
             * subject (lower_lent_subject, #2397), not for a call. The
             * arms read the value the hold yields, and an arm that changes
             * the subject where it is kept and does not read its binding
             * again is ordinary code: the bytes are not recorded against
             * a change where they are (iron_lent_copy_guard, #2391).
             * False on every other call; a pass that drops it leaves the
             * record, which stops more. */
            bool            subject_hold;
            /* A `$lent_pin` or a `$match_hold` whose operation is given a
             * copy of what the lent value owns, and the call that ends it
             * (#3098): a write of another task that a lock or an atomic
             * orders may come before what the operation reads next, and the
             * record of a lent value does not follow that order. Set by
             * copy_lent_where_ordered (lir_optimize.c). The copy is made
             * block by block, runs no `copy` block, and is let go by the
             * end without a `drop` block. */
            bool            lent_copies;
            /* A `$lent_guard` of an operand that is an object of a
             * concrete type given to a parameter of interface type
             * (#2572): the call is given a copy of the object's bytes in
             * the interface value, so the emitter records under the guard
             * what a copy of an interface value records (the objects
             * declared `nocopy` in the bytes; the bytes, for a value that
             * owns a list, a table or a `Box`). False on every other
             * call. */
            bool            converted;
            /* `$lent_pin` of a part of the variable of a round, taken when
             * the call is made (#3027): the read its bytes come from was
             * made for it alone and goes with it (prune_iter_pins). */
            bool            own_read;
            /* On a `$lent_guard` (#3106): the operand is the variable of a
             * `for` loop or a part of it in its bytes, so a value that is
             * lent where it lies (an object declared `nocopy`) is lent as
             * the loop's copy, and what a copy records is recorded where
             * the element is. False on every other call. */
            bool            of_loop_copy;
            /* With `of_loop_copy`: only that record is made, and releasing
             * the object where the element is stops nothing. */
            bool            records_only;
            /* On a `$lent_guard` (#3688): the operand is an element of a
             * view or a part of it in its bytes, lent where it lies, or
             * (the place is of a view type) the view itself. It is the
             * loop's copy when the view is of an array in the variable of
             * a loop, which the address says when the code runs: what
             * `of_loop_copy` records is recorded then, and only then. */
            bool            of_view;
            /* The receiver is a `shared` handle to an interface value (an
             * Iron_I * in C) and the callee, the interface's dispatcher,
             * takes the value: the emitter passes `(*args[0])` (#1202). */
            bool            self_through_handle;
            /* Receiver provenance (#542): set by iron_lir_prune_stack_scopes
             * when the callee is a pointer-receiver method that needs its
             * receiver's generation (it takes `&self...`); the emitter then
             * hands the generation over in iron_self_gen right before the
             * call. recv_scope is the scope of the receiver when it is a
             * local. */
            bool            pass_self_gen;
            /* No pointer the callee is given, or makes into a place it is
             * given, is found once the call has returned
             * (IronLIR_FuncSummary.keeps_pointer). A pointer to an element
             * of a bounded vector made for this call, and the generation
             * of a receiver or a `var` argument that is one, then need not
             * outlive the element's stay in its vector: the call pins the
             * element for as long as it runs (#2483), so the generation of
             * the vector's storage does (#2848). */
            bool            keeps_no_pointer;
            int             recv_scope;
            int            *var_scopes; /* caller scope per var argument, -1 for other arguments */
            /* Bit i: var argument i needs no generation, because the callee
             * never makes a pointer from that parameter or passes it on to
             * a callee that does (set by iron_lir_prune_stack_scopes). */
            uint64_t        var_nogen_mask;
            /* Bit i: var argument i is in an element of a growable list
             * that the callee cannot release, replace, grow or reorder
             * (iron_lir_rows_change_compute). With its bit of
             * var_nogen_mask the list is not pinned for the call (#3648). */
            uint64_t        var_list_stays_mask;
            /* List element borrows (#543): the receiver is an element of a
             * growable list and the callee might change lists (or needs
             * the receiver's generation): pin the list for the call. */
            bool            pin_recv;
            /* Receiver pins: the callee might free or reset storage: a
             * receiver reached through a heap or arena handle or a pointer
             * has its generation pinned for the call (iron_gen_pin). */
            bool            pin_gen_recv;
            /* Interface receiver pins (#650): a method dispatched on an
             * interface value that other code can reach (a capture cell, a
             * global, a field) pins the value's storage for the call. */
            bool            pin_iface_recv;
            /* Optional pins (#2336). Bit i: argument i is given by address
             * (the receiver of a method that changes it, a `var`
             * argument), the address lies in the value of an optional
             * place that other code can reach, and the callee may leave a
             * place null: the optional is pinned for the call, and a write
             * that leaves it null stops the program
             * (iron_lir_pinned_place_below, IRON_OPT_PIN_CHECK). The same
             * for an address in an element of a bounded vector, also when
             * the argument is a pointer made from the place, and a callee
             * that may shorten a vector (#2483). An argument past the 64th
             * is not marked and is pinned always. */
            uint64_t        pin_opt_mask;
            /* Bit i: argument i is given by the address of the value a
             * null check found in an optional the caller keeps, and a
             * call between the read of it and this one may have left the
             * place null: the call asks again (IRON_LENT_VALUE_CHECK,
             * #3068). */
            uint64_t        check_opt_mask;
            /* Narrowed pins (#2849). Bit i: argument i is given by address,
             * or is a pointer made from a place where the argument is
             * written, the address lies in the implementor of an interface
             * value that an `is` test narrowed and other code can reach,
             * and the callee may replace an interface value: the interface
             * value is pinned for the call, and what replaces it stops the
             * program (iron_narrow_pin). */
            uint64_t        pin_narrow_mask;
            /* 2026-07 remediation (ARENA-10 arena-OOM panic name): when the
             * call is an Arena ctor stub (arena_new / arena_new_threadsafe /
             * arena_with_capacity) bound by a LET, hir_to_lir records the
             * binding name here; the emit CALL arm then stores it into the
             * runtime handle (`_vN->name = "<binding>"`) so
             * iron_panic_arena_oom reports `arena "<binding>"` instead of
             * the generic "arena". NULL (zero-init) for every other call. */
            const char     *arena_binding_name;
            /* PARM-02 mutable-reference params: arena array of arg_count
             * flags (NULL when no arg is by-ref). args_by_addr[i] == true
             * means args[i] is the ALLOCA ValueId of the caller's mutable
             * binding and the emitter must render "&_vN" so the callee's
             * `T *` var-param slot receives the binding's address. Set by
             * hir_to_lir.c EXPR_CALL lowering when the callee's HIR decl
             * marks param i `var`. The function inliner refuses calls into
             * var-param callees (see run_function_inlining), so the flags
             * survive to emission untouched. */
            bool           *args_by_addr;
            /* The same for an argument that is given by address where the
             * parameter is the optional of its type: the address says that
             * the place is no optional (IRON_LENT_PLAIN_BIT, #3180). NULL
             * when there is none. */
            bool           *args_plain;
            /* Which of them are given to a `var` parameter whose type is a
             * handle (`shared T`, `weak T`): args[i] is or reads the
             * handle, and the callee is given the address of the place
             * that keeps it, not the handle, which is the address of the
             * object (#2109). NULL when none is. */
            bool           *args_handle_place;
            /* The callee may take a view of an argument it is given by
             * address (IronLIR_Func.param_lends_source, #2781): the view
             * outlives the call, so each such address is of a place or of
             * a variable of this function, never of a value written out
             * where it is used (iron_lir_compute_inline_eligible). */
            bool            lends_source;
            /* 1 + the index of the parameter of the function this call
             * copies whole (`p.copy()`: the copy glue on a slot holding
             * the parameter, or a list's clone), 0 on every other call.
             * Set by hir_to_lir for keep_move.c (#2034). */
            uint8_t         param_copy;
            /* A fill with escaping storage or non-scalar elements (#1963). */
            bool            fill_requires_heap;
        } call;

        /* IRON_LIR_JUMP */
        struct { IronLIR_BlockId target; } jump;

        /* IRON_LIR_BRANCH */
        struct {
            IronLIR_ValueId cond;
            IronLIR_BlockId then_block;
            IronLIR_BlockId else_block;
        } branch;

        /* IRON_LIR_SWITCH */
        struct {
            IronLIR_ValueId  subject;
            IronLIR_BlockId  default_block;
            int64_t        *case_values;   /* stb_ds array of case constants */
            IronLIR_BlockId *case_blocks;   /* stb_ds array, parallel to case_values */
            int             case_count;
        } sw;

        /* IRON_LIR_RETURN */
        struct { IronLIR_ValueId value; bool is_void; } ret;

        /* IRON_LIR_CAST */
        /* `lent_value`: the value of a narrowed optional is read where the
         * caller keeps it, in a function that may leave a place null: the
         * read asks whether the value is still there (mark_optional_pins,
         * IRON_LENT_VALUE_CHECK, #3068). */
        struct { IronLIR_ValueId value; Iron_Type *target_type; bool lent_value; } cast;

        /* IRON_LIR_HEAP_ALLOC */
        struct {
            IronLIR_ValueId inner_val;
            bool           auto_free;
            bool           escapes;
        } heap_alloc;

        /* IRON_LIR_RC_ALLOC */
        struct { IronLIR_ValueId inner_val; } rc_alloc;

        /* IRON_LIR_ARENA_ALLOC (Phase 28 ARENA-03/05, Plan 28-04) — mirror
         * heap_alloc. arena_val == IRON_LIR_VALUE_INVALID → iron_arena_rt_current(). */
        struct {
            IronLIR_ValueId inner_val;
            IronLIR_ValueId arena_val;      /* INVALID = TLS-current default */
            bool           allow_drop_skip;
        } arena_alloc;

        /* IRON_LIR_ARENA_PUSH (Phase 28 ARENA-04) — push arena onto TLS stack.
         * IRON_LIR_ARENA_POP carries no operands (pops the TLS top). */
        struct { IronLIR_ValueId arena_val; } arena_push;

        /* IRON_LIR_SCOPE_ENTER / IRON_LIR_SCOPE_LEAVE: the scope id (> 0). */
        struct { int id; } scope;

        /* IRON_LIR_RC_RETAIN / IRON_LIR_RC_RELEASE (Phase 26 POL-06) */
        /* for_kept_receiver: the handle of a receiver whose object is kept
         * for the call (#2419), retained until the keep ends; the pair
         * goes with the keep where that is removed (prune_iter_pins).
         * kept_read is the read of the object that keep was given (the
         * PTR_LOAD marked lent_whole): it says which keep the pair
         * belongs to and is never an operand. */
        struct { IronLIR_ValueId target; bool for_kept_receiver; IronLIR_ValueId kept_read; } rc_retain;
        struct { IronLIR_ValueId target; bool for_kept_receiver; IronLIR_ValueId kept_read; } rc_release;

        /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc payloads.
         * RETAIN/RELEASE are void-result; DOWNGRADE/UPGRADE produce a value
         * matching their result type slot (Iron_Type held in the instr->type
         * field is the weak rc T for DOWNGRADE; nullable rc T for UPGRADE). */
        struct { IronLIR_ValueId target; } weak_rc_retain;
        struct { IronLIR_ValueId target; } weak_rc_release;
        struct { IronLIR_ValueId source; } weak_rc_downgrade;
        struct { IronLIR_ValueId source; } weak_rc_upgrade;

        /* IRON_LIR_FREE -- named free_instr to avoid conflict with C stdlib free() */
        struct { IronLIR_ValueId value; } free_instr;

        /* IRON_LIR_CONSTRUCT */
        struct {
            Iron_Type      *type;
            IronLIR_ValueId *field_vals;   /* stb_ds array, in declaration order */
            int             field_count;
        } construct;

        /* IRON_LIR_ARRAY_LIT */
        struct {
            Iron_Type      *elem_type;
            IronLIR_ValueId *elements;    /* stb_ds array */
            int             element_count;
            bool            use_stack_repr;  /* emit as C stack array instead of Iron_List_T */
            bool            elems_need_cleanup; /* rc or droppable elements: a stack
                                                 * array would never release them */
        } array_lit;

        /* IRON_LIR_SLICE */
        struct {
            IronLIR_ValueId array;
            IronLIR_ValueId start;
            IronLIR_ValueId end;
        } slice;

        /* IRON_LIR_IS_NULL, IRON_LIR_IS_NOT_NULL */
        struct { IronLIR_ValueId value; } null_check;

        /* IRON_LIR_INTERP_STRING */
        struct {
            IronLIR_ValueId *parts;   /* stb_ds array */
            int             part_count;
        } interp_string;

        /* IRON_LIR_MAKE_CLOSURE */
        struct {
            const char        *lifted_func_name;
            IronLIR_ValueId   *captures;          /* stb_ds array of outer ValueIds */
            int                capture_count;
            Iron_CaptureEntry *capture_metadata;  /* field names, types, is_mutable */
        } make_closure;

        /* IRON_LIR_FUNC_REF. res_elem is set on the calls of the per element
         * Mutex / RWLock / Channel glue: func_name is then a format with one
         * %s that the emitter fills with the element type's C name
         * (emit_resolve_resource_calls), which only the emitter knows for a
         * list, a Map or a generic object element. */
        struct { const char *func_name; const Iron_Type *res_elem; } func_ref;

        /* IRON_LIR_SPAWN */
        struct {
            const char        *lifted_func_name;
            IronLIR_ValueId    pool_val;
            const char        *handle_name;
            IronLIR_ValueId   *captures;        /* stb_ds array of captured value IDs */
            int                capture_count;
            Iron_CaptureEntry *capture_metadata; /* name/type/is_mutable per capture */
            bool               surely_awaited;   /* Iron_SpawnStmt.surely_awaited */
        } spawn;

        /* IRON_LIR_PARALLEL_FOR */
        struct {
            const char        *loop_var_name;
            IronLIR_ValueId    range_val;
            const char        *chunk_func_name;
            IronLIR_ValueId    pool_val;
            IronLIR_ValueId   *captures;          /* stb_ds array */
            int                capture_count;
            Iron_CaptureEntry *capture_metadata;  /* name/type/is_mutable per capture */
        } parallel_for;

        /* IRON_LIR_AWAIT */
        struct { IronLIR_ValueId handle; } await;

        /* IRON_LIR_PHI */
        struct {
            IronLIR_ValueId *values;       /* stb_ds array, parallel with pred_blocks */
            IronLIR_BlockId *pred_blocks;  /* stb_ds array */
            int             count;
        } phi;

        /* IRON_LIR_POISON */
        struct { int _pad; } poison;

        /* IRON_LIR_ADDR_OF — Phase 20 PTR-04/08/09.
         * Produces an Iron_FatPtr value: { .addr = &target, .gen = src }.
         * gen_source==HEAP: emit_c recovers gen via
         *   ((IronAllocHdr*)target.addr - 1)->gen
         * gen_source==STACK: emit_c reads iron_stack_gen at &-site. */
        struct {
            IronLIR_ValueId    target;     /* lvalue whose address is taken */
            IronLIR_GenSource gen_source;
            /* The scope that owns the local the place lives in (#537),
             * stamped by iron_lir_prune_stack_scopes before any pass
             * rewrites value ids: 0 for the function's own scope. */
            int               scope_id;
            /* The pointer is made for one argument of one call whose
             * callee keeps no pointer (call.keeps_no_pointer) and is used
             * nowhere else (iron_lir_addr_made_for_call): it is gone with
             * the call. An element of a bounded vector then takes the
             * generation of its storage, without a lookup (#2848). */
            bool              for_call_arg;
            /* The same call, and its callee leaves no optional null: the
             * value of a narrowed optional stays while the call runs, and
             * a pointer into it takes the generation of the storage as
             * well (#2995). */
            bool              value_stays;
            /* Every use of the pointer follows it, with nothing in
             * between that could end the value of a narrowed
             * place it is made into: it takes the generation of the
             * storage (#2995). */
            bool              short_lived;
        } addr_of;

        /* IRON_LIR_PTR_LOAD — Phase 20 PTR-06 read half.
         * Calls iron_check_pointer_gen (HEAP) or
         * iron_check_stack_pointer_gen (STACK) on `fp` then loads through
         * fp.addr. dest_type is set on the instruction's `type` field. */
        struct {
            IronLIR_ValueId    fp;
            IronLIR_GenSource gen_source;
            /* The whole object behind a handle or a pointer, read to be
             * kept for an operation that borrows it (#2419). Where the
             * keep is removed the operation is given `fp`, as it was
             * before the object was read (prune_iter_pins). */
            bool               lent_whole;
            /* The same for a method that is given the object by value
             * (#2864): the call is given this read. `lent_value` says the
             * keep is the pin of what the object owns, stored from this
             * read; where it is removed, the handle retained for it
             * (rc_retain.for_kept_receiver) is let go with it, and with
             * `read_at_call` (no later operand runs code) the call is
             * given `fp` again and reads the object where it is made. */
            bool               lent_value;
            bool               read_at_call;
            /* The value `free` drops: the cell is checked as `free` checks
             * it (iron_heap_free_check), not as a read (#2978). */
            bool               for_free;
            /* The name of a binding made with `heap` or in an arena: its
             * address is that of the cell. Any other read is a copy, with an
             * address of its own (#2393). */
            bool               names_cell;
        } ptr_load;

        /* IRON_LIR_PTR_STORE — Phase 20 PTR-06 OQ-A write half.
         * Same dispatch as PTR_LOAD; stores `value` through fp.addr after
         * the gen-check passes. */
        struct {
            IronLIR_ValueId    fp;
            IronLIR_ValueId    value;
            IronLIR_GenSource gen_source;
        } ptr_store;

        /* IRON_LIR_PTR_OFFSET — Phase 25 UNCK-06 (Plan 25-02).
         * Pointer arithmetic: result = ptr + offset (element units).
         * C arith intrinsically scales by sizeof(T); elem_size carried for
         * verifier + Phase 30 optimizer (does not affect codegen itself). */
        struct {
            IronLIR_ValueId ptr;       /* *unchecked T */
            IronLIR_ValueId offset;    /* Int — element offset */
            size_t          elem_size; /* sizeof(T) for verifier/optimizer */
        } ptr_offset;

        /* IRON_LIR_PTR_DIFF — Phase 25 UNCK-06 (Plan 25-02).
         * Pointer subtraction: result = (a - b) / sizeof(T) (element count).
         * Both operands must be *unchecked T with same pointee. */
        struct {
            IronLIR_ValueId a;         /* *unchecked T */
            IronLIR_ValueId b;         /* *unchecked T (same pointee as a) */
            size_t          elem_size; /* sizeof(T) for verifier/optimizer */
        } ptr_diff;

        /* IRON_LIR_GENCHECK — Phase 30 OPT-03 (Plan 30-01).
         * "May trap, otherwise no side effect, deterministic." Void-result
         * (id == IRON_LIR_VALUE_INVALID). emit_c expands a SURVIVING gencheck
         * to the 3-way iron_check_{heap,stack,arena}_pointer_gen string
         * (byte-identical to the pre-refactor inline check); the elision pass
         * DELETES provably-redundant ones. The elision relation (OQ-08) is
         * keyed on `root_alloc` (the canonicalized outermost-allocation SSA
         * value) + `gen_source`, NOT on `ptr` identity. Mirrors ptr_load/
         * addr_of payload shape (lir.h ~:410-431). */
        struct {
            IronLIR_ValueId    ptr;         /* fat-ptr value whose .addr/.gen is checked */
            IronLIR_ValueId    root_alloc;  /* canonicalized outermost-allocation SSA (OQ-08 keying) */
            IronLIR_GenSource gen_source;  /* HEAP / STACK / ARENA → 3-way expansion routing */
        } gencheck;
    };
};

/* ── Parameter ────────────────────────────────────────────────────────────── */

/* NOTE: deliberately NOT extended for PARM-02 var params — unit tests
 * stack-allocate partial initializations of this struct, so the per-param
 * `var` bit lives in IronLIR_Func.param_is_var (memset-zeroed at create). */
typedef struct {
    const char *name;
    Iron_Type  *type;
} IronLIR_Param;

/* ── Basic block ──────────────────────────────────────────────────────────── */

struct IronLIR_Block {
    IronLIR_BlockId   id;
    const char      *label;

    /* Instruction list */
    IronLIR_Instr   **instrs;       /* stb_ds array */
    int              instr_count;

    /* CFG edges */
    IronLIR_BlockId  *preds;        /* stb_ds array */
    IronLIR_BlockId  *succs;        /* stb_ds array */

    /* Braun SSA construction state */
    bool             is_sealed;    /* all predecessors known */
    bool             is_filled;    /* block has a terminator */

    /* Current reaching definition for each variable name */
    struct { char *key; IronLIR_ValueId value; } *var_defs;       /* stb_ds string map */

    /* Incomplete phi nodes awaiting predecessor resolution */
    struct { char *key; IronLIR_Instr *value; } *incomplete_phis; /* stb_ds string map */
};

/* ── Type declarations ────────────────────────────────────────────────────── */

typedef enum {
    IRON_LIR_TYPE_OBJECT,
    IRON_LIR_TYPE_ENUM,
    IRON_LIR_TYPE_INTERFACE
} IronLIR_TypeDeclKind;

typedef struct {
    IronLIR_TypeDeclKind kind;
    const char         *name;
    Iron_Type          *type;
} IronLIR_TypeDecl;

/* ── Extern declaration ───────────────────────────────────────────────────── */

typedef struct {
    const char  *iron_name;
    const char  *c_name;
    Iron_Type  **param_types;
    int          param_count;
    Iron_Type   *return_type;
} IronLIR_ExternDecl;

/* IronLIR_Func.param_hold. */
#define IRON_LIR_PARAM_HOLD_NONE 0
#define IRON_LIR_PARAM_HOLD_RC   1   /* a `shared` / `weak` handle: a retain */
#define IRON_LIR_PARAM_HOLD_COPY 2   /* the copy of a `val` binding into a slot */
#define IRON_LIR_PARAM_HOLD_GIVEN 3  /* none: every caller holds the value, or, given by address, keeps the
                                      * object where it is, and none of its type is written whole (#3526) */

/* ── Function ─────────────────────────────────────────────────────────────── */

/* The keep `keep` of a round of a `for` loop (IronLIR_Instr.round_keep) whose
 * end is not settled yet: the slot of the loop variable and the slot of the
 * index its element is read at, and for the hold of an interface value the
 * slot that names it (`$round_hold`). */
typedef struct { int keep; IronLIR_ValueId var, at, hold; } IronLIR_RoundNames;
/* IronLIR_Instr.round_at of the part of an end that stays where the round
 * ends also when the keep has ended before: what was replaced is released
 * there. */
#define IRON_LIR_ROUND_STAYS 2

struct IronLIR_Func {
    const char        *name;
    Iron_Type         *return_type;
    IronLIR_Param     *params;
    int                param_count;

    bool               is_extern;
    /* An extern declared in a library's `.iron-stub`: an Iron function of
     * the library's archive. Its prototype is the one of a defined
     * function, not the one of a native wrapper. */
    bool               is_library_decl;
    const char        *extern_c_name;
    bool               ssa_done;     /* true if ssa_construct_func already ran */
    /* A function the runtime implements in C (IronHIR_Func.is_runtime_stub
     * with no body): is_extern is set as well. */
    bool               is_runtime_stub;
    /* An `init`: parameter 1 is the object being made (#2007). */
    bool               is_init;
    /* A `drop` block: parameter 1 is the object that ends. */
    bool               is_drop;
    /* Per parameter, how the function holds what it was lent when its body
     * may change the place the argument was read from (#2007,
     * iron_lir_hold_lent_params): IRON_LIR_PARAM_HOLD_*. NULL: none. */
    uint8_t           *param_hold;

    IronLIR_Block    **blocks;          /* stb_ds array */
    int               block_count;

    IronLIR_ValueId   next_value_id;   /* starts at 1 */
    IronLIR_BlockId   next_block_id;   /* starts at 1 */

    IronLIR_Instr    **value_table;     /* stb_ds array indexed by value id */
    IronLIR_Instr    **all_instrs;      /* stb_ds array: every instruction made for the function, also
                                           those no block has any more (iron_lir_instr_new) */

    IronLIR_RoundNames *round_names;    /* stb_ds array, gone after iron_lir_settle_round_ends */

    Iron_Arena        *arena;           /* pointer to owning arena */

    /* Capture metadata for lifted lambda functions (NULL for normal functions) */
    Iron_CaptureEntry *capture_metadata;
    int                capture_count;

    /* Phase 80 MUT-07: true when this func was lowered from a receiver-form
     * method decl whose receiver was declared `mut` (AST `func (mut t: T) m()`).
     * Propagated from IronHIR_Func.is_mut_receiver_method during HIR→LIR.
     * Consumed by emit_c.c to (a) emit the first C param as `T *_v1` instead
     * of `T _v1`, and (b) cause GET_FIELD/SET_FIELD on the receiver param to
     * use `->` instead of `.` (via emit_val_is_heap_ptr returning true for
     * vid==1 on mut-receiver methods). Together these make field mutations
     * through the receiver persist to the caller's binding — the MUT-07
     * mutation-persistence contract. Default false via lir.c memset. */
    bool               is_mut_receiver_method;
    const char        *dispatch_of;   /* IronHIR_Func.dispatch_of (#2986) */
    /* An arm of a type match in this function reads its subject through a
     * view of its own (#2019): a reference slot whose pointer is a value of
     * the function, not a parameter. Such a function is not inlined. */
    bool               has_type_view;
    /* Receiver provenance (#542): a pointer-receiver method whose body
     * takes the address of (a part of) self, directly or by passing self
     * on to such a method. Its prologue takes the receiver's generation
     * from iron_self_gen. */
    bool               needs_self_gen;
    /* The function takes an address (or hands a receiver's generation to
     * a method): its pointers need a generation even when its own scope is
     * elided because none of them escapes (emit_scope_gen falls back to
     * the generation live at entry, _iron_fg). */
    bool               has_addr_of;
    /* IRON_HINT_* (parser/ast.h): `//iron:inline` emits always_inline,
     * `noinline` noinline (and keeps the LIR inliner away), `cold` cold. */
    bool               public_api;
    bool               from_stdlib;   /* IronHIR_Func.from_stdlib */
    uint8_t            target_features;
    uint8_t            multiversion;
    uint8_t            hints;
    /* From IronHIR_Func.is_user_func (#524). */
    bool               is_user_func;
    bool               is_user_method;   /* IronHIR_Func.is_user_method */
    /* The declaration carries `//iron:fusible` (or `@fusible`): the hint's
     * location and the source name, for W0618 (fusion_safety.c). */
    bool               is_fusible_hint;
    Iron_Span          fusible_hint_span;
    const char        *fusible_hint_name;
    /* IronHIR_Func.source_decl: the declaration the function was lowered
     * from, NULL for lambdas, spawn bodies and glue (#1133). */
    const struct Iron_Node *source_decl;

    /* The var parameter flags select the C by-reference ABI and exclude caller-owned storage from value optimizations. */
    bool              *param_is_var;
    bool              *param_is_lent; /* const pointer to caller storage */
    /* A parameter that is given the address of the caller's place beside
     * its value (#2781, iron_func_type_lends_source): the C parameter is
     * a const pointer, the value of the parameter is the copy the function
     * makes of it on entry, as a by-value parameter is, and a view the
     * function takes of the parameter is taken at the address (an ALLOCA
     * with source_param). NULL: none. */
    bool              *param_lends_source;

    /* Phase 20 PTR-10 (Plan 20-02b): propagated from
     * IronHIR_Func.takes_local_addr (which mirrors Iron_FuncDecl /
     * Iron_MethodDecl flag set by Plan 20-02a's mark_takes_local_addr_pass).
     * emit_c.c reads this bit to inject `iron_stack_gen += 1;` in the
     * function prologue and before every IRON_LIR_RETURN. OQ-E lock:
     * per-call bump (recursive calls bump twice — entry + exit). Default
     * false via iron_lir_func_create memset. */
    bool               takes_local_addr;
    /* Phase 22 READ-08: propagated from IronHIR_Func.is_readonly.
     * Consumed by emit_c.c to emit sret ABI for fixed-array returns from
     * readonly functions ([T; N] and [T; <=N] return by caller-provided slot).
     * Default false via iron_lir_func_create memset. */
    bool               is_readonly;
    /* Iron names of the SSA values `val` bindings are bound to (stb_ds
     * hashmap, value id -> name). `var` bindings and parameters carry
     * their names on the alloca / IronLIR_Param. `ironc build --debug`
     * names the C locals after them so a debugger shows Iron names. */
    struct { IronLIR_ValueId key; const char *value; } *value_names;
    /* The scope that declared each `val` binding's value (#537): a val has
     * no slot, so `&v` addresses the value and takes this scope. */
    struct { IronLIR_ValueId key; int value; } *val_scopes;
    /* Scopes opened in the function's own body after a local with a
     * destructor (key: scope id). They end where the function's scope does,
     * with only destructors running after them, so for code of the function
     * itself their locals live as long as the function's own. */
    struct { int key; bool value; } *flat_scopes;
    /* The Iron function's closing `}` (0 when unknown), from IronHIR_Func:
     * --debug puts the C function's closing brace, where clang places the
     * shared return, on it. */
    const char        *end_file;
    uint32_t           end_line;
    const char        *task_name;  /* IronHIR_Func.task_name */
    Iron_Span          spawn_span;  /* IronHIR_Func.spawn_span */
    const char        *spawn_parent;
};

/* ── Module-level global binding (2026-07 remediation) ────────────────────
 * Mirror of IronHIR_Global (hir.h): one entry per referenced top-level
 * val/var, declaration order. hir_to_lir.c copies the HIR list; emit_c.c
 * emits one file-scope `static <ctype> Iron_g_<name>;` per entry (zero-
 * initialized; real initializers run in `__iron_module_init`, called from
 * the main() wrapper before Iron_main()). Arena-owned plain array. */
/* One element of a constant global initializer (see IronLIR_Global). */
typedef enum {
    IRON_LIR_GCONST_INT,
    IRON_LIR_GCONST_FLOAT,
    IRON_LIR_GCONST_BOOL,
    IRON_LIR_GCONST_STRING
} IronLIR_GConstKind;

typedef struct {
    IronLIR_GConstKind kind;
    int64_t            i;   /* INT (bit pattern for UInt64), BOOL */
    double             f;   /* FLOAT */
    const char        *s;   /* STRING: its bytes */
    size_t             slen; /* STRING: how many; the text may hold zero bytes (#2783) */
} IronLIR_GConst;

typedef struct {
    const char *name;
    Iron_Type  *type;
    bool        is_mutable;
    /* A `val` of constant data: emitted `static const` with its initializer
     * (const_vals: one scalar, or the elements of a list / fixed array /
     * bounded vector) and no code in __iron_module_init or the deinit. */
    bool            is_const;
    IronLIR_GConst *const_vals;
    int             const_count;
    /* Mirrors of IronHIR_Global: a global of a library's stub is declared
     * `extern`; a `pub` global of a library archive has external linkage. */
    bool            is_library_decl;
    bool            is_pub;
} IronLIR_Global;

/* ── Module ───────────────────────────────────────────────────────────────── */

/* A set of interfaces, by declaration (stb_ds map). */
typedef struct { const void *key; bool value; } IronLIR_IfaceSet;

struct IronLIR_Module {
    const char        *name;
    /* A build with --check-overflow (#3613): sum() of integers stops on
     * overflow, as the operators marked overflow_checked do. */
    bool               check_overflow;

    IronLIR_TypeDecl  **type_decls;    /* stb_ds array */
    int                type_decl_count;

    IronLIR_ExternDecl **extern_decls; /* stb_ds array */
    int                extern_decl_count;

    IronLIR_Func      **funcs;         /* stb_ds array */
    int                func_count;
    Iron_NameIndex    *func_index;     /* iron_lir_module_find_func */

    /* Module globals (2026-07 remediation): declaration-order, arena-owned.
     * NULL/0 when no top-level binding is referenced (iron_lir_module_create
     * memsets the struct, so builds without globals are byte-identical). */
    IronLIR_Global    *globals;
    int                global_count;
    /* One round of the frame loop of a web build, made from `main` by
     * iron_lir_web_main_loop_split; NULL when there is no such loop. */
    IronLIR_Func      *web_frame;
    /* Mirror of IronHIR_Module.library_inits (arena-owned). */
    const char       **library_inits;
    int                library_init_count;

    /* The objects that have a `drop` block (bit 1) or a `copy` block
     * (bit 2), by name (stb_ds string map), for shared_change.c. Not known
     * for a module built by hand: every object is then taken to have both. */
    struct { char *key; uint8_t value; } *user_glue;
    bool               user_glue_known;
    /* A `drop` block may run while the globals are released: the program
     * has one, or this is a library, whose program may (#2831), or a
     * library it uses may (#3220). */
    bool               ends_run_code;
    /* One may run after all the globals of this build were released: it
     * uses a library, or is one. */
    bool               ends_before_others;
    /* The objects that are an implementor of an interface or lie in the
     * bytes of one, and the other objects the module declares, by
     * declaration (stb_ds maps), for shared_change.c (#2490). Found when
     * first asked for. */
    struct { const void *key; bool value; } *implementor_parts;
    struct { const void *key; bool value; } *declared_objects;
    bool               implementor_parts_known;
    /* Some call carries IronLIR_Instr.call.hold_for. */
    bool               has_callee_holds;
    /* An object declared `nocopy` can end with a function value: a closure
     * of the module owns a share of a variable or a handle one can lie in
     * (#3234, type_ends_nocopy in hir_to_lir.c). */
    bool               closures_end_nocopy;
    /* The interfaces whose `[I, unordered]` loops hir_to_lir wrote by
     * position (#2286, iron_lir_ifaces_changed_by_position): such a loop
     * reads each element through the order of the list, and the emitter
     * writes none of them one implementor after another. stb_ds map. */
    IronLIR_IfaceSet  *position_ifaces;

    /* Monomorphization registry: maps mangled name -> seen */
    struct { char *key; bool value; } *mono_registry; /* stb_ds string map */

    int lambda_counter;
    int spawn_counter;
    int parallel_counter;

    /* Test build (`ironc build --test`): the test names and their functions,
     * in declaration order; the emitted main dispatches to them. */
    bool          test_mode;
    /* Some function pins a view (`$view_pin`): a write over a short text a
     * view may read is looked at (IRON_VIEW_TEXT_CHECK). */
    bool          pins_views;
    const char  **test_names;
    const char  **test_funcs;
    int           test_count;

    Iron_Arena *arena; /* dedicated ir_arena, separate from ast_arena */
};

/* ── Constructor declarations ─────────────────────────────────────────────── */

IronLIR_Module *iron_lir_module_create(Iron_Arena *ir_arena, const char *name);
void           iron_lir_module_destroy(IronLIR_Module *mod);
/* Free a function's own stb_ds arrays (its memory is the module arena's). */
void           iron_lir_func_destroy(IronLIR_Func *fn);

/* A zeroed instruction in no block. The function frees the arrays it holds
 * by its kind when the function is destroyed: an array belongs to one
 * instruction, and a pass that makes an instruction another kind frees the
 * arrays of the old one first. */
IronLIR_Instr *iron_lir_instr_new(IronLIR_Func *fn);

IronLIR_Func   *iron_lir_func_create(IronLIR_Module *mod, const char *name,
                                    IronLIR_Param *params, int param_count,
                                    Iron_Type *return_type);

/* The first function of the name in the order of `funcs`, or NULL. */
IronLIR_Func *iron_lir_module_find_func(const IronLIR_Module *mod, const char *name);
/* All of them, for a caller that wants another than the first:
 *     for (int i = iron_lir_module_first_func(mod, name); i >= 0;
 *          i = iron_lir_module_next_func(mod, i)) ... mod->funcs[i] ... */
int iron_lir_module_first_func(const IronLIR_Module *mod, const char *name);
int iron_lir_module_next_func(const IronLIR_Module *mod, int i);
/* After functions were taken out of `funcs`. */
void iron_lir_module_funcs_removed(IronLIR_Module *mod);

IronLIR_Block  *iron_lir_block_create(IronLIR_Func *func, const char *label);

/* Instruction constructors */
IronLIR_Instr *iron_lir_const_int(IronLIR_Func *fn, IronLIR_Block *block,
                                 int64_t value, Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_const_float(IronLIR_Func *fn, IronLIR_Block *block,
                                   double value, Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_const_bool(IronLIR_Func *fn, IronLIR_Block *block,
                                  bool value, Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_const_string(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *value, Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_const_null(IronLIR_Func *fn, IronLIR_Block *block,
                                  Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_binop(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_InstrKind kind,
                             IronLIR_ValueId left, IronLIR_ValueId right,
                             Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_unop(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_InstrKind kind, IronLIR_ValueId operand,
                            Iron_Type *type, Iron_Span span);
/* The capture of `fn` that `slot` stands for, or NULL. The name_hint of a
 * slot does not tell: a parameter of an inlined callee may have the name of
 * a capture. */
const Iron_CaptureEntry *iron_lir_slot_capture(const IronLIR_Func *fn, const IronLIR_Instr *slot);

IronLIR_Instr *iron_lir_alloca(IronLIR_Func *fn, IronLIR_Block *block,
                              Iron_Type *alloc_type, const char *name_hint,
                              Iron_Span span);
IronLIR_Instr *iron_lir_load(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId ptr, Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_store(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId ptr, IronLIR_ValueId value,
                             Iron_Span span);
IronLIR_Instr *iron_lir_get_field(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId object, const char *field,
                                 Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_set_field(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId object, const char *field,
                                 IronLIR_ValueId value, Iron_Span span);
IronLIR_Instr *iron_lir_get_index(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId array, IronLIR_ValueId idx,
                                 Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_set_index(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId array, IronLIR_ValueId idx,
                                 IronLIR_ValueId value, Iron_Span span);
IronLIR_Instr *iron_lir_call(IronLIR_Func *fn, IronLIR_Block *block,
                            Iron_FuncDecl *func_decl, IronLIR_ValueId func_ptr,
                            IronLIR_ValueId *args, int arg_count,
                            Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_jump(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_BlockId target, Iron_Span span);
IronLIR_Instr *iron_lir_branch(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId cond,
                              IronLIR_BlockId then_block, IronLIR_BlockId else_block,
                              Iron_Span span);
IronLIR_Instr *iron_lir_switch(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId subject, IronLIR_BlockId default_block,
                              int64_t *case_values, IronLIR_BlockId *case_blocks,
                              int case_count, Iron_Span span);
IronLIR_Instr *iron_lir_return(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId value, bool is_void,
                              Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_cast(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId value, Iron_Type *target_type,
                            Iron_Span span);
IronLIR_Instr *iron_lir_heap_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId inner_val,
                                  bool auto_free, bool escapes,
                                  Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_rc_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                IronLIR_ValueId inner_val,
                                Iron_Type *type, Iron_Span span);
/* Phase 28 ARENA-03/04/05 (Plan 28-04): arena opcode builders.
 * arena_val == IRON_LIR_VALUE_INVALID for arena_alloc means TLS-current. */
IronLIR_Instr *iron_lir_arena_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                    IronLIR_ValueId inner_val,
                                    IronLIR_ValueId arena_val,
                                    bool allow_drop_skip,
                                    Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_arena_push(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId arena_val, Iron_Span span);
IronLIR_Instr *iron_lir_scope_enter(IronLIR_Func *fn, IronLIR_Block *block,
                                    int scope_id, Iron_Span span);
IronLIR_Instr *iron_lir_scope_leave(IronLIR_Func *fn, IronLIR_Block *block,
                                    int scope_id, Iron_Span span);
IronLIR_Instr *iron_lir_arena_pop(IronLIR_Func *fn, IronLIR_Block *block,
                                  Iron_Span span);
IronLIR_Instr *iron_lir_rc_retain(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId target, Iron_Span span);
IronLIR_Instr *iron_lir_rc_release(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId target, Iron_Span span);
/* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc opcode builders.
 * RETAIN/RELEASE are void-result (produces_value=false).
 * DOWNGRADE/UPGRADE produce a value typed by the supplied Iron_Type. */
IronLIR_Instr *iron_lir_weak_rc_retain(IronLIR_Func *fn, IronLIR_Block *block,
                                        IronLIR_ValueId target, Iron_Span span);
IronLIR_Instr *iron_lir_weak_rc_release(IronLIR_Func *fn, IronLIR_Block *block,
                                         IronLIR_ValueId target, Iron_Span span);
IronLIR_Instr *iron_lir_weak_rc_downgrade(IronLIR_Func *fn, IronLIR_Block *block,
                                           IronLIR_ValueId source,
                                           Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_weak_rc_upgrade(IronLIR_Func *fn, IronLIR_Block *block,
                                         IronLIR_ValueId source,
                                         Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_free(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId value, Iron_Span span);
IronLIR_Instr *iron_lir_construct(IronLIR_Func *fn, IronLIR_Block *block,
                                 Iron_Type *type,
                                 IronLIR_ValueId *field_vals, int field_count,
                                 Iron_Span span);
IronLIR_Instr *iron_lir_array_lit(IronLIR_Func *fn, IronLIR_Block *block,
                                 Iron_Type *elem_type,
                                 IronLIR_ValueId *elements, int element_count,
                                 Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_slice(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId array,
                             IronLIR_ValueId start, IronLIR_ValueId end,
                             Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_is_null(IronLIR_Func *fn, IronLIR_Block *block,
                               IronLIR_ValueId value, Iron_Span span);
IronLIR_Instr *iron_lir_is_not_null(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId value, Iron_Span span);
IronLIR_Instr *iron_lir_interp_string(IronLIR_Func *fn, IronLIR_Block *block,
                                     IronLIR_ValueId *parts, int part_count,
                                     Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_make_closure(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *lifted_func_name,
                                    IronLIR_ValueId *captures, int capture_count,
                                    Iron_Type *type, Iron_Span span);
/* The function name of the dispatcher of `method` of the interface `iface`:
 * `Load.sum`. No function or method has a dot in its name, so it is never
 * taken for one (#1693). The dispatcher is emitted with the C and is no
 * function of the module. */
const char *iron_lir_dispatcher_name(Iron_Arena *arena, const char *iface, const char *method);
/* How much of `func_name` is the interface's name, when it is the name of a
 * dispatcher (the method follows the dot); 0 for any other name. */
size_t iron_lir_dispatcher_iface_len(const char *func_name);
/* Whether `v` is the slot of `self` in the pointer-receiver method fn: a name
 * of the receiver itself, which is given by address (`f(self)` for a `var`
 * parameter). */
bool iron_lir_is_self_slot(const IronLIR_Func *fn, IronLIR_ValueId v);

IronLIR_Instr *iron_lir_func_ref(IronLIR_Func *fn, IronLIR_Block *block,
                                const char *func_name,
                                Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_spawn(IronLIR_Func *fn, IronLIR_Block *block,
                             const char *lifted_func_name,
                             IronLIR_ValueId pool_val, const char *handle_name,
                             Iron_Type *type, Iron_Span span,
                             IronLIR_ValueId *captures, int capture_count,
                             Iron_CaptureEntry *capture_metadata);
IronLIR_Instr *iron_lir_parallel_for(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *loop_var_name,
                                    IronLIR_ValueId range_val,
                                    const char *chunk_func_name,
                                    IronLIR_ValueId pool_val,
                                    IronLIR_ValueId *captures, int capture_count,
                                    Iron_CaptureEntry *capture_metadata,
                                    Iron_Span span);
IronLIR_Instr *iron_lir_await(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId handle,
                             Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_phi(IronLIR_Func *fn, IronLIR_Block *block,
                           Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_poison(IronLIR_Func *fn, IronLIR_Block *block,
                              Iron_Type *type, Iron_Span span);

/* Phase 20 PTR-04/06/08/09 — pointer ops constructors. */
IronLIR_Instr *iron_lir_addr_of(IronLIR_Func *fn, IronLIR_Block *block,
                                IronLIR_ValueId target,
                                IronLIR_GenSource gen_source,
                                Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_ptr_load(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId fp,
                                 IronLIR_GenSource gen_source,
                                 Iron_Type *type, Iron_Span span);
IronLIR_Instr *iron_lir_ptr_store(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId fp, IronLIR_ValueId value,
                                  IronLIR_GenSource gen_source, Iron_Span span);

/* Phase 25 UNCK-06 (Plan 25-02): pointer arithmetic on *unchecked T. */
IronLIR_Instr *iron_lir_ptr_offset(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId ptr, IronLIR_ValueId offset,
                                   size_t elem_size,
                                   Iron_Type *result_type, Iron_Span span);
IronLIR_Instr *iron_lir_ptr_diff(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId a, IronLIR_ValueId b,
                                 size_t elem_size,
                                 Iron_Type *result_type, Iron_Span span);

/* Phase 30 OPT-03 (Plan 30-01): generation-check intrinsic constructor.
 * Void-result (id == IRON_LIR_VALUE_INVALID), like iron_lir_rc_retain/release.
 * `root_alloc` is the canonicalized outermost-allocation SSA value (OQ-08
 * keying); `gen_source` is copied from the deref instruction so the late
 * emit_c expansion (Plan 30-02) is byte-identical to today's inline check. */
IronLIR_Instr *iron_lir_gencheck(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId ptr, IronLIR_ValueId root_alloc,
                                 IronLIR_GenSource gen_source, Iron_Span span);

/* Phi manipulation */
void iron_lir_phi_add_incoming(IronLIR_Instr *phi, IronLIR_ValueId value,
                               IronLIR_BlockId pred_block);

/* Helpers */
bool iron_lir_is_terminator(IronLIR_InstrKind kind);

/* Set preds and succs of every block from the terminators (lir_optimize.c). */
void iron_lir_rebuild_cfg_edges(IronLIR_Func *fn);

/* Fixed operands followed by the instruction's variable-length operands.
 * Both the optimizer and verifier must see every use of a value. */
typedef struct {
    IronLIR_ValueId fixed[4];
    int count, index;
    const IronLIR_ValueId *tail;
    int remaining;
} IronLIR_Operands;
IronLIR_Operands iron_lir_operands(const IronLIR_Instr *instr);

static inline bool iron_lir_next_operand(IronLIR_Operands *ops, IronLIR_ValueId *out) {
    while (ops->index < ops->count || ops->remaining > 0) {
        if (ops->index < ops->count) {
            *out = ops->fixed[ops->index++];
        } else {
            *out = *ops->tail++;
            ops->remaining--;
        }
        if (*out != IRON_LIR_VALUE_INVALID) return true;
    }
    return false;
}

/* Module helpers */
void iron_lir_module_add_type_decl(IronLIR_Module *mod, IronLIR_TypeDeclKind kind,
                                   const char *name, Iron_Type *type);
void iron_lir_module_add_extern(IronLIR_Module *mod,
                                const char *iron_name, const char *c_name,
                                Iron_Type **param_types, int param_count,
                                Iron_Type *return_type);

/* The next place on the way of a by-address operand to its storage whose
 * value may cease to be there while the operand is in use (#2336, #2483):
 * `v` names a place (the receiver of a method that changes it, a `var`
 * argument, the place a pointer argument was made from), and going down
 * from it through fields of objects and tuples held by value and elements
 * of fixed arrays the next step is
 *   - the value of an optional (`T?` read as `T` where a null check
 *     narrowed it): returns the value that names the optional, with
 *     `*element` IRON_LIR_VALUE_INVALID;
 *   - an element of a bounded vector: returns the value that names the
 *     vector, with `*element` the GET_INDEX that reads the element;
 *   - an implementor of an interface value (`I` or `I?` read as one of
 *     its implementors where an `is` test narrowed it, #2849): returns
 *     the value that names the interface value, with `*element` the CAST
 *     that reads it as the implementor.
 * IRON_LIR_VALUE_INVALID when there is none on the way: the walk ends at
 * a handle, a pointer, an element of a list that grows, and at anything
 * that is not a place.
 * Call it again with the result for the next one the first lies in. */
IronLIR_ValueId iron_lir_pinned_place_below(IronLIR_Func *fn, IronLIR_ValueId v,
                                            IronLIR_ValueId *element);
/* The same for the place argument `i` of `call` is given by address. The
 * place of a handle that a null check narrowed is the value of the
 * optional, where a receiver is the object behind the handle (#2109). */
IronLIR_ValueId iron_lir_argument_pinned_below(IronLIR_Func *fn, IronLIR_Instr *call, int i,
                                               IronLIR_ValueId *element);
/* Whether `in` writes a value whose bytes may hold the flag of an
 * optional (iron_type_stores_optional) to a place a call could have
 * pinned: not a field of the object an `init` is making, and not a local
 * slot marked IronLIR_Instr.alloca.opt_private. */
bool iron_lir_store_may_null_optional(IronLIR_Func *fn, IronLIR_Instr *in);

/* Whether `in` (a STORE, SET_FIELD or SET_INDEX) may replace an interface
 * value where it is: the value written, or the place it is written to, is
 * of a type whose bytes include one (iron_type_stores_interface). The
 * place counts because the value may be a concrete object that becomes an
 * interface value in the write (`shapes[0] = Crate(3, 4)`). Such a write
 * ends the pointers made into the payload of the value it replaces
 * (iron_payload_replaced in the runtime, #2105). A type that is not known
 * counts as one that does. */
bool iron_lir_store_replaces_iface(IronLIR_Func *fn, IronLIR_Instr *in);
/* Whether the pointer `addr` (an ADDR_OF) was made where `call` is
 * written, for one of its arguments (`show(v[i])`), and not before it and
 * kept (`val q: *T = v[i]`, then `show(q)`): the address lies in the text
 * of the call. A pointer made for the argument names a place the call
 * works on while it runs (the pin and the second check of the index of an
 * element of a bounded vector, #2483). A kept pointer is a value like any
 * other: the place it was made from may have ended since, with its
 * storage (#2848), and what holds for it is its generation. An
 * instruction without a position counts as made for the call. */
bool iron_lir_addr_made_for_call(const IronLIR_Instr *addr, const IronLIR_Instr *call);
/* Whether `in` (a STORE, SET_FIELD, SET_INDEX or PTR_STORE) may leave a
 * bounded vector with fewer elements or an optional with no value where it
 * is: the value written is of a type whose bytes may include one
 * (iron_type_stores_emptied). Such a write ends the pointers made to the
 * elements that are gone (#2848) and into the value that is (#2995). */
bool iron_lir_store_replaces_emptied(IronLIR_Func *fn, IronLIR_Instr *in);

#endif /* IRON_LIR_H */
