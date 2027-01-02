#include "lir/lir.h"
#include <stdio.h>
#include <string.h>

/* ── Internal helper ──────────────────────────────────────────────────────── */

IronLIR_Instr *iron_lir_instr_new(IronLIR_Func *fn) {
    IronLIR_Instr *instr = ARENA_ALLOC(fn->arena, IronLIR_Instr);
    if (!instr) iron_oom_abort("lir.c:iron_lir_instr_new");
    memset(instr, 0, sizeof(*instr));
    arrput(fn->all_instrs, instr);
    return instr;
}

/* Allocate and initialize a new instruction, append to block, register in
 * value_table if it produces a value. */
static IronLIR_Instr *alloc_instr(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_InstrKind kind, Iron_Type *type,
                                  Iron_Span span, bool produces_value) {
    IronLIR_Instr *instr = iron_lir_instr_new(fn);
    instr->kind = kind;
    instr->type = type;
    instr->span = span;

    if (produces_value) {
        instr->id = fn->next_value_id++;
        /* Grow value_table to accommodate this id */
        while (arrlen(fn->value_table) <= (ptrdiff_t)instr->id) {
            arrput(fn->value_table, NULL);
        }
        fn->value_table[instr->id] = instr;
    } else {
        instr->id = IRON_LIR_VALUE_INVALID;
    }

    arrput(block->instrs, instr);
    block->instr_count = (int)arrlen(block->instrs);

    return instr;
}

/* ── Module ───────────────────────────────────────────────────────────────── */

IronLIR_Module *iron_lir_module_create(Iron_Arena *ir_arena, const char *name) {
    IronLIR_Module *mod = ARENA_ALLOC(ir_arena, IronLIR_Module);
    if (!mod) iron_oom_abort("lir.c:iron_lir_module_create");
    memset(mod, 0, sizeof(*mod));
    mod->name  = name;
    mod->arena = ir_arena;
    /* stb_ds convention: NULL = empty array/map */
    mod->type_decls    = NULL;
    mod->extern_decls  = NULL;
    mod->funcs         = NULL;
    mod->func_index    = iron_name_index_new();
    mod->mono_registry = NULL;
    return mod;
}

/* Free what a function owns outside the arena (its stb_ds arrays). */
void iron_lir_func_destroy(IronLIR_Func *fn) {
    if (!fn) return;

    /* The stb_ds arrays of every instruction the function ever had: one
     * that a pass took out of its block keeps its operands until here
     * (#1642). */
    for (ptrdiff_t ii = 0; ii < arrlen(fn->all_instrs); ii++) {
        IronLIR_Instr *instr = fn->all_instrs[ii];
        switch ((int)(instr->kind)) {
            case IRON_LIR_CALL:
                arrfree(instr->call.args);
                break;
            case IRON_LIR_SWITCH:
                arrfree(instr->sw.case_values);
                arrfree(instr->sw.case_blocks);
                break;
            case IRON_LIR_CONSTRUCT:
                arrfree(instr->construct.field_vals);
                break;
            case IRON_LIR_ARRAY_LIT:
                arrfree(instr->array_lit.elements);
                break;
            case IRON_LIR_INTERP_STRING:
                arrfree(instr->interp_string.parts);
                break;
            case IRON_LIR_MAKE_CLOSURE:
                arrfree(instr->make_closure.captures);
                break;
            case IRON_LIR_PARALLEL_FOR:
                arrfree(instr->parallel_for.captures);
                break;
            case IRON_LIR_SPAWN:
                arrfree(instr->spawn.captures);
                break;
            case IRON_LIR_PHI:
                arrfree(instr->phi.values);
                arrfree(instr->phi.pred_blocks);
                break;
            /* -Wswitch-enum opt-out: per-instruction free walker
             * only needs to release stb_ds arrays; scalar / pointer
             * fields on other IronLIR opcodes live in the arena. */
            default:
                break;
        }
    }
    arrfree(fn->all_instrs);

    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (!blk) continue;
        arrfree(blk->instrs);
        arrfree(blk->preds);
        arrfree(blk->succs);
        shfree(blk->var_defs);
        shfree(blk->incomplete_phis);
    }

    arrfree(fn->blocks);
    arrfree(fn->value_table);
    hmfree(fn->value_names);
    hmfree(fn->val_scopes);
    hmfree(fn->flat_scopes);
    arrfree(fn->round_names);
}

void iron_lir_module_destroy(IronLIR_Module *mod) {
    if (!mod) return;

    for (int fi = 0; fi < mod->func_count; fi++)
        iron_lir_func_destroy(mod->funcs[fi]);

    arrfree(mod->funcs);
    iron_name_index_free(mod->func_index);
    arrfree(mod->type_decls);
    arrfree(mod->extern_decls);
    shfree(mod->mono_registry);
    shfree(mod->user_glue);
    hmfree(mod->implementor_parts);
    hmfree(mod->position_ifaces);
    hmfree(mod->declared_objects);
    /* Caller is responsible for iron_arena_free() on the arena */
}

/* ── Function ─────────────────────────────────────────────────────────────── */

IronLIR_Func *iron_lir_func_create(IronLIR_Module *mod, const char *name,
                                  IronLIR_Param *params, int param_count,
                                  Iron_Type *return_type) {
    IronLIR_Func *fn = ARENA_ALLOC(mod->arena, IronLIR_Func);
    if (!fn) iron_oom_abort("lir.c:iron_lir_func_create");
    memset(fn, 0, sizeof(*fn));
    fn->name         = name;
    /* A procedure has no LIR result slot, including a written -> Void. */
    fn->return_type  = return_type && return_type->kind != IRON_TYPE_VOID ? return_type : NULL;
    fn->params       = params;
    fn->param_count  = param_count;
    fn->next_value_id = 1;
    fn->next_block_id = 1;
    fn->arena        = mod->arena;
    fn->blocks       = NULL;
    fn->value_table  = NULL;
    /* value_table[0] = NULL (IRON_LIR_VALUE_INVALID slot) */
    arrput(fn->value_table, NULL);

    arrput(mod->funcs, fn);
    mod->func_count = (int)arrlen(mod->funcs);
    /* Now, under the name it was made with: keep_move.c gives a function
     * another name for a moment. */
    (void)iron_lir_module_find_func(mod, name);
    return fn;
}

/* The functions of a module by name. The index follows the list as it
 * grows; what removes functions calls iron_lir_module_funcs_removed. */
static int iron_lir_synced_first(const IronLIR_Module *mod, const char *name) {
    if (!mod || !mod->func_index || !name) return -1;
    for (int i = iron_name_index_count(mod->func_index); i < mod->func_count; i++)
        iron_name_index_add(mod->func_index, mod->funcs[i] ? mod->funcs[i]->name : NULL);
    return iron_name_index_first(mod->func_index, name);
}

