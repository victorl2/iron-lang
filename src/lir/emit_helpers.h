/* emit_helpers.h -- Shared helpers and EmitCtx for the Iron C emitter.
 *
 * This header defines the central EmitCtx struct and declares utility
 * functions shared across all emitter sub-modules (emit_c.c, and future
 * emit_structs.c, emit_split.c, emit_fusion.c).
 *
 * Every sub-module includes this header for context and shared utilities.
 */

#ifndef IRON_EMIT_HELPERS_H
#define IRON_EMIT_HELPERS_H

#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "lir/layout_analysis.h"
#include "lir/value_range.h"
#include "util/strbuf.h"
#include "util/arena.h"
#include "analyzer/iface_collect.h"
#include "lir/self_calls.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "lir/fusion_safety.h"
#include "lir/func_summary.h"
#include "lir/shared_change.h"

/* ── Loop fusion chain types (Phase 49) ──────────────────────────────────── */

/* The members of a function's first parameter (self) that it may write
 * (emit_c.c emit_self_writes). */

/* An entry of a function besides the one of its name (emit_has_entries):
 * the end of its name, whether the result is returned in its cell, and the
 * parameters that are the address of a cell. */
typedef struct {
    IronLIR_Func *fn;
    const char   *suffix;
    bool          cell_result;
    unsigned      cell_args;
} EmitEntry;

typedef struct {
    IronLIR_ValueId call_vid;      /* ValueId of the CALL instruction */
    const char *method;            /* "map", "filter", "reduce", "forEach", "sum" */
    IronLIR_ValueId self_arg;      /* ValueId of the collection input */
    IronLIR_ValueId *lambda_args;  /* stb_ds array of closure argument ValueIds */
    int lambda_arg_count;
    IronLIR_ValueId init_arg;      /* reduce init arg (IRON_LIR_VALUE_INVALID if N/A) */
} FusionChainNode;

typedef struct {
    FusionChainNode *nodes;        /* stb_ds array, in execution order */
    int node_count;
    IronLIR_ValueId source;        /* original collection input to the chain */
    /* $drop glue of the lambda temporaries an interior node borrowed:
     * emitted after the fused loop instead of after the (unemitted)
     * interior call, which ran before the loop and freed the env (#190). */
    struct IronLIR_Instr **post_drops;
} FusionChain;

/* ── EmitCtx -- central emitter context ──────────────────────────────────── */

