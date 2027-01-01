#include "lir/print.h"
#include "util/strbuf.h"
#include "util/arena.h"
#include "analyzer/types.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ── Helpers ──────────────────────────────────────────────────────────────── */

/* Resolve a block ID to its label string within a function.
 * Returns "<invalid>" if the block ID is not found. */
static const char *resolve_block_label(const IronLIR_Func *fn, IronLIR_BlockId id) {
    if (id == IRON_LIR_BLOCK_INVALID) return "<invalid>";
    for (int i = 0; i < fn->block_count; i++) {
        if (fn->blocks[i]->id == id) {
            return fn->blocks[i]->label;
        }
    }
    return "<invalid>";
}

/* Print a type annotation using a temporary arena. */
static void append_type(Iron_StrBuf *sb, const Iron_Type *type, Iron_Arena *tmp) {
    if (!type) {
        iron_strbuf_appendf(sb, "Void");
        return;
    }
    const char *ts = iron_type_to_string(type, tmp);
    iron_strbuf_appendf(sb, "%s", ts);
}

/* ── Instruction printer ──────────────────────────────────────────────────── */

static void print_instr(Iron_StrBuf *sb, const IronLIR_Instr *instr,
                         const IronLIR_Func *fn, bool show_annotations,
                         Iron_Arena *tmp) {
    /* Integer arithmetic whose overflow stops the program (#3613). */
    const char *checked = instr->overflow_checked ? ".checked" : "";
    switch (instr->kind) {

    /* ── Constants ──────────────────────────────────────────────────────── */

    case IRON_LIR_CONST_INT:
        iron_strbuf_appendf(sb, "  %%%u = const_int %lld : ",
                            instr->id, (long long)instr->const_int.value);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_CONST_FLOAT:
        iron_strbuf_appendf(sb, "  %%%u = const_float %g : ",
                            instr->id, instr->const_float.value);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_CONST_BOOL:
        iron_strbuf_appendf(sb, "  %%%u = const_bool %s : ",
                            instr->id, instr->const_bool.value ? "true" : "false");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_CONST_STRING:
        iron_strbuf_appendf(sb, "  %%%u = const_string \"%s\" : ",
                            instr->id,
                            instr->const_str.value ? instr->const_str.value : "");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_CONST_NULL:
        iron_strbuf_appendf(sb, "  %%%u = const_null : ", instr->id);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Binary ops ─────────────────────────────────────────────────────── */

    case IRON_LIR_ADD:
        iron_strbuf_appendf(sb, "  %%%u = add%s %%%u, %%%u : ",
                            instr->id, checked, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_SUB:
        iron_strbuf_appendf(sb, "  %%%u = sub%s %%%u, %%%u : ",
                            instr->id, checked, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_MUL:
        iron_strbuf_appendf(sb, "  %%%u = mul%s %%%u, %%%u : ",
                            instr->id, checked, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_DIV:
        iron_strbuf_appendf(sb, "  %%%u = div%s %%%u, %%%u : ",
                            instr->id, checked, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_MOD:
        iron_strbuf_appendf(sb, "  %%%u = mod %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_EQ:
        iron_strbuf_appendf(sb, "  %%%u = eq %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_NEQ:
        iron_strbuf_appendf(sb, "  %%%u = neq %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_LT:
        iron_strbuf_appendf(sb, "  %%%u = lt %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_LTE:
        iron_strbuf_appendf(sb, "  %%%u = lte %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_GT:
        iron_strbuf_appendf(sb, "  %%%u = gt %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_GTE:
        iron_strbuf_appendf(sb, "  %%%u = gte %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_AND:
        iron_strbuf_appendf(sb, "  %%%u = and %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_OR:
        iron_strbuf_appendf(sb, "  %%%u = or %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Bitwise binary ops ─────────────────────────────────────────────── */

    case IRON_LIR_SHL:
        iron_strbuf_appendf(sb, "  %%%u = shl %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_SHR:
        iron_strbuf_appendf(sb, "  %%%u = shr %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_BAND:
        iron_strbuf_appendf(sb, "  %%%u = band %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_BOR:
        iron_strbuf_appendf(sb, "  %%%u = bor %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_BXOR:
        iron_strbuf_appendf(sb, "  %%%u = bxor %%%u, %%%u : ",
                            instr->id, instr->binop.left, instr->binop.right);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Unary ops ──────────────────────────────────────────────────────── */

    case IRON_LIR_NEG:
        iron_strbuf_appendf(sb, "  %%%u = neg%s %%%u : ",
                            instr->id, checked, instr->unop.operand);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_NOT:
        iron_strbuf_appendf(sb, "  %%%u = not %%%u : ",
                            instr->id, instr->unop.operand);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_BNOT:
        iron_strbuf_appendf(sb, "  %%%u = bnot %%%u : ",
                            instr->id, instr->unop.operand);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Memory ─────────────────────────────────────────────────────────── */

    case IRON_LIR_ALLOCA:
        iron_strbuf_appendf(sb, "  %%%u = alloca ", instr->id);
        append_type(sb, instr->alloca.alloc_type, tmp);
        if (show_annotations && instr->alloca.name_hint) {
            iron_strbuf_appendf(sb, " ; name_hint: \"%s\"", instr->alloca.name_hint);
        }
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_LOAD:
        iron_strbuf_appendf(sb, "  %%%u = load %%%u : ",
                            instr->id, instr->load.ptr);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_STORE:
        iron_strbuf_appendf(sb, "  store %%%u, %%%u\n",
                            instr->store.ptr, instr->store.value);
        break;

    /* ── Field / Index ──────────────────────────────────────────────────── */

    case IRON_LIR_GET_FIELD:
        iron_strbuf_appendf(sb, "  %%%u = get_field %%%u.%s : ",
                            instr->id, instr->field.object, instr->field.field);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_SET_FIELD:
        iron_strbuf_appendf(sb, "  set_field %%%u.%s, %%%u\n",
                            instr->field.object, instr->field.field, instr->field.value);
        break;

    case IRON_LIR_GET_INDEX:
        iron_strbuf_appendf(sb, "  %%%u = get_index %%%u[%%%u] : ",
                            instr->id, instr->index.array, instr->index.index);
        append_type(sb, instr->type, tmp);
        if (instr->index.bounds_ok) iron_strbuf_appendf(sb, " unless_ok %%%u", instr->index.bounds_ok);
        if (instr->index.gone) iron_strbuf_appendf(sb, " else_at %%%u", instr->index.gone);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_SET_INDEX:
        iron_strbuf_appendf(sb, "  set_index %%%u[%%%u], %%%u",
                            instr->index.array, instr->index.index, instr->index.value);
        if (instr->index.bounds_ok) iron_strbuf_appendf(sb, " unless_ok %%%u", instr->index.bounds_ok);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Call ───────────────────────────────────────────────────────────── */

    case IRON_LIR_CALL: {
        bool is_void = (instr->type == NULL);
        if (!is_void) {
            iron_strbuf_appendf(sb, "  %%%u = ", instr->id);
        } else {
            iron_strbuf_appendf(sb, "  ");
        }

        if (instr->call.func_decl) {
            iron_strbuf_appendf(sb, "call @%s(", instr->call.func_decl->name);
        } else {
            iron_strbuf_appendf(sb, "call %%%u(", instr->call.func_ptr);
        }

        for (int i = 0; i < instr->call.arg_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u", instr->call.args[i]);
        }

        if (!is_void) {
            iron_strbuf_appendf(sb, ") : ");
            append_type(sb, instr->type, tmp);
            iron_strbuf_appendf(sb, "\n");
        } else {
            iron_strbuf_appendf(sb, ")\n");
        }
        break;
    }

    /* ── Control flow (terminators) ─────────────────────────────────────── */

    case IRON_LIR_JUMP:
        iron_strbuf_appendf(sb, "  jump %s\n",
                            resolve_block_label(fn, instr->jump.target));
        break;

    case IRON_LIR_BRANCH:
        iron_strbuf_appendf(sb, "  branch %%%u, %s, %s\n",
                            instr->branch.cond,
                            resolve_block_label(fn, instr->branch.then_block),
                            resolve_block_label(fn, instr->branch.else_block));
        break;

    case IRON_LIR_SWITCH: {
        iron_strbuf_appendf(sb, "  switch %%%u, default: %s",
                            instr->sw.subject,
                            resolve_block_label(fn, instr->sw.default_block));
        if (instr->sw.case_count > 0) {
            iron_strbuf_appendf(sb, ", [");
            for (int i = 0; i < instr->sw.case_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ", ");
                iron_strbuf_appendf(sb, "%lld: %s",
                                    (long long)instr->sw.case_values[i],
                                    resolve_block_label(fn, instr->sw.case_blocks[i]));
            }
            iron_strbuf_appendf(sb, "]");
        }
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    case IRON_LIR_RETURN:
        if (instr->ret.is_void) {
            iron_strbuf_appendf(sb, "  ret void\n");
        } else {
            iron_strbuf_appendf(sb, "  ret %%%u\n", instr->ret.value);
        }
        break;

    /* ── Cast ───────────────────────────────────────────────────────────── */

    case IRON_LIR_CAST:
        iron_strbuf_appendf(sb, "  %%%u = cast %%%u : ",
                            instr->id, instr->cast.value);
        append_type(sb, instr->cast.target_type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Heap / RC / Free ───────────────────────────────────────────────── */

    case IRON_LIR_HEAP_ALLOC:
        iron_strbuf_appendf(sb, "  %%%u = heap_alloc %%%u : ",
                            instr->id, instr->heap_alloc.inner_val);
        append_type(sb, instr->type, tmp);
        if (show_annotations) {
            if (instr->heap_alloc.auto_free) iron_strbuf_appendf(sb, " ; auto_free");
            if (instr->heap_alloc.escapes)   iron_strbuf_appendf(sb, " ; escapes");
        }
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_RC_ALLOC:
        iron_strbuf_appendf(sb, "  %%%u = rc_alloc %%%u : ",
                            instr->id, instr->rc_alloc.inner_val);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_ARENA_ALLOC:
        if (instr->arena_alloc.arena_val != IRON_LIR_VALUE_INVALID) {
            iron_strbuf_appendf(sb, "  %%%u = arena_alloc %%%u in %%%u : ",
                                instr->id, instr->arena_alloc.inner_val,
                                instr->arena_alloc.arena_val);
        } else {
            iron_strbuf_appendf(sb, "  %%%u = arena_alloc %%%u in <tls-current> : ",
                                instr->id, instr->arena_alloc.inner_val);
        }
        append_type(sb, instr->type, tmp);
        if (show_annotations && instr->arena_alloc.allow_drop_skip) {
            iron_strbuf_appendf(sb, " ; allow_drop_skip");
        }
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_ARENA_PUSH:
        iron_strbuf_appendf(sb, "  arena_push %%%u\n", instr->arena_push.arena_val);
        break;

    case IRON_LIR_ARENA_POP:
        iron_strbuf_appendf(sb, "  arena_pop\n");
        break;

    case IRON_LIR_SCOPE_ENTER:
        iron_strbuf_appendf(sb, "  scope_enter #%d\n", instr->scope.id);
        break;

    case IRON_LIR_SCOPE_LEAVE:
        iron_strbuf_appendf(sb, "  scope_leave #%d\n", instr->scope.id);
        break;

    case IRON_LIR_RC_RETAIN:
        iron_strbuf_appendf(sb, "  rc_retain %%%u\n", instr->rc_retain.target);
        break;

    case IRON_LIR_RC_RELEASE:
        iron_strbuf_appendf(sb, "  rc_release %%%u\n", instr->rc_release.target);
        break;

    /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc opcode print arms. */
    case IRON_LIR_WEAK_RC_RETAIN:
        iron_strbuf_appendf(sb, "  weak_rc_retain %%%u\n",
                            instr->weak_rc_retain.target);
        break;

    case IRON_LIR_WEAK_RC_RELEASE:
        iron_strbuf_appendf(sb, "  weak_rc_release %%%u\n",
                            instr->weak_rc_release.target);
        break;

    case IRON_LIR_WEAK_RC_DOWNGRADE:
        iron_strbuf_appendf(sb, "  %%%u = weak_rc_downgrade %%%u : ",
                            instr->id, instr->weak_rc_downgrade.source);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_WEAK_RC_UPGRADE:
        iron_strbuf_appendf(sb, "  %%%u = weak_rc_upgrade %%%u : ",
                            instr->id, instr->weak_rc_upgrade.source);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_FREE:
        iron_strbuf_appendf(sb, "  free %%%u\n", instr->free_instr.value);
        break;

    /* ── Construct / Array / Slice ──────────────────────────────────────── */

    case IRON_LIR_CONSTRUCT: {
        iron_strbuf_appendf(sb, "  %%%u = construct ", instr->id);
        append_type(sb, instr->construct.type, tmp);
        iron_strbuf_appendf(sb, "(");
        for (int i = 0; i < instr->construct.field_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u", instr->construct.field_vals[i]);
        }
        iron_strbuf_appendf(sb, ") : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    case IRON_LIR_ARRAY_LIT: {
        iron_strbuf_appendf(sb, "  %%%u = array_lit [", instr->id);
        for (int i = 0; i < instr->array_lit.element_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u", instr->array_lit.elements[i]);
        }
        iron_strbuf_appendf(sb, "] : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    case IRON_LIR_SLICE: {
        iron_strbuf_appendf(sb, "  %%%u = slice %%%u[", instr->id, instr->slice.array);
        if (instr->slice.start == IRON_LIR_VALUE_INVALID) {
            iron_strbuf_appendf(sb, "begin");
        } else {
            iron_strbuf_appendf(sb, "%%%u", instr->slice.start);
        }
        iron_strbuf_appendf(sb, ":");
        if (instr->slice.end == IRON_LIR_VALUE_INVALID) {
            iron_strbuf_appendf(sb, "end");
        } else {
            iron_strbuf_appendf(sb, "%%%u", instr->slice.end);
        }
        iron_strbuf_appendf(sb, "] : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    /* ── Null checks ────────────────────────────────────────────────────── */

    case IRON_LIR_IS_NULL:
        iron_strbuf_appendf(sb, "  %%%u = is_null %%%u : Bool\n",
                            instr->id, instr->null_check.value);
        break;

    case IRON_LIR_IS_NOT_NULL:
        iron_strbuf_appendf(sb, "  %%%u = is_not_null %%%u : Bool\n",
                            instr->id, instr->null_check.value);
        break;

    /* ── String interpolation ───────────────────────────────────────────── */

    case IRON_LIR_INTERP_STRING: {
        iron_strbuf_appendf(sb, "  %%%u = interp_string [", instr->id);
        for (int i = 0; i < instr->interp_string.part_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u", instr->interp_string.parts[i]);
        }
        iron_strbuf_appendf(sb, "] : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    /* ── Closures / Refs ────────────────────────────────────────────────── */

    case IRON_LIR_MAKE_CLOSURE: {
        iron_strbuf_appendf(sb, "  %%%u = make_closure @%s(",
                            instr->id, instr->make_closure.lifted_func_name);
        for (int i = 0; i < instr->make_closure.capture_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u", instr->make_closure.captures[i]);
        }
        iron_strbuf_appendf(sb, ") : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    case IRON_LIR_FUNC_REF:
        iron_strbuf_appendf(sb, "  %%%u = func_ref @%s : ",
                            instr->id, instr->func_ref.func_name);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── Concurrency ────────────────────────────────────────────────────── */

    case IRON_LIR_SPAWN:
        if (instr->spawn.pool_val == IRON_LIR_VALUE_INVALID) {
            iron_strbuf_appendf(sb, "  %%%u = spawn @%s, pool: default\n",
                                instr->id, instr->spawn.lifted_func_name);
        } else {
            iron_strbuf_appendf(sb, "  %%%u = spawn @%s, pool: %%%u\n",
                                instr->id, instr->spawn.lifted_func_name,
                                instr->spawn.pool_val);
        }
        break;

    case IRON_LIR_PARALLEL_FOR: {
        if (instr->parallel_for.pool_val == IRON_LIR_VALUE_INVALID) {
            iron_strbuf_appendf(sb, "  parallel_for %s, %%%u, chunk: @%s, pool: default",
                                instr->parallel_for.loop_var_name,
                                instr->parallel_for.range_val,
                                instr->parallel_for.chunk_func_name);
        } else {
            iron_strbuf_appendf(sb, "  parallel_for %s, %%%u, chunk: @%s, pool: %%%u",
                                instr->parallel_for.loop_var_name,
                                instr->parallel_for.range_val,
                                instr->parallel_for.chunk_func_name,
                                instr->parallel_for.pool_val);
        }
        if (instr->parallel_for.capture_count > 0) {
            iron_strbuf_appendf(sb, ", captures: [");
            for (int i = 0; i < instr->parallel_for.capture_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ", ");
                iron_strbuf_appendf(sb, "%%%u", instr->parallel_for.captures[i]);
            }
            iron_strbuf_appendf(sb, "]");
        }
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    case IRON_LIR_AWAIT:
        iron_strbuf_appendf(sb, "  %%%u = await %%%u : ",
                            instr->id, instr->await.handle);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* ── SSA Phi ────────────────────────────────────────────────────────── */

    case IRON_LIR_PHI: {
        iron_strbuf_appendf(sb, "  %%%u = phi [", instr->id);
        for (int i = 0; i < instr->phi.count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%%%u: %s",
                                instr->phi.values[i],
                                resolve_block_label(fn, instr->phi.pred_blocks[i]));
        }
        iron_strbuf_appendf(sb, "] : ");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;
    }

    /* ── Poison ─────────────────────────────────────────────────────────── */

    case IRON_LIR_POISON:
        iron_strbuf_appendf(sb, "  %%%u = poison", instr->id);
        if (instr->type) {
            iron_strbuf_appendf(sb, " : ");
            append_type(sb, instr->type, tmp);
        }
        iron_strbuf_appendf(sb, "\n");
        break;

    /* Phase 20 PTR-04/06/08/09 (Plan 20-02b): pointer ops. */
    case IRON_LIR_ADDR_OF:
        iron_strbuf_appendf(sb, "  %%%u = addr_of %%%u (%s) : ",
                            instr->id, instr->addr_of.target,
                            instr->addr_of.gen_source == IRON_LIR_GEN_HEAP
                                ? "heap" : "stack");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_PTR_LOAD:
        iron_strbuf_appendf(sb, "  %%%u = ptr_load %%%u (%s) : ",
                            instr->id, instr->ptr_load.fp,
                            instr->ptr_load.gen_source == IRON_LIR_GEN_HEAP
                                ? "heap" : "stack");
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_PTR_STORE:
        iron_strbuf_appendf(sb, "  ptr_store %%%u, %%%u (%s)\n",
                            instr->ptr_store.fp, instr->ptr_store.value,
                            instr->ptr_store.gen_source == IRON_LIR_GEN_HEAP
                                ? "heap" : "stack");
        break;

    /* Phase 25 UNCK-06 (Plan 25-02): pointer arithmetic on *unchecked T */
    case IRON_LIR_PTR_OFFSET:
        iron_strbuf_appendf(sb, "  %%%u = ptr_offset %%%u + %%%u (elem_size=%zu) : ",
                            instr->id, instr->ptr_offset.ptr,
                            instr->ptr_offset.offset, instr->ptr_offset.elem_size);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    case IRON_LIR_PTR_DIFF:
        iron_strbuf_appendf(sb, "  %%%u = ptr_diff %%%u - %%%u (elem_size=%zu) : ",
                            instr->id, instr->ptr_diff.a,
                            instr->ptr_diff.b, instr->ptr_diff.elem_size);
        append_type(sb, instr->type, tmp);
        iron_strbuf_appendf(sb, "\n");
        break;

    /* Phase 30 OPT-03 (Plan 30-01): generation-check intrinsic. */
    case IRON_LIR_GENCHECK:
        iron_strbuf_appendf(sb, "  gencheck %%%u root=%%%u (%s)\n",
                            instr->gencheck.ptr, instr->gencheck.root_alloc,
                            instr->gencheck.gen_source == IRON_LIR_GEN_HEAP
                                ? "heap"
                            : instr->gencheck.gen_source == IRON_LIR_GEN_ARENA
                                ? "arena"
                            : instr->gencheck.gen_source == IRON_LIR_GEN_ANY
                                ? "any" : "stack");
        break;

    case IRON_LIR_INSTR_COUNT:
        /* sentinel — never a real instruction kind */
        break;
    }
}

/* ── Block printer ────────────────────────────────────────────────────────── */

static void print_block(Iron_StrBuf *sb, const IronLIR_Block *block,
                         const IronLIR_Func *fn, bool show_annotations,
                         Iron_Arena *tmp) {
    iron_strbuf_appendf(sb, "%s:", block->label);

    if (show_annotations && block->preds && arrlen(block->preds) > 0) {
        iron_strbuf_appendf(sb, " ; preds: ");
        for (int i = 0; i < (int)arrlen(block->preds); i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            iron_strbuf_appendf(sb, "%s", resolve_block_label(fn, block->preds[i]));
        }
    }
    iron_strbuf_appendf(sb, "\n");

    for (int i = 0; i < block->instr_count; i++) {
        print_instr(sb, block->instrs[i], fn, show_annotations, tmp);
    }
}

/* ── Function printer ─────────────────────────────────────────────────────── */

static void print_func(Iron_StrBuf *sb, const IronLIR_Func *fn,
                        bool show_annotations, Iron_Arena *tmp) {
    iron_strbuf_appendf(sb, "func @%s(", fn->name);
    for (int i = 0; i < fn->param_count; i++) {
        if (i > 0) iron_strbuf_appendf(sb, ", ");
        iron_strbuf_appendf(sb, "%s: ", fn->params[i].name);
        append_type(sb, fn->params[i].type, tmp);
    }
    iron_strbuf_appendf(sb, ") -> ");
    append_type(sb, fn->return_type, tmp);
    iron_strbuf_appendf(sb, " {\n");

    for (int i = 0; i < fn->block_count; i++) {
        print_block(sb, fn->blocks[i], fn, show_annotations, tmp);
    }

    iron_strbuf_appendf(sb, "}\n");
}

/* ── Public API ───────────────────────────────────────────────────────────── */

char *iron_lir_print(const IronLIR_Module *module, bool show_annotations) {
    if (!module) return NULL;

    Iron_StrBuf sb = iron_strbuf_create(4096);

    /* Temporary arena for iron_type_to_string calls */
    Iron_Arena tmp = iron_arena_create(4096);
    iron_types_init(&tmp);

    /* Module header */
    iron_strbuf_appendf(&sb, "; Module: %s\n", module->name);

    /* Type declarations */
    for (int i = 0; i < module->type_decl_count; i++) {
        const IronLIR_TypeDecl *td = module->type_decls[i];
        const char *kind_str;
        switch (td->kind) {
        case IRON_LIR_TYPE_OBJECT:    kind_str = "type";      break;
        case IRON_LIR_TYPE_ENUM:      kind_str = "type";      break;
        case IRON_LIR_TYPE_INTERFACE: kind_str = "interface"; break;
        /* -Wswitch-enum opt-out: IronLIR_TypeDeclKind currently has only
         * OBJECT / ENUM / INTERFACE; any future kind maps to the generic
         * "type" label. */
        default:                     kind_str = "type";      break;
        }
        iron_strbuf_appendf(&sb, "%s @%s = ", kind_str, td->name);
        append_type(&sb, td->type, &tmp);
        iron_strbuf_appendf(&sb, "\n");
    }

    /* Extern declarations */
    for (int i = 0; i < module->extern_decl_count; i++) {
        const IronLIR_ExternDecl *ed = module->extern_decls[i];
        iron_strbuf_appendf(&sb, "extern @%s(", ed->c_name);
        for (int j = 0; j < ed->param_count; j++) {
            if (j > 0) iron_strbuf_appendf(&sb, ", ");
            append_type(&sb, ed->param_types[j], &tmp);
        }
        iron_strbuf_appendf(&sb, ") -> ");
        append_type(&sb, ed->return_type, &tmp);
        iron_strbuf_appendf(&sb, "\n");
    }

    /* Functions */
    for (int i = 0; i < module->func_count; i++) {
        iron_strbuf_appendf(&sb, "\n");
        print_func(&sb, module->funcs[i], show_annotations, &tmp);
    }

    /* Copy to malloc'd string for caller */
    const char *content = iron_strbuf_get(&sb);
    size_t len = strlen(content);
    char *result = malloc(len + 1);
    if (result) {
        memcpy(result, content, len + 1);
    }

    iron_strbuf_free(&sb);
    iron_arena_free(&tmp);

    return result;
}