IronLIR_Func *iron_lir_module_find_func(const IronLIR_Module *mod, const char *name) {
    int i = iron_lir_synced_first(mod, name);
    return i >= 0 ? mod->funcs[i] : NULL;
}

int iron_lir_module_first_func(const IronLIR_Module *mod, const char *name) {
    return iron_lir_synced_first(mod, name);
}

int iron_lir_module_next_func(const IronLIR_Module *mod, int i) {
    return mod && mod->func_index ? iron_name_index_next(mod->func_index, i) : -1;
}

void iron_lir_module_funcs_removed(IronLIR_Module *mod) {
    if (mod && mod->func_index) iron_name_index_clear(mod->func_index);
}

/* ── Block ────────────────────────────────────────────────────────────────── */

IronLIR_Block *iron_lir_block_create(IronLIR_Func *func, const char *label) {
    IronLIR_Block *blk = ARENA_ALLOC(func->arena, IronLIR_Block);
    if (!blk) iron_oom_abort("lir.c:iron_lir_block_create");
    memset(blk, 0, sizeof(*blk));
    blk->id    = func->next_block_id++;
    blk->label = label;
    blk->instrs          = NULL;
    blk->preds           = NULL;
    blk->succs           = NULL;
    blk->var_defs        = NULL;
    blk->incomplete_phis = NULL;

    arrput(func->blocks, blk);
    func->block_count = (int)arrlen(func->blocks);
    return blk;
}

/* ── Instruction constructors ─────────────────────────────────────────────── */

IronLIR_Instr *iron_lir_const_int(IronLIR_Func *fn, IronLIR_Block *block,
                                 int64_t value, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONST_INT, type, span, true);
    i->const_int.value = value;
    return i;
}

IronLIR_Instr *iron_lir_const_float(IronLIR_Func *fn, IronLIR_Block *block,
                                   double value, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONST_FLOAT, type, span, true);
    i->const_float.value = value;
    return i;
}

IronLIR_Instr *iron_lir_const_bool(IronLIR_Func *fn, IronLIR_Block *block,
                                  bool value, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONST_BOOL, type, span, true);
    i->const_bool.value = value;
    return i;
}

IronLIR_Instr *iron_lir_const_string(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *value, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONST_STRING, type, span, true);
    i->const_str.value = value;
    return i;
}

IronLIR_Instr *iron_lir_const_null(IronLIR_Func *fn, IronLIR_Block *block,
                                  Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONST_NULL, type, span, true);
    i->const_null.synthetic_receiver = false;
    return i;
}

IronLIR_Instr *iron_lir_binop(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_InstrKind kind,
                             IronLIR_ValueId left, IronLIR_ValueId right,
                             Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, kind, type, span, true);
    i->binop.left  = left;
    i->binop.right = right;
    return i;
}

IronLIR_Instr *iron_lir_unop(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_InstrKind kind, IronLIR_ValueId operand,
                            Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, kind, type, span, true);
    i->unop.operand = operand;
    return i;
}

const Iron_CaptureEntry *iron_lir_slot_capture(const IronLIR_Func *fn, const IronLIR_Instr *slot) {
    if (!fn || !slot || slot->kind != IRON_LIR_ALLOCA || !fn->capture_metadata) return NULL;
    int cap = slot->alloca.capture;
    return cap > 0 && cap <= fn->capture_count ? &fn->capture_metadata[cap - 1] : NULL;
}

IronLIR_Instr *iron_lir_alloca(IronLIR_Func *fn, IronLIR_Block *block,
                              Iron_Type *alloc_type, const char *name_hint,
                              Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_ALLOCA, alloc_type, span, true);
    i->alloca.alloc_type = alloc_type;
    i->alloca.name_hint  = name_hint;
    return i;
}

IronLIR_Instr *iron_lir_load(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId ptr, Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_LOAD, type, span, true);
    i->load.ptr = ptr;
    return i;
}

IronLIR_Instr *iron_lir_store(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId ptr, IronLIR_ValueId value,
                             Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_STORE, NULL, span, false);
    i->store.ptr   = ptr;
    i->store.value = value;
    /* `weak rc null` is one constant for every weak type: stored into a
     * `weak rc T` slot it is a `weak rc T`, so the SSA value that stands
     * for the slot (and a phi joining it) carries the slot's type. */
    if (ptr != IRON_LIR_VALUE_INVALID && value != IRON_LIR_VALUE_INVALID &&
        (ptrdiff_t)ptr < arrlen(fn->value_table) && (ptrdiff_t)value < arrlen(fn->value_table)) {
        IronLIR_Instr *slot = fn->value_table[ptr];
        IronLIR_Instr *val  = fn->value_table[value];
        if (slot && val && slot->kind == IRON_LIR_ALLOCA && val->kind == IRON_LIR_CONST_NULL &&
            slot->alloca.alloc_type && slot->alloca.alloc_type->kind == IRON_TYPE_WEAK_RC &&
            (!val->type || val->type->kind == IRON_TYPE_WEAK_RC))
            val->type = slot->alloca.alloc_type;
    }
    return i;
}

IronLIR_Instr *iron_lir_get_field(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId object, const char *field,
                                 Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_GET_FIELD, type, span, true);
    i->field.object = object;
    i->field.field  = field;
    i->field.value  = IRON_LIR_VALUE_INVALID;
    return i;
}

IronLIR_Instr *iron_lir_set_field(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId object, const char *field,
                                 IronLIR_ValueId value, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SET_FIELD, NULL, span, false);
    i->field.object = object;
    i->field.field  = field;
    i->field.value  = value;
    return i;
}

IronLIR_Instr *iron_lir_get_index(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId array, IronLIR_ValueId idx,
                                 Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_GET_INDEX, type, span, true);
    i->index.array = array;
    i->index.index = idx;
    i->index.value = IRON_LIR_VALUE_INVALID;
    return i;
}

IronLIR_Instr *iron_lir_set_index(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId array, IronLIR_ValueId idx,
                                 IronLIR_ValueId value, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SET_INDEX, NULL, span, false);
    i->index.array = array;
    i->index.index = idx;
    i->index.value = value;
    return i;
}