typedef struct {
    /* Core context: arena, diagnostics, IR module */
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    IronLIR_Module *module;
    /* The counters of the loops being written that are never negative, as C
     * (stb_ds, outermost first; only with --check-overflow). */
    const char **loop_counters;

    /* Output sections -- emitted in order to produce final C source */
    Iron_StrBuf    includes;
    Iron_StrBuf    forward_decls;
    Iron_StrBuf    struct_bodies;
    Iron_StrBuf    enum_defs;
    Iron_StrBuf    global_consts;
    Iron_StrBuf    prototypes;
    Iron_StrBuf    lifted_funcs;
    Iron_StrBuf    implementations;
    Iron_StrBuf    main_wrapper;
    /* --debug: the variables that name a type for the debugger, written last,
     * where every type is declared (see emit_debug_type_anchor). */
    Iron_StrBuf    debug_anchors;

    /* General emission state */
    char        **emitted_optionals;             /* stb_ds string array */
    /* Interned literal cache (#202): literal text -> index of its static. */
    struct { char *key; int value; } *literal_cache;
    /* The string constants of this function that an assert keeps to itself
     * (emit_assert_text). */
    struct { IronLIR_ValueId key; bool value; } *assert_texts;
    int           literal_cache_count;
    /* Boxed allocas of the function being emitted (#210): each got a
     * `#define _vN (*_vN_box)` that is undefined after the body. */
    IronLIR_ValueId *boxed_vids;
    /* Cell drop thunks already emitted, keyed by the value's C type. */
    struct { char *key; int value; } *cell_drop_fns;
    char        **emitted_tuples;                /* Phase 59 01d: stb_ds string array of tuple mangled names */
    /* Phase 23 VEC-01: per-(T, N) Iron_BVec_T_N typedef dedup.
     * Parallel to emitted_tuples; same arrput/arrlen/strcmp shape. */
    char        **emitted_bvecs;
    /* Phase 24 DROP-01/06 (Plan 24-02): per-type drop/copy synthesis dedup.
     * Parallel to emitted_bvecs; same arrput/arrlen/strcmp shape. */
    char        **emitted_drops;
    char        **emitted_copies;
    char        **emitted_copy_fixups;  /* <T>_copied glue already emitted */
    char        **emitted_lent;         /* <Iface>_lent_pin / _lent_unpin already emitted (#2032);
                                         * "<Iface>:take" for _lent_take / _lent_untake (#2088) */
    struct { char *key; int value; } *lent_takes;  /* emit_iface_lent_takes, by interface:
                                                    * 0 no, 1 yes, 2 being looked at */
    struct { void *key; bool value; } *lent_part_decls;  /* emit_type_lent_change_listed: the object
                                                          * types a copy of an interface value
                                                          * holds the bytes of (#2384) */
    bool          lent_parts_walked;
    /* The guarded place of a `$lent_guard` that names a round, while it is
     * written: its bytes are those the round read (`_rv`, emit_c.c). */
    IronLIR_ValueId round_bytes_of;
    /* The store to a field whose question (IRON_LENT_CHANGE_CHECK) was
     * asked before the release of the value it replaces. */
    /* What the assignment being written replaces that a pointer or a running
     * method may still use: 1 an interface value, 2 a value that may leave
     * an optional or a slot of a bounded vector empty (emit_instr). */
    int store_replaces;
    const IronLIR_Instr *store_asked;
    /* The guard `_lent_take` gives the cell a copy is made from (#2891):
     * the C of the `how` argument written where emit_lent_stmt takes an
     * interface value, IRON_LENT_CELL_OPERATION when NULL. */
    const char   *lent_take_how;
    /* The statements of the method being written that may hand a list, a
     * map, a set or a `Box` of its receiver to code this build does not
     * write, and whether each was written with its question (#2384, #2878,
     * emit_fn_change_sites); where the
     * head of the method is in its buffer; whether the method read once,
     * at its head, that something is lent. */
    struct { struct IronLIR_Instr *key; bool value; } *lent_change_sites;
    size_t        lent_change_head_pos;
    bool          lent_change_cached;
    /* emit_param_writes: per function and parameter, 0 while it is being
     * looked at, 1 "hands nothing of it on", 2 "may", 3 "nothing, as
     * long as the functions that were being looked at hand nothing on". */
    struct { uintptr_t key; int value; } *lent_param_scans;
    int           lent_outside;         /* emit_outside_code: 0 not asked, 1 no, 2 yes */
    int           lent_values_outside;  /* emit_function_values_outside: the same */
    char        **emitted_adopt;        /* <T>_adopt already emitted (#2315) */
    /* The types a place of which can lie in bytes an operation reads
     * through a copy of their owner (#2876, emit_lent_ranges_note): the
     * statements that write a place of another type ask nothing. With
     * `lent_ranges_all` every type counts (a library is built, or its
     * functions are called: the keeps of the other side are not seen). */
    struct { char *key; bool value; } *lent_range_types;
    bool          lent_ranges_all;
    bool          parts_hold_view;      /* emit_parts_holds writes the holds of a round over a view (#2759) */
    bool          parts_hold_stage;     /* ... or those of a list stage over an array (#2670) */
    char        **emitted_rc_lists;     /* Iron_List_rc_<T> types already emitted */
    /* Phase 26 POL-06 (Plan 26-03): per-type rc-drop trampoline synthesis dedup.
     * Parallel to emitted_drops; same arrput/arrlen/strcmp shape. The trampoline
     * <TypeName>_rc_drop(void *self_void) is a type-erased wrapper around the
     * Phase 24 <TypeName>_drop helper, suitable for storage in
     * Iron_RcHeader.drop_fn (function-pointer field with void* arg). */
    char        **emitted_rc_drops;
    /* Phase 26 OQ-03 (Plan 26-03): per-lifted-func closure env-drop synthesis dedup.
     * Stores lifted_func_name keys. The companion <func_name>_env_drop(void*)
     * function emitted into ctx->lifted_funcs releases each rc-typed captured
     * field and frees the env block. */
    char        **emitted_env_drops;
    /* Phase 25 UNCK-01/02 (Plan 25-02): per-T Iron_Box_<T> dedup.
     * Parallel to emitted_bvecs/drops/copies; same arrput/strcmp shape. */
    char        **emitted_boxes;

    /* Phase 33 STDLIB-07/08/09 (Plan 33-05): per-T nocopy resource glue dedup.
     * emitted_mutexes keys the synthesized Iron_Mutex_<T>_* helper set;
     * emitted_channels keys the Iron_Channel_<T>_* send/recv glue; the
     * FileHandle glue is non-generic so a single bool guards it. Same
     * arrput/arrlen/strcmp shape as emitted_boxes. */
    char        **emitted_mutexes;
    char        **emitted_channels;
    char        **emitted_rwlocks;
    /* Map[K, V] / Set[T] hash tables (#193): typedef names already defined,
     * and the keys()/values() list builders already emitted. */
    char        **emitted_hashes;
    char        **emitted_hash_lists;
    /* An implementor of I holding [I] or Map[K, I] (#1281): the unions
     * emitted so far, the split lists declared ahead of their union, and
     * the table functions waiting for a union (the table's struct, which
     * only points to its keys and values, is declared with its holder). */
    struct { char *key; bool value; } *emitted_unions;
    /* The object and enum structs written so far, by C name, and whether
     * every type is out (nothing waits from there on, #1668). A holder of
     * its own type (`Map[K, Node]`, `[Node?]` or `RWLock[Node]` in Node)
     * names the type ahead of its struct; what takes it by size waits for
     * the struct as it waits for a union. */
    struct { char *key; bool value; } *emitted_structs;
    bool          types_complete;
    struct { char *key; bool value; } *emitted_split_structs;
    struct EmitPendingTable {
        const Iron_Type *t; const char *name; const char **ifaces;
    } *pending_tables;
    /* An optional or tuple holding an interface inline, and the functions
     * of a list of such optionals, declared for a type ahead of the
     * interface's union (an implementor of I holding [I?], Map[K, I?] or
     * Map[K, (I, Int)], #1309): the C text waiting for the unions. */
    struct EmitPendingBody {
        char *text; const char **ifaces;
    } *pending_bodies;
    /* Object-element list typedefs already emitted (emit_structs.c), keyed
     * by the mangled element name. */
    struct { char *key; bool value; } *emitted_mono_list_types;
    bool          emitted_filehandle;
    /* The function being emitted is an `init`, and the fields of its `self`
     * that a panic in it drops (stb_ds array, collect_init_cleanup_fields). */
    bool in_init_method;
    const char **init_cleanup_fields;

    /* Phase 24 DROP-04 (Plan 24-03): drop-method panic trap.
     * in_drop_method: true when currently emitting a user drop body
     *   (IronLIR_Func.is_drop). The function prologue sets
     *   iron_in_destructor=true and the RETURN handler clears it, so that
     *   any iron_panic_* call inside the drop body re-routes to
     *   iron_panic_destructor_aborted. The LIR drop name is the original
     *   lowercased type name (e.g., "bomb_drop" for "Bomb"). */
    bool in_drop_method;
    /* Pointer to the type-name portion of fn->name for drop methods
     * (the part before "_drop"), for use in the epilogue emit. */
    const char *drop_method_type_name;
    struct { char *key; bool value; } *mono_registry; /* stb_ds string map */
    int           next_type_tag;                 /* starts at 1 */
    int           indent;

    /* Optimization info from iron_lir_optimize() -- carries array_param_modes
     * and per-function tracking maps (stack_array_ids,
     * heap_array_ids, escaped_heap_ids) that are reset per function. */
    IronLIR_OptimizeInfo *opt_info;

    /* Read-only parameter alias tracking: maps alloca ValueId -> param ValueId.
     * For parameters that are never modified (only read), we skip the
     * alloca+store+load chain and reference the parameter value directly. */
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *param_alias_ids;  /* stb_ds hashmap */

    /* Expression inlining: per-function maps built in emit_func_body pre-scan.
     * inline_eligible: ValueId -> true (values to skip and reconstruct at use site).
     * value_block: ValueId -> BlockId (for block-boundary enforcement).
     * current_block_id: set before each emit_instr call. */
    IronLIR_InlineEligEntry *inline_eligible;  /* per-function inline eligibility map */
    /* per function: results already moved into the cell of the recursive
     * value they are a payload of (emit_box_early) */
    struct { IronLIR_ValueId key; bool value; } *boxed_early;
    /* the name of the cell the result of the call written next goes to
     * (emit_block_instr) */
    const char *cell_result;
    /* per function: payloads whose cell has a name (`__at_<id>`) */
    struct { IronLIR_ValueId key; bool value; } *cell_named;
    /* functions written as a body and entries (emit_has_entries), the
     * entries the calls use, and the form emit_func_signature writes */
    struct { char *key; bool value; } *entry_funcs;
    bool entries_known;
    EmitEntry *entries;
    IronLIR_FuncSummaryEntry *cell_summaries;
    const char *signature_suffix;
    bool signature_cell_result;
    unsigned signature_cell_args;
    /* functions written with the texts they are given where the caller keeps
     * them (emit_text_entry), what each function may change (shared_change.h),
     * and per function the elements that are read where they lie */
    struct { char *key; unsigned value; } *text_funcs;
    bool texts_known;
    IronLIR_SharedChangeEntry *text_changes;
    struct { IronLIR_ValueId key; bool value; } *texts_in_place;
    /* per function: values that only name the element a `for` variable's
     * view is held at (emit_note_view_places); written where they are used */
    struct { IronLIR_ValueId key; bool value; } *view_place_only;
    /* The slot of the variable of a round that may read its element in
     * place -> the read of that element (#2473; emit_note_round_keys). */
    struct { IronLIR_ValueId key; IronLIR_Instr *value; } *round_var_elements;
    /* The slots the keys of the holds of a round lie in
     * (IronLIR_Instr.call.round_slot, #2517; emit_note_round_keys): true
     * where the round holds the parts of its element one by one, false
     * where it holds the element as a whole. */
    struct { IronLIR_ValueId key; bool value; } *round_slots;
    bool round_var_raw;      /* the address being written is the slot itself, for the hold (#2327) */
    /* the keys of the holds on an element of a list of interface values
     * (`$match_hold`, #2033), each with the read of its element
     * (emit_note_held_elements) */
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *held_split_keys;
    /* the keys of the holds whose place is reached through a pointer that
     * may be a descriptor of the place (a `var` parameter of interface
     * type, a captured one), each with that place (#2585;
     * emit_note_held_refs) */
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *held_ref_keys;
    /* Set by a branch emitter just before it emits `if (cond)`: the top
     * comparison of cond may skip its own parentheses (they would read
     * `if ((a == b))`, -Wparentheses-equality). Consumed on entry to
     * emit_expr_to_buf, so nested comparisons keep theirs. */
    bool bare_cond;
    /* Set just before emit_expr_to_buf re-enters itself to emit the body
     * of an 8 or 16 bit arithmetic result inside its truncating cast;
     * consumed on entry (#342). */
    bool narrow_wrapped;
    IronLIR_ValueBlockEntry *value_block;      /* per-function value->block map */
    IronLIR_BlockId          current_block_id; /* set before each emit_instr call */
    /* When set, emit_expr_to_buf reconstructs this one value's producing
     * instruction even if it was materialized into a temporary. Used to take
     * the address of an indexed element for a pointer receiver: `&_vN` of
     * the temporary would hand the callee a copy. INVALID (0) when unused. */
    IronLIR_ValueId          force_inline_vid;
    /* Above zero while the address of a place is written as the operand a
     * call of the program reads or writes through (a `var` or lent
     * argument, a receiver that is changed): an element of a bounded
     * vector addressed inside storage then carries its bounds check
     * (#2322). An address that is only recorded (the hold of a match
     * subject, compared again after its element may be gone) does not. */
    int                      place_addr_checked;

    /* Backward-referenced values hoisted to function entry (type _vN;).
     * At the definition site, emit assignment without type prefix. */
    struct { IronLIR_ValueId key; bool value; } *phi_hoisted;

    /* Per-lifted-function capture alias map: maps alloca ValueId -> capture index.
     * Built at the start of emit_func_body for functions with capture_count > 0.
     * Used to redirect ALLOCA/LOAD/STORE for captured variables to env field accesses. */
    struct { IronLIR_ValueId key; int value; } *capture_alias_map;
    /* Current function's capture metadata (pointer into fn->capture_metadata) */
    Iron_CaptureEntry *current_captures;
    int                current_capture_count;

    /* Per-function map of ALLOCA ids whose type is a recursive ADT enum
     * with at least one boxed payload field.  Populated in the pre-scan;
     * consulted at RETURN sites to emit _free() calls for non-returned locals. */
    struct { IronLIR_ValueId key; Iron_Type *value; } *adt_boxed_allocas;

    /* Interface implementor registry for tagged union dispatch */
    Iron_IfaceRegistry *iface_reg;

    /* Split collection tracking within the function being emitted.
     * When a ValueId is in this map, it's a split collection (Iron_SplitList_<Iface>)
     * instead of a standard array (Iron_List_<Iface>). */
    struct { IronLIR_ValueId key; const char *value; } *split_collection_ids;

    /* Dead field elimination -- field access analysis results (Phase 48) */
    LayoutAnalysis layout;

    /* Value range compression (Phase 50) */
    ValueRangeAnalysis value_range;
    bool report_compression;  /* --report-compression: show narrowed fields */

    /* Split loop direct-access context (Phase 48) */
    struct {
        IronLIR_ValueId get_index_vid;   /* loop var vid from GET_INDEX */
        IronLIR_ValueId iterable_vid;    /* the split collection vid */
        const char *lower_name;          /* lowercase impl type for array field */
        bool is_reduced;                 /* true = using reduced storage struct */
        bool is_soa;                     /* Phase 48-02: true = SoA layout for this type */
    } split_loop_ctx;
    bool in_split_loop;
    /* Split-loop body: loads of the loop variable's slot render as the
     * per-branch item value (the slot itself is never written there). */
    IronLIR_ValueId split_loop_var_alloca;
    IronLIR_ValueId split_loop_item_vid;

    /* Reduced storage (Phase 48). Two kinds of key:
     *   "<iface_mangled>:<TypeName>"  the list of that interface stores this
     *                                 implementor as Iron_<Type>_Stor;
     *   "<TypeName>"                  the Iron_<Type>_Stor typedef is emitted.
     * The decision is per interface: an implementor of two interfaces can
     * be reduced in the list of one and stored whole in the other's (one
     * of them has an element assignment, say). Ask
     * emit_split_impl_is_reduced. */
    struct { char *key; bool value; } *reduced_storage_types;
    /* Interfaces with an element assignment `xs[i] = v` on one of their
     * lists: their implementors are stored whole (AoS, no reduced storage)
     * so a set can move any element between the per-type arrays. */
    struct { char *key; bool value; } *iface_elem_assigned;
    struct { char *key; bool value; } *iface_elem_lent;
    /* interfaces with a list element some `for` variable's view is held at (#2192) */
    struct { char *key; bool value; } *iface_elem_viewed;
    /* interfaces with a list element that is held while it is lent by
     * value to an operation (`$match_hold` of the element, #2033) */
    struct { char *key; bool value; } *iface_elem_held;
    /* interfaces with a list element that a round of a `for` loop holds
     * (`$round_hold`, #2218) */
    struct { char *key; bool value; } *iface_elem_round;

    /* Mangled element types that have a list with layout: soa somewhere in
     * the module: their Iron_List_<T> can hold columns (emit_structs.c). */
    struct { char *key; const Iron_Type *value; } *soa_object_types;
    /* Mangled element types whose lists stay in rows, since C reaches one
     * in a way no call converts (emit_find_rows_only). */
    struct { const char *key; bool value; } *rows_only;
    /* C name of a native -> the function that gives it lists in rows
     * (emit_native_rows.c). */
    struct { const char *key; const char *value; } *native_rows;
    /* Keep each whole-row projection registered through the call using it. */
    struct EmitSoaBorrow {
        IronLIR_ValueId vid;    /* the GET_INDEX */
        IronLIR_ValueId ptr;
    } *soa_borrows;

    /* The fills of this function that stay in it with a count that is not a
     * small constant: 1 when the call runs at most once per activation, 2
     * when it is inside a loop. Each has a `_fh<id>` buffer declared at the
     * top of the function (#1919). */
    struct { IronLIR_ValueId key; int value; } *dyn_fill_sites;

    /* Map of "iface_mangled:type_name" -> true for SoA types (Phase 48-02) */
    struct { char *key; bool value; } *soa_types;

    /* Map of "iface:type" -> true for variants stored via pointer indirection (Phase 48-03) */
    struct { char *key; bool value; } *indirect_variants;

    /* First explicit layout hint for each interface (one split list
     * representation per interface across the whole module). */
    struct { char *key; const IronLIR_Instr *value; } *layout_overrides;

    /* The order index of an interface's split list (emit_split.c). Keyed by
     * the mangled interface name: the interfaces with a list literal typed
     * `[I, unordered]`, those with one typed `[I]`, and those for which
     * code that reads or edits the order index was emitted. */
    struct { char *key; bool value; } *iface_unordered_lit;
    struct { char *key; bool value; } *iface_ordered_lit;
    struct { char *key; bool value; } *iface_order_used;
    int split_order_build;    /* 0: not asked yet; 1: a whole program; 2: a library or its consumer */

    /* Fusion chain detection (Phase 49) */
    bool warn_fusion_break;  /* --warn-fusion-break: emit diagnostic at chain break points */
    FusionChain *fusion_chains;        /* stb_ds array of detected chains */
    struct { IronLIR_ValueId key; int value; } *fusion_chain_member;
    /* STOREs and $drop glue calls of fused intermediates: the intermediate
     * list is never materialised, so its binding's store and drop vanish.
     * Keyed by instruction pointer: value-less instructions share an id. */
    struct { const void *key; bool value; } *fusion_dead;  /* keyed by instruction */
        /* maps call_vid -> chain_index; positive = chain idx */
    struct { IronLIR_ValueId key; int value; } *fusion_chain_position;
    /* Which functions may run inside a fused loop (fusion_safety.c); made
     * on first use, one per module. */
    IronLIR_FusionSafety *fusion_safety;
        /* maps call_vid -> position within its chain (0 = first, N-1 = terminal) */

    /* Monomorphic collection tracking (Phase 49) */
    struct { uint64_t key; const char *value; } *monomorphic_collections;
        /* maps a collection (emit_mono_key: its function and ValueId) ->
         * sole concrete type name (e.g., "Circle") */
        /* only populated when a split collection has exactly one type pushed */

    /* Specialization registry (Phase 49) */
    struct { char *key; const char *value; } *specialization_registry;
        /* maps "func_name:concrete_type" -> emitted C function name */
        /* prevents duplicate function body emission for same specialization */
    struct { char *key; bool value; } *assert_callers;
    /* The last `IRON_SITE` definition emitted (see emit_instr): the buffer,
     * function and source line it named. */
    const void      *site_sb;
    const void      *site_fn;
    const char      *site_file;
    uint32_t         site_line;
    /* The summaries of the module as it is emitted (which callee may keep
     * a pointer it is given, #2848), made on first use. */
    void            *call_summaries;
    bool             call_summaries_made;
    /* Which functions may become a loop (#3453), made on first use. */
    IronSelfCallsEntry *self_calls;
    bool             self_calls_made;
} EmitCtx;

/* ── Name mangling ───────────────────────────────────────────────────────── */

/* A user-chosen Iron identifier as a collision-free C identifier. Safe names
 * are returned unchanged. Reserved names are encoded reversibly in a namespace
 * which is itself reserved below, so no user spelling can collide with one. */
const char *emit_c_user_identifier(const char *name, Iron_Arena *arena);
/* A lowercased identifier component used by split-list storage members. */
const char *emit_c_lower_user_identifier(const char *name, Iron_Arena *arena);
/* The same operation for a dot-separated member path such as
 * `data.SomeVariant._0`. */
const char *emit_c_user_member_path(const char *path, Iron_Arena *arena);
/* A static object member, preserving a runtime header's fixed full C symbol. */
const char *emit_c_static_member_identifier(const char *type_c,
                                             const char *member,
                                             Iron_Arena *arena);
const char *emit_mangle_name(const char *name, Iron_Arena *arena);
const char *emit_object_type_name(const char *name, EmitCtx *ctx);
const char *emit_mangle_func_name(const char *name, Iron_Arena *arena);
/* #524: the build registers the C symbols of the runtime and standard
 * library headers; iron_lir_emit_c renames a colliding free function. */
void iron_lir_emit_add_reserved_c_name(const char *name);
void emit_plan_func_renames(IronLIR_Module *module);
/* Mark the interfaces whose values an arm of a type match views (#2019,
 * emit_c.c); every emitter runs it before it emits a type. */