IronLIR_Instr *iron_lir_call(IronLIR_Func *fn, IronLIR_Block *block,
                            Iron_FuncDecl *func_decl, IronLIR_ValueId func_ptr,
                            IronLIR_ValueId *args, int arg_count,
                            Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CALL, type, span, true);
    i->call.func_decl = func_decl;
    i->call.func_ptr  = func_ptr;
    i->call.arg_count = arg_count;
    i->call.args      = NULL;
    for (int k = 0; k < arg_count; k++) {
        arrput(i->call.args, args[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_jump(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_BlockId target, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_JUMP, NULL, span, false);
    i->jump.target = target;
    return i;
}

IronLIR_Instr *iron_lir_branch(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId cond,
                              IronLIR_BlockId then_block, IronLIR_BlockId else_block,
                              Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_BRANCH, NULL, span, false);
    i->branch.cond       = cond;
    i->branch.then_block = then_block;
    i->branch.else_block = else_block;
    return i;
}

IronLIR_Instr *iron_lir_switch(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId subject, IronLIR_BlockId default_block,
                              int64_t *case_values, IronLIR_BlockId *case_blocks,
                              int case_count, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SWITCH, NULL, span, false);
    i->sw.subject       = subject;
    i->sw.default_block = default_block;
    i->sw.case_count    = case_count;
    i->sw.case_values   = NULL;
    i->sw.case_blocks   = NULL;
    for (int k = 0; k < case_count; k++) {
        arrput(i->sw.case_values, case_values[k]);
        arrput(i->sw.case_blocks, case_blocks[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_return(IronLIR_Func *fn, IronLIR_Block *block,
                              IronLIR_ValueId value, bool is_void,
                              Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_RETURN, type, span, false);
    i->ret.value   = value;
    i->ret.is_void = is_void;
    return i;
}

IronLIR_Instr *iron_lir_cast(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId value, Iron_Type *target_type,
                            Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CAST, target_type, span, true);
    i->cast.value       = value;
    i->cast.target_type = target_type;
    return i;
}

IronLIR_Instr *iron_lir_heap_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId inner_val,
                                  bool auto_free, bool escapes,
                                  Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_HEAP_ALLOC, type, span, true);
    i->heap_alloc.inner_val = inner_val;
    i->heap_alloc.auto_free = auto_free;
    i->heap_alloc.escapes   = escapes;
    return i;
}

IronLIR_Instr *iron_lir_rc_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                IronLIR_ValueId inner_val,
                                Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_RC_ALLOC, type, span, true);
    i->rc_alloc.inner_val = inner_val;
    return i;
}

/* Phase 28 ARENA-03/05 (Plan 28-04): arena allocation — value-producing
 * (Iron_FatPtr). arena_val == IRON_LIR_VALUE_INVALID → TLS-current default. */
IronLIR_Instr *iron_lir_arena_alloc(IronLIR_Func *fn, IronLIR_Block *block,
                                    IronLIR_ValueId inner_val,
                                    IronLIR_ValueId arena_val,
                                    bool allow_drop_skip,
                                    Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_ARENA_ALLOC, type, span, true);
    i->arena_alloc.inner_val       = inner_val;
    i->arena_alloc.arena_val       = arena_val;
    i->arena_alloc.allow_drop_skip = allow_drop_skip;
    return i;
}

/* Phase 28 ARENA-04 (Plan 28-04): TLS active-arena push/pop — void-result. */
IronLIR_Instr *iron_lir_arena_push(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId arena_val, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_ARENA_PUSH, NULL, span, false);
    i->arena_push.arena_val = arena_val;
    return i;
}

IronLIR_Instr *iron_lir_arena_pop(IronLIR_Func *fn, IronLIR_Block *block,
                                  Iron_Span span) {
    return alloc_instr(fn, block, IRON_LIR_ARENA_POP, NULL, span, false);
}

/* Stack scopes (#537): void-result markers carrying the scope id. */
IronLIR_Instr *iron_lir_scope_enter(IronLIR_Func *fn, IronLIR_Block *block,
                                    int scope_id, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SCOPE_ENTER, NULL, span, false);
    i->scope.id = scope_id;
    return i;
}

IronLIR_Instr *iron_lir_scope_leave(IronLIR_Func *fn, IronLIR_Block *block,
                                    int scope_id, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SCOPE_LEAVE, NULL, span, false);
    i->scope.id = scope_id;
    return i;
}

/* Phase 26 POL-06 (Plan 26-02): IRON_LIR_RC_RETAIN constructor.
 * Void-result opcode (produces_value = false) — wraps an atomic relaxed
 * increment of the refcount header. Emitted by HIR-to-LIR at copy sites
 * (STORE / CALL arg / RETURN with IRON_TYPE_RC target). */
IronLIR_Instr *iron_lir_rc_retain(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId target, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_RC_RETAIN, NULL, span, false);
    i->rc_retain.target = target;
    return i;
}

/* Phase 26 POL-06 (Plan 26-02): IRON_LIR_RC_RELEASE constructor.
 * Void-result opcode (produces_value = false) — wraps an atomic release
 * decrement of the refcount header + acquire-fence + drop_fn trampoline
 * on last-reference. Emitted by HIR-to-LIR at scope-exit drop entries
 * for IRON_TYPE_RC bindings. */
IronLIR_Instr *iron_lir_rc_release(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId target, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_RC_RELEASE, NULL, span, false);
    i->rc_release.target = target;
    return i;
}

/* Phase 27 POL-08 (Plan 27-02): IRON_LIR_WEAK_RC_RETAIN — atomic relaxed
 * increment of weak_count via iron_weak_rc_retain (Plan 27-01 runtime).
 * Void result; emitted at closure-capture sites (Plan 27-03) and any
 * future weak-rc copy site. */
IronLIR_Instr *iron_lir_weak_rc_retain(IronLIR_Func *fn, IronLIR_Block *block,
                                        IronLIR_ValueId target, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_WEAK_RC_RETAIN, NULL, span, false);
    i->weak_rc_retain.target = target;
    return i;
}

/* Phase 27 POL-08 (Plan 27-02): IRON_LIR_WEAK_RC_RELEASE — atomic relaxed
 * decrement of weak_count via iron_weak_rc_release (Plan 27-01 runtime).
 * Releases the header allocation when weak=0 AND strong=0 (the runtime
 * does the cross-counter acquire-load + conditional free). */
IronLIR_Instr *iron_lir_weak_rc_release(IronLIR_Func *fn, IronLIR_Block *block,
                                         IronLIR_ValueId target, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_WEAK_RC_RELEASE, NULL, span, false);
    i->weak_rc_release.target = target;
    return i;
}

/* Phase 27 POL-08 (Plan 27-02): IRON_LIR_WEAK_RC_DOWNGRADE — rc → weak rc
 * via iron_rc_downgrade (Plan 27-01). Bumps weak_count and returns the
 * same user-pointer (weak rc T is alias-typed at compile time). Result
 * type is IRON_TYPE_WEAK_RC of the source's inner. */
IronLIR_Instr *iron_lir_weak_rc_downgrade(IronLIR_Func *fn, IronLIR_Block *block,
                                           IronLIR_ValueId source,
                                           Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_WEAK_RC_DOWNGRADE, type, span, true);
    i->weak_rc_downgrade.source = source;
    return i;
}