void emit_mark_viewed_ifaces(EmitCtx *ctx, IronLIR_Module *module);
const char *emit_resolve_func_c_name(EmitCtx *ctx, const char *ir_name);
const char *emit_sanitize_label(const char *label, Iron_Arena *arena);

/* ── Type mapping ────────────────────────────────────────────────────────── */

const char *emit_type_to_c(const Iron_Type *t, EmitCtx *ctx);
const char *emit_annotation_to_c(const char *name, EmitCtx *ctx);
const char *emit_optional_struct_name(const Iron_Type *inner, EmitCtx *ctx);
void emit_ensure_optional(EmitCtx *ctx, const Iron_Type *inner);

/* Phase 59 01d: synthesise a C typedef for a tuple type on demand.
 * Dedupes via ctx->emitted_tuples. Nested tuples recurse so inner
 * typedefs land first. No-op for non-tuple input. */
void emit_ensure_tuple(EmitCtx *ctx, const Iron_Type *tuple_ty);
/* The list of a fixed or bounded vector type: its struct, prototypes and
 * functions, once per vector type. */
void emit_ensure_bvec_list(EmitCtx *ctx, const Iron_Type *bvec_ty);

/* Phase 23 VEC-01: synthesize a C typedef for a bounded vector type on demand.
 * Emits `typedef struct { uint32_t len; T data[N]; } Iron_BVec_T_N;` into
 * ctx->struct_bodies.  Dedupes via ctx->emitted_bvecs (same arrput/strcmp shape
 * as emitted_tuples).  Recurses for nested-bvec elements so inner typedefs land
 * first (Pitfall 3 mitigation).  No-op for non-bounded or non-array input. */
void emit_ensure_bvec(EmitCtx *ctx, const Iron_Type *bvec_ty);

/* The type of a field, an instantiated generic one too. */
Iron_Type *emit_field_type(Iron_Field *f);

/* Phase 24 DROP-01 (Plan 24-02): synthesize a static destructor function for an
 * object type. Emits `static void <TypeName>_drop(<TypeName> *self) { ... }`
 * into ctx->lifted_funcs (Pitfall 3: NOT struct_bodies). Dedupes via
 * ctx->emitted_drops. Recurses for field types that have drop blocks (so inner
 * destructors land before the outer one — forward-reference safe).
 * The user drop body is lowered inline; field destructors run in REVERSE
 * declaration order (Pitfall 6 + DROP-02). */
void emit_ensure_drop(EmitCtx *ctx, const char *obj_c_name,
                      struct Iron_ObjectDecl *od);

/* Phase 24 DROP-01 (Plan 24-02): returns true if the object type od has a
 * compiled drop method in the LIR module. Methods are LIR top-level functions
 * (Plan 86 layout), NOT stored on Iron_ObjectDecl.
 * Used by emit_c.c and emit_helpers.c to gate drop synthesis. */
bool od_has_drop_lir(EmitCtx *ctx, struct Iron_ObjectDecl *od);

/* Transitive lifecycle needs: destroying / copying a value of this object
 * type has work to do (user body, rc fields, or object fields needing it). */
bool od_needs_drop(EmitCtx *ctx, struct Iron_ObjectDecl *od);
bool od_needs_copy_fixup(EmitCtx *ctx, struct Iron_ObjectDecl *od);
/* Interface value glue (#180): does the interface need drop (want_copy
 * false) / copy glue, and emit `<Iface>_drop` / `<Iface>_copied`. */
bool iface_needs_glue(EmitCtx *ctx, const Iron_Type *it, bool want_copy);
bool iface_entry_needs_glue(EmitCtx *ctx, Iron_IfaceEntry *e, bool want_copy);
void emit_ensure_iface_glue(EmitCtx *ctx, const Iron_Type *it, bool drop);
/* What an interface value lent to an operation owns, kept for the
 * operation (#2032): emits `<Iface>_lent_pin` and `<Iface>_lent_unpin`,
 * which walk a copy of the value's bytes by its tag. Counted parts (a
 * String, a handle, a function value) are retained and released; every
 * buffer (a list, a map, a set, the cell of a large variant or of a boxed
 * enum payload) is pinned and unpinned.
 *
 * With `take`, `<Iface>_lent_take` and `<Iface>_lent_untake` (#2088): the
 * same, and a variant kept behind a pointer is copied (bytes only) into a
 * cell of the hold's own, which the bytes walked are pointed at, so that
 * the callee given those bytes reads the value as it was at the call. Only
 * for an interface emit_iface_lent_takes is true for. */
void emit_ensure_iface_lent_glue(EmitCtx *ctx, const Iron_Type *it, bool take);
/* Whether a value of the interface can hold a variant kept behind a
 * pointer, itself or in an interface value it holds by value: the callee
 * of a held call is then given the key of the hold, not the place. */
bool emit_iface_lent_takes(EmitCtx *ctx, const Iron_Type *it);
/* Is `place` a pointer to an interface value that may be a descriptor of
 * the place instead (#2585): the slot of a parameter given by reference
 * (also the view of a type match arm, whose subject may be one), or a
 * variable the lambda `fn` captured by reference? A `var` parameter is
 * given the list and the position of an element of a list of interface
 * values (IRON_IFACE_ROW), or the object of a concrete type it was bound
 * to (IRON_IFACE_REF). */
bool emit_place_may_be_iface_ref(IronLIR_Func *fn, IronLIR_ValueId place);
/* Whether a value of type `t` holds, by value, a part that the keep of a
 * lent value neither retains nor pins and whose release runs code or gives
 * a resource back (a lock, a channel, a file, a `nocopy` object other than
 * a `Box`, an object with a `drop` block): the bytes an operation is given
 * a copy of are guarded while it runs (iron_lent_guard, #2320).
 * emit_impl_lent_unkept: the same for one implementor of an interface. */
bool emit_type_lent_unkept(EmitCtx *ctx, const Iron_Type *t);
/* Whether a value of type `t` holds, by value, an object with a `drop`
 * block: the part of the element of a `for` loop that the round guards
 * (iron_lent_guard_round, #2382). */
bool emit_type_round_held(EmitCtx *ctx, const Iron_Type *t);
bool emit_type_drop_part(EmitCtx *ctx, const Iron_Type *t);
/* The same, leaving out what lies in an enum or an interface value that a
 * round holds by its place (emit_type_round_held): false for a value with
 * such objects only there, which a round that holds those places parks
 * (IRON_LENT_HELD_PARTS_CHECK). */
bool emit_type_drop_part_unheld(EmitCtx *ctx, const Iron_Type *t);
/* `<T>_round_live`, the walk over the objects with a `drop` block that are
 * in a value of type `t` when a round begins to read it, for the guard of
 * the round (iron_lent_guard_round_live, #2659). Written on first use.
 * NULL for a type without such an object. */
const char *emit_round_live_fn(EmitCtx *ctx, const Iron_Type *t);
/* `Iron_List_<T>_round_guard`, which guards the element at an index of a
 * list that may be kept in columns for a round, member by member. */
const char *emit_columns_round_guard_fn(EmitCtx *ctx, const Iron_Type *elem);
bool emit_impl_lent_unkept(EmitCtx *ctx, const Iron_IfaceImpl *im);
bool emit_type_lent_code(EmitCtx *ctx, const Iron_Type *t);
bool emit_impl_lent_code(EmitCtx *ctx, const Iron_IfaceImpl *im);
/* Whether a value of the type is, or holds by value, an object declared
 * `nocopy` (a `Box` aside), which there is one of: a copy of its bytes
 * that an operation reads goes stale when a method changes the object
 * where it is kept (#2391). emit_impl_lent_single: the same for one
 * implementor of an interface. */
bool emit_type_lent_single(EmitCtx *ctx, const Iron_Type *t);
/* Whether the bytes of a value of type `t` can be recorded for a call that
 * was lent a copy of them (iron_lent_copy_guard, #2391, #2384). */
bool emit_type_value_recorded(EmitCtx *ctx, const Iron_Type *t);
/* The function that says whether a value of type `t`, for which
 * emit_type_lent_single is true, holds an object declared `nocopy` in its own
 * bytes as it is now (an optional may be null, and the implementor of an
 * interface value another one, or in a cell). NULL where it always does. */
const char *emit_ensure_holds_single(EmitCtx *ctx, const Iron_Type *t);
/* The statements that record, under the guard `key` (a C expression), the
 * implementor each interface value in the place `lv` keeps inline when it
 * can be or hold an object declared `nocopy`: the bytes an operation that
 * was lent the value of the place reads a copy of (#2431). Nothing for a
 * type emit_type_lent_single is false for. */
void emit_copy_guard_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                           const char *key);
/* `<T>_lent_objects`, the walk over the objects declared `nocopy` in the
 * bytes of a value of type `t`, for the note of where the elements of a loop
 * over an array are (iron_lent_track_span, #3104). Written on first use. */
const char *emit_lent_objects_fn(EmitCtx *ctx, const Iron_Type *t);
/* The walk `iron_lent_copy_guard_in` is given for a record in a value of type
 * `t`, or in the implementor `im` where a list or a reference has it: every
 * object in it whose methods ask before they change it (#4254). Written to
 * lifted_funcs; "NULL" for a type that can hold none. */
const char *emit_lent_parts_fn(EmitCtx *ctx, const Iron_Type *t);
const char *emit_lent_impl_parts_fn(EmitCtx *ctx, const Iron_IfaceImpl *im);
/* `<T>_lent_ends`, the walk over the objects declared `nocopy` that end with
 * a value of type `t`: in its bytes, and in everything it owns (#3234).
 * Written on first use; NULL when no such object can. The declaration goes
 * to the prototypes; what is written before them declares it itself. */
const char *emit_lent_ends_fn(EmitCtx *ctx, const Iron_Type *t);
/* The statements of that walk for the value `lv`, handed to `_to`; nothing
 * where no such object can end with it. */
void emit_lent_ends_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, int depth);
/* Can such an object end with a value of this implementor? */
bool emit_impl_lent_ends(EmitCtx *ctx, const Iron_IfaceImpl *im);
/* Is `t` (or what a pointer points at) an object a program or a library
 * declared `nocopy`: not a `Box`, a lock, a channel, a table or a file. */
bool emit_type_declared_nocopy(const Iron_Type *t);
bool emit_impl_lent_single(EmitCtx *ctx, const Iron_IfaceImpl *im);
/* Whether a value of the type is, or holds by value, a list, a map, a set
 * or a `Box` (#2384). The bytes an operation is given a copy of do not
 * copy those: the operation would read the plain fields as they were and
 * what such a part holds as it is now, so the value is not changed where
 * it is kept while the operation runs. An interface whose values cross a
 * library boundary counts: its implementors are not all known here.
 * emit_impl_lent_listed: the same for one implementor of an interface.
 * emit_type_lent_change_listed: for the receiver of a method, an object
 * type of that kind that is an implementor of an interface or is held by
 * value by one: the types the recorded bytes can be of.
 * emit_ensure_iface_lent_cells: see emit_helpers.c. */
bool emit_type_lent_listed(EmitCtx *ctx, const Iron_Type *t);
/* May a value of type `t` reach the cell of a `Box` (emit_helpers.c)? */
bool emit_type_reaches_box(EmitCtx *ctx, const Iron_Type *t);
/* The same, a pointer held in the value counting too. */
bool emit_type_holds_pointer(EmitCtx *ctx, const Iron_Type *t);
/* Does a value of type `t` share nothing with what it was read from? */
bool emit_type_shares_nothing(const Iron_Type *t);
bool emit_impl_lent_listed(EmitCtx *ctx, const Iron_IfaceImpl *im);
bool emit_type_lent_change_listed(EmitCtx *ctx, const Iron_Type *t);
bool emit_ensure_iface_lent_cells(EmitCtx *ctx, const Iron_Type *it);
/* The same walk for a value of any type lent to an operation (#2027):
 * appends to `sb` the statements that retain and pin (`pin`), or let go,
 * every part the value at the C lvalue `lv` owns. Nothing is appended for
 * a type that owns nothing. With `take` an interface value in it that can
 * lie behind a pointer is taken (`_lent_take`, #2088): only for a type
 * emit_lent_value_takes is true for, and the operation must then be given
 * the bytes at `lv`. */
bool emit_type_lent_ranges(const Iron_Type *t);
void emit_lent_deep_object(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od, const char *lv);
void emit_split_ensure_lent_copy(EmitCtx *ctx, const Iron_Type *list_type);
void emit_split_ensure_lent_ranges(EmitCtx *ctx, const Iron_Type *list_type);
/* `<SplitList>_lent_ends`, emit_lent_ends_fn for such a list. */
void emit_split_ensure_lent_ends(EmitCtx *ctx, const Iron_Type *list_type);
void emit_lent_ranges_note(EmitCtx *ctx, const Iron_Type *t);
/* The copy an operation is given of what a value owns (#3098), and its end:
 * `lv` is an lvalue that holds the bytes of the value. */