/* Phase 27 POL-09 (Plan 27-02): IRON_LIR_WEAK_RC_UPGRADE — weak rc → T?
 * via iron_rc_upgrade (Plan 27-01 Rust Arc canonical CAS loop). Returns
 * NULL when strong_count has dropped to 0. Result type is the IRON_TYPE_
 * NULLABLE wrapper around IRON_TYPE_RC of the inner. */
IronLIR_Instr *iron_lir_weak_rc_upgrade(IronLIR_Func *fn, IronLIR_Block *block,
                                         IronLIR_ValueId source,
                                         Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_WEAK_RC_UPGRADE, type, span, true);
    i->weak_rc_upgrade.source = source;
    return i;
}

IronLIR_Instr *iron_lir_free(IronLIR_Func *fn, IronLIR_Block *block,
                            IronLIR_ValueId value, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_FREE, NULL, span, false);
    i->free_instr.value = value;
    return i;
}

IronLIR_Instr *iron_lir_construct(IronLIR_Func *fn, IronLIR_Block *block,
                                 Iron_Type *type,
                                 IronLIR_ValueId *field_vals, int field_count,
                                 Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_CONSTRUCT, type, span, true);
    i->construct.type        = type;
    i->construct.field_count = field_count;
    i->construct.field_vals  = NULL;
    for (int k = 0; k < field_count; k++) {
        arrput(i->construct.field_vals, field_vals[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_array_lit(IronLIR_Func *fn, IronLIR_Block *block,
                                 Iron_Type *elem_type,
                                 IronLIR_ValueId *elements, int element_count,
                                 Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_ARRAY_LIT, type, span, true);
    i->array_lit.elem_type     = elem_type;
    i->array_lit.element_count = element_count;
    i->array_lit.elements      = NULL;
    for (int k = 0; k < element_count; k++) {
        arrput(i->array_lit.elements, elements[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_slice(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId array,
                             IronLIR_ValueId start, IronLIR_ValueId end,
                             Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SLICE, type, span, true);
    i->slice.array = array;
    i->slice.start = start;
    i->slice.end   = end;
    return i;
}

IronLIR_Instr *iron_lir_is_null(IronLIR_Func *fn, IronLIR_Block *block,
                               IronLIR_ValueId value, Iron_Span span) {
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_IS_NULL, bool_type, span, true);
    i->null_check.value = value;
    return i;
}

IronLIR_Instr *iron_lir_is_not_null(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId value, Iron_Span span) {
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_IS_NOT_NULL, bool_type, span, true);
    i->null_check.value = value;
    return i;
}

IronLIR_Instr *iron_lir_interp_string(IronLIR_Func *fn, IronLIR_Block *block,
                                     IronLIR_ValueId *parts, int part_count,
                                     Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_INTERP_STRING, type, span, true);
    i->interp_string.part_count = part_count;
    i->interp_string.parts      = NULL;
    for (int k = 0; k < part_count; k++) {
        arrput(i->interp_string.parts, parts[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_make_closure(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *lifted_func_name,
                                    IronLIR_ValueId *captures, int capture_count,
                                    Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_MAKE_CLOSURE, type, span, true);
    i->make_closure.lifted_func_name = lifted_func_name;
    i->make_closure.capture_count   = capture_count;
    i->make_closure.captures        = NULL;
    for (int k = 0; k < capture_count; k++) {
        arrput(i->make_closure.captures, captures[k]);
    }
    return i;
}

const char *iron_lir_dispatcher_name(Iron_Arena *arena, const char *iface, const char *method) {
    size_t cap = strlen(iface) + strlen(method) + 2;
    char *name = (char *)iron_arena_alloc(arena, cap, 1);
    if (!name) iron_oom_abort("lir.c:iron_lir_dispatcher_name");
    snprintf(name, cap, "%s.%s", iface, method);
    return name;
}

size_t iron_lir_dispatcher_iface_len(const char *func_name) {
    const char *dot = func_name ? strchr(func_name, '.') : NULL;
    return dot ? (size_t)(dot - func_name) : 0;
}

IronLIR_Instr *iron_lir_func_ref(IronLIR_Func *fn, IronLIR_Block *block,
                                const char *func_name,
                                Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_FUNC_REF, type, span, true);
    i->func_ref.func_name = func_name;
    return i;
}

IronLIR_Instr *iron_lir_spawn(IronLIR_Func *fn, IronLIR_Block *block,
                             const char *lifted_func_name,
                             IronLIR_ValueId pool_val, const char *handle_name,
                             Iron_Type *type, Iron_Span span,
                             IronLIR_ValueId *captures, int capture_count,
                             Iron_CaptureEntry *capture_metadata) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_SPAWN, type, span, true);
    i->spawn.lifted_func_name  = lifted_func_name;
    i->spawn.pool_val          = pool_val;
    i->spawn.handle_name       = handle_name;
    i->spawn.capture_count     = capture_count;
    i->spawn.capture_metadata  = capture_metadata;
    i->spawn.captures          = NULL;
    for (int k = 0; k < capture_count; k++) {
        arrput(i->spawn.captures, captures[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_parallel_for(IronLIR_Func *fn, IronLIR_Block *block,
                                    const char *loop_var_name,
                                    IronLIR_ValueId range_val,
                                    const char *chunk_func_name,
                                    IronLIR_ValueId pool_val,
                                    IronLIR_ValueId *captures, int capture_count,
                                    Iron_CaptureEntry *capture_metadata,
                                    Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PARALLEL_FOR, NULL, span, false);
    i->parallel_for.loop_var_name    = loop_var_name;
    i->parallel_for.range_val        = range_val;
    i->parallel_for.chunk_func_name  = chunk_func_name;
    i->parallel_for.pool_val         = pool_val;
    i->parallel_for.capture_count    = capture_count;
    i->parallel_for.capture_metadata = capture_metadata;
    i->parallel_for.captures         = NULL;
    for (int k = 0; k < capture_count; k++) {
        arrput(i->parallel_for.captures, captures[k]);
    }
    return i;
}

IronLIR_Instr *iron_lir_await(IronLIR_Func *fn, IronLIR_Block *block,
                             IronLIR_ValueId handle,
                             Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_AWAIT, type, span, true);
    i->await.handle = handle;
    return i;
}

IronLIR_Instr *iron_lir_phi(IronLIR_Func *fn, IronLIR_Block *block,
                           Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PHI, type, span, true);
    i->phi.values      = NULL;
    i->phi.pred_blocks = NULL;
    i->phi.count       = 0;
    return i;
}

IronLIR_Instr *iron_lir_poison(IronLIR_Func *fn, IronLIR_Block *block,
                              Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_POISON, type, span, true);
    i->poison._pad = 0;
    return i;
}

/* ── Phi manipulation ─────────────────────────────────────────────────────── */

void iron_lir_phi_add_incoming(IronLIR_Instr *phi, IronLIR_ValueId value,
                               IronLIR_BlockId pred_block) {
    arrput(phi->phi.values, value);
    arrput(phi->phi.pred_blocks, pred_block);
    phi->phi.count++;
}

/* Phase 20 PTR-04/08/09 — IRON_LIR_ADDR_OF constructor.
 * Produces an Iron_FatPtr value; emit_c.c assembles the compound literal
 * (addr, gen) with gen_source choosing between IronAllocHdr-recovered gen
 * (HEAP) and iron_stack_gen TLS counter (STACK). */
IronLIR_Instr *iron_lir_addr_of(IronLIR_Func *fn, IronLIR_Block *block,
                                IronLIR_ValueId target,
                                IronLIR_GenSource gen_source,
                                Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_ADDR_OF, type, span, true);
    i->addr_of.target     = target;
    i->addr_of.gen_source = gen_source;
    return i;
}

/* Phase 20 PTR-06 — IRON_LIR_PTR_LOAD constructor. */
IronLIR_Instr *iron_lir_ptr_load(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId fp,
                                 IronLIR_GenSource gen_source,
                                 Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PTR_LOAD, type, span, true);
    i->ptr_load.fp         = fp;
    i->ptr_load.gen_source = gen_source;
    return i;
}

/* Phase 20 PTR-06 OQ-A write half — IRON_LIR_PTR_STORE constructor. */
IronLIR_Instr *iron_lir_ptr_store(IronLIR_Func *fn, IronLIR_Block *block,
                                  IronLIR_ValueId fp, IronLIR_ValueId value,
                                  IronLIR_GenSource gen_source, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PTR_STORE, NULL, span, false);
    i->ptr_store.fp         = fp;
    i->ptr_store.value      = value;
    i->ptr_store.gen_source = gen_source;
    return i;
}

/* Phase 25 UNCK-06 (Plan 25-02) — IRON_LIR_PTR_OFFSET constructor.
 * Emits pointer arithmetic: result = ptr + offset (element units). */
IronLIR_Instr *iron_lir_ptr_offset(IronLIR_Func *fn, IronLIR_Block *block,
                                   IronLIR_ValueId ptr, IronLIR_ValueId offset,
                                   size_t elem_size,
                                   Iron_Type *result_type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PTR_OFFSET, result_type, span, true);
    i->ptr_offset.ptr       = ptr;
    i->ptr_offset.offset    = offset;
    i->ptr_offset.elem_size = elem_size;
    return i;
}

/* Phase 25 UNCK-06 (Plan 25-02) — IRON_LIR_PTR_DIFF constructor.
 * Emits pointer subtraction: result = (a - b) in element units. */
IronLIR_Instr *iron_lir_ptr_diff(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId a, IronLIR_ValueId b,
                                 size_t elem_size,
                                 Iron_Type *result_type, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_PTR_DIFF, result_type, span, true);
    i->ptr_diff.a         = a;
    i->ptr_diff.b         = b;
    i->ptr_diff.elem_size = elem_size;
    return i;
}

/* Phase 30 OPT-03 (Plan 30-01) — IRON_LIR_GENCHECK constructor.
 * Void-result opcode (produces_value = false), like RC_RETAIN/RC_RELEASE, so
 * block compaction needs no value_table fixup when the elision pass deletes a
 * gencheck. Carries the checked fat-ptr value, its canonicalized
 * root-allocation SSA value (OQ-08 keying), and the gen_source routing tag. */
IronLIR_Instr *iron_lir_gencheck(IronLIR_Func *fn, IronLIR_Block *block,
                                 IronLIR_ValueId ptr, IronLIR_ValueId root_alloc,
                                 IronLIR_GenSource gen_source, Iron_Span span) {
    IronLIR_Instr *i = alloc_instr(fn, block, IRON_LIR_GENCHECK, NULL, span, false);
    i->gencheck.ptr        = ptr;
    i->gencheck.root_alloc = root_alloc;
    i->gencheck.gen_source = gen_source;
    return i;
}

/* ── Helpers ──────────────────────────────────────────────────────────────── */

bool iron_lir_is_terminator(IronLIR_InstrKind kind) {
    return kind == IRON_LIR_JUMP   ||
           kind == IRON_LIR_BRANCH ||
           kind == IRON_LIR_SWITCH ||
           kind == IRON_LIR_RETURN;
}

/* ── Module helpers ───────────────────────────────────────────────────────── */

void iron_lir_module_add_type_decl(IronLIR_Module *mod, IronLIR_TypeDeclKind kind,
                                   const char *name, Iron_Type *type) {
    IronLIR_TypeDecl *decl = ARENA_ALLOC(mod->arena, IronLIR_TypeDecl);
    if (!decl) iron_oom_abort("lir.c:iron_lir_module_add_type_decl");
    decl->kind = kind;
    decl->name = name;
    decl->type = type;
    arrput(mod->type_decls, decl);
    mod->type_decl_count = (int)arrlen(mod->type_decls);
}

void iron_lir_module_add_extern(IronLIR_Module *mod,
                                const char *iron_name, const char *c_name,
                                Iron_Type **param_types, int param_count,
                                Iron_Type *return_type) {
    IronLIR_ExternDecl *decl = ARENA_ALLOC(mod->arena, IronLIR_ExternDecl);
    if (!decl) iron_oom_abort("lir.c:iron_lir_module_add_extern");
    decl->iron_name   = iron_name;
    decl->c_name      = c_name;
    decl->param_types = param_types;
    decl->param_count = param_count;
    decl->return_type = return_type;
    arrput(mod->extern_decls, decl);
    mod->extern_decl_count = (int)arrlen(mod->extern_decls);
}