void emit_lent_copy_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool start);
/* Whether the copy leaves a block of a value of type `t` shared, pinned and
 * recorded as for a value that is not copied, or guards a cell it copied:
 * the caller names the key in iron_lent_walk_key for the start and ends the
 * record. */
bool emit_lent_copy_shares(EmitCtx *ctx, const Iron_Type *t);
void emit_lent_copy_object(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od, const char *lv,
                           bool start);
bool emit_lent_type_listed(EmitCtx *ctx, const Iron_Type *t);
void emit_lent_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool pin,
                     bool take);
bool emit_lent_value_takes(EmitCtx *ctx, const Iron_Type *t);
/* The places a round of a `for` loop holds (#2326): a hold of every
 * interface value and every enum whose copy makes another value in the own
 * bytes of the element `at`, keyed by the same part of the round's slot
 * `key`; with `hold` false the end of those holds, from the slot alone.
 * `columns`: the C name of the element when its list may be kept in
 * columns, read from `_rlist` at `_rindex`; NULL otherwise. */
void emit_parts_holds(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *at,
                      const char *key, bool hold, const char *columns);
/* Makes the lists of a value that was handed over read as those of a copy (#2315). */
void emit_adopt_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv);
/* The glue of an element of a list of interface values (#2033):
 * `<Iface>_lent_pin_elem` and `<Iface>_lent_unpin_elem` walk what a large
 * implementor owns too, since the operation reads a copy of it, and take
 * an interface value it holds that can lie behind a pointer (#2088). */
void emit_ensure_iface_lent_elem_glue(EmitCtx *ctx, const Iron_Type *it);

/* Synthesize `static void <T>_copied(<T> *self)`, the fixup run on a fresh
 * bitwise copy (retain rc fields, fix up object fields, user copy body). */
void emit_ensure_copy_fixup(EmitCtx *ctx, const char *obj_c_name,
                            struct Iron_ObjectDecl *od);
/* Bounded vector / fixed-size array element glue (#245): do the elements
 * own anything (want_copy false: to drop; true: to fix up on a copy), and
 * emit `<BVec>_drop` / `<BVec>_copied`, loops over data[0 .. len). */
bool bvec_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy);
bool tuple_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy);
void emit_ensure_tuple_glue(EmitCtx *ctx, const Iron_Type *t, bool drop);
void emit_ensure_bvec_glue(EmitCtx *ctx, const Iron_Type *t, bool drop);
/* `T?` glue: `<Iron_Optional_T>_drop` / `_copied` apply T's glue to
 * .value when has_value (objects, interfaces, vectors, closures, lists). */
bool optional_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy);
void emit_ensure_optional_glue(EmitCtx *ctx, const Iron_Type *t, bool drop);
/* An enum whose payloads own something (#258): `<Enum>_drop` / `_copied`
 * are emitted with the enum's struct (emit_structs.c). */
bool enum_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy);
/* The drop (drop = true) or copy-fixup statement for one value `lv` of
 * type `et`, indented for a glue function body; nothing when the type
 * needs none. */
/* The lines that pin the buffer a list copy reads, `_from`, while the copy
 * glue of the elements runs, for an element whose copy may run code of the
 * program (#2009): a `copy` block that frees, clears or shrinks the list
 * being copied stops the program at that change, as it does under a `for`
 * loop over the list. */
#define IRON_EMIT_COPY_PIN   "        iron_list_iter_pin(_from);\n"
#define IRON_EMIT_COPY_UNPIN "        iron_list_iter_unpin(_from);\n"
void emit_shared_cell_drop(EmitCtx *ctx, const char *name, const char *body, const Iron_Type *t, const char *lv);
void emit_value_left(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool last);
/* Take one more count of the lock, channel or arena at `lv`, or give one
 * back (`drop`). Emits nothing for any other type. */
void emit_resource_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool drop);
void emit_part_left(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv);
void emit_elem_lifecycle_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *et,
                              const char *lv, bool drop);

/* Ensure the list type for `[rc T]` / `[weak rc T]` elements; returns its
 * C name. */
const char *emit_ensure_nested_list(EmitCtx *ctx, const Iron_Type *elem);
const char *emit_ensure_rc_list(EmitCtx *ctx, const Iron_Type *elem);
/* `[T?]`: Iron_List_Iron_Optional_<T>, whose elements are released /
 * retained through the optional's own lifecycle; returns its C name. */
const char *emit_ensure_nullable_list(EmitCtx *ctx, const Iron_Type *elem);
/* `[Map[K, V]]`, `[Set[T]]`, `[Channel[T]]`: a list of tables or channel
 * handles; returns its C name. */
bool emit_type_is_container_elem(const Iron_Type *t);
const char *emit_ensure_container_list(EmitCtx *ctx, const Iron_Type *elem);

/* Phase 26 POL-06 (Plan 26-03): synthesize <TypeName>_rc_drop trampoline.
 *
 * The trampoline is a void*-signature wrapper around the Phase 24
 * <TypeName>_drop helper, suitable for storage in Iron_RcHeader.drop_fn
 * (function-pointer field with type-erased void* arg).
 *
 * Only synthesizes when od_has_drop_lir(ctx, od) OR any field has its
 * own drop (RESEARCH Anti-Pattern 4). For types without any drop need,
 * the caller passes NULL to iron_rc_alloc and the trampoline is never
 * emitted (iron_rc_release simply frees the block on refcount=0).
 *
 * Dedup via ctx->emitted_rc_drops (mirrors Phase 24 emitted_drops). */
void emit_ensure_rc_drop(EmitCtx *ctx, const char *obj_c_name,
                         const Iron_Type *t);

/* Phase 26 POL-06 (Plan 26-03): returns true when object type od has a
 * drop need (user drop body OR any field with its own drop). Used by
 * emit_c.c IRON_LIR_RC_ALLOC arm to gate trampoline synthesis. */
bool od_has_rc_drop_need(EmitCtx *ctx, struct Iron_ObjectDecl *od);

/* Phase 24 DROP-06 (Plan 24-02): synthesize a shallow copy function for an
 * object type. Emits `static void <TypeName>_copy(<TypeName> *dest, const
 * <TypeName> *src) { ... }` into ctx->lifted_funcs. Dedupes via
 * ctx->emitted_copies. No-op when od->is_nocopy (Pitfall 5).
 * Per-field copy hooks call <FieldType>_copy for fields whose
 * Iron_Type.has_user_copy_transitive is true (cached by typecheck). */
/* Phase 25 UNCK-01/02 (Plan 25-02): synthesize Iron_Box_<T> typedef + helpers.
 * elem_type is the pointee type T (not *unchecked T). Idempotent via
 * emitted_boxes dedup (Phase 23 emitted_bvecs precedent). */
void emit_ensure_box(EmitCtx *ctx, const Iron_Type *elem_type);

/* Phase 33 STDLIB-07 (Plan 33-05): synthesize the per-T Mutex glue.
 *   - Iron_Mutex_<T>_new(T v)            -> Iron_Mutex* (Iron_mutex_create)
 *   - typedef struct { Iron_Mutex *owner; T *valptr; } Iron_MutexGuard_<T>;
 *   - Iron_MutexGuard_<T>_lock(Iron_Mutex *const *m) -> guard (Iron_mutex_lock)
 *   - Iron_MutexGuard_<T>_get(guard*)    -> T   (*valptr)
 *   - Iron_MutexGuard_<T>_set(guard*, T) -> void (*valptr = v)
 *   - Iron_Mutex_<T>_destroy(Iron_Mutex**) / Iron_MutexGuard_<T>_unlock(guard*)
 * Helpers land in ctx->lifted_funcs, the guard typedef in ctx->struct_bodies.
 * Idempotent via emitted_mutexes (mirrors emit_ensure_box). */