IronLIR_Operands iron_lir_operands(const IronLIR_Instr *instr) {
    IronLIR_Operands ops = {0};
    switch ((int)(instr->kind)) {
    case IRON_LIR_CONST_INT:
    case IRON_LIR_CONST_FLOAT:
    case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL:
    case IRON_LIR_FUNC_REF:
        /* No value operands */
        break;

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
        ops.fixed[ops.count++] = instr->binop.left;
        ops.fixed[ops.count++] = instr->binop.right;
        break;

    case IRON_LIR_NEG:
    case IRON_LIR_NOT:
    case IRON_LIR_BNOT:
        ops.fixed[ops.count++] = instr->unop.operand;
        break;

    case IRON_LIR_ALLOCA:
        /* No value operands */
        break;

    case IRON_LIR_LOAD:
        ops.fixed[ops.count++] = instr->load.ptr;
        break;

    case IRON_LIR_STORE:
        ops.fixed[ops.count++] = instr->store.ptr;
        ops.fixed[ops.count++] = instr->store.value;
        break;

    case IRON_LIR_GET_FIELD:
        ops.fixed[ops.count++] = instr->field.object;
        break;

    case IRON_LIR_SET_FIELD:
        ops.fixed[ops.count++] = instr->field.object;
        ops.fixed[ops.count++] = instr->field.value;
        break;

    case IRON_LIR_GET_INDEX:
        ops.fixed[ops.count++] = instr->index.array;
        ops.fixed[ops.count++] = instr->index.index;
        ops.fixed[ops.count++] = instr->index.bounds_ok;
        ops.fixed[ops.count++] = instr->index.gone;
        break;

    case IRON_LIR_SET_INDEX:
        ops.fixed[ops.count++] = instr->index.array;
        ops.fixed[ops.count++] = instr->index.index;
        ops.fixed[ops.count++] = instr->index.value;
        ops.fixed[ops.count++] = instr->index.bounds_ok;
        break;

    case IRON_LIR_CALL:
        if (instr->call.func_decl == NULL) {
            ops.fixed[ops.count++] = instr->call.func_ptr;
        }
        ops.tail = instr->call.args;
        ops.remaining = instr->call.arg_count;
        break;

    case IRON_LIR_JUMP:
        /* No value operands */
        break;

    case IRON_LIR_BRANCH:
        ops.fixed[ops.count++] = instr->branch.cond;
        break;

    case IRON_LIR_SWITCH:
        ops.fixed[ops.count++] = instr->sw.subject;
        break;

    case IRON_LIR_RETURN:
        if (!instr->ret.is_void) {
            ops.fixed[ops.count++] = instr->ret.value;
        }
        break;

    case IRON_LIR_CAST:
        ops.fixed[ops.count++] = instr->cast.value;
        break;

    case IRON_LIR_HEAP_ALLOC:
        ops.fixed[ops.count++] = instr->heap_alloc.inner_val;
        break;

    case IRON_LIR_RC_ALLOC:
        ops.fixed[ops.count++] = instr->rc_alloc.inner_val;
        break;

    /* Phase 28 ARENA-03/04/05 (Plan 28-04): arena opcode verify arms. */
    case IRON_LIR_ARENA_ALLOC:
        ops.fixed[ops.count++] = instr->arena_alloc.inner_val;
        if (instr->arena_alloc.arena_val != IRON_LIR_VALUE_INVALID) {
            ops.fixed[ops.count++] = instr->arena_alloc.arena_val;
        }
        break;

    case IRON_LIR_ARENA_PUSH:
        ops.fixed[ops.count++] = instr->arena_push.arena_val;
        break;

    case IRON_LIR_ARENA_POP:
        /* No operands — pops the TLS active-arena top. */
        break;

    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
        /* No value operands: the scope id is a constant. */
        break;

    case IRON_LIR_RC_RETAIN:
        ops.fixed[ops.count++] = instr->rc_retain.target;
        break;

    case IRON_LIR_RC_RELEASE:
        ops.fixed[ops.count++] = instr->rc_release.target;
        break;

    /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc opcode verify arms. */
    case IRON_LIR_WEAK_RC_RETAIN:
        ops.fixed[ops.count++] = instr->weak_rc_retain.target;
        break;

    case IRON_LIR_WEAK_RC_RELEASE:
        ops.fixed[ops.count++] = instr->weak_rc_release.target;
        break;

    case IRON_LIR_WEAK_RC_DOWNGRADE:
        ops.fixed[ops.count++] = instr->weak_rc_downgrade.source;
        break;

    case IRON_LIR_WEAK_RC_UPGRADE:
        ops.fixed[ops.count++] = instr->weak_rc_upgrade.source;
        break;

    case IRON_LIR_FREE:
        ops.fixed[ops.count++] = instr->free_instr.value;
        break;

    case IRON_LIR_CONSTRUCT:
        ops.tail = instr->construct.field_vals;
        ops.remaining = instr->construct.field_count;
        break;

    case IRON_LIR_ARRAY_LIT:
        ops.tail = instr->array_lit.elements;
        ops.remaining = instr->array_lit.element_count;
        break;

    case IRON_LIR_SLICE:
        ops.fixed[ops.count++] = instr->slice.array;
        ops.fixed[ops.count++] = instr->slice.start;
        ops.fixed[ops.count++] = instr->slice.end;
        break;

    case IRON_LIR_IS_NULL:
    case IRON_LIR_IS_NOT_NULL:
        ops.fixed[ops.count++] = instr->null_check.value;
        break;

    case IRON_LIR_INTERP_STRING:
        ops.tail = instr->interp_string.parts;
        ops.remaining = instr->interp_string.part_count;
        break;

    case IRON_LIR_MAKE_CLOSURE:
        ops.tail = instr->make_closure.captures;
        ops.remaining = instr->make_closure.capture_count;
        break;

    case IRON_LIR_SPAWN:
        ops.fixed[ops.count++] = instr->spawn.pool_val;
        ops.tail = instr->spawn.captures;
        ops.remaining = instr->spawn.capture_count;
        break;

    case IRON_LIR_PARALLEL_FOR:
        ops.fixed[ops.count++] = instr->parallel_for.range_val;
        ops.fixed[ops.count++] = instr->parallel_for.pool_val;
        ops.tail = instr->parallel_for.captures;
        ops.remaining = instr->parallel_for.capture_count;
        break;

    case IRON_LIR_AWAIT:
        ops.fixed[ops.count++] = instr->await.handle;
        break;

    case IRON_LIR_PHI:
        ops.tail = instr->phi.values;
        ops.remaining = instr->phi.count;
        break;

    case IRON_LIR_POISON:
        /* No operands — poison is a standalone error placeholder */
        break;

    /* Phase 20 PTR-04/08/09 (Plan 20-02b): pointer ops.
     * Pitfall 9: explicit cases for the new opcodes so the operand-tracker
     * sees their sub-values; gen_source is a tag-only field with no
     * IronLIR_ValueId payload. */
    case IRON_LIR_ADDR_OF:
        ops.fixed[ops.count++] = instr->addr_of.target;
        break;

    case IRON_LIR_PTR_LOAD:
        ops.fixed[ops.count++] = instr->ptr_load.fp;
        break;

    case IRON_LIR_PTR_STORE:
        ops.fixed[ops.count++] = instr->ptr_store.fp;
        ops.fixed[ops.count++] = instr->ptr_store.value;
        break;

    /* Phase 25 UNCK-06 (Plan 25-02): pointer arithmetic — collect operands */
    case IRON_LIR_PTR_OFFSET:
        ops.fixed[ops.count++] = instr->ptr_offset.ptr;
        ops.fixed[ops.count++] = instr->ptr_offset.offset;
        break;

    case IRON_LIR_PTR_DIFF:
        ops.fixed[ops.count++] = instr->ptr_diff.a;
        ops.fixed[ops.count++] = instr->ptr_diff.b;
        break;

    /* Phase 30 OPT-03 (Plan 30-01): gencheck consumes the checked fat-ptr and
     * its canonicalized root-allocation SSA value; both must read as used so
     * the verifier's def/use accounting (and any DCE) keeps them live. */
    case IRON_LIR_GENCHECK:
        ops.fixed[ops.count++] = instr->gencheck.ptr;
        ops.fixed[ops.count++] = instr->gencheck.root_alloc;
        break;

    /* -Wswitch-enum opt-out: the operand iterator enumerates every opcode that
     * consumes a typed value operand; opcodes whose data lives entirely in
     * the arena-allocated per-op union (and the IRON_LIR_INSTR_COUNT
     * sentinel) intentionally produce an empty operand list. */
    default:
        break;
    }

    return ops;
}