void emit_ensure_mutex(EmitCtx *ctx, const Iron_Type *elem_type);

/* Phase 33 STDLIB-08 (Plan 33-05): synthesize the per-T Channel glue.
 *   - Iron_Channel_<T>_new(capacity)         -> Iron_Channel* of slots of T
 *   - Iron_Channel_<T>_send(Iron_Channel*, T)  moves the value into the ring
 *   - Iron_Channel_<T>_recv(Iron_Channel*) -> T moves the oldest one out
 *   - Iron_Channel_<T>_close(Iron_Channel*)  no more items
 * Idempotent via emitted_channels. */
void emit_ensure_channel(EmitCtx *ctx, const Iron_Type *elem_type);

/* Map[K, V] / Set[T] (#193): the typedef `Iron_Map_<K>_<V>` / `Iron_Set_<T>`
 * and its table functions, instantiated once per element type pair from
 * IRON_HMAP_DEFINE / IRON_HSET_DEFINE with the key hash, equality, copy and
 * drop helpers of the concrete types. Returns the typedef name. */
const char *emit_ensure_hash(EmitCtx *ctx, const Iron_Type *t);
void emit_flush_pending_tables(EmitCtx *ctx, bool force);
/* Emits the pending bodies whose unions are all out, counting `ready` (an
 * interface whose union struct was just written) as out; all with force. */
void emit_flush_pending_bodies(EmitCtx *ctx, bool force, const char *ready);
/* The struct of object or enum `c_name` is written, with the glue that a
 * table of it calls: writes what waited for it. */
void emit_struct_written(EmitCtx *ctx, const char *c_name);
/* Whether t holds inline a union or a struct that is not written yet; and
 * `text` appended to the struct bodies once they are all out. */
bool emit_type_waits_for_union(EmitCtx *ctx, const Iron_Type *t);
void emit_text_after_unions_of(EmitCtx *ctx, const char *text, const Iron_Type *t);
/* Resolve the symbolic `__hash.<method>` callee names hir_to_lir emits for
 * Map/Set calls into `<typedef>_<method>` for the whole module. */
void emit_resolve_hash_calls(EmitCtx *ctx);
/* Fill in the element C name of the Mutex / RWLock / Channel glue callees
 * hir_to_lir emits as formats (func_ref.res_elem). */
void emit_resolve_resource_calls(EmitCtx *ctx);
void emit_ensure_object_list(EmitCtx *ctx, const Iron_Type *et);
/* The prototypes of the lists of objects and enums nested in t (a table's
 * key or value, an optional, a tuple component), declared now so that glue
 * written before those lists' own definitions can call them. */
void emit_early_list_decls(EmitCtx *ctx, const Iron_Type *t);

/* Lifecycle statements for any type (emit_c.c): the copy fixup that runs
 * when the value at `lv` was duplicated, and a `void (*)(void *)` thunk
 * that drops a value of type t ("NULL" when nothing needs to run). */
void emit_drop_lvalue(Iron_StrBuf *sb, int ind, EmitCtx *ctx, Iron_Type *t, const char *lv);
/* The C name of a container element type with spaces and `*` as `_`, as
 * the per-T Mutex / Channel / RWLock glue names spell it. */
const char *emit_elem_c_escaped(EmitCtx *ctx, const Iron_Type *elem);
/* The C struct of View[elem] / ViewMut[elem] (Iron_View_<elem>), emitting
 * its typedef on first use for non-scalar element types. */
const char *emit_ensure_view(EmitCtx *ctx, const Iron_Type *elem);
void emit_copy_fixup_lvalue(Iron_StrBuf *sb, int ind, EmitCtx *ctx,
                            Iron_Type *t, const char *lv);
const char *emit_cell_drop_fn(EmitCtx *ctx, Iron_Type *t);

/* Phase 33 STDLIB-07 (Plan 33-05): synthesize the per-T RWLock glue over the
 * IRON_RWLOCK_* macros (POSIX pthread_rwlock_t / Win32 SRWLOCK):
 *   - typedef struct { iron_rwlock_t lk; T value; } Iron_RWLock_<T>;
 *   - read/write guard typedefs (back-pointer to the lock)
 *   - new / destroy / read / write / rdunlock / wrunlock / get / set helpers
 * Idempotent via emitted_rwlocks. */
void emit_ensure_rwlock(EmitCtx *ctx, const Iron_Type *elem_type);

/* Phase 33 STDLIB-09 (Plan 33-05): synthesize the (non-generic) FileHandle glue.
 *   - typedef struct { int fd; } Iron_FileHandle;
 *   - Iron_FileHandle_open(Iron_String path) -> Iron_FileHandle
 *   - Iron_FileHandle_close(Iron_FileHandle*) closes the fd once and sets -1
 *   - Iron_FileHandle_drop(Iron_FileHandle*) scope-exit close
 * Idempotent via emitted_filehandle. */
void emit_ensure_filehandle(EmitCtx *ctx);

void emit_ensure_copy(EmitCtx *ctx, const char *obj_c_name,
                      struct Iron_ObjectDecl *od);

/* ── Emit utilities ──────────────────────────────────────────────────────── */

void emit_indent(Iron_StrBuf *sb, int level);
void emit_set_lent_parameters(const IronLIR_Func *fn, EmitCtx *ctx);
void emit_val(Iron_StrBuf *sb, IronLIR_ValueId id);

/* The enums without a tag (#3480): two variants, one without payload and one
 * whose payload has a value of the enum itself, `enum Tree { Empty,
 * Node(Tree, Tree) }`. That value is a pointer to its cell and never null in
 * a live `Node`, so a null one says `Empty` and the struct holds the payload
 * alone: a cell of a tree is two words, not three. `*full` is the variant
 * with the payload, `*field` its first payload of the enum itself. Every
 * read of a tag goes through emit_enum_tag, and every construction leaves
 * `.tag` out; code that names the member of such a struct does not compile. */
bool emit_enum_is_tagless(const Iron_Type *t, int *full, int *field);
/* The tag of the enum or interface value `lv`, a C lvalue: `lv.tag`, or what
 * a tagless enum has in its place. In the arena. */
const char *emit_enum_tag(EmitCtx *ctx, const Iron_Type *t, const char *lv);
/* What follows a value of enum `t`, written between parentheses after a `(`,
 * to make its tag: `.tag`, or the test and the closing parenthesis. */
const char *emit_enum_tag_open(const Iron_Type *t);
const char *emit_enum_tag_close(EmitCtx *ctx, const Iron_Type *t);

/* The C name of a value: `_v12`, or while a function body is emitted for
 * `ironc build --debug`, the Iron name of the binding it holds (so a
 * debugger shows `total`, not `_v12`). Valid until eight more calls. */
const char *emit_vname(IronLIR_ValueId id);

/* Names for the values of the function being emitted (stb_ds hashmap,
 * value id -> C identifier); NULL restores `_vN` everywhere. */
typedef struct { IronLIR_ValueId key; const char *value; } EmitValueName;
void emit_set_value_names(EmitValueName *names);
/* Values that are a place reached through a pointer: the C of the place.
 * Gives back the names that were set. */
EmitValueName *emit_set_place_names(EmitValueName *names);

/* ── Value helpers ───────────────────────────────────────────────────────── */