/* ── Stores that replace an interface value (#2105) ───────────────────── */

static Iron_Type *replaced_value_type(IronLIR_Func *fn, IronLIR_ValueId v, bool *known) {
    *known = true;
    if (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table) &&
        fn->value_table[v]) {
        IronLIR_Instr *d = fn->value_table[v];
        if (d->kind == IRON_LIR_ALLOCA && d->alloca.alloc_type) return d->alloca.alloc_type;
        return d->type;
    }
    if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) return fn->params[v - 1].type;
    *known = false;
    return NULL;
}

/* The type of what a place reached through `t` holds: the pointee of a
 * pointer, the object of a shared handle, the value of an optional. */
static Iron_Type *replaced_through(Iron_Type *t) {
    for (int i = 0; t && i < 8; i++) {
        if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else break;
    }
    return t;
}

bool iron_lir_store_replaces_iface(IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_ValueId value, place;
    if (in->kind == IRON_LIR_STORE) { value = in->store.value; place = in->store.ptr; }
    else if (in->kind == IRON_LIR_SET_FIELD) { value = in->field.value; place = in->field.object; }
    else if (in->kind == IRON_LIR_SET_INDEX) { value = in->index.value; place = in->index.array; }
    else return false;
    bool known = false;
    Iron_Type *vt = replaced_value_type(fn, value, &known);
    if (!known || !vt || iron_type_stores_interface(vt)) return true;
    Iron_Type *pt = replaced_through(replaced_value_type(fn, place, &known));
    if (!known || !pt) return true;
    /* So is an element written through a view (`v[1] = Circle(9)`, where
     * `v` is a view of interface values): the value it replaces ends
     * whatever names its place. */
    if (in->kind == IRON_LIR_SET_INDEX && pt->kind == IRON_TYPE_VIEW)
        return iron_type_stores_interface(pt->view.elem);
    /* An element of a list is in the list's own storage. */
    if (in->kind == IRON_LIR_SET_INDEX && pt->kind == IRON_TYPE_ARRAY)
        return iron_type_stores_interface(pt->array.elem);
    return iron_type_stores_interface(pt);
}

bool iron_lir_addr_made_for_call(const IronLIR_Instr *addr, const IronLIR_Instr *call) {
    if (!addr || !call) return true;
    Iron_Span a = addr->span, c = call->span;
    if (a.line == 0 || c.line == 0 || c.end_line == 0) return true;
    if (a.filename && c.filename && a.filename != c.filename && strcmp(a.filename, c.filename) != 0)
        return true;
    if (a.line < c.line || (a.line == c.line && a.col < c.col)) return false;
    if (a.line > c.end_line || (a.line == c.end_line && a.col > c.end_col)) return false;
    return true;
}

bool iron_lir_store_replaces_emptied(IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_ValueId value;
    if (in->kind == IRON_LIR_STORE) value = in->store.value;
    else if (in->kind == IRON_LIR_SET_FIELD) value = in->field.value;
    else if (in->kind == IRON_LIR_SET_INDEX) value = in->index.value;
    else if (in->kind == IRON_LIR_PTR_STORE) value = in->ptr_store.value;
    else return false;
    bool known = false;
    Iron_Type *vt = replaced_value_type(fn, value, &known);
    /* A value that becomes an optional in the write (`self.last = i` for a
     * field of type `Int?`) leaves the place with a value. */
    IronLIR_Instr *d = value != IRON_LIR_VALUE_INVALID && value < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[value] : NULL;
    if (known && vt && vt->kind == IRON_TYPE_NULLABLE && d && d->kind == IRON_LIR_CAST) {
        Iron_Type *from = replaced_value_type(fn, d->cast.value, &known);
        if (known && from && from->kind != IRON_TYPE_NULLABLE && from->kind != IRON_TYPE_NULL) vt = from;
        known = true;
    }
    return !known || !vt || iron_type_stores_emptied(vt);
}

/* ── Optional places a call is given the value of by address (#2336), and
 * elements of bounded vectors (#2483) ─────────────────────────────────── */

/* The interface value a narrowing CAST reads is the binding of an arm of
 * a type match or the variable of a `for` loop: the arm reads the value it
 * matched in the slot of the match, or through a view the runtime moves
 * when the subject is replaced (#2024), and the round keeps what its
 * element owns (#2218), so neither is a place that is replaced under the
 * call. */
static bool narrowed_source_is_held(IronLIR_Func *fn, IronLIR_ValueId src) {
    IronLIR_Instr *d = src != IRON_LIR_VALUE_INVALID && src < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[src] : NULL;
    if (!d || d->kind != IRON_LIR_LOAD) return false;
    IronLIR_ValueId slot = d->load.ptr;
    IronLIR_Instr *a = slot != IRON_LIR_VALUE_INVALID && slot < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[slot] : NULL;
    if (!a || a->kind != IRON_LIR_ALLOCA) return false;
    if (a->alloca.for_variable) return true;
    const char *hint = a->alloca.name_hint;
    if (!hint) return false;
    /* The view of an arm, and the slot a match keeps its subject in:
     * no other code names that slot. */
    return (a->alloca.reference_param != 0 && strcmp(hint, "__type_view") == 0) ||
           strcmp(hint, "__type_match") == 0;
}