bool emit_type_is_pointer(const Iron_Type *t);
bool emit_val_is_heap_ptr(IronLIR_Func *fn, IronLIR_ValueId vid);
bool emit_slot_is_heap_handle(IronLIR_Func *fn, IronLIR_ValueId slot,
                              Iron_Type *load_type);
bool emit_val_is_heap_fat_ptr(IronLIR_Func *fn, IronLIR_ValueId vid);
/* Phase 21: Returns true when the value is ANY Iron_FatPtr at runtime:
 * IRON_LIR_HEAP_ALLOC (heap binding) or IRON_LIR_ADDR_OF (pointer to heap/stack).
 * Used at field-access sites to select the ((T *)_vN.addr)->field form. */
bool emit_val_is_any_fat_ptr(IronLIR_Func *fn, IronLIR_ValueId vid);
/* Phase 21: Return the C pointee-type string for any Iron_FatPtr value.
 * For HEAP_ALLOC: returns emit_type_to_c(instr->type, ctx).
 * For ADDR_OF targeting HEAP_ALLOC: returns the heap alloc's C type.
 * Returns NULL if not a fat ptr. */
const char *emit_debug_fatptr(EmitCtx *ctx, const char *pointee_c);
const char *emit_fat_ptr_pointee_type_c(IronLIR_Func *fn, IronLIR_ValueId vid, EmitCtx *ctx);
bool emit_val_is_type_ref(IronLIR_Func *fn, IronLIR_ValueId vid);
Iron_Type *emit_get_value_type(IronLIR_Func *fn, IronLIR_ValueId vid);
IronLIR_Func *emit_find_ir_func(EmitCtx *ctx, const char *ir_name);
ArrayParamMode emit_get_array_param_mode(EmitCtx *ctx, const char *func_name, int param_index);
const char *emit_make_block_label(IronLIR_BlockId id, const char *raw_label, Iron_Arena *arena);
const char *emit_resolve_label(IronLIR_Func *fn, IronLIR_BlockId id, Iron_Arena *arena);

/* ── Cleanup ─────────────────────────────────────────────────────────────── */

void emit_ctx_cleanup(EmitCtx *ctx);
/* Free the fused chains of the function just written. */
void emit_fusion_chains_free(EmitCtx *ctx);

/* ── Function + instruction emission (shared with emit_web.c, Phase 6) ──
 *
 * These three helpers are defined in src/lir/emit_c.c. They were static
 * until Phase 6 plan 01 promoted them so that src/lir/emit_web.c can
 * reuse the native emitter's function-body + per-instruction dispatch
 * path for every non-main-loop function and for the frame-callback
 * body of the main-loop function. Zero behavioral change in emit_c.c.
 */
void emit_func_signature(Iron_StrBuf *sb, IronLIR_Func *fn,
                         EmitCtx *ctx, bool with_newline);
void emit_func_body(EmitCtx *ctx, IronLIR_Func *fn);
/* The further entries of functions that calls use; after every body. */
void emit_entries(EmitCtx *ctx);

/* The file-scope definition of module global `g` (emit_c.c): a zero-
 * initialized static, or for constant data a `static const` with its
 * initializer. Shared by the native and web emitters. */
void emit_module_global_decl(Iron_StrBuf *sb, EmitCtx *ctx, const IronLIR_Global *g);
void emit_defined_func_prototypes(EmitCtx *ctx);
void emit_interface_dispatchers(EmitCtx *ctx);
/* What a target other than the native one writes differently: headers that
 * come before every other, and the C `main`. */
typedef struct {
    const char *name;
    void (*emit_includes)(EmitCtx *ctx);
    void (*emit_main)(EmitCtx *ctx);
} EmitTarget;
/* The C file of a module, on every target (NULL: the native one). */
const char *emit_module(IronLIR_Module *module, Iron_Arena *arena, Iron_DiagList *diags,
                        IronLIR_OptimizeInfo *opt_info, Iron_IfaceRegistry *iface_reg,
                        bool warn_fusion_break, bool report_compression, const EmitTarget *target);
void emit_program_main(EmitCtx *ctx);
/* What the C `main` does before the Iron `main` runs, and after it is done. */
void emit_program_enter(Iron_StrBuf *sb, const IronLIR_Module *module);
void emit_program_exit(Iron_StrBuf *sb, const IronLIR_Module *module);
void emit_library_init_prototypes(EmitCtx *ctx);
void emit_library_init_calls(Iron_StrBuf *sb, const IronLIR_Module *module);
void emit_library_exit_call(Iron_StrBuf *sb, const IronLIR_Module *module);
/* Declare the env structs of lambdas whose closure is never built. */
void emit_unbuilt_closure_envs(EmitCtx *ctx, IronLIR_Module *module);
void emit_instr(Iron_StrBuf *sb, IronLIR_Instr *instr,
                IronLIR_Func *fn, EmitCtx *ctx);

/* A value of one function in a module-wide map. ValueIds are numbered per
 * function, so the monomorphic collection analysis, which spans functions,
 * keys each value with its function's index (#1221). */
/* Whether the list of `iface_mangled` stores implementor `type_name` as
 * its reduced struct. */
static inline bool emit_split_impl_is_reduced(EmitCtx *ctx, const char *iface_mangled,
                                              const char *type_name) {
    char key[768];
    int n = snprintf(key, sizeof(key), "%s:%s", iface_mangled, type_name);
    if (n < 0 || (size_t)n >= sizeof(key)) return false;
    return ctx->reduced_storage_types &&
           shgeti(ctx->reduced_storage_types, key) >= 0;
}

static inline uint64_t emit_mono_key(int func_index, IronLIR_ValueId vid) {
    return ((uint64_t)(uint32_t)func_index << 32) | (uint64_t)vid;
}

/* The suffix of the iron_ck_* helpers for the integer type t, and the name of
 * the type in *name; NULL for any other type. */
const char *iron_int_check_suffix(const Iron_Type *t, const char **name);

#endif /* IRON_EMIT_HELPERS_H */

bool emit_list_has_columns(EmitCtx *ctx, const Iron_Type *t);
/* The number of its columns (`Iron_List_<T>_col0` and on, emit_structs.c). */
int  emit_soa_column_count(EmitCtx *ctx, Iron_ObjectDecl *od);
/* The type of the values in one of them, NULL for the tag or the parent of
 * an object. */
const Iron_Type *emit_soa_column_type(EmitCtx *ctx, Iron_ObjectDecl *od, int at);

/* Looks for a pinned view of bytes that lie in the `count` rows at `base`
 * themselves (IRON_VIEW_ROWS_CHECK, #3081); defined in emit_c.c. */
bool emit_view_rows_check(Iron_StrBuf *sb, int ind, EmitCtx *ctx, const char *base,
                          const char *count, const Iron_Type *t, const char *lv, int how, int depth);
/* May a view be pinned while code of this program, or of a program that uses
 * this library, runs? Without one the checks of a view are not written. */
bool emit_may_run_under_view_pin(const EmitCtx *ctx);
/* The look at the bounded vectors in a place that was written, or in each
 * of `count` rows at `base` (IRON_VIEW_LEFT_CHECK, #3167): false, and
 * nothing written, when none can lie there. */
bool emit_view_left_check(Iron_StrBuf *sb, int ind, EmitCtx *ctx, const Iron_Type *t,
                          const char *lv, int depth);
bool emit_view_left_rows(Iron_StrBuf *sb, int ind, EmitCtx *ctx, const Iron_Type *elem,
                         const char *base, const char *count);
const char *emit_object_in_columns(EmitCtx *ctx, const char *type_name);
void emit_prescan_object_soa(EmitCtx *ctx);
bool ir_is_runtime_provided_type(const char *name);