IronLIR_ValueId iron_lir_pinned_place_below(IronLIR_Func *fn, IronLIR_ValueId v,
                                            IronLIR_ValueId *element) {
    bool known = false;
    if (element) *element = IRON_LIR_VALUE_INVALID;
    for (int depth = 0; depth < 64; depth++) {
        if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table))
            return IRON_LIR_VALUE_INVALID;
        IronLIR_Instr *d = fn->value_table[v];
        if (!d) return IRON_LIR_VALUE_INVALID;
        if (d->kind == IRON_LIR_CAST) {
            Iron_Type *dst = d->cast.target_type;
            Iron_Type *src = replaced_value_type(fn, d->cast.value, &known);
            if (!known || !src || !dst) return IRON_LIR_VALUE_INVALID;
            /* An interface value read as one of its implementors where an
             * `is` test narrowed it (#2849): the place is in the bytes of
             * the interface value, for as long as it holds that
             * implementor. */
            if (src->kind == IRON_TYPE_INTERFACE && dst->kind == IRON_TYPE_OBJECT) {
                if (narrowed_source_is_held(fn, d->cast.value)) return IRON_LIR_VALUE_INVALID;
                if (element) *element = v;
                return d->cast.value;
            }
            if (src->kind != IRON_TYPE_NULLABLE || dst->kind == IRON_TYPE_NULLABLE)
                return IRON_LIR_VALUE_INVALID;
            /* An optional handle read as the handle: the place is the
             * object behind it. An optional interface value read as one
             * of its implementors: the place is in the interface value,
             * which is the value of the optional (the narrowed kind of
             * step, as above). */
            Iron_Type *inner = src->nullable.inner;
            if (dst->kind == IRON_TYPE_RC || dst->kind == IRON_TYPE_WEAK_RC ||
                dst->kind == IRON_TYPE_PTR)
                return IRON_LIR_VALUE_INVALID;
            if (inner && inner->kind == IRON_TYPE_INTERFACE && dst->kind != IRON_TYPE_INTERFACE) {
                if (dst->kind != IRON_TYPE_OBJECT || narrowed_source_is_held(fn, d->cast.value))
                    return IRON_LIR_VALUE_INVALID;
                if (element) *element = v;
            }
            return d->cast.value;
        }
        if (d->kind == IRON_LIR_GET_FIELD) {
            Iron_Type *ot = replaced_value_type(fn, d->field.object, &known);
            if (!known || !ot || (ot->kind != IRON_TYPE_OBJECT && ot->kind != IRON_TYPE_TUPLE))
                return IRON_LIR_VALUE_INVALID;
            v = d->field.object;
        } else if (d->kind == IRON_LIR_GET_INDEX) {
            Iron_Type *at = replaced_value_type(fn, d->index.array, &known);
            if (!known || !at || at->kind != IRON_TYPE_ARRAY ||
                (at->array.size < 0 && !at->array.is_bounded))
                return IRON_LIR_VALUE_INVALID;
            if (at->array.is_bounded) {
                /* An element of a bounded vector: there while its index
                 * is below the length. */
                if (element) *element = v;
                return d->index.array;
            }
            v = d->index.array;
        } else {
            return IRON_LIR_VALUE_INVALID;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

IronLIR_ValueId iron_lir_argument_pinned_below(IronLIR_Func *fn, IronLIR_Instr *call, int i,
                                               IronLIR_ValueId *element) {
    IronLIR_ValueId v = call->call.args[i];
    IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[v] : NULL;
    if (call->call.args_handle_place && call->call.args_handle_place[i] && d && d->kind == IRON_LIR_CAST) {
        bool known = false;
        Iron_Type *src = replaced_value_type(fn, d->cast.value, &known);
        if (known && src && src->kind == IRON_TYPE_NULLABLE) {
            if (element) *element = IRON_LIR_VALUE_INVALID;
            return d->cast.value;
        }
    }
    return iron_lir_pinned_place_below(fn, v, element);
}

bool iron_lir_store_may_null_optional(IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_ValueId value, place;
    if (in->kind == IRON_LIR_STORE) { value = in->store.value; place = in->store.ptr; }
    else if (in->kind == IRON_LIR_SET_FIELD) { value = in->field.value; place = in->field.object; }
    else if (in->kind == IRON_LIR_SET_INDEX) { value = in->index.value; place = in->index.array; }
    else return false;
    /* The object an `init` is making: nothing else has it yet. */
    if (in->kind == IRON_LIR_SET_FIELD && fn->is_init && fn->param_count >= 1 && place == 1)
        return false;
    /* A local slot nothing else can reach, or a part of the value in it:
     * the place written is the slot itself, or a field or an element of a
     * value held in it by value. A place behind a handle, a pointer or a
     * view read out of the slot is not in the slot (`o.h.p = null` with
     * `o` a private local and `h` a handle). */
    IronLIR_ValueId root = place;
    {
        bool pknown = false;
        Iron_Type *pt = replaced_value_type(fn, place, &pknown);
        IronLIR_Instr *pi = place != IRON_LIR_VALUE_INVALID &&
                            place < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[place] : NULL;
        bool in_value;
        if (in->kind == IRON_LIR_STORE)
            in_value = pi && pi->kind == IRON_LIR_ALLOCA;
        else if (in->kind == IRON_LIR_SET_FIELD)
            in_value = pknown && pt && (pt->kind == IRON_TYPE_OBJECT || pt->kind == IRON_TYPE_TUPLE);
        else
            in_value = pknown && pt && pt->kind == IRON_TYPE_ARRAY;
        if (!in_value) root = IRON_LIR_VALUE_INVALID;
    }
    for (int depth = 0; depth < 64; depth++) {
        IronLIR_Instr *pd = root != IRON_LIR_VALUE_INVALID &&
                            root < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[root] : NULL;
        if (!pd) break;
        if (pd->kind == IRON_LIR_ALLOCA) {
            if (pd->alloca.opt_private) return false;
            break;
        }
        bool known = false;
        if (pd->kind == IRON_LIR_LOAD) {
            Iron_Type *st = replaced_value_type(fn, pd->load.ptr, &known);
            if (!known || !st || st->kind == IRON_TYPE_PTR || st->kind == IRON_TYPE_RC ||
                st->kind == IRON_TYPE_WEAK_RC || st->kind == IRON_TYPE_NULLABLE)
                break;
            root = pd->load.ptr;
        } else if (pd->kind == IRON_LIR_GET_FIELD) {
            Iron_Type *ot = replaced_value_type(fn, pd->field.object, &known);
            if (!known || !ot || (ot->kind != IRON_TYPE_OBJECT && ot->kind != IRON_TYPE_TUPLE)) break;
            root = pd->field.object;
        } else {
            break;
        }
    }
    bool known = false;
    Iron_Type *vt = replaced_value_type(fn, value, &known);
    if (!known || !vt) return true;
    /* A value that becomes an optional in the write (`p.tag = "x"` for a
     * field of type `String?`) leaves no place null. */
    return iron_type_stores_optional(vt);
}
