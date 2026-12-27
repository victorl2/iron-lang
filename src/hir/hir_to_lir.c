/* hir_to_lir.c — Three-pass HIR-to-LIR lowering with SSA construction.
 *
 * Pass 0: lower_type_decls_from_ast()
 *   Walk Iron_Program->decls[] to register interfaces, objects, enums, externs.
 *
 * Pass 1: flatten_func()
 *   For each HIR function, walk HIR body recursively, emitting LIR basic blocks.
 *   Named variables become alloca/store/load. Control flow is flattened to
 *   CFG blocks with BRANCH/JUMP/SWITCH terminators.
 *
 * Pass 2: ssa_construct_func()
 *   Rebuild CFG edges, build dominator tree, compute dominance frontiers,
 *   insert phi nodes at DF+ sites, rename variables to SSA form.
 */

#include "hir/hir_to_lir.h"
#include "lir/keep_move.h"
#include "lir/verify.h"
#include "lir/lir_optimize.h"
#include "lir/shared_change.h"
#include "lir/emit_c.h"
#include "lir/c_names.h"
#include "diagnostics/diagnostics.h"
#include "analyzer/types.h"
#include "analyzer/intrinsics.h"
#include "analyzer/list_ownership.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>

/* ── Domtree entry type (mirrors lir_optimize.c) ──────────────────────────── */
typedef struct { IronLIR_BlockId key; IronLIR_BlockId value; } HirLir_DomEntry;

/* ── Per-variable alloca tracking ────────────────────────────────────────── */
typedef struct { IronHIR_VarId key; IronLIR_ValueId value; } VarAllocaEntry;
typedef struct { IronHIR_VarId key; IronLIR_ValueId value; } VarValEntry;
/* A FileHandle bound by a match arm: the binding names the payload in the
 * matched value, so a read of it sees what `close()` did to that payload. */
typedef struct {
    IronHIR_VarId    key;
    IronHIR_Expr    *init;          /* the payload path off the subject */
    IronHIR_Expr    *scrut_expr;
    IronLIR_ValueId  scrut_alloca;
    Iron_Type       *scrut_type;
} PayloadAliasEntry;
typedef struct { IronHIR_VarId key; IronLIR_ValueId value; } ParamEntry;

/* Phase 24 DROP-01 (Plan 24-02): returns true if the type has a drop block.
 * Methods are NOT stored on Iron_ObjectDecl (Plan 86 layout) — scan
 * program->decls for IRON_NODE_METHOD_DECL with matching type_name + is_drop. */
static bool type_has_drop_block(Iron_Type *t, Iron_Program *program) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    if (!program) return false;
    const char *type_name = t->object.decl->name;
    if (!type_name) return false;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *m = (Iron_MethodDecl *)d;
        if (!m->type_name || strcmp(m->type_name, type_name) != 0) continue;
        if (m->is_drop) return true;
    }
    return false;
}

/* True when object type `t` has a user `copy { }` block. */
static bool type_has_copy_block(Iron_Type *t, Iron_Program *program) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !program) return false;
    const char *type_name = t->object.decl->name;
    if (!type_name) return false;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *m = (Iron_MethodDecl *)d;
        if (m->type_name && strcmp(m->type_name, type_name) == 0 && m->is_copy)
            return true;
    }
    return false;
}

static bool type_is_rc_like(Iron_Type *t);

/* The type a field is stored as (resolved by the type checker). */
static Iron_Type *field_stored_type(Iron_Field *f) {
    if (!f) return NULL;
    return f->resolved_type ? f->resolved_type : f->field_type_cached;
}

/* Does destroying a value of type `t` have work to do: a user drop block,
 * an rc / weak rc field to release, or a by-value object field that itself
 * needs drop? `want_copy` asks the copy-side question instead: does a
 * fresh copy need fixing up (a user copy block, rc fields to retain, or a
 * by-value object field needing the same)? `inside` is true for a part of
 * a value. The walk goes as deep as the value does (#3034). */
static bool type_lifecycle_rec(Iron_Type *t, Iron_Program *program,
                               bool want_copy, bool inside, Iron_TypeSeen *seen);

/* An interface value holds one of its implementors (#180). */
static bool iface_lifecycle(Iron_Type *t, Iron_Program *program, bool want_copy) {
    if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl ||
        !t->interface.decl->name || !program)
        return false;
    /* A large implementor is stored behind a heap pointer in the union
     * (emit_structs decides by size), which the value owns: every
     * interface value gets drop and copy glue, and the emitter makes it a
     * no-op when no implementor needs anything. */
    (void)want_copy;
    return true;
}

/* A recursive enum keeps its recursive payloads in heap cells (#245 is the
 * fixed array story; this is the ADT one): dropping the value frees them
 * through the emitted <Enum>_free, and a copy (a payload bound by match and
 * stored in a new value, a binding copied) gets cells of its own through
 * <Enum>_copied; sharing them freed them twice. */
static bool enum_has_boxed_payload(Iron_Type *t) {
    return iron_type_enum_has_boxed_payload(t);
}

static bool type_is_owned_list(const Iron_Type *t);
static bool type_is_counted_string(const Iron_Type *t);

/* A bounded vector (or fixed-size array, #245) holds its elements inline:
 * it needs glue when its elements do. */
static bool bvec_lifecycle(Iron_Type *t, Iron_Program *program, bool want_copy,
                           Iron_TypeSeen *seen) {
    Iron_Type *et = t->array.elem;
    if (!et) return false;
    if (type_is_rc_like(et) || type_is_owned_list(et) || type_is_counted_string(et)) return true;
    if (et->kind == IRON_TYPE_FUNC) return true;
    return type_lifecycle_rec(et, program, want_copy, true, seen);
}

static bool type_lifecycle_rec(Iron_Type *t, Iron_Program *program,
                               bool want_copy, bool inside, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, type_lifecycle_rec(t, program, want_copy, inside, &start));
    if (t && t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && t->array.size >= 0)
        return bvec_lifecycle(t, program, want_copy, seen);
    /* A tuple owns its elements like an object its fields (#450): it
     * needs glue when one of them does. */
    if (t && t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            Iron_Type *et = t->tuple.elem_types ? t->tuple.elem_types[i] : NULL;
            if (!et) continue;
            if (type_is_rc_like(et) || type_is_owned_list(et) || type_is_counted_string(et) ||
                et->kind == IRON_TYPE_FUNC)
                return true;
            if (type_lifecycle_rec(et, program, want_copy, true, seen)) return true;
        }
        return false;
    }
    /* `T?` of an owning T (object, interface, enum, tuple, vector, closure, list)
     * needs T's glue on its value; String? and rc T? have their own paths. */
    if (t && t->kind == IRON_TYPE_NULLABLE && t->nullable.inner) {
        Iron_Type *in = t->nullable.inner;
        if (in->kind == IRON_TYPE_FUNC || type_is_owned_list(in)) return true;
        if (in->kind == IRON_TYPE_OBJECT || in->kind == IRON_TYPE_INTERFACE ||
            in->kind == IRON_TYPE_ENUM || in->kind == IRON_TYPE_TUPLE ||
            (in->kind == IRON_TYPE_ARRAY && in->array.is_bounded))
            return type_lifecycle_rec(in, program, want_copy, true, seen);
        return false;
    }
    if (t && t->kind == IRON_TYPE_INTERFACE)
        return iface_lifecycle(t, program, want_copy);
    if (t && t->kind == IRON_TYPE_ENUM) {
        if (enum_has_boxed_payload(t)) return true;
        /* A payload that owns something (#258). */
        if (!t->enu.decl || !t->enu.variant_payload_types || !iron_type_enter(seen, t))
            return false;
        Iron_EnumDecl *ed = t->enu.decl;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (!t->enu.variant_payload_types[j]) continue;
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_Type *pt = t->enu.variant_payload_types[j][k];
                /* the same instance (a recursive payload); another instance
                 * of a generic enum (`Opt[Opt[rc T]]`) has its own glue */
                if (!pt || pt == t ||
                    (pt->kind == IRON_TYPE_ENUM && pt->enu.decl == ed &&
                     (pt->enu.mangled_name == t->enu.mangled_name ||
                      (pt->enu.mangled_name && t->enu.mangled_name &&
                       strcmp(pt->enu.mangled_name, t->enu.mangled_name) == 0))))
                    continue;
                if (type_is_rc_like(pt) || type_is_counted_string(pt) || pt->kind == IRON_TYPE_FUNC)
                    return true;
                if (!want_copy && type_is_owned_list(pt)) return true;
                if (want_copy && type_is_owned_list(pt)) return true;
                if (type_lifecycle_rec(pt, program, want_copy, true, seen)) return true;
            }
        }
        return false;
    }
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl)
        return false;
    /* A FileHandle held inside another value (an enum payload such as the
     * `Ok` of FileHandle.open's Result, an object field, a tuple element,
     * an optional) is closed when its holder is dropped. A FileHandle
     * binding itself is closed through resource_destroy_helper. */
    if (!want_copy && inside && t->object.decl->name &&
        strcmp(t->object.decl->name, "FileHandle") == 0)
        return true;
    /* A Map or Set owns its table (#193): freed on drop, cloned on copy. */
    if (t->object.decl->name &&
        (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0))
        return true;
    /* An Arena value owns its memory: destroyed when the binding ends
     * (#231). It is never copied, so there is no copy glue. */
    if (!want_copy && t->object.decl->name && strcmp(t->object.decl->name, "Arena") == 0)
        return true;
    if (want_copy ? type_has_copy_block(t, program)
                  : type_has_drop_block(t, program))
        return true;
    if (!iron_type_enter(seen, t)) return false;
    Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Type *ft = field_stored_type((Iron_Field *)od->fields[i]);
        if (!ft) continue;
        /* rc fields and owned list fields (#174, #180) need lifecycle glue. */
        if (type_is_rc_like(ft)) return true;
        if (ft->kind == IRON_TYPE_ARRAY && ft->array.size < 0 && !ft->array.is_bounded)
            return true;
        if (ft->kind == IRON_TYPE_STRING ||
            (ft->kind == IRON_TYPE_NULLABLE && ft->nullable.inner &&
             ft->nullable.inner->kind == IRON_TYPE_STRING))
            return true;
        if (ft->kind == IRON_TYPE_FUNC) return true;
        /* A Mutex, RWLock or Channel field is destroyed with its object. */
        if (!want_copy && ft->kind == IRON_TYPE_OBJECT && ft->object.decl &&
            ft->object.decl->name && ft->object.elem &&
            (strcmp(ft->object.decl->name, "Mutex") == 0 ||
             strcmp(ft->object.decl->name, "RWLock") == 0 ||
             strcmp(ft->object.decl->name, "Channel") == 0))
            return true;
        /* An enum field whose payloads own something (a String, an rc
         * handle, a list) makes the holder need glue too: without this an
         * `object W { val node: N }` binding was never dropped. */
        if ((ft->kind == IRON_TYPE_OBJECT || ft->kind == IRON_TYPE_INTERFACE ||
             ft->kind == IRON_TYPE_NULLABLE || ft->kind == IRON_TYPE_ENUM ||
             ft->kind == IRON_TYPE_TUPLE ||
             (ft->kind == IRON_TYPE_ARRAY && ft->array.is_bounded)) &&
            type_lifecycle_rec(ft, program, want_copy, true, seen))
            return true;
    }
    return false;
}

/* A dynamic list owns its buffer and its elements (#174), interface-element
 * split lists included (#180). */
static bool type_is_owned_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 &&
           !t->array.is_bounded;
}

/* Values that must be destroyed by their owner: objects with lifecycle
 * glue, and owned lists (freed through the same $drop glue). */
/* A String (or String?) shares counted characters (#182): a copy retains
 * them and a drop releases them. */
static bool type_is_counted_string(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_STRING) return true;
    return t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
           t->nullable.inner->kind == IRON_TYPE_STRING;
}

/* A closure value shares its counted env (#190). */
static bool type_is_closure(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_FUNC;
}

static bool type_needs_drop(Iron_Type *t, Iron_Program *program) {
    return type_is_owned_list(t) || type_is_counted_string(t) || type_is_closure(t) ||
           type_lifecycle_rec(t, program, false, false, NULL);
}

static bool type_needs_copy_fixup(Iron_Type *t, Iron_Program *program) {
    return type_is_counted_string(t) || type_is_closure(t) ||
           type_lifecycle_rec(t, program, true, false, NULL);
}

/* ── Phase 37 rc-balance helpers ─────────────────────────────────────────── */

/* True for `rc T?` — IRON_TYPE_NULLABLE wrapping IRON_TYPE_RC. Produced by
 * weak.upgrade() (POL-09). The binding owns a conditional +1 strong ref
 * (has_value) which must be conditionally released at scope exit (M1). */
static bool type_is_nullable_rc(Iron_Type *t) {
    return t && t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
           t->nullable.inner->kind == IRON_TYPE_RC;
}

/* True when `t` is a refcount-carrying binding type that needs scope-exit
 * release bookkeeping: rc T, weak rc T, or rc T? (nullable strong). */
static bool type_is_rc_like(Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC ||
                 type_is_nullable_rc(t));
}

/* Ownership classification for a copy-site source expression (M2/M4 core).
 *
 * Returns true when the expression PRODUCES an owned (+1) reference that
 * transfers to the receiving binding/slot, so the copy site must NOT emit
 * a retain:
 *   - rc T(...)            fresh allocation, refcount = 1
 *   - f(...) / o.m(...)    STMT_RETURN retains the returned rc value before
 *                          callee cleanup, so a call result arrives at +1
 *   - weak rc null         NULL header pointer, no count involved
 *   - .downgrade()         iron_rc_downgrade bumps weak_count by 1
 *   - .upgrade()           iron_rc_upgrade's successful CAS reserves +1 strong
 *   - await h              the task's return retained the value the same
 *                          way a call's does; the handle hands it over
 * Everything else (ident/field aliasing an existing binding) is a BORROWED
 * view; storing it into a binding requires its own retain. */
static bool rc_expr_transfers_ownership(IronHIR_Expr *e) {
    if (!e) return false;
    /* A field or element read off an owned temporary (`make().handle`):
     * take_from_owned_temp retains the value before dropping the
     * temporary, so the read already arrives at +1. Treating it as a
     * borrowed alias retained it a second time and leaked the handle. */
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS || e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *base = e->kind == IRON_HIR_EXPR_FIELD_ACCESS
                           ? e->field_access.object : e->index.array;
        if (!base || !base->type || base->kind == IRON_HIR_EXPR_STRING_LIT) return false;
        /* Destructuring a tuple literal or a call's tuple moves each
         * element out of the temporary; destructuring a tuple binding
         * copies them. */
        if (base->type->kind == IRON_TYPE_TUPLE) return iron_hir_tuple_temp_moves(base);
        if (type_is_rc_like(base->type)) return rc_expr_transfers_ownership(base);
        return !iron_hir_expr_is_place(e);
    }
    /* if-chain (not switch) to stay clear of -Werror=switch-enum. */
    return e->kind == IRON_HIR_EXPR_RC ||
           e->kind == IRON_HIR_EXPR_CALL ||
           e->kind == IRON_HIR_EXPR_METHOD_CALL ||
           e->kind == IRON_HIR_EXPR_AWAIT ||
           e->kind == IRON_HIR_EXPR_TRY ||     /* moved out of the Ok */
           e->kind == IRON_HIR_EXPR_WEAK_RC_NULL ||
           e->kind == IRON_HIR_EXPR_WEAK_RC_DOWNGRADE ||
           e->kind == IRON_HIR_EXPR_WEAK_RC_UPGRADE;
}

/* ── Phase 24 DROP-01 (Plan 24-02): drop-entry for scope cleanup ──────────── */
/* Records a stack-local binding that needs its destructor called at scope exit.
 * Pushed during val/var lowering when the binding's Iron_Type has a drop block.
 * Emitted in LIFO order inside emit_defer_cleanup (after defer-free bodies). */
typedef struct IronLIR_DropEntry_s {
    IronLIR_ValueId alloca_id;   /* ALLOCA ValueId (or direct value if is_direct_value) */
    Iron_Type      *object_type; /* Iron_Type* of the object (kind == IRON_TYPE_OBJECT) */
    bool            is_direct_value; /* true: alloca_id is a direct value (immutable val); */
                                     /* false: alloca_id is a pointer to load from (mutable var) */
    /* Phase 28 ARENA-04 (Plan 28-04): when true this entry is NOT an object
     * destructor — it is an `in arena {}` scope-exit marker that emits
     * IRON_LIR_ARENA_POP. Registered on block entry so the pop fires on EVERY
     * exit edge (normal fall-through, early return, break/continue) through the
     * same drop-stack pump that runs defer/drop cleanup. object_type is NULL. */
    bool            is_arena_pop;
    /* Phase 37 rc-balance (M3): when non-NULL this entry is a capturing
     * closure whose heap env must be torn down at scope exit. Holds the
     * full companion name "<lifted_name>_env_drop"; alloca_id is the
     * Iron_Closure value (direct). object_type is NULL. The emitter passes
     * `<closure>.env` to the companion (emit_c.c CALL arm env-drop rule),
     * which releases rc/weak-rc captures and frees the env block —
     * pairing the construct-time capture retains that previously leaked. */
    const char     *env_drop_name;
    /* The slot is a mutable capture cell (#210): scope exit releases the
     * frame's share instead of dropping the value. */
    bool            is_cell;
    /* Stack scopes (#537): when > 0 this entry is the exit marker of the
     * block scope with this id (IRON_LIR_SCOPE_LEAVE), registered first at
     * the block's depth so it runs after the block's defers and drops on
     * every exit edge. */
    int             scope_leave;
    /* The binding may have been moved by take() (#1473): the slot of a
     * Bool that is true once its value has been moved out. The drop runs
     * only while it is false. 0 (no such slot) for every other entry. */
    IronLIR_ValueId moved_flag;
    /* scope_leave == DROP_ENTRY_ROUND_END: the glue that ends a keep of a
     * `for` variable for the round (keep_for_round), called on alloca_id,
     * and the number of that keep in its function. */
    const char     *round_glue;
    int             round_id;
    /* round_glue `$loop_unpin_at` and `$loop_unpin_rest` (the pins of the
     * copy a loop over an array owns, loop_copy_kind): the slot of the
     * loop's index and the slot that counts the elements let go. */
    IronLIR_ValueId round_index;
    IronLIR_ValueId round_done;
} IronLIR_DropEntry;
/* scope_leave value of the entry that ends a for loop's pin on its list. */
#define DROP_ENTRY_ITER_UNPIN (-1)
#define DROP_ENTRY_MAP_UNPIN (-2)
#define DROP_ENTRY_MATCH_UNHOLD (-3)
#define DROP_ENTRY_VIEW_UNHOLD (-4)
/* The end of the hold a `for` loop has on its element for the round (#2218). */
#define DROP_ENTRY_ROUND_UNHOLD (-6)
#define DROP_ENTRY_ROUND_END (-5)
/* The end of the pin a type match has on a list its subject lies in (#2397). */
#define DROP_ENTRY_HOLD_UNPIN (-7)
/* The end of the keep a type match has on what its subject owns (#2397). */
#define DROP_ENTRY_LENT_UNPIN (-8)
/* DROP_ENTRY_HOLD_UNPIN for a pin under which the list may grow (#2310):
 * a pin is let go as the kind it was taken as. */
#define DROP_ENTRY_HOLD_UNPIN_GROWS (-9)
/* The end of the keeps of the views a round made of parts of its variable
 * (#2505, view_keep_note); round_id is the number of the round, plus one. */
#define DROP_ENTRY_VIEW_UNKEEP (-10)
/* The round_glue of the same pin when a `for` variable is kept for the
 * round: `$hold_unpin` with call.pin_grows. */
#define ROUND_GLUE_UNPIN_GROWS "$hold_unpin+grows"
/* `$loop_unpin_at` and `$loop_unpin_rest` of a loop that also holds the
 * places of the parts of its elements (LOOP_COPY_HOLDS): the glue ends
 * those holds as well (call.loop_holds). */
#define LOOP_GLUE_AT_HOLDS   "$loop_unpin_at+holds"
#define LOOP_GLUE_REST_HOLDS "$loop_unpin_rest+holds"

/* An owned temporary passed as a call argument, released / dropped after
 * the call (value is the rc value, or the slot holding the object). */
typedef struct {
    IronLIR_ValueId value;
    Iron_Type      *type;
    bool            is_slot;
    bool            statement_lifetime;
    bool            pin;    /* a list held for the operation: unpinned, not dropped */
    bool            place;  /* the key of a held place (HOLD_PLACE): the hold ends */
    const char     *for_callee;  /* a copy kept only for this callee (HOLD_FOR_CALLEE) */
    bool            lent;   /* the bytes whose parts are kept (HOLD_LENT): they are let go */
    bool            grows;  /* with `pin`: the list may grow under the pin (#2310) */
    bool            guard;  /* the key of a guard on the bytes the value lies in (#2390): it ends */
} TempOwned;

/* `for_callee` of a temporary that is no slot: the handle of a receiver
 * whose object is kept for the call (#2419) is retained until the keep has
 * ended. `value` is the read of the object through that handle. */
static const char KEPT_RECEIVER_HANDLE[] = "$kept_receiver";
/* `for_callee` of a pinned list one of whose elements is given by its
 * position (#2884): the pin is let go as the kind it was taken as. */
static const char LENT_BY_POSITION[] = "$lent_by_position";

typedef struct {
    IronLIR_ValueId slot;
    Iron_Type *type;
    IronLIR_ValueId active;  /* only needed for a short-circuited operand */
    int view_handle;         /* the keep of a handle a view was read through (view_handle_keep), or 0 */
} StatementTemp;

/* An expression evaluated ahead of the statement it is part of: its value
 * waits in `slot` until the expression that uses it is lowered. */
typedef struct TryHoist {
    IronHIR_Expr   *expr;
    IronLIR_ValueId slot;      /* IRON_LIR_VALUE_INVALID: no value (Void) */
    Iron_Type      *type;      /* the type of the stored value */
    bool            owned;     /* dropped on an early return while it waits */
    bool            required;  /* the statement must use it: it ran code */
    bool            used;
} TryHoist;

/* ── Lowering context ────────────────────────────────────────────────────── */
/* The element a `for` variable copied, in the function that has the loop
 * (for_element_place). */
struct ForElement { IronHIR_Expr *place; IronLIR_Func *func;
                    int kept;   /* the keep of its round (keep_for_round): its number, -1 unnumbered, 0 none */ };
/* The slot of the round that names where the element of a loop over an
 * array is, in the function that has the loop (round_track_of). */
struct ForTrack { IronLIR_ValueId key; IronLIR_Func *func; };
/* Where the loop of a `for` variable reads the element the variable is a
 * copy of (#2192): the list value the loop took and its counter, in the
 * function that has the loop. `source` is the loop's list as written, for
 * an array of fixed size or a bounded vector, which the loop reads out of
 * a copy of its own. */
/* The place the subject of an enum match was read from, as a value of
 * the function that evaluated it (view_subject_places). */
struct ViewSubjectPlace {
    IronLIR_Func    *func;
    IronLIR_ValueId  place;
};

/* An entry of view_handle_reads. */
typedef struct {
    const IronHIR_Expr *key;
    struct ViewHandleValue { IronLIR_Func *func; IronLIR_ValueId value; } value;
} ViewHandleRead;

struct ForVarElement {
    IronLIR_ValueId list;
    IronLIR_ValueId index;
    IronHIR_Expr   *source;
    IronLIR_Func   *func;
};

typedef struct {
    IronHIR_Module  *hir;
    Iron_Program    *program;
    Iron_Scope      *global_scope;
    Iron_Arena      *lir_arena;
    Iron_DiagList   *diags;
    IronLIR_Module  *lir_module;

    StatementTemp *statement_temps;
    /* The temporaries of statements marked temps_to_next, dropped after
     * the first statement after them that is not marked. */
    StatementTemp *carried_temps;
    bool conditional_operand;

    /* `try` (#2037). The expressions of the statement being lowered that
     * were evaluated ahead of it, innermost region last (see try_walk),
     * and the temporaries an earlier statement carried over to this one
     * when they are not in statement_temps. */
    struct TryHoist *try_hoists;
    IronHIR_Expr    *try_root;       /* the expression whose `try`s are being evaluated ahead */
    StatementTemp   *try_carried;
    /* The statement about to be lowered was written here out of an
     * expression (`xs.set(i, v)` as `xs[i] = v`), and the statement that
     * holds the expression has evaluated its `try`s ahead already. */
    bool             try_ahead_done;

    /* Current function state */
    IronLIR_Func    *current_func;
    IronLIR_Block   *current_block;
    IronLIR_Block   *entry_block;   /* fn->blocks[0] — for alloca insertion */

    /* Variable maps (per-function, reset each function) */
    VarAllocaEntry  *var_alloca_map;  /* HIR VarId -> LIR alloca ValueId */
    VarValEntry     *loop_vars;       /* for-loop variables: they borrow list elements */
    /* for-loop variable -> where its loop reads the element (ForVarElement) */
    struct { IronHIR_VarId key; struct ForVarElement value; } *for_var_elements;
    /* The `for` variables of the loops being lowered that nothing keeps for
     * their round: no keep_for_round, no copy the loop owns
     * (loop_copy_kind) and no hold of an interface value (#2218). Their
     * bytes may name what a round released. */
    VarValEntry     *for_vars_unkept;
    /* The `for` variables of the loops being lowered whose bytes stay good
     * for their round: the round keeps the element (keep_for_round), the
     * loop reads a copy it owns (loop_copy_kind) or a temporary it owns,
     * or the list is a part of a `val` of the function, which nothing can
     * change. The binding of an arm of an enum match on such a variable
     * views a value that is kept for the arm (match_arm_kept, #2433). */
    VarValEntry     *for_vars_kept;
    VarValEntry     *owned_vars;      /* bindings that own their value: see place_is_private */
    VarValEntry     *lent_params;     /* parameters the caller keeps by what they own: see place_is_kept_parameter */
    /* The parameters that are given the address of the caller's place
     * beside their value (source_lent_parameter), with the slot that
     * stands for that place. A view is taken there, not in the value the
     * function holds: `source_ctx` is above zero while an expression of a
     * view type, or an argument a callee takes a view of, is lowered. */
    VarValEntry     *source_slots;
    int              source_ctx;
    /* The name at the root of the argument a callee takes a view of
     * (lower_source_argument). */
    IronHIR_Expr    *source_root;
    /* The value each expression of a `shared` type was lowered to inside
     * an expression of a view type (view_handle_keep). */
    ViewHandleRead  *view_handle_reads;
    int              view_exprs;         /* above zero inside an expression of a view type */
    int              view_handle_keeps;  /* how many the module has: the number of the last one */
    /* The parameters of lambdas that are given by value and that every
     * caller keeps by what they own for the call, as lent_params for a
     * named function: see subject_in_kept_parameter (#2433). */
    VarValEntry     *lambda_lent_params;
    VarValEntry     *view_vars;       /* bindings that view another place: see match_subject_needs_hold */
    /* For a view of a subject nothing holds (view_vars value 2): that
     * subject, a private place (view_of_private_subject). */
    struct { IronHIR_VarId key; IronHIR_Expr *value; } *view_subjects;
    /* The same subjects as the place their match evaluated, for one that
     * cannot be written a second time (hold_cover_place, #2433). */
    struct { IronHIR_VarId key; struct ViewSubjectPlace value; } *view_subject_places;
    /* The views of type match arms that are held (lower_type_view), and
     * the parameters of a function of the program or of a lambda that it
     * is given by value: see type_view_owner. */
    VarValEntry     *type_views;
    VarValEntry     *value_params;
    /* Every parameter the C function takes by value, `self` and those of
     * a function value included: the bytes are the function's own copy
     * for the call (loop_guard_wanted, #2398). */
    VarValEntry     *own_byte_params;
    /* Parameters whose value nobody keeps for the call: given by value (or
     * to a function the compiler makes that is not a lambda: the body of a
     * `spawn` or of a parallel `for`) and neither held by the caller
     * (owned_vars), nor a list or a map, which the caller pins, nor an
     * interface value, which every caller lends from a place it holds. What
     * is read out of one is not lent to a type match (lower_lent_subject).
     * A lambda is called as a named function used as a value is, and its
     * parameters are kept as those are (#2433). */
    VarValEntry     *unkept_params;
    /* While the arms of an enum match are lowered: whether the value the
     * bindings of its patterns view is kept for the arm, by the hold of
     * the subject's place, by the match that owns a subject that is no
     * place, or by what keeps the view the subject is a part of. */
    bool             match_arm_kept;
    /* The variable of a `for` loop over interface values, and each binding
     * that views one (the binding of an arm of a type match, of a pattern)
     * -> the round whose views keep what they point into (view_keep_note,
     * #2505).
     * The value is the number of the round in view_rounds, plus one. */
    struct { IronHIR_VarId key; int value; } *view_keep_rounds;
    /* Those rounds. Nothing is written for one until it makes its first
     * such view (view_round_begin): `head` is the slot from then on, and
     * `pending` are the ways out of the round that were lowered before,
     * each where its end goes. `sites` counts the keeps written so far: a
     * round that has one is offered an end of its keeps after each
     * statement (view_keep_offer). */
    struct ViewRound {
        IronLIR_ValueId head;
        IronLIR_Func *func;
        int sites;
        bool open;
        bool broken;        /* an end could not be placed: the build fails at the keep */
        bool only_builders; /* not a round over interface values: the views of builders alone (#3091) */
        bool own_copy;      /* the loop reads a copy of its array, which it keeps (LOOP_COPY_*) */
        struct ViewRoundEnd { IronLIR_Block *blk; IronLIR_Instr *after; Iron_Span span; } *pending;
    } *view_rounds;
    int view_rounds_open;             /* how many of them are being lowered */
    /* The one of the function being lowered, plus one: the views of the
     * builders in what it was lent (view_round_open_func, #3091). */
    int view_round_func;
    /* > 0 while an expression is being lowered: no end is offered after
     * a statement that is lowered inside one (view_keep_offer). */
    int view_keep_no_offer;
    /* Inside a match whose subject may be read out of a view: the ends
     * offered are of the kind offered inside an expression. */
    int view_keep_match_hold;
    /* Operations on a view lowered so far (view_keep_reads_view). */
    long view_keep_reads;
    /* for-loop variable -> the element it copied, as a place (for_element_place) */
    struct { IronHIR_VarId key; struct ForElement value; } *for_elements;
    /* for-loop variable of a loop over an array of fixed size or a bounded
     * vector -> the slot of the round that says where the element is
     * (loop_track_start, #3042) */
    struct { IronHIR_VarId key; struct ForTrack value; } *for_tracks;
    /* the lists of the loops that pinned them, as for_element_note named them */
    struct { const IronHIR_Expr *key; int value; } *for_lists;
    int round_keeps;                  /* keeps of a `for` variable made so far (keep_for_round) */
    int round_made;                   /* the keep the last keep_for_round made and marked, or 0 */
    int round_offer;                  /* the group of the end being offered (round_offer_end), or 0 */
    int round_groups;                 /* groups of offered ends made so far */
    /* The rounds being lowered whose keep may end early, innermost last:
     * the keep, the scope its ends are on, and how many loops were open
     * when its body began. */
    struct RoundOpen { int id; int depth; int loops; } *rounds_open;
    /* The `if` statements without `else` lowered in such a round: the
     * keep may end on the way past the body, which has no block yet
     * (round_edge_blocks). */
    struct RoundEdge {
        IronLIR_Instr *branch;
        IronLIR_BlockId merge;
        int id, end_count;
        struct { IronLIR_ValueId on; const char *glue; } ends[4];
        Iron_Span span;
    } *round_edges;
    /* Method name -> whether String's method of that name is the runtime's
     * (string_method_reads_values). */
    struct { char *key; bool value; } *string_stub_cache;
    /* Set by operand_needs_hold_for when it answers HOLD_FOR_CALLEE, read
     * and cleared by the note_operand that follows. */
    const char *hold_callee;
    /* Set while a keep is lowered that is not the keep of an operand of an
     * operation (the round of a `for` loop, the subject of a match): no
     * guard is taken there (note_lent_guard, #2390). */
    bool no_lent_guard;
    /* The operand was read for its keep alone (keep_round_operands). */
    bool keep_own_read;
    /* The receiver argument_lent_place is asked about is that of a method
     * of the program that is given its value (#2580). */
    bool by_value_receiver;
    /* note_operand is taking the hold of the subject of a type match
     * (lower_lent_subject): the hold is marked call.subject_hold. */
    bool hold_for_subject;
    /* The type of the parameter the next operand given to note_operand is
     * bound to, set by the lowering of a call and cleared by that
     * note_operand: an object given to a parameter of interface type is
     * converted at the call, which copies its bytes (#2572). */
    const Iron_Type *operand_param_type;
    /* The next operand given to note_operand is given to a parameter that
     * takes the caller's place for a view (source_lent_parameter); cleared
     * as operand_param_type is. */
    bool operand_source;
    /* The same operand is given by address: the parameter is lent its
     * argument (lent_optional_place). */
    bool operand_param_lent;
    /* Set by note_operand around the keep of such an operand: the guard
     * taken for it is marked call.converted (note_lent_guard), and counted
     * in `converted_guards`. */
    bool operand_converted;
    /* the guard that is taken records changes only (HOLD_RECORD) */
    bool guard_records_only;
    int converted_guards;
    /* The element operand of the call a list stage is lowered to
     * (lower_list_stage_loop): kept without running a block of the program. */
    const IronHIR_Expr *stage_operand;
    /* the note of where the elements of the array of that stage are, or
     * IRON_LIR_VALUE_INVALID (lower_list_stage_loop, #3042) */
    IronLIR_ValueId stage_track;
    /* Set while the array a list stage goes over is noted: the stage keeps
     * the bytes of an array of fixed size or of a bounded vector whole
     * and reads them in a slot of its own (#2623), so the array is not
     * lent as a guarded copy as well (#2420). */
    bool no_guarded_copy;
    /* The indexes of the target of an assignment that run code, and the
     * values they were lowered to: the target is named a second time for
     * the question asked after the store (note_nocopy_replace, #2420),
     * and that reading is given the values instead of running the
     * indexes again. */
#define ASKED_INDEX_TWICE ((IronLIR_ValueId)-1)   /* lowered more than once by the store */
    struct AskedIndexes {
        const IronHIR_Expr *expr[4];
        IronLIR_ValueId value[4];
        int count;
        bool replay;
    } asked_indexes;
    /* The lambda that call runs, when it is written at the stage (or the
     * thunk of a function given by name): the only code that can change
     * the element while it is lent. NULL for any other function value. */
    const char *stage_callee;
    VarValEntry     *val_binding_map; /* HIR VarId -> LIR ValueId (immutable, no alloca) */
    PayloadAliasEntry *payload_aliases; /* FileHandle bindings of match arms */
    ParamEntry      *param_map;       /* HIR VarId -> LIR param ValueId */

    /* Module globals (2026-07 remediation): per-function global-slot cache,
     * surface name -> tagged ALLOCA ValueId (see get_global_slot). Reset at
     * every flatten_func like the maps above. */
    struct { char *key; IronLIR_ValueId value; } *global_slot_map;

    /* PARM-02 mutable-reference params (per-function, reset each function).
     * var_param_ids: HIR VarId of every honored `var` param — IDENT lowering
     * routes these through their alloca LOAD (post-store reads then observe
     * mutations) instead of the direct param_map short-circuit.
     */
    ParamEntry      *var_param_ids;   /* HIR VarId -> LIR param ValueId (var params only) */

    /* Defer tracking (per-function) */
    IronHIR_Block ***defer_stacks;   /* stb_ds array of stb_ds arrays */
    int              defer_depth;
    int              function_scope_depth;

    /* Stack scopes (#537): the scope id of each defer depth (0 for the
     * function's own scope), the last id given out in this function, and
     * the scope that declared each `val` binding (whose `&` gets a slot of
     * its own where it is taken). */
    int             *scope_ids;
    int              next_scope_id;
    struct { IronHIR_VarId key; int value; } *var_scope_map;
    /* Whether the program declares any `drop` block: 0 unknown, 1 no, 2 yes. */
    int              user_drop_state;

    /* Phase 24 DROP-01 (Plan 24-02): per-scope drop-call entries (LIFO).
     * Parallel to defer_stacks — one stb_ds IronLIR_DropEntry array per
     * scope depth. Entries are pushed at val/var bindings whose type has
     * a drop block; emit_defer_cleanup emits drop calls AFTER defer-free
     * bodies at the same depth (DROP-DEFER-04 ordering). */
    IronLIR_DropEntry **drop_stacks; /* stb_ds array of stb_ds arrays of IronLIR_DropEntry */
    /* `return x` of a local droppable binding moves it: the scope-exit drop
     * pump skips this slot while the return's cleanup runs. */
    IronLIR_ValueId moved_slot;
    /* A local binding some take() moves, when it is dropped at scope
     * exit: its `moved` flag slot (see IronLIR_DropEntry.moved_flag). */
    struct { IronHIR_VarId key; IronLIR_ValueId value; } *take_flags;
    /* The copy glue call copy_for_new_owner made last, for the copy of a
     * whole parameter (#2034). */
    IronLIR_Instr *last_copy_glue;
    /* Lowering an object's init (fields start uninitialized). */
    bool            cur_is_init;

    /* Cleanup blocks for defer */
    IronLIR_Block  **cleanup_blocks; /* stb_ds array, one per scope depth */

    /* Counter for generating unique block labels */
    int label_counter;

    /* Match-scrutinee single-evaluation: while lowering the arm bodies of an
     * ADT match, the HIR scrutinee node (match_scrut_expr) maps to a re-LOAD
     * of the __match_scrut alloca instead of being re-lowered. hir_lower.c
     * reuses the SAME scrutinee HIR node as the object of every injected
     * pattern-binding FIELD_ACCESS let, so without this interception a
     * side-effectful scrutinee (`match make() { … }`) was re-evaluated once
     * per binding. Saved/restored around each ADT match for correct nesting. */
    IronHIR_Expr    *match_scrut_expr;
    IronLIR_ValueId  match_scrut_alloca;
    /* The place the subject of that match was read from, as the match
     * evaluated it; INVALID for a subject that is no place. */
    IronLIR_ValueId  match_scrut_place;
    Iron_Type       *match_scrut_type;
    /* Capture list of the lifted function being lowered (lambda / spawn /
     * parallel-for body); NULL for ordinary functions. */
    Iron_CaptureEntry *cur_captures;
    int                cur_capture_count;
    /* Enclosing loops, innermost last (stb_ds): where `break` and
     * `continue` jump, and the defer depth of the loop body they unwind. */
    struct HIR_LoopTarget { IronLIR_BlockId exit_id, next_id; int base_depth; } *loops;

    /* The interfaces of the `[I, unordered]` loops written one implementor
     * after another (unordered_loop_by_position). */
    IronLIR_IfaceSet *unordered_loops;
} HIR_to_LIR_Ctx;

static bool var_is_capture(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid);

/* ── Forward declarations ────────────────────────────────────────────────── */
static IronLIR_ValueId lower_expr(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr);
static IronLIR_ValueId lower_expr_region(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e);
static void try_unsupported(HIR_to_LIR_Ctx *ctx, Iron_Span span);
static int try_variant_index(const Iron_Type *t, const char *name);
static int64_t enum_variant_runtime_value(Iron_Type *et, int vi);
/* The checker marks an expect() as a move only on a receiver nothing else
 * owns; a receiver that is not one here is never moved from. */
static void expect_unsupported(HIR_to_LIR_Ctx *ctx, Iron_Span span) {
    if (!ctx->diags) return;
    iron_diag_emit(ctx->diags, ctx->lir_arena, IRON_DIAG_ERROR, IRON_ERR_TRY_POSITION, span,
                   "the value cannot be moved out of this Result or match subject",
                   "bind the value first and `match` on the binding");
}
static const char *box_helper_name(HIR_to_LIR_Ctx *ctx, const Iron_Type *elem,
                                   const char *suffix, const Iron_Type **res_elem);
static void lower_block_stmts(HIR_to_LIR_Ctx *ctx, IronHIR_Block *block);
struct ViewRound;
static void view_round_end(HIR_to_LIR_Ctx *ctx, struct ViewRound *vr, IronLIR_Block *blk, Iron_Span span);
static void round_offer_end(HIR_to_LIR_Ctx *ctx, Iron_Span span);
static void round_note_edge(HIR_to_LIR_Ctx *ctx, IronLIR_Instr *branch, IronLIR_BlockId merge,
                            Iron_Span span);
static void round_mark_owned(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, const Iron_Type *type,
                             ptrdiff_t first);
static void lower_stmt(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt);
static void ssa_construct_func(IronLIR_Func *fn);
static bool block_is_terminated(IronLIR_Block *block);

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static char *make_label(HIR_to_LIR_Ctx *ctx, const char *prefix) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s_%d", prefix, ctx->label_counter++);
    size_t len = strlen(buf) + 1;
    char *label = (char *)iron_arena_alloc(ctx->lir_arena, len, 1);
    if (!label) iron_oom_abort("hir_to_lir.c:make_label");
    memcpy(label, buf, len);
    return label;
}

static IronLIR_Block *new_block(HIR_to_LIR_Ctx *ctx, const char *label) {
    return iron_lir_block_create(ctx->current_func, label);
}

static void switch_block(HIR_to_LIR_Ctx *ctx, IronLIR_Block *block) {
    ctx->current_block = block;
}

/* Lower an argument that a callee takes a view of (#2781): the callee
 * is given the address of the place the argument names. */
static IronLIR_ValueId lower_source_argument(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    IronHIR_Expr *saved = ctx->source_root;
    IronHIR_Expr *root = e;
    for (;;) {
        if (root && root->kind == IRON_HIR_EXPR_FIELD_ACCESS) root = root->field_access.object;
        else if (root && root->kind == IRON_HIR_EXPR_INDEX) root = root->index.array;
        else break;
    }
    ctx->source_root = root && root->kind == IRON_HIR_EXPR_IDENT ? root : NULL;
    ctx->source_ctx++;
    IronLIR_ValueId v = lower_expr(ctx, e);
    ctx->source_ctx--;
    ctx->source_root = saved;
    return v;
}

/* Emit alloca into entry block (not current block).
 * If the entry block already has a terminator, insert the alloca BEFORE it
 * (terminator must be the last instruction for correctness). */
static int cur_scope_id(HIR_to_LIR_Ctx *ctx);

/* Whether `v` is the read of a place: a field or an element, which the
 * emitter writes as that place where its address is taken. */
static bool value_reads_place(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v) {
    IronLIR_Func *fn = ctx->current_func;
    for (int depth = 0; depth < 64; depth++) {
        if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
        IronLIR_Instr *d = fn->value_table[v];
        if (!d) return false;
        if (d->kind == IRON_LIR_GET_FIELD || d->kind == IRON_LIR_GET_INDEX) return true;
        if (d->kind != IRON_LIR_CAST) return false;
        v = d->cast.value;
    }
    return false;
}

static IronLIR_ValueId emit_alloca_in_entry(HIR_to_LIR_Ctx *ctx,
                                             Iron_Type *type,
                                             const char *name_hint,
                                             Iron_Span span) {
    IronLIR_Block *entry = ctx->entry_block;
    IronLIR_Instr *instr = iron_lir_alloca(ctx->current_func, entry,
                                            type, name_hint, span);
    instr->alloca.scope_id = cur_scope_id(ctx);   /* the scope that owns it (#537) */
    /* If entry block already has a terminator, move it to the end:
     * alloca was appended after terminator — swap alloca and terminator. */
    int n = entry->instr_count;
    if (n >= 2) {
        IronLIR_Instr *second_last = entry->instrs[n - 2];
        if (iron_lir_is_terminator(second_last->kind)) {
            /* second_last is a terminator and instr was appended after it — swap */
            entry->instrs[n - 2] = instr;
            entry->instrs[n - 1] = second_last;
        }
    }
    return instr->id;
}

/* ── Module-level globals (2026-07 remediation) ──────────────────────────── */

/* Look up a module global by surface name (declaration-order list built by
 * hir_lower's synthesize_module_init_hir). NULL when not a global. */
static const IronHIR_Global *find_module_global(HIR_to_LIR_Ctx *ctx,
                                                const char *name) {
    if (!name || !ctx->hir || !ctx->hir->globals) return NULL;
    for (int i = 0; i < ctx->hir->global_count; i++) {
        if (ctx->hir->globals[i].name &&
            strcmp(ctx->hir->globals[i].name, name) == 0) {
            return &ctx->hir->globals[i];
        }
    }
    return NULL;
}

/* Get (or lazily create) the current function's slot for a module global: an
 * entry-block ALLOCA tagged with alloca.global_name. emit_c.c renders the
 * tagged alloca as `<ctype> *_vN = &Iron_g_<name>;` — a pointer alias to the
 * file-scope static — so LOAD/STORE through the slot become real global
 * reads/writes and a self_by_addr call arg passes the static's address. */
static IronLIR_ValueId get_global_slot(HIR_to_LIR_Ctx *ctx,
                                       const IronHIR_Global *g) {
    ptrdiff_t idx = shgeti(ctx->global_slot_map, g->name);
    if (idx >= 0) return ctx->global_slot_map[idx].value;
    IronLIR_ValueId slot = emit_alloca_in_entry(ctx, g->type, g->name,
                                                g->span);
    IronLIR_Instr *instr =
        (slot != IRON_LIR_VALUE_INVALID &&
         (ptrdiff_t)slot < arrlen(ctx->current_func->value_table))
        ? ctx->current_func->value_table[slot] : NULL;
    if (instr && instr->kind == IRON_LIR_ALLOCA) {
        instr->alloca.global_name = g->name;
    }
    shput(ctx->global_slot_map, (char *)g->name, slot);
    return slot;
}

/* When `e` is a module-global marker ident (var_id == INVALID + name), return
 * the current function's slot for it; else IRON_LIR_VALUE_INVALID. */
static IronLIR_ValueId global_ident_slot(HIR_to_LIR_Ctx *ctx,
                                         IronHIR_Expr *e) {
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return IRON_LIR_VALUE_INVALID;
    if (e->ident.var_id != IRON_HIR_VAR_INVALID) return IRON_LIR_VALUE_INVALID;
    const IronHIR_Global *g = find_module_global(ctx, e->ident.name);
    if (!g) return IRON_LIR_VALUE_INVALID;
    return get_global_slot(ctx, g);
}

/* The slot of a module global that holds its value in place (an object, an
 * interface value, a heap binding): the place a field write or a mutating
 * method goes through, since a load of it is a copy. A global holding a
 * `shared` or `weak` handle or a pointer has no such place: the loaded value
 * is the pointer, as for a local (see the receiver rule in the method call
 * arm), and its slot is the address of the static that holds the pointer.
 * The declared type decides, not the expression's type, which differs for a
 * narrowed global. IRON_LIR_VALUE_INVALID for those and for a non-global. */
static IronLIR_ValueId global_value_place(HIR_to_LIR_Ctx *ctx,
                                          IronHIR_Expr *e) {
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return IRON_LIR_VALUE_INVALID;
    if (e->ident.var_id != IRON_HIR_VAR_INVALID) return IRON_LIR_VALUE_INVALID;
    const IronHIR_Global *g = find_module_global(ctx, e->ident.name);
    if (!g) return IRON_LIR_VALUE_INVALID;
    if (g->type && (g->type->kind == IRON_TYPE_RC ||
                    g->type->kind == IRON_TYPE_WEAK_RC ||
                    g->type->kind == IRON_TYPE_PTR))
        return IRON_LIR_VALUE_INVALID;
    return get_global_slot(ctx, g);
}

/* Emit an instruction into the entry block, ensuring it goes BEFORE any
 * terminator.  Used for constants that need to be visible everywhere. */
static void insert_in_entry_before_terminator(HIR_to_LIR_Ctx *ctx,
                                               IronLIR_Instr *instr) {
    IronLIR_Block *entry = ctx->entry_block;
    int n = entry->instr_count;
    if (n >= 2) {
        IronLIR_Instr *second_last = entry->instrs[n - 2];
        if (iron_lir_is_terminator(second_last->kind)) {
            entry->instrs[n - 2] = instr;
            entry->instrs[n - 1] = second_last;
        }
    }
}

/* ── Defer scope management ──────────────────────────────────────────────── */

static int cur_scope_id(HIR_to_LIR_Ctx *ctx) {
    if (ctx->defer_depth <= 0 || ctx->defer_depth > (int)arrlen(ctx->scope_ids)) return 0;
    return ctx->scope_ids[ctx->defer_depth - 1];
}

static bool block_is_terminated(IronLIR_Block *block);

static void push_defer_scope(HIR_to_LIR_Ctx *ctx) {
    ctx->defer_depth++;
    /* Stack scopes (#537): every lexical block below the function's own
     * scope gets an id, an entry marker here and an exit marker on every
     * exit edge. Blocks none of whose locals have their address taken lose
     * both again (iron_lir_prune_stack_scopes). */
    while ((int)arrlen(ctx->scope_ids) < ctx->defer_depth) arrput(ctx->scope_ids, 0);
    int scope_id = ctx->defer_depth > 1 ? ctx->scope_ids[ctx->defer_depth - 2] : 0;
    bool entered = false;
    if (ctx->defer_depth > 1 && ctx->current_func && ctx->current_block &&
        !block_is_terminated(ctx->current_block)) {
        scope_id = ++ctx->next_scope_id;
        iron_lir_scope_enter(ctx->current_func, ctx->current_block, scope_id,
                             (Iron_Span){0});
        entered = true;
    }
    ctx->scope_ids[ctx->defer_depth - 1] = scope_id;
    while ((int)arrlen(ctx->defer_stacks) < ctx->defer_depth) {
        arrput(ctx->defer_stacks, (IronHIR_Block **)NULL);
    }
    ctx->defer_stacks[ctx->defer_depth - 1] = NULL;
    /* Phase 24 DROP-01 (Plan 24-02): parallel drop_stacks initialization */
    while ((int)arrlen(ctx->drop_stacks) < ctx->defer_depth) {
        arrput(ctx->drop_stacks, (IronLIR_DropEntry *)NULL);
    }
    ctx->drop_stacks[ctx->defer_depth - 1] = NULL;
    if (entered) {
        IronLIR_DropEntry leave = {0};
        leave.alloca_id = IRON_LIR_VALUE_INVALID;
        leave.scope_leave = scope_id;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], leave);
    }
}

/* ── Destruction order and pointers ───────────────────────────────────────
 * A block's locals are destroyed in reverse order of declaration, and the
 * `drop` block of one can dereference a pointer to another. A pointer to a
 * local declared later reaches a value that is already destroyed (its
 * strings, lists and handles released): it has to dangle there. A pointer
 * to a local declared earlier is fine (a guard that holds a pointer to what
 * it guards).
 *
 * So the locals declared after a local whose destruction can run user code
 * get a scope of their own, entered right after that local's declaration
 * and left right before its destruction: the leave marker sits on the drop
 * stack just above the local's own entry. Scopes none of whose locals have
 * an escaping address are pruned like any other block scope. */
static bool program_has_user_drop(HIR_to_LIR_Ctx *ctx) {
    if (ctx->user_drop_state == 0) {
        ctx->user_drop_state = 1;
        Iron_Program *program = ctx->program;
        for (int i = 0; program && i < program->decl_count; i++) {
            Iron_Node *d = program->decls[i];
            if (d && d->kind == IRON_NODE_METHOD_DECL && ((Iron_MethodDecl *)d)->is_drop) {
                ctx->user_drop_state = 2;
                break;
            }
        }
    }
    return ctx->user_drop_state == 2;
}

/* Whether destroying a value of type t can run a `drop` block. Anything
 * whose contents are not known here (an interface value, a closure and
 * what it captured, an enum, a tuple, a Map or a Set) counts. */
static bool type_may_run_user_drop(HIR_to_LIR_Ctx *ctx, Iron_Type *t, int depth) {
    if (!t || !program_has_user_drop(ctx)) return false;
    if (depth > 16) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_STRING:
    case IRON_TYPE_PTR:
    case IRON_TYPE_WEAK_RC:
        return false;
    case IRON_TYPE_NULLABLE:
        return type_may_run_user_drop(ctx, t->nullable.inner, depth + 1);
    case IRON_TYPE_RC:
        return type_may_run_user_drop(ctx, t->rc.inner, depth + 1);
    case IRON_TYPE_ARRAY:
        return type_may_run_user_drop(ctx, t->array.elem, depth + 1);
    case IRON_TYPE_OBJECT: {
        Iron_ObjectDecl *od = t->object.decl;
        if (!od) return true;
        if (type_has_drop_block(t, ctx->program)) return true;
        if (od->name && strcmp(od->name, "Arena") == 0) return false;
        if (od->generic_param_count > 0 || (od->name && (strcmp(od->name, "Map") == 0 ||
                                                         strcmp(od->name, "Set") == 0)))
            return true;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Type *ft = field_stored_type((Iron_Field *)od->fields[i]);
            if (!ft) return true;
            if (type_may_run_user_drop(ctx, ft, depth + 1)) return true;
        }
        return false;
    }
    default:
        if (iron_type_is_integer(t) || iron_type_is_float(t) || t->kind == IRON_TYPE_BOOL)
            return false;
        return true;
    }
}

/* Open the scope of the locals declared after a local whose drop entry was
 * just pushed at the current depth. */
static void open_scope_after_droppable(HIR_to_LIR_Ctx *ctx) {
    if (ctx->defer_depth <= 0 || !ctx->current_func || !ctx->current_block ||
        block_is_terminated(ctx->current_block) ||
        ctx->defer_depth > (int)arrlen(ctx->scope_ids) ||
        ctx->defer_depth > (int)arrlen(ctx->drop_stacks))
        return;
    int scope_id = ++ctx->next_scope_id;
    iron_lir_scope_enter(ctx->current_func, ctx->current_block, scope_id, (Iron_Span){0});
    /* At the function's own depth nothing of the function runs after the
     * scope ends except destructors. */
    if (ctx->defer_depth == 1) hmput(ctx->current_func->flat_scopes, scope_id, true);
    ctx->scope_ids[ctx->defer_depth - 1] = scope_id;
    IronLIR_DropEntry leave = {0};
    leave.alloca_id = IRON_LIR_VALUE_INVALID;
    leave.scope_leave = scope_id;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], leave);
}

/* The scope that keeps the views of `round` is left: no view made from here
 * on belongs to it. */
static void view_round_close(HIR_to_LIR_Ctx *ctx, int round) {
    if (round <= 0 || round > (int)arrlen(ctx->view_rounds)) return;
    struct ViewRound *vr = &ctx->view_rounds[round - 1];
    if (!vr->open) return;
    vr->open = false;
    arrfree(vr->pending);
    vr->pending = NULL;
    ctx->view_rounds_open--;
}

/* A scope that keeps what the views made in it point into, from here to its
 * end: on every way out of the scope being lowered, after what is dropped
 * there and was made later. Nothing is written until such a view is made.
 * Returns the number of the round. */
static int view_round_open(HIR_to_LIR_Ctx *ctx, bool only_builders, bool own_copy) {
    struct ViewRound vr = { IRON_LIR_VALUE_INVALID, ctx->current_func, 0, true, false, only_builders,
                            own_copy, NULL };
    arrput(ctx->view_rounds, vr);
    ctx->view_rounds_open++;
    IronLIR_DropEntry ke = {0};
    ke.alloca_id = IRON_LIR_VALUE_INVALID;
    ke.scope_leave = DROP_ENTRY_VIEW_UNKEEP;
    ke.round_id = (int)arrlen(ctx->view_rounds);
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], ke);
    return ke.round_id;
}

static void pop_defer_scope(HIR_to_LIR_Ctx *ctx) {
    if (ctx->defer_depth <= 0) return;
    ctx->defer_depth--;
    if (ctx->defer_depth < (int)arrlen(ctx->defer_stacks)) {
        arrfree(ctx->defer_stacks[ctx->defer_depth]);
        ctx->defer_stacks[ctx->defer_depth] = NULL;
    }
    /* Phase 24 DROP-01 (Plan 24-02): parallel drop_stacks cleanup */
    if (ctx->defer_depth < (int)arrlen(ctx->drop_stacks)) {
        for (ptrdiff_t i = 0; i < arrlen(ctx->drop_stacks[ctx->defer_depth]); i++) {
            const IronLIR_DropEntry *e = &ctx->drop_stacks[ctx->defer_depth][i];
            if (e->scope_leave == DROP_ENTRY_VIEW_UNKEEP) view_round_close(ctx, e->round_id);
        }
        arrfree(ctx->drop_stacks[ctx->defer_depth]);
        ctx->drop_stacks[ctx->defer_depth] = NULL;
    }
}

/* Phase 37 rc-balance: retain matching `t` for value `v` in the current block.
 * rc T → RC_RETAIN; rc T? → RC_RETAIN with instr->type = t so emit_c.c
 * guards on .has_value; weak rc T → WEAK_RC_RETAIN. No-op for non-rc types
 * and terminated blocks. */
static void emit_rc_retain_for_type(HIR_to_LIR_Ctx *ctx, Iron_Type *t,
                                     IronLIR_ValueId v, Iron_Span span) {
    if (!t || v == IRON_LIR_VALUE_INVALID) return;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    if (t->kind == IRON_TYPE_RC) {
        iron_lir_rc_retain(ctx->current_func, ctx->current_block, v, span);
    } else if (type_is_nullable_rc(t)) {
        IronLIR_Instr *r = iron_lir_rc_retain(ctx->current_func,
                                              ctx->current_block, v, span);
        if (r) r->type = t;  /* NULLABLE marks the conditional emission */
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        iron_lir_weak_rc_retain(ctx->current_func, ctx->current_block, v, span);
    }
}

/* Release mirror of emit_rc_retain_for_type. */
static void emit_rc_release_for_type(HIR_to_LIR_Ctx *ctx, Iron_Type *t,
                                      IronLIR_ValueId v, Iron_Span span) {
    if (!t || v == IRON_LIR_VALUE_INVALID) return;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    if (t->kind == IRON_TYPE_RC) {
        iron_lir_rc_release(ctx->current_func, ctx->current_block, v, span);
    } else if (type_is_nullable_rc(t)) {
        IronLIR_Instr *r = iron_lir_rc_release(ctx->current_func,
                                               ctx->current_block, v, span);
        if (r) r->type = t;  /* NULLABLE marks the conditional emission */
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        iron_lir_weak_rc_release(ctx->current_func, ctx->current_block, v, span);
    }
}

/* Call the emitter-synthesized lifecycle glue `name` ("$drop" / "$copy")
 * on the object stored at `slot` (an ALLOCA or a storage path; the callee
 * receives its address). */
static IronLIR_Instr *emit_lifecycle_glue_call(HIR_to_LIR_Ctx *ctx, const char *name,
                                               IronLIR_ValueId slot, Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return NULL;
    IronLIR_Instr *fref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                            name, NULL, span);
    if (!fref) return NULL;
    IronLIR_ValueId args[1] = { slot };
    IronLIR_Instr *call = iron_lir_call(ctx->current_func, ctx->current_block,
                                        NULL, fref->id, args, 1, NULL, span);
    if (call) call->call.self_by_addr = true;
    return call;
}

static IronLIR_Instr *emit_drop_glue_call(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId slot,
                                          Iron_Span span) {
    return emit_lifecycle_glue_call(ctx, "$drop", slot, span);
}

/* Fix up the copy stored at `slot` when it was copied out of a place. */
static void emit_copy_fixup_at(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *src,
                               Iron_Type *t, IronLIR_ValueId slot,
                               Iron_Span span) {
    if (iron_hir_expr_is_place(src) && type_needs_copy_fixup(t, ctx->program))
        emit_lifecycle_glue_call(ctx, "$copy", slot, span);
}

/* Heap and arena bindings have a value surface type in HIR but are represented
 * by Iron_FatPtr in LIR/C.  When such a binding is copied into an ordinary
 * owner, materialize the pointee through PTR_LOAD so generation validation is
 * not bypassed and the destination receives T rather than Iron_FatPtr. */
static bool fat_handle_value_source(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v,
                                    IronLIR_GenSource *source) {
    if (!ctx || !ctx->current_func ||
        v == IRON_LIR_VALUE_INVALID ||
        v >= (IronLIR_ValueId)arrlen(ctx->current_func->value_table))
        return false;
    IronLIR_Instr *in = ctx->current_func->value_table[v];
    if (!in) return false;
    if (in->kind == IRON_LIR_HEAP_ALLOC) {
        *source = IRON_LIR_GEN_HEAP;
        return true;
    }
    if (in->kind == IRON_LIR_ARENA_ALLOC) {
        *source = IRON_LIR_GEN_ARENA;
        return true;
    }
    if (in->kind == IRON_LIR_LOAD &&
        in->load.ptr != IRON_LIR_VALUE_INVALID &&
        in->load.ptr < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)) {
        IronLIR_Instr *slot = ctx->current_func->value_table[in->load.ptr];
        Iron_Type *st = slot && slot->kind == IRON_LIR_ALLOCA
                        ? slot->alloca.alloc_type : NULL;
        if (st && st->kind == IRON_TYPE_PTR && !st->ptr.is_unchecked) {
            *source = IRON_LIR_GEN_ANY;
            return true;
        }
    }
    return false;
}

static bool type_keeps_array_inline(const Iron_Type *t, Iron_TypeSeen *seen);
static bool value_names_place(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v);

/* A value about to be owned by a new holder (field, element, return
 * value) that has no slot of its own yet: when it was copied out of a
 * place, spill it, fix the copy up, and hand back the fixed-up value. */
static IronLIR_ValueId copy_for_new_owner(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *src,
                                          IronLIR_ValueId v, Iron_Type *t,
                                          Iron_Span span) {
    /* The copy is of the source's own type: a concrete object on its way
     * into an interface (or optional) slot is fixed up as itself and
     * wrapped afterwards. */
    if (src && src->type && src->type->kind == IRON_TYPE_OBJECT) t = src->type;
    IronLIR_GenSource gen_source = IRON_LIR_GEN_HEAP;
    if (ctx->current_block && !block_is_terminated(ctx->current_block) &&
        t && t->kind == IRON_TYPE_OBJECT &&
        fat_handle_value_source(ctx, v, &gen_source)) {
        v = iron_lir_ptr_load(ctx->current_func, ctx->current_block,
                              v, gen_source, t, span)->id;
    }
    if (!iron_hir_expr_is_place(src) || !type_needs_copy_fixup(t, ctx->program))
        return v;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return v;
    IronLIR_ValueId tmp = emit_alloca_in_entry(ctx, t, "__copy", span);
    iron_lir_store(ctx->current_func, ctx->current_block, tmp, v, span);
    ctx->last_copy_glue = emit_lifecycle_glue_call(ctx, "$copy", tmp, span);
    return iron_lir_load(ctx->current_func, ctx->current_block, tmp, t, span)->id;
}

/* 1 + the index of the parameter `e` names, when it names a parameter of
 * the function being lowered that is passed by value and read as the
 * value it was given; 0 otherwise. For the copies keep_move.c may turn
 * into moves (#2034). */
static uint8_t whole_param_index(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    if (!e || e->kind != IRON_HIR_EXPR_IDENT || e->ident.var_id == IRON_HIR_VAR_INVALID)
        return 0;
    if (hmgeti(ctx->var_param_ids, e->ident.var_id) >= 0) return 0;
    ptrdiff_t pi = hmgeti(ctx->param_map, e->ident.var_id);
    if (pi < 0) return 0;
    IronLIR_ValueId pv = ctx->param_map[pi].value;
    if (pv == IRON_LIR_VALUE_INVALID || !ctx->current_func ||
        pv > (IronLIR_ValueId)ctx->current_func->param_count || pv > 200)
        return 0;
    return (uint8_t)pv;
}

/* The type a value is copied as on its way into a `T?` slot: its own T,
 * since the wrap into the optional follows the copy (#1121). */
static Iron_Type *copy_type_before_wrap(IronHIR_Expr *src, Iron_Type *slot_t) {
    Iron_Type *st = src ? src->type : NULL;
    if (!slot_t || slot_t->kind != IRON_TYPE_NULLABLE || !st ||
        st->kind == IRON_TYPE_NULLABLE || st->kind == IRON_TYPE_NULL ||
        st->kind == IRON_TYPE_ERROR || st->kind == IRON_TYPE_VOID)
        return slot_t;
    return st;
}

/* Lower the field values of an object construction. The object owns its
 * fields: an rc field takes its own reference unless the argument hands one
 * over, and an object copied out of a place is fixed up for its new owner.
 * Returns an stb_ds array the caller frees. */
static IronLIR_ValueId coerce_to_optional(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v,
                                          Iron_Type *target, Iron_Span span);
static IronLIR_ValueId coerce_to_interface(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v,
                                           Iron_Type *target, Iron_Span span);
static IronLIR_ValueId *lower_construct_fields(HIR_to_LIR_Ctx *ctx,
                                               Iron_Type *obj_type,
                                               IronHIR_Expr **vals, int count,
                                               Iron_Span span) {
    IronLIR_ValueId *field_vals = NULL;
    Iron_ObjectDecl *cod = (obj_type && obj_type->kind == IRON_TYPE_OBJECT)
                           ? obj_type->object.decl : NULL;
    for (int i = 0; i < count; i++) {
        IronHIR_Expr *fe = vals[i];
        IronLIR_ValueId fv = lower_expr(ctx, fe);
        Iron_Type *ft = (cod && i < cod->field_count)
                        ? field_stored_type((Iron_Field *)cod->fields[i]) : NULL;
        /* A tuple owns its elements like an object its fields: `return
         * (local_rc, n)` used to hand out a handle the local's scope exit
         * then released. */
        if (!ft && obj_type && obj_type->kind == IRON_TYPE_TUPLE &&
            i < obj_type->tuple.elem_count)
            ft = obj_type->tuple.elem_types[i];
        /* A `T?` field takes a T argument wrapped (#189): the bare value
         * would only fill the optional's first member. A copied object is
         * fixed up as itself before it is wrapped (#1121). */
        if (ft && type_is_rc_like(ft)) {
            fv = coerce_to_optional(ctx, fv, ft, span);
            if (!rc_expr_transfers_ownership(fe))
                emit_rc_retain_for_type(ctx, ft, fv, span);
        } else if (ft) {
            fv = copy_for_new_owner(ctx, fe, fv, copy_type_before_wrap(fe, ft), span);
            fv = coerce_to_optional(ctx, fv, ft, span);
        }
        arrput(field_vals, fv);
    }
    return field_vals;
}

static const char *resource_destroy_helper(HIR_to_LIR_Ctx *ctx, const Iron_Type *t, const Iron_Type **res_elem) {
    *res_elem = NULL;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name)
        return NULL;
    const char *n = t->object.decl->name;
    if (strcmp(n, "FileHandle") == 0) return "Iron_FileHandle_drop";
    if (!t->object.elem) return NULL;
    *res_elem = t->object.elem;
    if (strcmp(n, "Box") == 0) return box_helper_name(ctx, t->object.elem, "free", res_elem);
    if (strcmp(n, "MutexGuard") == 0) return "Iron_MutexGuard_%s_unlock";
    if (strcmp(n, "RWReadGuard") == 0) return "Iron_RWReadGuard_%s_rdunlock";
    if (strcmp(n, "RWWriteGuard") == 0) return "Iron_RWWriteGuard_%s_wrunlock";
    if (strcmp(n, "Mutex") == 0) return "Iron_Mutex_%s_destroy";
    if (strcmp(n, "Channel") == 0) return "Iron_Channel_%s_destroy";
    if (strcmp(n, "RWLock") == 0) return "Iron_RWLock_%s_destroy";
    *res_elem = NULL;
    return NULL;
}

/* Named and temporary owners use the same destructor. */
static void emit_owned_drop(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId slot,
                            const Iron_Type *t, Iron_Span span) {
    const Iron_Type *res_elem = NULL;
    const char *helper = resource_destroy_helper(ctx, t, &res_elem);
    if (!helper) {
        emit_drop_glue_call(ctx, slot, span);
        return;
    }
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_Instr *dref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                            helper, NULL, span);
    if (!dref) return;
    dref->func_ref.res_elem = res_elem;
    IronLIR_ValueId dargs[1] = { slot };
    IronLIR_Instr *dcall = iron_lir_call(ctx->current_func, ctx->current_block, NULL,
                                         dref->id, dargs, 1, NULL, span);
    if (dcall) dcall->call.self_by_addr = true;
}

/* ── The value an assignment replaces (#2805) ──────────────────────────
 * The release of a value may run code of the program (a `drop` block), and
 * that code reaches the place under its own name. So the value leaves its
 * place first: `$replaced(place, slot)` moves it to a slot of this
 * function, the new value is stored, and the old one is released out of
 * the slot last. The block then finds the new value, a block that assigns
 * the place again replaces that one, and nothing the place was reached
 * through (a handle, an element of a list) is used after the block.
 * A release that runs no code stays where it is, before the store. */
typedef struct {
    IronLIR_ValueId  slot;        /* the old value; INVALID: none is waiting */
    const Iron_Type *type;
    bool             left;        /* moved by `$replaced` (an element: `$match_moved`) */
    IronLIR_ValueId  moved;       /* the flag of a binding take() may have moved, read before the store */
} ReplacedValue;

static bool replaced_value_runs_code(HIR_to_LIR_Ctx *ctx, const Iron_Type *t) {
    const Iron_Type *inner = NULL;
    if (resource_destroy_helper(ctx, t, &inner)) {
        const char *n = t->object.decl->name;
        /* A guard gives back a lock, and a file owns no value. */
        if (!t->object.elem || strcmp(n, "MutexGuard") == 0 || strcmp(n, "RWReadGuard") == 0 ||
            strcmp(n, "RWWriteGuard") == 0)
            return false;
        return iron_lir_drop_runs_code(ctx->lir_module, t->object.elem);
    }
    return iron_lir_drop_runs_code(ctx->lir_module, t);
}

/* Move the value at `place` out of it, to be released by release_replaced. */
static void move_replaced(HIR_to_LIR_Ctx *ctx, ReplacedValue *old, IronLIR_ValueId place,
                          Iron_Type *t, Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_ValueId slot = emit_alloca_in_entry(ctx, t, "__replaced", span);
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block, "$replaced",
                                           NULL, span);
    if (!ref) return;
    IronLIR_ValueId args[2] = { place, slot };
    IronLIR_Instr *call = iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id,
                                        args, 2, NULL, span);
    if (call) call->call.self_by_addr = true;
    old->slot = slot;
    old->type = t;
    old->left = true;
}

static IronLIR_Block *begin_unless_moved(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId flag, Iron_Span span);
static void end_unless_moved(HIR_to_LIR_Ctx *ctx, IronLIR_Block *join_b, Iron_Span span);

static void release_replaced(HIR_to_LIR_Ctx *ctx, ReplacedValue *old, Iron_Span span) {
    if (old->slot == IRON_LIR_VALUE_INVALID) return;
    IronLIR_Block *join_b = old->moved != IRON_LIR_VALUE_INVALID
        ? begin_unless_moved(ctx, old->moved, span) : NULL;
    emit_owned_drop(ctx, old->slot, old->type, span);
    end_unless_moved(ctx, join_b, span);
    if (old->left && ctx->current_block && !block_is_terminated(ctx->current_block))
        emit_lifecycle_glue_call(ctx, "$replaced_end", old->slot, span);
    old->slot = IRON_LIR_VALUE_INVALID;
}

/* Conditional operands can be skipped on any evaluation, including later
 * trips around a loop. Arm the slot only after the constructor has run. */
static IronLIR_ValueId register_statement_temp(HIR_to_LIR_Ctx *ctx, Iron_Type *type,
                                                IronLIR_ValueId slot, Iron_Span span) {
    StatementTemp temp = { slot, type, IRON_LIR_VALUE_INVALID, 0 };
    if (ctx->conditional_operand) {
        Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
        temp.active = emit_alloca_in_entry(ctx, bt, "__temp_active", span);
        IronLIR_Instr *no = iron_lir_const_bool(ctx->current_func, ctx->entry_block, false, bt, span);
        insert_in_entry_before_terminator(ctx, no);
        insert_in_entry_before_terminator(ctx, iron_lir_store(ctx->current_func, ctx->entry_block,
                                                              temp.active, no->id, span));
        IronLIR_Instr *yes = iron_lir_const_bool(ctx->current_func, ctx->current_block, true, bt, span);
        iron_lir_store(ctx->current_func, ctx->current_block, temp.active, yes->id, span);
    }
    arrput(ctx->statement_temps, temp);
    return slot;
}

static IronLIR_ValueId intr_call(HIR_to_LIR_Ctx *ctx, const char *base, const char *suffix,
                                 IronLIR_ValueId *args, int argc, Iron_Type *type,
                                 bool by_addr, Iron_Span span);
static void view_handles_end(HIR_to_LIR_Ctx *ctx, ptrdiff_t first, Iron_Span span);

static void finish_statement_temp(HIR_to_LIR_Ctx *ctx, StatementTemp temp, Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_Block *next = NULL;
    if (temp.active != IRON_LIR_VALUE_INVALID) {
        Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
        IronLIR_Instr *active = iron_lir_load(ctx->current_func, ctx->current_block,
                                              temp.active, bt, span);
        IronLIR_Block *drop = new_block(ctx, make_label(ctx, "temp_drop"));
        next = new_block(ctx, make_label(ctx, "temp_done"));
        iron_lir_branch(ctx->current_func, ctx->current_block, active->id, drop->id, next->id, span);
        switch_block(ctx, drop);
        IronLIR_Instr *no = iron_lir_const_bool(ctx->current_func, drop, false, bt, span);
        iron_lir_store(ctx->current_func, drop, temp.active, no->id, span);
    }
    if (temp.view_handle != 0) {
        IronLIR_Block *blk = ctx->current_block;
        int from = blk->instr_count;
        /* (No type: the arena the view lies in, view_cell_keep_source.) */
        if (temp.type) emit_rc_release_for_type(ctx, temp.type, temp.slot, span);
        else intr_call(ctx, "$arena_unkeep", NULL, &temp.slot, 1, NULL, false, span);
        for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->view_handle = -temp.view_handle;
        return;
    }
    if (!temp.type) /* token for a map value lent through this expression */
        intr_call(ctx, "iron_list_iter_unpin", NULL, &temp.slot, 1, NULL, false, span);
    else if (type_is_rc_like(temp.type))
        emit_rc_release_for_type(ctx, temp.type, temp.slot, span);
    else
        emit_owned_drop(ctx, temp.slot, temp.type, span);
    if (next) {
        iron_lir_jump(ctx->current_func, ctx->current_block, next->id, span);
        switch_block(ctx, next);
    }
}

static void finish_statement_temps(HIR_to_LIR_Ctx *ctx, Iron_Span span) {
    while (arrlen(ctx->statement_temps))
        finish_statement_temp(ctx, arrpop(ctx->statement_temps), span);
}

static bool is_nocopy_object(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->is_nocopy;
}

/* Record a borrowed operand. A pointer receiver uses the returned slot
 * so mutations and the eventual destructor see the same temporary. */
static IronLIR_ValueId note_owned_temp(HIR_to_LIR_Ctx *ctx, TempOwned **temps,
                            IronHIR_Expr *ae, IronLIR_ValueId av, Iron_Span span) {
    Iron_Type *at = ae ? ae->type : NULL;
    if (!at || !ctx->current_block || block_is_terminated(ctx->current_block))
        return av;
    /* A string literal is interned: the runtime owns it. */
    if (ae->kind == IRON_HIR_EXPR_STRING_LIT) return av;
    if (type_is_rc_like(at)) {
        if (rc_expr_transfers_ownership(ae)) {
            TempOwned to = { av, at, false, false, false, false, NULL, false, false, false };
            arrput(*temps, to);
        }
    } else if (!iron_hir_expr_is_place(ae) && type_needs_drop(at, ctx->program)) {
        IronLIR_ValueId ts = emit_alloca_in_entry(ctx, at, "__arg_tmp", span);
        iron_lir_store(ctx->current_func, ctx->current_block, ts, av, span);
        /* A loan of a temporary lasts through the caller's full expression. */
        bool statement_lifetime = iron_type_lent_part(at) != NULL;
        TempOwned to = { ts, at, true, statement_lifetime, false, false, NULL, false, false, false };
        arrput(*temps, to);
        if (statement_lifetime)
            return register_statement_temp(ctx, at, ts, span);
    }
    return av;
}

/* The name of a list of `elem` after its Iron_List_ prefix: the list
 * helpers are Iron_List_<suffix>_<method> (iron_c_list_suffix, the
 * spelling the emitter declares the list under). */
static const char *list_elem_suffix(HIR_to_LIR_Ctx *ctx, Iron_Type *elem) {
    return iron_c_list_suffix(elem, ctx->lir_module, ctx->lir_arena);
}

static IronLIR_Instr *emit_hold_pin(HIR_to_LIR_Ctx *ctx, const char *glue, IronLIR_ValueId list,
                                    Iron_Span span);
static void release_owned_temps(HIR_to_LIR_Ctx *ctx, TempOwned **temps,
                                Iron_Span span) {
    for (int ti = 0; ti < (int)arrlen(*temps); ti++) {
        if ((*temps)[ti].statement_lifetime) continue;
        if ((*temps)[ti].guard)
            emit_hold_pin(ctx, "$lent_unguard", (*temps)[ti].value, span);
        else if ((*temps)[ti].place)
            emit_hold_pin(ctx, "$match_unhold", (*temps)[ti].value, span);
        else if ((*temps)[ti].lent)
            emit_lifecycle_glue_call(ctx, "$lent_unpin", (*temps)[ti].value, span);
        else if ((*temps)[ti].pin && !(*temps)[ti].type)   /* the token of a held map */
            intr_call(ctx, "iron_list_iter_unpin", NULL, &(*temps)[ti].value, 1, NULL, false, span);
        else if ((*temps)[ti].pin && (*temps)[ti].type->kind == IRON_TYPE_PTR)   /* of an element of a bounded vector */
            emit_hold_pin(ctx, "$hold_elem_end", (*temps)[ti].value, span);
        else if ((*temps)[ti].pin) {
            IronLIR_Instr *unpin = emit_hold_pin(ctx, "$hold_unpin", (*temps)[ti].value, span);
            if (unpin) unpin->call.pin_grows = (*temps)[ti].grows;
            if (unpin) unpin->call.pin_row = (*temps)[ti].for_callee == LENT_BY_POSITION;
        }
        else if ((*temps)[ti].is_slot) {
            IronLIR_Instr *drop = emit_drop_glue_call(ctx, (*temps)[ti].value, span);
            if (drop) drop->call.hold_for = (*temps)[ti].for_callee;
        } else if ((*temps)[ti].for_callee == KEPT_RECEIVER_HANDLE) {
            /* `value` is the read of the object the keep was given: the
             * handle it was read through is released. */
            IronLIR_ValueId rv = (*temps)[ti].value;
            IronLIR_Instr *rd = rv < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)
                                ? ctx->current_func->value_table[rv] : NULL;
            if (rd && rd->kind == IRON_LIR_PTR_LOAD && ctx->current_block &&
                !block_is_terminated(ctx->current_block)) {
                IronLIR_Instr *rel = iron_lir_rc_release(ctx->current_func, ctx->current_block,
                                                         rd->ptr_load.fp, span);
                if (rel) {
                    rel->rc_release.for_kept_receiver = true;
                    rel->rc_release.kept_read = rv;
                }
            }
        } else
            emit_rc_release_for_type(ctx, (*temps)[ti].type, (*temps)[ti].value, span);
    }
    arrfree(*temps);
}

/* ── Operands in use (#1522) ─────────────────────────────────────────────
 * The operands of an operation are evaluated in order and the operation
 * runs after the last of them. An operand that names a place is read
 * without a copy: the callee is handed the string, the handle or the list
 * header as it sits in the place. Code that runs between that read and the
 * end of the operation (a later operand that is a call, a function value
 * the callee was given) may replace the place and free what was read.
 *
 * Where that can happen the operand is kept for the operation:
 *   - a string, a function value, an object, tuple, optional or enum that
 *     may be copied implicitly: the copy a `val` binding would make (a
 *     retain for the counted parts), dropped after the operation;
 *   - a `shared` or `weak` handle: a retain, released after the operation;
 *   - a list: its buffer is pinned ($hold_pin, the pin of a `for` loop
 *     under a name of its own), so a change that would move or free the
 *     buffer panics instead; a list is never copied implicitly (E0328);
 *   - a map: pinned like one whose value a getter lends (__hash.pin).
 *   - an interface value, or an optional one: the place it was read from
 *     is held ($match_hold, the hold of a match subject, #1994) and what
 *     is released there while the operation runs is parked until its end
 *     (#2023). An interface value is never copied implicitly, and a hold
 *     needs no copy. A place that has one address is held
 *     (operand_place_has_address), and an element of a list of interface
 *     values, which has none, by its entry in the order of its list
 *     (operand_split_element, #2033).
 *     What the value owns is kept with the hold (#2032): emit_c.c copies
 *     the bytes of the place into the key and retains or pins every part
 *     from that copy (emit_ensure_iface_lent_glue), so a value that is
 *     changed where it is does not free what the callee reads.
 *     The operation is given the key, not the read of the place, where
 *     the value can lie behind a pointer (#2088): it reads the value as
 *     it was when the hold started, whatever the size of the variant.
 *   - any other value that owns memory and is not copied for a call (an
 *     object, tuple, optional, enum or fixed array that owns a list, a map
 *     or a set or holds an interface value, a set, an optional list, map or
 *     set; and, for the callee's sake, a value whose copy would run a
 *     `copy` block): what it owns is kept, not the value (#2027). The
 *     bytes the operation is given are stored in a slot and every part is
 *     retained or pinned from them ($lent_pin), and let go from the same
 *     bytes after the operation ($lent_unpin): the walk an interface value
 *     gets with its hold (#2032, emit_lent_value). Nothing is copied and
 *     no block of the program runs. A change that only releases counted
 *     parts goes on; one that frees or moves a buffer the operation may
 *     read stops the program with the pin's panic, as for a list.
 * A value with a part that is never copied in its own bytes
 * (iron_type_lent_part: a `Box`, a `nocopy` object, a lock, a channel, a
 * file) is not kept: its parameter borrows it and it is lent where it
 * lies. The variable of a `for` loop is the bytes of such a value and is
 * kept for the round all the same (round_keeps_nocopy).
 * A value whose only such part is an interface value with an implementor
 * that is or holds a `nocopy` object (iron_type_nocopy_part counts the
 * interface, iron_type_lent_part does not) is given as its bytes, and is
 * kept like any other value that holds an interface value (#2431): an
 * enum by the hold of its place, anything else by what it owns, with the
 * bytes it was read from guarded for the part the keep does not answer
 * for (#2390) and the implementors in them recorded for a method that
 * changes a `nocopy` object where it lies (#2391, emit_copy_guard_value).
 *
 * When it is not needed, each a fact of the source alone:
 *   - no later operand runs code (operand_scan: no call, no construction,
 *     only reads) and the callee is given no function value and is not one;
 *   - the place is private (place_is_private): a part of a binding of this
 *     function that owns its value, reached through no handle or pointer,
 *     that no closure shares and whose address is not taken. Nothing but
 *     this function's own code can name it, so only a later operand that
 *     itself mentions the binding can change it.
 * The pin of a list is removed later where nothing between the pin and the
 * unpin frees or calls a function that may (prune_iter_pins). */
typedef enum { HOLD_NONE, HOLD_RC, HOLD_PIN, HOLD_MAP, HOLD_COPY, HOLD_PLACE, HOLD_LENT } HoldKind;

static bool lent_parameter(const IronHIR_Func *f, int i);
static bool type_holds_declared_nocopy(const Iron_Type *t, Iron_TypeSeen *seen);
static void ask_nocopy_place(HIR_to_LIR_Ctx *ctx, const char *glue, IronLIR_ValueId pv, Iron_Type *t,
                             Iron_Span span);
static IronHIR_Expr *index_lowered(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *ix);
static IronHIR_Expr *place_indexes_lowered(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth);
static int match_subject_lists(IronHIR_Expr *e, IronHIR_Expr **out, int max);
static bool match_subject_needs_hold(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *subject);
static bool match_place_reads_only(const IronHIR_Expr *e);
static bool match_growable_list(const Iron_Type *t);

/* A function whose body is Iron code, here or in a library: not one the
 * runtime implements in C, and not a foreign one. */
static bool func_runs_program_code(const IronHIR_Func *f) {
    if (!f || f->is_extern) return false;
    if (f->is_library_decl) return true;
    return !(f->is_runtime_stub && (!f->body || f->body->stmt_count == 0));
}

/* A `Map` or a `Set`, or an optional one. */
static bool type_is_table(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           t->object.elem &&
           (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0);
}

/* A value kept by what it owns (HOLD_LENT): it owns a list or a table, or
 * holds an interface value, anywhere in it. */
static bool type_is_lent_kind(const Iron_Type *t) {
    return type_is_table(t) || iron_type_owns_list(t) || iron_type_held_interface(t);
}

static bool round_keeps_nocopy(HIR_to_LIR_Ctx *ctx, Iron_Type *t);
static HoldKind hold_kind(HIR_to_LIR_Ctx *ctx, Iron_Type *t) {
    if (!t) return HOLD_NONE;
    if (type_is_rc_like(t)) return HOLD_RC;
    if (type_is_owned_list(t)) return HOLD_PIN;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name && t->object.elem &&
        strcmp(t->object.decl->name, "Map") == 0)
        return HOLD_MAP;
    const Iron_Type *v = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    if (v && v->kind == IRON_TYPE_INTERFACE && v->interface.decl) return HOLD_PLACE;
    /* An enum whose copy makes another value (a recursive payload lives in
     * cells, a list payload is cloned): its release goes by the address of
     * the place and parks the value for a hold, as for the subject of a
     * match (#1994), which costs no clone. So does one whose payload is or
     * holds an interface value with an implementor that is or holds a
     * `nocopy` object (#2431): a payload is changed only by giving the
     * place another value (E0235), which parks this one, as for the
     * interface value itself. */
    if (t->kind == IRON_TYPE_ENUM && type_needs_drop(t, ctx->program) &&
        !iron_type_lent_part(t) && !iron_lir_copy_is_retain(ctx->lir_module, t))
        return HOLD_PLACE;
    if (!v || v->kind == IRON_TYPE_INTERFACE || v->kind == IRON_TYPE_PTR ||
        v->kind == IRON_TYPE_VIEW)
        return HOLD_NONE;
    /* A value a parameter borrows because it owns a `Box`, and that owns
     * nothing else the keep does not answer for: what it owns is kept and
     * the operation is given the kept bytes (#2319). */
    if (iron_lir_lent_by_copy(ctx->lir_module, t)) return HOLD_LENT;
    /* A value that holds a `nocopy` object, a lock, a channel or a file in
     * its own bytes is borrowed: the operation is given the address of the
     * place and reads the value where it lies. */
    if (iron_type_lent_part(t)) return HOLD_NONE;
    /* (A value whose only part that is never copied is an interface value
     * with an implementor that is or holds a `nocopy` object is given as
     * its bytes like any other value that holds an interface value, and
     * what it owns is kept below (#2431). The bytes it was read from are
     * guarded beside the keep for the part the keep does not answer for,
     * operand_lent_guarded.) */
    /* A value that is not copied for a call: a copy would clone a list or
     * a table, and an interface value is never copied implicitly. What it
     * owns is kept instead (#2027). */
    if (type_is_lent_kind(t)) return type_needs_drop(t, ctx->program) ? HOLD_LENT : HOLD_NONE;
    return type_needs_copy_fixup(t, ctx->program) ? HOLD_COPY : HOLD_NONE;
}

/* A value that is kept by what it owns although a part of it is never
 * copied: the part is an interface value with an implementor that is or
 * holds a `nocopy` object, and the value holds no such object, lock,
 * channel or file in its own bytes (#2431). An operand of this kind is
 * given as its bytes and is kept and guarded; the stage of a list goes on
 * keeping its element for the round as before (#2623). */
static bool hold_nocopy_behind_interface(HIR_to_LIR_Ctx *ctx, Iron_Type *t) {
    const Iron_Type *v = t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    if (!v || v->kind == IRON_TYPE_INTERFACE || iron_type_lent_part(t) || !iron_type_nocopy_part(t))
        return false;
    HoldKind k = hold_kind(ctx, t);
    return k == HOLD_LENT || (k == HOLD_PLACE && t->kind == IRON_TYPE_ENUM);
}

/* A value read without running code of the program: a number, a Bool, a
 * String. Comparing, adding or interpolating anything else may call a
 * method or a `copy` block. */
static bool type_is_plain_value(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                 t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_NULL);
}

typedef struct {
    IronHIR_VarId root;   /* the binding looked for, or IRON_HIR_VAR_INVALID */
    bool runs;            /* evaluating the expression may run code that changes a place */
    bool mentions;        /* the expression names `root` */
    HIR_to_LIR_Ctx *ctx;
    bool copies;          /* asked for an operand of a call: a read of a value
                           * whose copy runs a block counts as running code.
                           * Not set by the order rules of `try`, which ask
                           * about evaluating the expression, not copying it. */
    bool any_write;       /* a write of a number in the binding counts as well */
} OperandScan;

/* `s.byte_at(i)`, `s.contains(t)`: a method of String that the runtime
 * implements, given only numbers, Booleans and strings. It reads values
 * and runs no code of the program. A method a `patch object String` adds
 * has a body and is not one of these. */
static bool string_method_reads_values(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    const Iron_Type *rt = e->method_call.object ? e->method_call.object->type : NULL;
    if (!ctx || !ctx->hir || !rt || rt->kind != IRON_TYPE_STRING || !e->method_call.method)
        return false;
    for (int i = 0; i < e->method_call.arg_count; i++)
        if (!e->method_call.args[i] || !type_is_plain_value(e->method_call.args[i]->type))
            return false;
    ptrdiff_t ci = shgeti(ctx->string_stub_cache, e->method_call.method);
    if (ci >= 0) return ctx->string_stub_cache[ci].value;
    char name[160];
    int len = snprintf(name, sizeof(name), "string_%s", e->method_call.method);
    bool stub = false;
    if (len > 0 && len < (int)sizeof(name)) {
        for (int fi = 0; fi < ctx->hir->func_count; fi++) {
            IronHIR_Func *tf = ctx->hir->funcs[fi];
            if (!tf || !tf->name || strcmp(tf->name, name) != 0) continue;
            stub = tf->is_runtime_stub && !tf->is_extern;
            break;
        }
    }
    shput(ctx->string_stub_cache, e->method_call.method, stub);
    return stub;
}

/* `m.get(k)`, `m.has(k)`, `m.len()` on a Map or a Set whose key is a
 * number, a Bool or a String, where the result is a number or a Bool: the
 * runtime hashes and compares the key itself and copies a plain result, so
 * no code of the program runs. */
static bool hash_method_reads_values(const IronHIR_Expr *e) {
    const Iron_Type *rt = e->method_call.object ? e->method_call.object->type : NULL;
    if (rt && rt->kind == IRON_TYPE_RC) rt = rt->rc.inner;
    const char *m = e->method_call.method;
    if (!rt || rt->kind != IRON_TYPE_OBJECT || !rt->object.decl || !rt->object.decl->name || !m)
        return false;
    if (strcmp(rt->object.decl->name, "Map") != 0 && strcmp(rt->object.decl->name, "Set") != 0)
        return false;
    if (strcmp(m, "get") != 0 && strcmp(m, "has") != 0 && strcmp(m, "len") != 0 &&
        strcmp(m, "is_empty") != 0)
        return false;
    if (!type_is_plain_value(rt->object.elem) || !e->type ||
        !(iron_type_is_numeric(e->type) || e->type->kind == IRON_TYPE_BOOL))
        return false;
    for (int i = 0; i < e->method_call.arg_count; i++)
        if (!e->method_call.args[i] || !type_is_plain_value(e->method_call.args[i]->type))
            return false;
    return true;
}

static void operand_scan(const IronHIR_Expr *e, OperandScan *s, int depth);

/* Whether a write through a value of type `t` can free a part of a list
 * the function names another way: a writable view of elements that own
 * memory or are kept in some way (a `shared` handle is released by the
 * write and is no value that "needs a drop"), or, with `any_write`, of
 * any elements. */
static bool type_is_freeing_view(HIR_to_LIR_Ctx *ctx, const Iron_Type *t, bool any_write) {
    return t && t->kind == IRON_TYPE_VIEW && t->view.is_mut &&
           (any_write || type_needs_drop(t->view.elem, ctx->program) ||
            hold_kind(ctx, t->view.elem) != HOLD_NONE);
}

/* Whether operand `e` hands the operation such a view (#2426): it is one,
 * or it is a lambda that captures one. A view lives in no field, no list
 * and no function value bound to a name (E0369), so these are the two
 * ways one reaches a callee. */
static bool operand_gives_view(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e, bool any_write) {
    if (!e) return false;
    if (type_is_freeing_view(ctx, e->type, any_write)) return true;
    if (e->kind != IRON_HIR_EXPR_CLOSURE || !e->closure.capture_var_ids) return false;
    for (int i = 0; i < e->closure.capture_count; i++) {
        IronHIR_VarId vid = e->closure.capture_var_ids[i];
        if (vid != IRON_HIR_VAR_INVALID && (ptrdiff_t)vid < arrlen(ctx->hir->name_table) &&
            type_is_freeing_view(ctx, ctx->hir->name_table[vid].type, any_write))
            return true;
    }
    return false;
}

/* Whether the place `e` lies in an element of such a view: `m[0]`,
 * `m[0].items`, `m[i].rows[j]`. */
static bool place_through_view(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e, bool any_write) {
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) {
            if (e->index.array && type_is_freeing_view(ctx, e->index.array->type, any_write)) return true;
            e = e->index.array;
        } else return false;
    }
    return false;
}

/* Whether the array of fixed size or bounded vector `arr`, which an index
 * or the bounds of a slice `ops` work in, is to be read after them
 * (#2899). Such an array keeps its elements in itself, so a read of it is
 * a copy of its elements, bit for bit: read before an index that runs
 * code, it was the array as it was, and an element the index replaced
 * (and freed) was then taken out of that copy. A list keeps its elements
 * elsewhere and is held while its index runs instead (#1522). Only where
 * an operand may run code, and for a place reached from a binding by
 * fields, elements of lists, arrays and views, and what a test found in a
 * binding or a field (cast_reads_narrowed_place); inline_array_place_after
 * makes its computed indexes bindings first.
 *
 * With `any_list` the question is asked for the target of a store, and a
 * list counts as well (#2892): the store is given the place, as a method
 * that changes its receiver is, so the place is found when the index and
 * the value have run and the store goes where they left it. */
static bool cast_reads_narrowed_place(const IronHIR_Expr *e);
static bool inline_array_read_after(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *arr,
                                    const IronHIR_Expr *const *ops, int n, bool any_list) {
    const Iron_Type *t = arr ? arr->type : NULL;
    if (!t || t->kind != IRON_TYPE_ARRAY) return false;
    if (!any_list && !(t->array.size >= 0 || t->array.is_bounded)) return false;
    const IronHIR_Expr *e = arr;
    for (int depth = 0; e && e->kind != IRON_HIR_EXPR_IDENT; depth++) {
        if (depth >= 32) return false;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX && e->index.array && e->index.array->type &&
                   (e->index.array->type->kind == IRON_TYPE_ARRAY ||
                    e->index.array->type->kind == IRON_TYPE_VIEW) && e->index.index) {
            /* An element of a view with no name (`xs.view()[0].tags[f()]`):
             * the view is made here, before the index runs, and what it
             * names is read after (#2999). */
            if (!any_list && e->index.array->type->kind == IRON_TYPE_VIEW &&
                e->index.array->kind == IRON_HIR_EXPR_METHOD_CALL)
                break;
            e = e->index.array;
        } else if (cast_reads_narrowed_place(e)) {
            e = e->cast.value;
        } else {
            return false;
        }
    }
    if (!e) return false;
    OperandScan s = { IRON_HIR_VAR_INVALID, false, false, ctx, false, false };
    for (int i = 0; i < n; i++) operand_scan(ops[i], &s, 0);
    return s.runs;
}

/* Whether `e` is a binding or a field read as what a test found in it: the
 * value of an optional after a null check, the implementor (or the other
 * interface) of an interface value after a type test. The lowering of the
 * name writes this cast around the place (hir_lower.c, IRON_NODE_IDENT and
 * IRON_NODE_FIELD_ACCESS); the value lies in the place, so a path goes
 * through it as through a field (#2997). A cast that makes a value (an
 * object given as an interface, a number converted) is none. */
static bool cast_reads_narrowed_place(const IronHIR_Expr *e) {
    const IronHIR_Expr *in = e && e->kind == IRON_HIR_EXPR_CAST ? e->cast.value : NULL;
    if (!in || !in->type || !e->type) return false;
    if (in->kind != IRON_HIR_EXPR_IDENT && in->kind != IRON_HIR_EXPR_FIELD_ACCESS) return false;
    const Iron_Type *from = in->type;
    if (from->kind == IRON_TYPE_NULLABLE) {
        from = from->nullable.inner;
        if (from && iron_type_equals(from, e->type)) return true;
    }
    return from && from->kind == IRON_TYPE_INTERFACE &&
           (e->type->kind == IRON_TYPE_OBJECT || e->type->kind == IRON_TYPE_INTERFACE);
}

static IronHIR_Expr *match_index_binding(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *ix);

/* The place `e` of inline_array_read_after with every index on the way to
 * it that is not a literal evaluated here, once, into a binding of its
 * own, innermost first, so that it is a place that only reads: `m[k()]` of
 * `m[k()][f()]` runs `k` before `f`, as written, and `m` is read at that
 * index after `f`; in `m[k][f()]` the `k` read is the one before `f` ran.
 * The binding at the root, and the fields and elements on the way, are
 * read after. NULL when the block ended while an index was evaluated. */
static IronHIR_Expr *inline_array_place_after(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 32 || e->kind == IRON_HIR_EXPR_IDENT) return e;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *inner = inline_array_place_after(ctx, e->field_access.object, depth + 1);
        if (!inner) return NULL;
        if (inner == e->field_access.object) return e;
        return iron_hir_expr_field_access(ctx->hir, inner, e->field_access.field, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_CAST) {
        IronHIR_Expr *inner = inline_array_place_after(ctx, e->cast.value, depth + 1);
        if (!inner) return NULL;
        if (inner == e->cast.value) return e;
        return iron_hir_expr_cast(ctx->hir, inner, e->cast.target_type, e->span);
    }
    /* An element: inline_array_read_after let nothing else through. */
    IronHIR_Expr *of = e->index.array;
    IronHIR_Expr *inner;
    if (of->kind == IRON_HIR_EXPR_METHOD_CALL && of->type && of->type->kind == IRON_TYPE_VIEW) {
        /* A view with no name is a buffer and a length: a binding of its
         * own names it. */
        IronLIR_ValueId vv = lower_expr(ctx, of);
        if (vv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return NULL;
        IronHIR_VarId vid = iron_hir_alloc_var(ctx->hir, "__view_at", of->type, false);
        hmput(ctx->val_binding_map, vid, vv);
        inner = iron_hir_expr_ident(ctx->hir, vid, iron_hir_var_name(ctx->hir, vid), of->type, of->span);
    } else {
        inner = inline_array_place_after(ctx, of, depth + 1);
    }
    if (!inner) return NULL;
    IronHIR_Expr *ix = e->index.index;
    if (ix->kind != IRON_HIR_EXPR_INT_LIT && !(ix = match_index_binding(ctx, ix))) return NULL;
    if (inner == e->index.array && ix == e->index.index) return e;
    IronHIR_Expr *copy = iron_hir_expr_index(ctx->hir, inner, ix, e->type, e->span);
    *copy = *e;
    copy->index.array = inner;
    copy->index.index = ix;
    return copy;
}

static int operand_needs_hold(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                               bool unknown_code, const bool *by_addr, bool callee_runs);

/* The array and the index of `xs.get(i)` and `xs.get_unchecked(i)` where
 * they are lowered to the element read `xs[i]` is, kept as the subscript
 * keeps them (#2892): an array of fixed size or a bounded vector is read
 * after an index that runs code, and a list read from a place is pinned
 * while its index runs (`*pinned`, to be ended by the caller once the
 * element is read). */
static void lower_get_operands(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *obj, IronHIR_Expr *ix,
                               IronLIR_ValueId *arr, IronLIR_ValueId *idx, bool *pinned,
                               Iron_Span span) {
    *pinned = false;
    const IronHIR_Expr *after_ops[1] = { ix };
    IronHIR_Expr *place = inline_array_read_after(ctx, obj, after_ops, 1, false)
                          ? inline_array_place_after(ctx, obj, 0) : NULL;
    if (place) {
        *idx = lower_expr(ctx, ix);
        *arr = lower_expr(ctx, place);
        return;
    }
    *arr = lower_expr(ctx, obj);
    IronHIR_Expr *iops[2] = { obj, ix };
    *pinned = obj && type_is_owned_list(obj->type) &&
              operand_needs_hold(ctx, iops, 2, 0, false, NULL, false) &&
              emit_hold_pin(ctx, "$hold_pin", *arr, span) != NULL;
    *idx = lower_expr(ctx, ix);
}

/* The target of a store `obj[ix] = value` (an element assignment, `set`,
 * `set_unchecked`) that is found after its index and its value have run
 * (#2892): `obj` with the indexes on the way to it evaluated here, in the
 * order they are written, and NULL when the target is found where it is
 * written, as before. The store is given the place, not a value: found
 * before an index that replaced the element the list lies in, it was the
 * list that was freed, and the store wrote there. Found after, it is the
 * list the index left, which is what a method that changes its receiver
 * is given (`xs.push(f(xs))`) and what a compound assignment writes
 * (`xs[f()] += 1` evaluates `f()` first). `*failed` when the block ended
 * while an index on the way was evaluated. */
static IronHIR_Expr *store_target_after(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *obj, IronHIR_Expr *ix,
                                        IronHIR_Expr *value, bool *failed) {
    *failed = false;
    const IronHIR_Expr *ops[2] = { ix, value };
    if (!inline_array_read_after(ctx, obj, ops, 2, true)) return NULL;
    IronHIR_Expr *place = inline_array_place_after(ctx, obj, 0);
    if (!place) *failed = true;
    return place;
}

/* A read that ends in a number or a Bool (`p.count`, `xs[i].price`,
 * `xs.len()`): naming the binding this way hands nobody the binding, so it
 * is no mention. The index expressions on the way are scanned as usual. */
static void operand_scan_plain_read(const IronHIR_Expr *e, OperandScan *s, int depth) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) {
            operand_scan(e->index.index, s, depth + 1);
            e = e->index.array;
        } else break;
    }
    if (e && e->kind != IRON_HIR_EXPR_IDENT) operand_scan(e, s, depth + 1);
}

static bool type_is_number_or_bool(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL);
}

static void operand_scan(const IronHIR_Expr *e, OperandScan *s, int depth) {
    if (!e) return;
    if (depth > 256) { s->runs = s->mentions = true; return; }
    if ((e->kind == IRON_HIR_EXPR_FIELD_ACCESS || e->kind == IRON_HIR_EXPR_INDEX) &&
        type_is_number_or_bool(e->type)) {
        operand_scan_plain_read(e, s, depth);
        return;
    }
    /* A value read from a place may be copied for the operation (an
     * argument a built-in stores, `xs.push(d)`), and the copy of a value
     * whose type has a `copy` block, or holds one that has, runs that
     * block (#2009). */
    if ((e->kind == IRON_HIR_EXPR_IDENT || e->kind == IRON_HIR_EXPR_FIELD_ACCESS ||
         e->kind == IRON_HIR_EXPR_INDEX) && s->copies && e->type && s->ctx &&
        iron_lir_copy_runs_code(s->ctx->lir_module, e->type))
        s->runs = true;
    /* A writable view is a way to the list it is a view of, which this
     * scan does not name: the binding may be that list (#2426). A view of
     * elements that own nothing frees nothing by a write. */
    if (s->root != IRON_HIR_VAR_INVALID && type_is_freeing_view(s->ctx, e->type, s->any_write))
        s->mentions = true;
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_INT_LIT: case IRON_HIR_EXPR_FLOAT_LIT: case IRON_HIR_EXPR_STRING_LIT:
    case IRON_HIR_EXPR_BOOL_LIT: case IRON_HIR_EXPR_NULL_LIT: case IRON_HIR_EXPR_FUNC_REF:
        return;
    case IRON_HIR_EXPR_IDENT:
        if (s->root != IRON_HIR_VAR_INVALID && e->ident.var_id == s->root) s->mentions = true;
        return;
    case IRON_HIR_EXPR_FIELD_ACCESS:
        operand_scan(e->field_access.object, s, depth + 1);
        return;
    case IRON_HIR_EXPR_INDEX:
        operand_scan(e->index.array, s, depth + 1);
        operand_scan(e->index.index, s, depth + 1);
        return;
    case IRON_HIR_EXPR_CAST:
        operand_scan(e->cast.value, s, depth + 1);
        return;
    case IRON_HIR_EXPR_IS_NULL: case IRON_HIR_EXPR_IS_NOT_NULL:
        operand_scan(e->null_check.value, s, depth + 1);
        return;
    case IRON_HIR_EXPR_IS:
        operand_scan(e->is_check.value, s, depth + 1);
        return;
    case IRON_HIR_EXPR_UNOP:
        if (!type_is_plain_value(e->unop.operand ? e->unop.operand->type : NULL)) s->runs = true;
        operand_scan(e->unop.operand, s, depth + 1);
        return;
    case IRON_HIR_EXPR_BINOP:
        if (!type_is_plain_value(e->binop.left ? e->binop.left->type : NULL) ||
            !type_is_plain_value(e->binop.right ? e->binop.right->type : NULL))
            s->runs = true;
        operand_scan(e->binop.left, s, depth + 1);
        operand_scan(e->binop.right, s, depth + 1);
        return;
    case IRON_HIR_EXPR_INTERP_STRING:
        for (int i = 0; i < e->interp_string.part_count; i++) {
            const IronHIR_Expr *pe = e->interp_string.parts[i];
            if (pe && !type_is_plain_value(pe->type)) s->runs = true;
            operand_scan(pe, s, depth + 1);
        }
        return;
    case IRON_HIR_EXPR_CLOSURE:
        /* Making a function value runs nothing; the callee may run it
         * (operand_needs_hold looks at the types of the operands). A
         * writable view it captures may be of the binding (#2426). */
        for (int i = 0; i < e->closure.capture_count; i++)
            if (s->root != IRON_HIR_VAR_INVALID && e->closure.capture_var_ids &&
                e->closure.capture_var_ids[i] == s->root)
                s->mentions = true;
        if (s->root != IRON_HIR_VAR_INVALID && operand_gives_view(s->ctx, e, s->any_write))
            s->mentions = true;
        return;
    case IRON_HIR_EXPR_CALL: {
        /* `len(xs)` reads a count. */
        bool len = e->call.callee && e->call.callee->kind == IRON_HIR_EXPR_FUNC_REF &&
                   e->call.callee->func_ref.func_name &&
                   strcmp(e->call.callee->func_ref.func_name, "len") == 0 &&
                   e->call.arg_count == 1 && e->call.args[0] && e->call.args[0]->type &&
                   (e->call.args[0]->type->kind == IRON_TYPE_ARRAY ||
                    e->call.args[0]->type->kind == IRON_TYPE_STRING);
        if (len) { operand_scan_plain_read(e->call.args[0], s, depth); return; }
        s->runs = true;
        operand_scan(e->call.callee, s, depth + 1);
        for (int i = 0; i < e->call.arg_count; i++) operand_scan(e->call.args[i], s, depth + 1);
        return;
    }
    case IRON_HIR_EXPR_METHOD_CALL: {
        /* `xs.len()`, `s.len()`, `xs.is_empty()` read a count. */
        const Iron_Type *rt = e->method_call.object ? e->method_call.object->type : NULL;
        bool count = e->method_call.method && e->method_call.arg_count == 0 && rt &&
                     (rt->kind == IRON_TYPE_ARRAY || rt->kind == IRON_TYPE_STRING) &&
                     (strcmp(e->method_call.method, "len") == 0 ||
                      strcmp(e->method_call.method, "is_empty") == 0);
        if (count) { operand_scan_plain_read(e->method_call.object, s, depth); return; }
        if (!string_method_reads_values(s->ctx, e) && !hash_method_reads_values(e)) s->runs = true;
        operand_scan(e->method_call.object, s, depth + 1);
        for (int i = 0; i < e->method_call.arg_count; i++)
            operand_scan(e->method_call.args[i], s, depth + 1);
        return;
    }
    case IRON_HIR_EXPR_CONSTRUCT:
        s->runs = true;
        for (int i = 0; i < e->construct.field_count; i++)
            operand_scan(e->construct.field_values[i], s, depth + 1);
        return;
    case IRON_HIR_EXPR_ARRAY_LIT:
        s->runs = true;
        for (int i = 0; i < e->array_lit.element_count; i++)
            operand_scan(e->array_lit.elements[i], s, depth + 1);
        return;
    case IRON_HIR_EXPR_ENUM_CONSTRUCT:
        s->runs = true;
        for (int i = 0; i < e->enum_construct.arg_count; i++)
            operand_scan(e->enum_construct.args[i], s, depth + 1);
        return;
    case IRON_HIR_EXPR_RC:
        s->runs = true;
        operand_scan(e->rc.inner, s, depth + 1);
        return;
    case IRON_HIR_EXPR_HEAP:
        s->runs = true;
        operand_scan(e->heap.inner, s, depth + 1);
        return;
    default:
        /* Anything else is taken to run code and to name every binding. */
        s->runs = s->mentions = true;
        return;
    }
}

/* The place a `for` variable, or a part of it, was copied from (#2136).
 * The variable of `for t in ts` is the bytes of the element, copied
 * without a retain, so what it owns is released where the element is: a
 * keep taken on the variable keeps nothing. Where an operand or the
 * subject of a match is such a variable, or a part of it reached through
 * fields and elements only, the keep is decided for and taken on the
 * element, `ts[i]` with the loop's own list and index, as if the program
 * had written that. `e` itself when it is no such place, or when the loop
 * has no element to name (for_element_note). */
static IronHIR_Expr *for_element_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    for (int round = 0; e && round < 8; round++) {
        IronHIR_Expr *steps[64];
        int n = 0;
        IronHIR_Expr *r = e;
        while (r && n < 64) {
            const IronHIR_Expr *base = NULL;
            if (r->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
                base = r->field_access.object;
                if (!base || !base->type ||
                    (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                    return e;
            } else if (r->kind == IRON_HIR_EXPR_INDEX) {
                base = r->index.array;
                if (!base || !base->type || base->type->kind != IRON_TYPE_ARRAY) return e;
            } else {
                break;
            }
            steps[n++] = r;
            r = (IronHIR_Expr *)base;
        }
        if (!r || r->kind != IRON_HIR_EXPR_IDENT || r->ident.var_id == IRON_HIR_VAR_INVALID) return e;
        ptrdiff_t fi = hmgeti(ctx->for_elements, r->ident.var_id);
        /* Inside a lambda the variable is a capture: the loop's list and
         * counter are values of the function that has the loop. */
        if (fi < 0 || ctx->for_elements[fi].value.func != ctx->current_func) return e;
        IronHIR_Expr *place = ctx->for_elements[fi].value.place;
        for (int k = n - 1; k >= 0; k--) {
            IronHIR_Expr *st = steps[k];
            place = st->kind == IRON_HIR_EXPR_FIELD_ACCESS
                  ? iron_hir_expr_field_access(ctx->hir, place, st->field_access.field, st->type, st->span)
                  : iron_hir_expr_index(ctx->hir, place, st->index.index, st->type, st->span);
        }
        e = place;      /* the list of the loop may itself lie in an outer loop's variable */
    }
    return e;
}

/* The keep of the round (its number, or -1 for one that has none and is
 * never taken out) when `e` is a `for` variable of this function that is
 * kept for the round (keep_for_round), or a part of one reached through
 * fields and elements: what it owns lives until the round ends, whatever
 * its element holds by now. 0 otherwise. */
static int for_variable_kept(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else break;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT || e->ident.var_id == IRON_HIR_VAR_INVALID) return 0;
    ptrdiff_t fi = hmgeti(ctx->for_elements, e->ident.var_id);
    return fi >= 0 && ctx->for_elements[fi].value.func == ctx->current_func
           ? ctx->for_elements[fi].value.kept : 0;
}

/* Note the element the variable `vid` of a `for` loop is a copy of:
 * `source[index]`, where `index` is a binding made here for the loop's
 * counter (`idx_alloca`) and the list is
 *   - `source` itself when it is private to the function
 *     (place_is_private): nothing but a statement that names it can
 *     change it, and the element is then private as well;
 *   - else, for a list that grows, the list value the loop took when it
 *     started (`list_val`), which is the buffer the loop reads and has
 *     pinned (`pinned`), whatever `source` names by now. A hold of the
 *     element pins that list no second time (hold_subject_lists);
 *   - else, for a fixed array or a bounded vector, which the loop reads
 *     from a copy of its own, `source` read again where that only reads.
 * Nothing is noted for a loop over a temporary, which is the loop's own,
 * over a view, or over an array that cannot be read again. */
static bool place_is_private(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e, IronHIR_VarId *root);
static void for_element_note(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, IronHIR_Expr *source,
                             IronLIR_ValueId list_val, IronLIR_ValueId idx_alloca, bool own,
                             bool pinned, Iron_Span span) {
    Iron_Type *lt = source ? source->type : NULL;
    if (own || !lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem ||
        list_val == IRON_LIR_VALUE_INVALID || idx_alloca == IRON_LIR_VALUE_INVALID ||
        !iron_hir_expr_is_place(source))
        return;
    IronHIR_Expr *list = NULL;
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    IronHIR_Expr *whole = for_element_place(ctx, source);
    if (whole == source && place_is_private(ctx, source, &root)) {
        list = source;
    } else if (lt->array.size < 0 && !lt->array.is_bounded) {
        if (!pinned) return;
        IronHIR_VarId lv = iron_hir_alloc_var(ctx->hir, "__for_list", lt, false);
        hmput(ctx->val_binding_map, lv, list_val);
        list = iron_hir_expr_ident(ctx->hir, lv, iron_hir_var_name(ctx->hir, lv), lt, span);
    } else if (match_place_reads_only(source)) {
        list = source;
    }
    if (!list) return;
    if (pinned) hmput(ctx->for_lists, (const IronHIR_Expr *)list, 1);
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    IronHIR_VarId iv = iron_hir_alloc_var(ctx->hir, "__for_at", int_type, false);
    hmput(ctx->var_alloca_map, iv, idx_alloca);
    IronHIR_Expr *ix = iron_hir_expr_ident(ctx->hir, iv, iron_hir_var_name(ctx->hir, iv), int_type, span);
    struct ForElement fe = { iron_hir_expr_index(ctx->hir, list, ix, lt->array.elem, span),
                             ctx->current_func, 0 };
    hmput(ctx->for_elements, vid, fe);
}

/* The lists to pin for a hold of a place (match_subject_lists), without
 * the list of a `for` loop that the place is an element of: the loop has
 * that list pinned for the whole of its body. */
static int hold_subject_lists(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, IronHIR_Expr **out, int max) {
    int n = match_subject_lists(e, out, max), kept = 0;
    for (int i = 0; i < n; i++) {
        if (hmgeti(ctx->for_lists, (const IronHIR_Expr *)out[i]) >= 0) continue;
        out[kept++] = out[i];
    }
    return kept;
}

/* Whether the place `e` is a part of a binding of this function that only
 * this function's own code can reach: the binding owns its value (a `val`
 * or `var` with a value of its own, a parameter taken by value), no
 * closure shares it, its address is not taken, and the path to the part
 * goes through fields and elements only, never through a handle, a
 * pointer or a view. `*root` is the binding. */
static bool place_is_private(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e, IronHIR_VarId *root) {
    for (int guard = 0; e && guard < 256; guard++) {
        const IronHIR_Expr *base = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return false;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            base = e->index.array;
            if (!base || !base->type || base->type->kind != IRON_TYPE_ARRAY) return false;
        } else if (e->kind == IRON_HIR_EXPR_CAST) {
            base = e->cast.value;
            const Iron_Type *bt = base ? base->type : NULL;
            if (bt && bt->kind == IRON_TYPE_NULLABLE) bt = bt->nullable.inner;
            if (!bt || bt->kind == IRON_TYPE_PTR || bt->kind == IRON_TYPE_RC ||
                bt->kind == IRON_TYPE_WEAK_RC || bt->kind == IRON_TYPE_VIEW)
                return false;
        } else {
            break;
        }
        e = base;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return false;
    IronHIR_VarId vid = e->ident.var_id;
    if (vid == IRON_HIR_VAR_INVALID || (ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
    if (hmgeti(ctx->owned_vars, vid) < 0) return false;
    if (ctx->hir->name_table[vid].is_boxed || ctx->hir->name_table[vid].needs_storage ||
        var_is_capture(ctx, vid) || hmgeti(ctx->loop_vars, vid) >= 0 ||
        hmgeti(ctx->var_param_ids, vid) >= 0)
        return false;
    /* A `heap` or arena binding has the type of its value and is a handle. */
    ptrdiff_t ai = hmgeti(ctx->var_alloca_map, vid);
    ptrdiff_t vi = hmgeti(ctx->val_binding_map, vid);
    IronLIR_ValueId def = ai >= 0 ? ctx->var_alloca_map[ai].value
                        : vi >= 0 ? ctx->val_binding_map[vi].value : IRON_LIR_VALUE_INVALID;
    if (def != IRON_LIR_VALUE_INVALID && def < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)) {
        IronLIR_Instr *in = ctx->current_func->value_table[def];
        Iron_Type *st = in && in->kind == IRON_LIR_ALLOCA ? in->alloca.alloc_type : in ? in->type : NULL;
        if (in && (in->kind == IRON_LIR_HEAP_ALLOC || in->kind == IRON_LIR_ARENA_ALLOC)) return false;
        if (st && st->kind == IRON_TYPE_PTR && e->type && e->type->kind != IRON_TYPE_PTR) return false;
    }
    *root = vid;
    return true;
}

/* Whether the place `e` is a parameter of this function that its caller
 * keeps by what it owns (HOLD_LENT, #2027), or a part of it reached through
 * fields only. The function is lent the bytes of the caller's place, and
 * the caller keeps every part those bytes own for the whole call wherever
 * the function may change a place that is not its own (the callee's-sake
 * rule of operand_needs_hold_for), as it holds the place of an enum
 * parameter for the call (#2050). A value of this kind read from such a
 * parameter owns a subset of those parts: handing it on to another function
 * needs no second keep, which a function that hands its parameter down a
 * recursion would pay at every level. Like a private place it is still
 * kept beside a later operand that runs code and names the binding.
 *
 * Not the parameter of a function value (a lambda): a built-in stage over
 * a list of the caller's own (`forEach`, `map`; lower_list_stage_loop for
 * the others) runs it with no call of the program and keeps nothing. Not
 * `self`, and not a path through an element, a handle or a pointer: the
 * caller's walk does not go into the elements of a list. `*root` is the
 * binding. */
static bool place_is_kept_parameter(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e, IronHIR_VarId *root) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind != IRON_HIR_EXPR_FIELD_ACCESS) break;
        const IronHIR_Expr *base = e->field_access.object;
        if (!base || !base->type ||
            (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
            return false;
        e = base;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return false;
    IronHIR_VarId vid = e->ident.var_id;
    if (vid == IRON_HIR_VAR_INVALID || (ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
    if (hmgeti(ctx->lent_params, vid) < 0) return false;
    if (ctx->hir->name_table[vid].is_boxed || ctx->hir->name_table[vid].needs_storage ||
        var_is_capture(ctx, vid) || hmgeti(ctx->loop_vars, vid) >= 0 ||
        hmgeti(ctx->var_param_ids, vid) >= 0)
        return false;
    *root = vid;
    return true;
}

/* Whether changing place `b` can end what was read from place `a`: one of
 * them may lie inside the other. Not when one is private to this function
 * and the other is not or has another root, and not when both go down
 * from the same binding through different fields. */
static bool places_may_overlap(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *a, const IronHIR_Expr *b) {
    IronHIR_VarId ra = IRON_HIR_VAR_INVALID, rb = IRON_HIR_VAR_INVALID;
    bool pa = place_is_private(ctx, a, &ra), pb = place_is_private(ctx, b, &rb);
    if (pa != pb) return false;
    if (pa && ra != rb) return false;
    /* The field steps of each, from the root down, up to the first step
     * that is not a field. */
    const char *fa[32], *fb[32];
    int na = 0, nb = 0;
    const IronHIR_Expr *roots[2] = { a, b };
    for (int k = 0; k < 2; k++) {
        const char **f = k == 0 ? fa : fb;
        int n = 0;
        const IronHIR_Expr *e = roots[k];
        while (e && (e->kind == IRON_HIR_EXPR_FIELD_ACCESS || e->kind == IRON_HIR_EXPR_INDEX ||
                     e->kind == IRON_HIR_EXPR_CAST)) {
            if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
                if (n >= 32) return true;
                const Iron_Type *bt = e->field_access.object ? e->field_access.object->type : NULL;
                /* A field reached through a handle or a pointer starts
                 * over: what is above it is another object. */
                if (!bt || (bt->kind != IRON_TYPE_OBJECT && bt->kind != IRON_TYPE_TUPLE)) n = 0;
                else f[n++] = e->field_access.field;
                e = e->field_access.object;
            } else {
                n = 0;      /* the steps below an element or a cast do not count */
                e = e->kind == IRON_HIR_EXPR_INDEX ? e->index.array : e->cast.value;
            }
        }
        roots[k] = e;
        if (k == 0) na = n; else nb = n;
    }
    if (!roots[0] || !roots[1] || roots[0]->kind != IRON_HIR_EXPR_IDENT ||
        roots[1]->kind != IRON_HIR_EXPR_IDENT)
        return true;
    if (roots[0]->ident.var_id != roots[1]->ident.var_id) return true;   /* two references */
    if (roots[0]->ident.var_id == IRON_HIR_VAR_INVALID &&
        (!roots[0]->ident.name || !roots[1]->ident.name ||
         strcmp(roots[0]->ident.name, roots[1]->ident.name) != 0))
        return true;
    /* fa / fb are innermost first: compare from the root's side. */
    for (int k = 1; k <= na && k <= nb; k++) {
        const char *x = fa[na - k], *y = fb[nb - k];
        if (x && y && strcmp(x, y) != 0) return false;
    }
    return true;
}

static bool type_gives_function(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

/* Whether an operand names a place whose value is released at one address,
 * the address the generated code can take of it: a binding, a field of
 * one (through a handle or a pointer as well), an element of a fixed
 * array or of a list that keeps whole elements. Not an element of a list
 * of interface values, which is kept in a column for each type and
 * released there, not a converted place, and not what a getter lends. An
 * optional binding narrowed by a null check is the binding
 * (narrowed_optional_binding), and an optional field narrowed by one is
 * the field (#2336): the value in it is released at the address of the
 * optional, which is the address of its value. */
static bool operand_place_has_address(const IronHIR_Expr *e);
static const IronHIR_Expr *narrowed_optional_binding(const IronHIR_Expr *e) {
    const IronHIR_Expr *in = e && e->kind == IRON_HIR_EXPR_CAST ? e->cast.value : NULL;
    if (!in || !in->type || !e->type ||
        in->type->kind != IRON_TYPE_NULLABLE || !iron_type_equals(in->type->nullable.inner, e->type))
        return NULL;
    if (in->kind == IRON_HIR_EXPR_IDENT) return in;
    /* A field of something that has one address (a binding, a field, an
     * element of a list that keeps whole elements). */
    return in->kind == IRON_HIR_EXPR_FIELD_ACCESS && operand_place_has_address(in) ? in : NULL;
}

static bool operand_place_has_address(const IronHIR_Expr *e) {
    if (narrowed_optional_binding(e)) return true;
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_CAST && e->cast.value && e->cast.value->type &&
                   e->cast.value->type->kind == IRON_TYPE_NULLABLE &&
                   iron_type_equals(e->cast.value->type->nullable.inner, e->type)) {
            /* The value of an optional narrowed by a null check, on the way
             * to a field of it (`self.a.t` where `a` is an `A?`): the value
             * is at the address of the optional. */
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_CAST && e->type && e->type->kind == IRON_TYPE_OBJECT &&
                   e->cast.value && e->cast.value->kind == IRON_HIR_EXPR_FIELD_ACCESS &&
                   e->cast.value->type &&
                   (e->cast.value->type->kind == IRON_TYPE_INTERFACE ||
                    (e->cast.value->type->kind == IRON_TYPE_NULLABLE &&
                     e->cast.value->type->nullable.inner &&
                     e->cast.value->type->nullable.inner->kind == IRON_TYPE_INTERFACE))) {
            /* The implementor of an interface value that an `is` test
             * narrowed, on the way to a part of it (`self.shape.inner`
             * where `shape` is a `Shape` found to be a `Sq`, #2849): the
             * part is released where the interface value keeps the
             * implementor, at one address for as long as the value is
             * there. Only a path of fields: a binding read as an
             * implementor is the binding of an arm of a type match, which
             * is lent what it owns (#2397), or a local nothing else
             * reaches. */
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY || !at->array.elem) return false;
            if (at->array.elem->kind == IRON_TYPE_INTERFACE && at->array.size < 0 &&
                !at->array.is_bounded)
                return false;
            e = e->index.array;
        } else {
            return false;
        }
    }
    return false;
}

/* Whether operand `e` is an element of a growable list of interface
 * values that can be held (#2033). Such a list keeps a column for each
 * implementor and an order of entries that say where each element is: the
 * element has no one address, and its replacement releases it in its
 * column. It is held by its entry in the order instead, where
 * Iron_SplitList_<I>_set looks for a hold and parks the value it would
 * release (emit_c.c, `$match_hold` of such an element). The entry stays
 * where it is while the list is pinned, and the hold pins the list it
 * read the element out of, so the list need not be a place that can be
 * read again. */
static bool operand_split_element(const IronHIR_Expr *e) {
    const IronHIR_Expr *list = NULL;
    if (e && e->kind == IRON_HIR_EXPR_INDEX) {
        list = e->index.array;
    } else if (e && e->kind == IRON_HIR_EXPR_METHOD_CALL && e->method_call.method &&
               (strcmp(e->method_call.method, "get") == 0 ||
                strcmp(e->method_call.method, "get_unchecked") == 0) &&
               e->method_call.arg_count == 1) {
        /* `xs.get(i)` and `xs.get_unchecked(i)` are `xs[i]` */
        list = e->method_call.object;
    }
    if (!list) return false;
    const Iron_Type *at = list->type;
    if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size >= 0 || at->array.is_bounded ||
        !at->array.elem || at->array.elem->kind != IRON_TYPE_INTERFACE ||
        !at->array.elem->interface.decl)
        return false;
    return true;
}

/* Whether the place `e` is, or lies in, an element of a list that is not
 * a fixed array: the element moves when the list grows or shifts. */
static bool operand_place_in_list_element(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size < 0 || at->array.is_bounded)
                return true;
            e = e->index.array;
        } else {
            return e->kind != IRON_HIR_EXPR_IDENT;
        }
    }
    return true;
}

/* ── A part of a lent value that nothing keeps (#2320, #2390) ────────────
 * An operation that is lent a value reads the bytes it was given, and the
 * keep of the value retains or pins what those bytes own. A part whose
 * release runs code or gives a resource back (an object with a `drop`
 * block, a `nocopy` object, a lock, a channel, a file) cannot be kept that
 * way: there is one of it, and its release cannot be put off without
 * changing when a `drop` block runs. So the bytes the value was read from
 * are guarded for the operation (`$lent_guard(place, key)` and
 * `$lent_unguard(key)`, iron_lent_guard_object): releasing such a part
 * there, or moving it out, stops the program before the `drop` block runs.
 *
 * Whether a value of type `t` holds such a part in its own bytes: 2 when
 * it does, 1 when only an interface value in it may (the emitter knows the
 * implementors, emit_type_lent_unkept, and takes out a guard that has
 * nothing to guard: emit_settle_lent_holds), 0 otherwise. A part behind a
 * list, a table, a handle or a `Box` is not in the bytes. */
static int type_lent_unkept(HIR_to_LIR_Ctx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(int, seen, type_lent_unkept(ctx, t, &start));
    if (!t || !iron_type_enter(seen, t)) return 0;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return type_lent_unkept(ctx, t->nullable.inner, seen);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !t->array.is_bounded) return 0;
            return type_lent_unkept(ctx, t->array.elem, seen);
        case IRON_TYPE_TUPLE: {
            int r = 0;
            for (int i = 0; i < t->tuple.elem_count && r < 2; i++) {
                int k = type_lent_unkept(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL,
                                         seen);
                if (k > r) r = k;
            }
            return r;
        }
        case IRON_TYPE_ENUM: {
            Iron_EnumDecl *ed = t->enu.decl;
            if (!ed || !ed->has_payloads) return 0;
            int r = 0;
            for (int j = 0; j < ed->variant_count && r < 2; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                for (int k = 0; ev && k < ev->payload_count && r < 2; k++) {
                    if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                        t->enu.payload_is_boxed[j][k])
                        continue;
                    Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                    ? t->enu.variant_payload_types[j][k] : NULL;
                    int u = pt && pt->kind != IRON_TYPE_VOID ? type_lent_unkept(ctx, pt, seen) : 0;
                    if (u > r) r = u;
                }
            }
            return r;
        }
        case IRON_TYPE_INTERFACE:
            return t->interface.decl ? 1 : 0;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od) return 0;
            if (od->name && t->object.elem) {
                if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0 ||
                    strcmp(od->name, "Box") == 0)
                    return 0;
                if (strcmp(od->name, "Mutex") == 0 || strcmp(od->name, "RWLock") == 0 ||
                    strcmp(od->name, "Channel") == 0)
                    return 2;
            }
            if (od->name && strcmp(od->name, "FileHandle") == 0) return 2;
            if (od->is_nocopy) return 2;
            if (od->name && ctx->lir_module) {
                ptrdiff_t gi = shgeti(ctx->lir_module->user_glue, od->name);
                if (gi >= 0 && (ctx->lir_module->user_glue[gi].value & 1)) return 2;
            }
            int r = 0;
            for (int i = 0; i < od->field_count && r < 2; i++) {
                int k = type_lent_unkept(ctx, field_stored_type((Iron_Field *)od->fields[i]), seen);
                if (k > r) r = k;
            }
            return r;
        }
        default:
            return 0;
    }
}

static IronHIR_Expr *match_hold_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth);
static bool match_list_get(const IronHIR_Expr *e);

/* Whether operand `e` names bytes that lie at one address behind a value
 * the operation evaluates once (#2580): the object behind a `shared`
 * handle or a pointer (the receiver of a method that does not change it,
 * written as a read through the handle), a field reached through a
 * pointer or a handle that is not read from a binding (`getp().r`), an
 * element of a view (`v[0]`, `xs.view()[0]`), or a part of one of these
 * reached through fields, through the value of a narrowed optional and
 * through elements of arrays of fixed size and of bounded vectors. The
 * address is that of the pointee or of the element in the buffer the view
 * is of, whatever the place the handle, the pointer or the view was read
 * from holds afterwards: the read of the operand names it, and it is not
 * read again. (A list of interface values, which keeps an element in a
 * column of its implementor, has no view: E0220.) */
static bool place_behind_value(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_DEREF) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            const IronHIR_Expr *base = e->field_access.object;
            const Iron_Type *bt = base ? base->type : NULL;
            if (!bt) return false;
            if (bt->kind == IRON_TYPE_PTR || bt->kind == IRON_TYPE_RC) return true;
            if (bt->kind != IRON_TYPE_OBJECT && bt->kind != IRON_TYPE_TUPLE) return false;
            e = base;
        } else if (e->kind == IRON_HIR_EXPR_CAST && e->cast.value && e->cast.value->type &&
                   e->cast.value->type->kind == IRON_TYPE_NULLABLE &&
                   iron_type_equals(e->cast.value->type->nullable.inner, e->type)) {
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at) return false;
            if (at->kind == IRON_TYPE_VIEW) return at->view.elem != NULL;
            if (at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
                return false;
            e = e->index.array;
        } else {
            return false;
        }
    }
    return false;
}

static bool operand_converts(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *ae, const Iron_Type *pt);

/* Whether operand `e` is, or lies in, an element of a growable list that
 * is itself reached behind a value the operation evaluates once
 * (`b.unwrap().ts[0]`, `b.unwrap().o.ts[i].t`; place_behind_value). The
 * element has an address, in the buffer of the list that was read; the
 * record of it needs that list pinned, which note_operand does with the
 * lists the read of the operand went through (#2938). */
static bool place_in_list_behind_value(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            const Iron_Type *bt = e->field_access.object ? e->field_access.object->type : NULL;
            if (!bt || (bt->kind != IRON_TYPE_OBJECT && bt->kind != IRON_TYPE_TUPLE)) return false;
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY || !at->array.elem) return false;
            e = e->index.array;
            if (at->array.size >= 0 || at->array.is_bounded) continue;
            if (at->array.elem->kind == IRON_TYPE_INTERFACE) return false;
            if (place_behind_value(e)) return true;
        } else {
            return false;
        }
    }
    return false;
}

/* The same, for an operand that is converted to an interface at the call
 * (#2572): asked before the operand is kept (by the type of its
 * parameter) and while it is. */
static bool converted_in_list_behind_value(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    return (ctx->operand_converted || operand_converts(ctx, e, ctx->operand_param_type)) &&
           place_in_list_behind_value(e);
}

/* The place the guard of operand `e` is taken on, NULL when it has none
 * the guard can name. `e` itself where it has one address
 * (operand_place_has_address). What `get` lends is the element where the
 * list keeps it: `xs.get(i)`, and a part of it, is guarded as `xs[i]`,
 * written again (`*again`) where that only reads (match_hold_place: the
 * list is a place, the index a constant or a binding), and
 * `xs.get_unchecked(i)` of a list that has one address is lowered to the
 * element where it is and names its own place. */
static IronHIR_Expr *lent_guard_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, bool *again) {
    *again = false;
    if (!e) return NULL;
    if (operand_place_has_address(e)) return e;
    if (place_behind_value(e)) return e;
    if (converted_in_list_behind_value(ctx, e)) return e;
    IronHIR_Expr *place = match_hold_place(ctx, e, 0);
    if (!place) return NULL;
    if (place != e) {
        *again = true;
        return operand_place_has_address(place) ? place : NULL;
    }
    if (!match_list_get(e) || strcmp(e->method_call.method, "get_unchecked") != 0) return NULL;
    const Iron_Type *lt = e->method_call.object->type;
    if (lt->array.elem && lt->array.elem->kind == IRON_TYPE_INTERFACE && lt->array.size < 0 &&
        !lt->array.is_bounded)
        return NULL;
    return operand_place_has_address(e->method_call.object) ? e : NULL;
}

/* Whether the bytes operand `e` is read from are guarded while it is lent
 * (0, 1 or 2 as type_lent_unkept): the place has one address, which is
 * where such a part is released. */
static int operand_lent_guarded(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    if (!e || !e->type || ctx->no_lent_guard) return 0;
    int unkept = type_lent_unkept(ctx, e->type, 0);
    bool again = false;
    return unkept && lent_guard_place(ctx, (IronHIR_Expr *)e, &again) ? unkept : 0;
}

/* Whether operand `e` is read as a copy of bytes that have no address the
 * operation could be lent: the value `get` of a map lends, or an element
 * of a list laid out in columns (the address of such an element is that
 * of a copy of its row), or a part of either that lies in those bytes
 * (reached through fields and through elements of arrays of fixed size). */
static bool operand_read_as_copy(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            const IronHIR_Expr *base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return false;
            e = base;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY) return false;
            if (at->array.size < 0 && !at->array.is_bounded) return at->array.layout_hint == 1;
            e = e->index.array;
        } else {
            return iron_hir_map_get_lends(e);
        }
    }
    return false;
}

/* Whether the place `e` lies in an element of a view: `v[0]`, `v[0].tag`,
 * `v[i].rows[1]`, `v[i].items[0]`. A view names a buffer and no list, so
 * the place cannot be found again once the list has left that buffer. */
static bool place_in_view(const IronHIR_Expr *e) {
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) {
            e = e->index.array;
            if (e && e->type && e->type->kind == IRON_TYPE_VIEW) return true;
        } else return false;
    }
    return false;
}

/* How operand `e` is kept: by its type, and for a held place only where
 * the place has one address. An enum may be copied implicitly where an
 * interface value may not: one read from a place without one address, or
 * from an element of a list, is kept by the copy a `val` binding makes, as
 * it was before #2050. Holding the place in an element would pin the list
 * and stop a callee that grows it, which runs with a copy. */
static HoldKind operand_hold_kind(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    Iron_Type *t = e ? e->type : NULL;
    HoldKind kind = hold_kind(ctx, t);
    if (kind != HOLD_PLACE) return kind;
    if (t->kind != IRON_TYPE_ENUM)
        return operand_place_has_address(e) || operand_split_element(e) ? kind : HOLD_NONE;
    /* The hold of an enum is keyed by a slot of the enum's type: a
     * narrowed optional binding is a place of another type. */
    if (operand_place_has_address(e) && !narrowed_optional_binding(e) &&
        !operand_place_in_list_element(e))
        return kind;
    /* An enum that owns a list or holds an interface value is not copied
     * either: what it owns is kept (#2027). */
    if (type_is_lent_kind(t)) return HOLD_LENT;
    return type_needs_copy_fixup(t, ctx->program) ? HOLD_COPY : HOLD_NONE;
}

/* How an operand of an operation is kept: operand_hold_kind, and for what
 * `get` of a map lends and for an element of a list laid out in columns,
 * or a part of one, by what it owns where it had no keep (#2542). The
 * operation is given a copy of the bytes in the table or of the row, which
 * has no address to lend or to hold: a value with a `nocopy` part, which
 * is lent where it lies everywhere else, and an interface value, whose
 * place is held, were not kept at all, and a method that changed the value
 * where the collection keeps it freed what the copy names. Not the round
 * of a loop and not the subject of a match, which ask operand_hold_kind.
 *
 * An interface value (or an optional one) read out of an element of a view
 * is held by its place as well (#2999): the address it has in the buffer
 * the view is of. A view names no list to pin, but the elements stay where
 * they are for the operation: what moves or frees them under it is E0377
 * on every build. */
static HoldKind operand_keep_kind(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    HoldKind kind = operand_hold_kind(ctx, e);
    Iron_Type *t = e ? e->type : NULL;
    if (kind != HOLD_NONE || !t || !type_needs_drop(t, ctx->program)) return kind;
    if (operand_read_as_copy(e)) return HOLD_LENT;
    if (hold_kind(ctx, t) == HOLD_PLACE && place_in_view(e)) return HOLD_PLACE;
    return kind;
}

/* Whether every growable list the place `e` is read out of is one
 * match_subject_lists names (a place to read again), and there are no
 * more of them than a hold pins. */
static bool place_lists_pinned_by_name(const IronHIR_Expr *e) {
    int n = 0;
    for (int depth = 0; e && depth < 64; depth++) {
        const IronHIR_Expr *list = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_CAST) {
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            list = e->index.array;
            e = list;
        } else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e)) {
            list = e->method_call.object;
            e = list;
        } else {
            return true;
        }
        if (!list || !match_growable_list(list->type)) continue;
        if (!match_place_reads_only(list) || ++n > 4) return false;
    }
    return false;
}

/* Whether operand `e`, which a parameter borrows through a pointer, is
 * lent as the bytes it had when it was evaluated although it holds a part
 * the keep does not retain or pin (a lock, a channel, a file, an object
 * declared `nocopy`, an object with a `drop` block, an interface value:
 * iron_lir_lent_by_guarded_copy, #2420). Only where the bytes it is read
 * from are guarded for the operation, so that such a part is not released
 * there, nor an object declared `nocopy` changed there, while the
 * operation reads the copy: the place has an address the guard can name
 * (operand_lent_guarded). Elsewhere the value is lent where the caller
 * keeps it, as before. `e` is the place that is kept: for the variable of
 * a `for` loop, the element (operand_keep_place). */
static bool operand_guarded_copy(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    if (!e || !e->type || ctx->no_lent_guard || ctx->no_guarded_copy) return false;
    if (!iron_lir_lent_by_guarded_copy(ctx->lir_module, e->type)) return false;
    if (hold_kind(ctx, e->type) != HOLD_NONE) return false;
    /* What `get` of a map lends and an element of a list laid out in
     * columns are read as a copy already and kept by what they own
     * (operand_keep_kind, #2542). */
    if (operand_keep_kind(ctx, e) != HOLD_NONE) return false;
    /* The record of an object declared `nocopy` in an element of a list
     * needs that list pinned for the operation (note_operand). A list
     * that is not a place to read again (`rs[next()].hs[1]`: the element
     * of `rs` at an index that runs code) cannot be pinned by its name:
     * the value is lent where it lies, as before, and the emitter pins
     * the buffer it lies in by its address. */
    if (type_holds_declared_nocopy(e->type, 0) && !place_lists_pinned_by_name(e) &&
        !converted_in_list_behind_value(ctx, e))
        return false;
    return type_lent_unkept(ctx, e->type, 0) == 0 || operand_lent_guarded(ctx, e) != 0;
}

/* The place operand `e` is kept as: the element a `for` variable copied
 * (for_element_place), `e` itself otherwise. An element that has no one
 * address and is not one of a list of interface values, which is held by
 * its entry in the order of the list (operand_split_element, #2033), is
 * kept through the variable. */
static IronHIR_Expr *operand_keep_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    IronHIR_Expr *place = for_element_place(ctx, e);
    if (place != e && hold_kind(ctx, e->type) == HOLD_PLACE && !operand_place_has_address(place) &&
        !operand_split_element(place))
        return e;
    return place;
}

/* Whether `v` is the read of an element of a growable list of interface
 * values: the variable of a loop over such a list, when nothing but the
 * loop writes it, is that read. */
static bool value_reads_split_element(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v) {
    IronLIR_Func *fn = ctx->current_func;
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *in = fn->value_table[v];
    if (!in || in->kind != IRON_LIR_GET_INDEX ||
        in->index.array >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[in->index.array])
        return false;
    const Iron_Type *at = fn->value_table[in->index.array]->type;
    return at && at->kind == IRON_TYPE_ARRAY && at->array.size < 0 && !at->array.is_bounded &&
           at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE &&
           at->array.elem->interface.decl;
}

/* An argument that is what `get` or `get_unchecked` of a list lends, or a
 * part of it, as the place it is (#2542). Such a `get` lends the element
 * where the list keeps it (a value with an interface value or a `nocopy`
 * part in it, manual 6.8), and the questions an operand is kept by are
 * asked of places: whether it has one address, whether it is private,
 * whether it may lie in an operand given by address. Asked of the call,
 * `xs[0].absorb(xs.get(0).h)` held nothing, and where the element has a
 * `nocopy` part and no interface value the argument was a second set of
 * its bytes (`Iron_List_<T>_get`), which a parameter that borrows was
 * given the address of: the callee read parts the method had released
 * through the receiver. The argument is lowered as the element `xs[i]`,
 * once, with the bounds check of the method that was written, and is kept
 * and lent as that element is. The receiver of a method is such an
 * operand too (`receiver`): `xs.get(0).absorb(xs[0])` gives the method the
 * address of the element, and the argument was not seen to lie in it.
 *
 * Only where the list is itself read from a place: an element of a
 * temporary list is kept by the getter (keep_getter_temps). Not an element
 * of a list of interface values, which is lowered to the element already
 * and is held by its entry (operand_split_element). */
static IronHIR_Expr *argument_lent_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, bool receiver, int depth) {
    if (!e || depth > 32) return e;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *inner = argument_lent_place(ctx, e->field_access.object, receiver, depth + 1);
        if (inner == e->field_access.object) return e;
        IronHIR_Expr *copy = iron_hir_expr_field_access(ctx->hir, inner, e->field_access.field,
                                                        e->type, e->span);
        *copy = *e;
        copy->field_access.object = inner;
        return copy;
    }
    if (e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *inner = argument_lent_place(ctx, e->index.array, receiver, depth + 1);
        if (inner == e->index.array) return e;
        IronHIR_Expr *copy = iron_hir_expr_index(ctx->hir, inner, e->index.index, e->type, e->span);
        *copy = *e;
        copy->index.array = inner;
        return copy;
    }
    if (e->kind != IRON_HIR_EXPR_METHOD_CALL || !e->method_call.method || !e->method_call.object ||
        e->method_call.arg_count != 1 || !e->method_call.args[0] || iron_hir_map_get_lends(e))
        return e;
    bool unchecked = strcmp(e->method_call.method, "get_unchecked") == 0;
    if (!unchecked && strcmp(e->method_call.method, "get") != 0) return e;
    const Iron_Type *lt = e->method_call.object->type;
    /* An element with a part whose release runs code (an object with a
     * `drop` block, a lock, a channel) is such an operand as well: the
     * bytes `get` hands over are those of the element, whose place the
     * guard of the operation has to name whatever the index is (#2580). */
    if (!lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem ||
        lt->array.elem->kind == IRON_TYPE_INTERFACE ||
        (!iron_type_map_value_lends(lt->array.elem) &&
         type_lent_unkept(ctx, lt->array.elem, 0) != 2))
        return e;
    /* The receiver of a method is written as the place only where the
     * element is lowered in place as it is: `get` of an element with a
     * `nocopy` part and no interface value hands a method that changes its
     * receiver a copy of the bytes (#1832). */
    /* (`by_value_receiver`: the method is given the value like an
     * argument, and an element that is not lent where it lies is read as
     * the element, #2580.) */
    if (receiver && !unchecked && !iron_type_holds_interface(e->type) &&
        !(ctx->by_value_receiver && !iron_type_lent_part(e->type)))
        return e;
    IronHIR_Expr *list = argument_lent_place(ctx, e->method_call.object, receiver, depth + 1);
    if (!iron_hir_expr_is_place(list) || iron_hir_expr_is_owned_temporary(list)) return e;
    IronHIR_Expr *at = iron_hir_expr_index(ctx->hir, list, e->method_call.args[0], e->type, e->span);
    at->index.unchecked = unchecked;
    return at;
}

/* The operands of `xs.set(i, v)`, lowered as `xs[i] = v`. An assignment
 * evaluates the value first and the place after it; a method call
 * evaluates its receiver first and its arguments from left to right
 * (7.5.1). Where that can be seen, the indexes of the receiver and the
 * index are lowered first (place_indexes_lowered) and the assignment is
 * given their values (#2373). It can be seen unless the value is a
 * literal, or the value, the index and the receiver read only bindings
 * and fields. (A receiver that starts at a call, which a `shared` handle
 * returned by a function allows, is still evaluated after the value.) */
static bool set_operand_constant(const IronHIR_Expr *e) {
    return e && (e->kind == IRON_HIR_EXPR_INT_LIT || e->kind == IRON_HIR_EXPR_FLOAT_LIT ||
                 e->kind == IRON_HIR_EXPR_STRING_LIT || e->kind == IRON_HIR_EXPR_BOOL_LIT ||
                 e->kind == IRON_HIR_EXPR_NULL_LIT);
}

static bool set_operand_quiet(const IronHIR_Expr *e, int depth) {
    if (!e || depth > 32) return false;
    if (set_operand_constant(e) || e->kind == IRON_HIR_EXPR_IDENT) return true;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS)
        return set_operand_quiet(e->field_access.object, depth + 1);
    if (e->kind == IRON_HIR_EXPR_INDEX)
        return set_operand_quiet(e->index.array, depth + 1) &&
               set_operand_quiet(e->index.index, depth + 1);
    return false;
}

/* Why an operand is kept. HOLD_FOR_CALLEE: only because the function the
 * operation calls, named in HIR_to_LIR_Ctx.hold_callee, may itself change
 * the place the operand was read from; the copy is taken out again when
 * that function changes no place that is not its own
 * (iron_lir_hold_lent_params). */
enum { HOLD_NO = 0, HOLD_YES = 1, HOLD_FOR_CALLEE = 2, HOLD_PARTS = 3, HOLD_RECORD = 4 };
/* HOLD_PARTS: only because of what the callee does, and the copy would run
 * a `copy` block of the program, or its drop a `drop` block, which a call
 * does not do: what the value owns is kept instead, as for HOLD_LENT
 * (#2027). */
/* HOLD_RECORD: only because the operand is a loop's copy of an object
 * declared `nocopy` (operand_is_loop_copy, #3106): a change of the object
 * where the element is, is recorded, and releasing it there is not
 * guarded, since the loop keeps what its copy owns. */

/* Whether operand `i` of an operation is kept for it. `ops` are the
 * operands in the order they are evaluated (NULL entries are skipped);
 * `unknown_code` says the operation itself runs a function value,
 * `by_addr` (or NULL) which operands the callee is given the address of
 * and may change, and `callee_runs` that the operation calls a function
 * or a method of the program or of a library, `callee` its name when it
 * is one function of this program (not a method reached through an
 * interface).
 *
 * What the callee does decides, not the types of the operands (#2050): a
 * function value that frees the operand reaches the callee inside an
 * object, a list or a handle, in a global, or in `self`, and the callee
 * may as well assign the place itself. A string, a handle and a value
 * whose copy is a retain are held by the callee (#2007); a list and a map
 * are pinned here; the place of an interface value or of an enum is held
 * here; any other value that may be copied implicitly, and whose copy runs
 * no `copy` block, is copied here. Each of the three is taken out again
 * where the callee changes nothing (prune_iter_pins, prune_match_holds,
 * iron_lir_hold_lent_params). */
/* Whether an operand of type `at` given to a parameter of type `pt` is an
 * object of a concrete type converted to an interface where the call is
 * written (also to an optional one): the callee is given a copy of the
 * object's bytes in the interface value (#2572). */
static bool param_converts_object(const Iron_Type *pt, const Iron_Type *at) {
    if (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
    if (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
    return pt && pt->kind == IRON_TYPE_INTERFACE && pt->interface.decl &&
           at && at->kind == IRON_TYPE_OBJECT && at->object.decl;
}

/* The variable whose own bytes `e` lies in: `e` is it, or a part of it
 * reached through fields, elements of arrays of fixed size and of bounded
 * vectors and the values of narrowed optionals. NULL for anything else:
 * what lies behind a list or a handle is not in the bytes. */
static const IronHIR_Expr *variable_in_bytes(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        const IronHIR_Expr *base = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return NULL;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            base = e->index.array;
            if (!base || !base->type || base->type->kind != IRON_TYPE_ARRAY ||
                (base->type->array.size < 0 && !base->type->array.is_bounded))
                return NULL;
        } else if (e->kind == IRON_HIR_EXPR_CAST) {
            base = e->cast.value;
            if (!base || !base->type || base->type->kind != IRON_TYPE_NULLABLE ||
                !iron_type_equals(base->type->nullable.inner, e->type))
                return NULL;
        } else {
            break;
        }
        e = base;
    }
    return e && e->kind == IRON_HIR_EXPR_IDENT ? e : NULL;
}

/* Whether operand `e` is the variable of a `for` loop of this function, or
 * a part of it in its bytes, that is or holds an object declared `nocopy`
 * (#3106): an operation that is lent it where it lies is lent the loop's
 * copy of the object, which a change of the element does not reach. Not
 * where the loop has no element to name (a view, a temporary), and not the
 * element a stage over a growable list gives its function, which is the
 * address of the element in the list. */
static bool operand_is_loop_copy(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    /* (The array a stage goes over: each call it makes is lent an element,
     * which is recorded for that call.) */
    if (ctx->no_guarded_copy) return false;
    if (!e || !e->type || !type_holds_declared_nocopy(e->type, 0)) return false;
    const IronHIR_Expr *var = variable_in_bytes(e);
    if (!var || hmgeti(ctx->loop_vars, var->ident.var_id) < 0) return false;
    ptrdiff_t ti = hmgeti(ctx->for_tracks, var->ident.var_id);
    if (ti >= 0 && ctx->for_tracks[ti].value.func == ctx->current_func) return true;
    ptrdiff_t fi = hmgeti(ctx->for_elements, var->ident.var_id);
    if (fi < 0 || ctx->for_elements[fi].value.func != ctx->current_func) return false;
    return e != ctx->stage_operand;
}

static bool operand_converts(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *ae, const Iron_Type *pt);

static struct ViewRound *view_keep_round_of(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e);
static bool var_is_capture(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid);
static HoldKind operand_hold_kind(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e);

/* Whether operand `e` is a part of the variable of a `for` loop over
 * interface values that no other keep answers for (#3027): the variable
 * read as one of its implementors (narrowed by `is`, the binding of an arm
 * of a type match), or a part of it, whose type has a part that is never
 * copied (a `StringBuilder`, a `nocopy` object, a lock).
 *
 * Such a value is lent where it lies and hold_kind gives it no keep: what
 * keeps it elsewhere is the guard on its bytes. The narrowed variable has
 * no address the guard can name (the element lies in the column of its
 * implementor), and the round of a loop over a list of interface values
 * answers only for an element that is assigned or released: a method that
 * changes the element where it lies leaves the variable as it left the
 * element (#2218, #2327). That is right for the variable and not for the
 * callee, whose views of its parameter go on pointing into the buffer the
 * builder or the list had. So the call keeps what the value owns, from the
 * bytes it is given ($lent_pin), as it does for a value that owns only
 * lists: the buffer pinned, so that what moves or frees it under the call
 * stops the program.
 *
 * The same for a part that is an interface value: what keeps it elsewhere
 * is the hold of its place, which needs the address the narrowed variable
 * does not have.
 *
 * Not in the round of a loop over an array of fixed size or a bounded
 * vector, whose own copy has every buffer pinned (LOOP_COPY_PINS). */
static bool operand_kept_in_round(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    if (!e || !e->type || ctx->view_rounds_open == 0 || !iron_hir_expr_is_place(e)) return false;
    const Iron_Type *v = e->type->kind == IRON_TYPE_NULLABLE ? e->type->nullable.inner : e->type;
    if (v && v->kind == IRON_TYPE_INTERFACE) {
        if (operand_hold_kind(ctx, e) != HOLD_NONE || !type_needs_drop(e->type, ctx->program)) return false;
    } else if (hold_kind(ctx, e->type) != HOLD_NONE || !round_keeps_nocopy(ctx, e->type)) {
        return false;
    }
    struct ViewRound *round = view_keep_round_of(ctx, e);
    return round && !round->own_copy && !round->only_builders;
}

static int operand_needs_hold_in(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                                 bool unknown_code, const bool *by_addr, bool callee_runs,
                                 const char *callee, bool loop_copy) {
    ctx->hold_callee = NULL;
    IronHIR_Expr *e = i >= 0 && i < n ? ops[i] : NULL;
    if (!e || !e->type || e->kind == IRON_HIR_EXPR_STRING_LIT || !iron_hir_expr_is_place(e))
        return HOLD_NO;
    /* A `for` variable is kept as the element it copied (#2136). */
    IronHIR_Expr *given = e;
    e = operand_keep_place(ctx, e);
    bool guarded_copy = operand_guarded_copy(ctx, e);
    HoldKind kind = guarded_copy ? HOLD_LENT : operand_keep_kind(ctx, e);
    /* A value that nothing is kept of, with a part whose release runs
     * code: the bytes it lies in are guarded for the operation (#2390). */
    bool guarded = kind == HOLD_NONE && operand_lent_guarded(ctx, e) != 0;
    bool in_round = kind == HOLD_NONE && !guarded && operand_kept_in_round(ctx, e);
    if (in_round) kind = HOLD_LENT;
    if (kind == HOLD_NONE && !guarded) return HOLD_NO;
    /* A value that is kept by what it owns and guarded beside it (it holds
     * an interface value with an implementor that is or holds a `nocopy`
     * object, #2431): the guard is taken wherever it was before the value
     * had a keep. */
    bool lent_guarded = kind == HOLD_LENT && (guarded_copy || iron_type_nocopy_part(e->type)) &&
                        operand_lent_guarded(ctx, e) != 0;
    /* A pin stops a program whose callee changes the list after it is done
     * reading it, which runs today: an operand given by address beside it
     * is no reason for one. */
    bool pins = kind == HOLD_PIN || kind == HOLD_MAP || kind == HOLD_LENT;
    /* A value that owns a `Box` is given to the operation as the bytes
     * that are kept (#2319): any write of the place it was read from
     * counts, not only one that frees what it owns. */
    bool by_copy = kind == HOLD_LENT &&
                   (guarded_copy || iron_lir_lent_by_copy(ctx->lir_module, e->type));
    /* So is an object converted to an interface at the call, whose callee
     * reads a copy of its bytes whatever its keep is (#2572). */
    if ((kind == HOLD_LENT || guarded) && operand_converts(ctx, e, ctx->operand_param_type))
        by_copy = true;
    /* And the variable of a loop, which is a copy of the element (#3106). */
    if (loop_copy) {
        if (!guarded) return HOLD_NO;
        by_copy = true;
    }
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    bool is_private = place_is_private(ctx, e, &root);
    /* A place of this function's own, which a callee that is given the
     * address of it reaches all the same (below). Not a parameter the
     * caller keeps: that keep lasts for the call whatever this function
     * hands on, and to whom. */
    bool own_place = is_private;
    /* A parameter the caller keeps by what it owns, handed on (#2027). */
    if (!is_private && kind == HOLD_LENT && e == given && place_is_kept_parameter(ctx, e, &root))
        is_private = true;
    /* An operand beside a writable view, or beside a lambda that captures
     * one: the callee is given a way to the list the view is of, which may
     * be the one the operand was read from (#2426). The place is then no
     * more private than a global, and is kept as one read from a global
     * is. That goes for a value that is pinned too (a list, a map, what a
     * value owns): the callee that replaces the element through the view
     * and then reads what it was lent read freed memory, and now stops at
     * the pin, as it does when the list is a global. prune_iter_pins takes
     * the pin out again where the callee changes nothing. */
    bool beside_view = false;
    for (int j = 0; is_private && j < n; j++) {
        if (j == i) continue;
        if (operand_gives_view(ctx, ops[j], by_copy)) beside_view = true;
        /* The same for the address of an element of such a view, given
         * to a callee that runs code (`use(gs[0].items, m[0])` with a
         * `var` parameter, `m[0].absorb(gs[0].items)`): the address is of
         * a place in the list the view is of, which the scan of the
         * places given by address (below) cannot name. */
        else if (callee_runs && by_addr && by_addr[j] &&
                 place_through_view(ctx, argument_lent_place(ctx, ops[j], false, 0), by_copy))
            beside_view = true;
    }
    if (beside_view) is_private = false;
    /* The element of a list of the function's own. The variable of its
     * loop is kept wherever it was before the keep went by the element (a
     * `for` variable never counted as private); only the keep for the
     * callee's sake, which is new for a `for` variable, is left out: the
     * callee cannot reach the list. */
    bool own_element = e != given && is_private;
    if (own_element) {
        is_private = false;
        root = IRON_HIR_VAR_INVALID;
    }
    /* The callee is given the address of a place this one may lie in, or
     * that may lie in this one (#2542): it reaches the place through that
     * address, so the place is not this function's own for the call. A
     * value that is kept by a pin (a list, a map, what a value owns) is
     * then kept as it is when it is read from a global: the callee that
     * frees or moves the buffer through the address stops at the pin, where
     * it went on to read the buffer it had freed. */
    bool reached = false;
    if (pins && callee_runs && by_addr && own_place) {
        for (int j = 0; j < n && !reached; j++)
            reached = j != i && ops[j] && by_addr[j] &&
                      places_may_overlap(ctx, e, argument_lent_place(ctx, ops[j], false, 0));
        if (reached) {
            is_private = own_element = false;
            root = IRON_HIR_VAR_INVALID;
        }
    }
    if (!is_private) {
        /* The element a list stage hands to its function (#2266). The
         * stage ran no `copy` and no `drop` block for it before it was
         * lowered as a loop, and a call of a function of the program runs
         * none either (#2027): what the element owns is kept, not a copy
         * of a `val` binding (#1522), as note_operand keeps it for every
         * other call of a function value since #2907. */
        if (unknown_code && given == ctx->stage_operand && kind == HOLD_COPY) {
            if (iron_lir_copy_runs_code(ctx->lir_module, e->type) ||
                iron_lir_drop_runs_code(ctx->lir_module, e->type))
                return HOLD_PARTS;
            /* A copy (an enum whose copy makes another value, read from
             * an element): made for the sake of the one function the
             * stage runs, and taken out again where that function changes
             * no place that is not its own (iron_lir_hold_lent_params). */
            if (ctx->stage_callee) {
                ctx->hold_callee = ctx->stage_callee;
                return HOLD_FOR_CALLEE;
            }
        }
        if (unknown_code) return HOLD_YES;
        /* The callee is code of the program: it may itself change the list
         * or the map it was lent (#2007), or the place of an interface
         * value or of an enum (#2050). The pin or the hold is removed
         * again where the callee changes no place that is not its own. */
        if (pins && kind != HOLD_LENT && callee_runs) return HOLD_YES;
        for (int k = 0; k < n; k++)
            if (k != i && ops[k] &&
                (ops[k]->kind == IRON_HIR_EXPR_CLOSURE || type_gives_function(ops[k]->type)))
                return HOLD_YES;
    }
    for (int j = 0; j < n; j++) {
        if (j == i || !ops[j]) continue;
        /* An operand the callee is given the address of and may assign:
         * that frees the held one when the place owns memory and one of
         * the two may lie inside the other. */
        /* (A receiver that is what `get` of a list lends is compared as
         * the element it is, also where the method is still handed a copy
         * of its bytes, #1832: the copy names the same buffers.) */
        const IronHIR_Expr *given_addr = by_addr && by_addr[j]
                                         ? argument_lent_place(ctx, ops[j], false, 0) : NULL;
        if (given_addr && (!pins || lent_guarded) && type_needs_drop(ops[j]->type, ctx->program) &&
            places_may_overlap(ctx, e, given_addr))
            return HOLD_YES;
        /* The callee may write a number through that address, and would
         * read it back through the pointer it has to the same place. */
        if (given_addr && by_copy && places_may_overlap(ctx, e, given_addr))
            return HOLD_YES;
        if (j < i) continue;
        OperandScan s = { is_private ? root : IRON_HIR_VAR_INVALID, false, false, ctx, true, by_copy };
        operand_scan(ops[j], &s, 0);
        if (s.runs && (!is_private || s.mentions)) return HOLD_YES;
    }
    /* Nothing at the call frees the operand: what is left is the callee.
     * A part of a view (the payload an arm of a match reads in place)
     * reached through no handle or pointer lies in the place the view was
     * read out of, and the hold of that place covers it
     * (match_subject_needs_hold). A `for` variable is the element here. */
    if (is_private || own_element || !callee_runs) return HOLD_NO;
    /* (The hold of the place a view was read out of parks what is released
     * there; it does not keep the callee from reading a number written
     * there.) */
    if (!by_copy && !beside_view && !reached && !in_round && !match_subject_needs_hold(ctx, e))
        return HOLD_NO;
    if (kind == HOLD_PLACE || kind == HOLD_LENT || guarded) return HOLD_YES;
    /* An object converted to an interface at the call (#2572): the callee
     * holds a parameter of the object's type whose copy is a retain, and
     * holds nothing of a parameter of interface type, which it expects
     * the caller to hold by its place. The place is of the object's type
     * and has no such hold, so the value is copied here, for the sake of
     * the callee where it is one function of the program. */
    if (kind == HOLD_COPY && param_converts_object(ctx->operand_param_type, e->type)) {
        if (iron_lir_copy_runs_code(ctx->lir_module, e->type) ||
            iron_lir_drop_runs_code(ctx->lir_module, e->type))
            return HOLD_PARTS;
        ctx->hold_callee = callee;
        return callee ? HOLD_FOR_CALLEE : HOLD_YES;
    }
    /* A value the callee holds itself needs nothing here. One it does not
     * hold (its copy is not a retain) is copied, unless the copy would run
     * a `copy` block of the program, or the drop of that copy a `drop`
     * block, which a call does not do: what such a value owns is kept
     * instead (#2027). */
    if (kind == HOLD_COPY && !iron_lir_copy_is_retain(ctx->lir_module, e->type)) {
        if (iron_lir_copy_runs_code(ctx->lir_module, e->type) ||
            iron_lir_drop_runs_code(ctx->lir_module, e->type))
            return HOLD_PARTS;
        ctx->hold_callee = callee;
        return callee ? HOLD_FOR_CALLEE : HOLD_YES;
    }
    return HOLD_NO;
}

static int operand_needs_hold_for(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                                  bool unknown_code, const bool *by_addr, bool callee_runs,
                                  const char *callee) {
    int hold = operand_needs_hold_in(ctx, ops, n, i, unknown_code, by_addr, callee_runs, callee, false);
    if (hold != HOLD_NO || i < 0 || i >= n || !operand_is_loop_copy(ctx, ops[i])) return hold;
    hold = operand_needs_hold_in(ctx, ops, n, i, unknown_code, by_addr, callee_runs, callee, true);
    ctx->hold_callee = NULL;
    return hold != HOLD_NO ? HOLD_RECORD : HOLD_NO;
}

static int operand_needs_hold(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                               bool unknown_code, const bool *by_addr, bool callee_runs) {
    return operand_needs_hold_for(ctx, ops, n, i, unknown_code, by_addr, callee_runs, NULL);
}

static IronLIR_Instr *emit_hold_pin(HIR_to_LIR_Ctx *ctx, const char *glue, IronLIR_ValueId list,
                                    Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return NULL;
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block, glue, NULL, span);
    if (!ref) return NULL;
    IronLIR_ValueId args[1] = { list };
    return iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id, args, 1, NULL, span);
}

/* The slot of the round that says where the element is that `e`, the
 * variable of a loop over an array of fixed size or a bounded vector or a
 * part of one in its bytes, was copied from (loop_track_start, #3042).
 * IRON_LIR_VALUE_INVALID for anything else: what lies behind a list or a
 * handle in the element is where the element keeps it as well. */
static IronLIR_ValueId round_track_of(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    const IronHIR_Expr *var = variable_in_bytes(e);
    if (!var) return IRON_LIR_VALUE_INVALID;
    ptrdiff_t ti = hmgeti(ctx->for_tracks, var->ident.var_id);
    return ti >= 0 && ctx->for_tracks[ti].value.func == ctx->current_func
           ? ctx->for_tracks[ti].value.key : IRON_LIR_VALUE_INVALID;
}

/* Whether the place `e`, read through fields, elements and the values of
 * narrowed optionals, can be read again: every index is a constant or a
 * binding (match_place_reads_only). */
static bool guard_place_reads_only(const IronHIR_Expr *e) {
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const IronHIR_Expr *ix = e->index.index;
            if (!ix || (ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT)) return false;
            e = e->index.array;
        } else return false;
    }
    return false;
}

/* The place `e` with the variable of a loop over a list in it written as
 * the element (for_element_place), also where a null check narrowed the
 * variable or a part of it on the way (`x` and `x.h` of `[H?]` after
 * `if x != null`). `e` itself when there is no such variable. */
static IronHIR_Expr *narrowed_element_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 64) return e;
    if (e->kind == IRON_HIR_EXPR_IDENT) return for_element_place(ctx, e);
    IronHIR_Expr *base = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? e->field_access.object
                         : e->kind == IRON_HIR_EXPR_INDEX ? e->index.array
                         : e->kind == IRON_HIR_EXPR_CAST ? e->cast.value : NULL;
    if (!base || !base->type || !e->type) return e;
    const Iron_Type *bt = base->type;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? bt->kind != IRON_TYPE_OBJECT && bt->kind != IRON_TYPE_TUPLE
        : e->kind == IRON_HIR_EXPR_INDEX ? bt->kind != IRON_TYPE_ARRAY || (bt->array.size < 0 && !bt->array.is_bounded)
        : bt->kind != IRON_TYPE_NULLABLE || !iron_type_equals(bt->nullable.inner, e->type))
        return e;
    IronHIR_Expr *place = narrowed_element_place(ctx, base, depth + 1);
    if (place == base) return e;
    return e->kind == IRON_HIR_EXPR_FIELD_ACCESS
           ? iron_hir_expr_field_access(ctx->hir, place, e->field_access.field, e->type, e->span)
         : e->kind == IRON_HIR_EXPR_INDEX
           ? iron_hir_expr_index(ctx->hir, place, e->index.index, e->type, e->span)
           : iron_hir_expr_cast(ctx->hir, place, e->cast.target_type, e->span);
}

/* The guard on the bytes operand `ae` (the place that is kept, `given` the
 * operand as written, `av` its value) is read from, for the operation
 * (#2390). `key` names the guard: the slot of the keep of the value when
 * it has one, a slot of its own otherwise. */
static bool note_lent_guard(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronHIR_Expr *ae,
                            IronHIR_Expr *given, IronLIR_ValueId av, IronLIR_ValueId key,
                            Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return false;
    /* The place the value lies in: an optional binding narrowed by a null
     * check is the binding, and a `for` variable the element, each read
     * again, which runs nothing. */
    IronLIR_ValueId place = av;
    /* The variable of a loop over an array of fixed size or a bounded
     * vector: the element may have changed its place in the array since
     * the loop took its copy, or have left it. The guard names the
     * variable and the round, which knows where the element is (#3042,
     * iron_lent_guard_to_round). */
    IronLIR_ValueId round = round_track_of(ctx, given);
    const IronHIR_Expr *whole = narrowed_optional_binding(round != IRON_LIR_VALUE_INVALID ? given : ae);
    if (!whole && round == IRON_LIR_VALUE_INVALID) {
        /* What `get` lends is guarded as the element, read again. */
        bool again = false;
        IronHIR_Expr *named = lent_guard_place(ctx, ae, &again);
        if (!named) return false;
        if (again || ae != given) whole = named;
    }
    /* A variable a null check narrowed is not among those: its element is
     * named here, for the guard alone. */
    if (round == IRON_LIR_VALUE_INVALID && (whole ? whole != ae : true)) {
        IronHIR_Expr *from = whole ? (IronHIR_Expr *)whole : ae;
        IronHIR_Expr *element = narrowed_element_place(ctx, from, 0);
        if (element != from && operand_place_has_address(element) && guard_place_reads_only(element))
            whole = element;
    }
    if (whole) {
        place = lower_expr(ctx, (IronHIR_Expr *)whole);
        if (place == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return false;
    }
    if (key == IRON_LIR_VALUE_INVALID)
        key = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL), "__guard", span);
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block, "$lent_guard",
                                           NULL, span);
    if (!ref) return false;
    IronLIR_ValueId args[3] = { place, key, round };
    IronLIR_Instr *guard = iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id, args,
                                         round != IRON_LIR_VALUE_INVALID ? 3 : 2, NULL, span);
    if (!guard) return false;
    /* The operation is lent the loop's copy of the element, not the
     * element, also where the operand is itself an object declared `nocopy`,
     * which is lent where it lies elsewhere: a change of it in the element
     * is recorded, as it is for an object that holds one (#3106). */
    guard->call.of_loop_copy = operand_is_loop_copy(ctx, given);
    guard->call.records_only = guard->call.of_loop_copy && ctx->guard_records_only;
    if (ctx->operand_converted) {
        guard->call.converted = true;
        ctx->converted_guards++;
    }
    TempOwned to = { key, NULL, false, false, false, false, NULL, false, false, true };
    arrput(*temps, to);
    return true;
}

/* Note operand `ae`, lowered to `av`, for release after the operation:
 * kept as described above when `hold` says so, and as note_owned_temp
 * does otherwise. Returns the value the operation is given; `*slot` is
 * what a parameter that takes an address is given. */
static IronLIR_ValueId note_operand_kept(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronHIR_Expr *ae,
                                         IronLIR_ValueId av, int hold, IronLIR_ValueId *slot,
                                         Iron_Span span) {
    /* What a `for` variable owns is released where the element is: the
     * kind of the keep, the place that is held and the lists that are
     * pinned are those of the element (for_element_place). The value that
     * is retained, pinned or copied is the one the operation is given. */
    IronHIR_Expr *given = ae;
    if (hold != HOLD_NO && ae) ae = operand_keep_place(ctx, ae);
    bool of_element = ae != given;
    HoldKind kind = hold != HOLD_NO && ae && av != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)
                    ? operand_keep_kind(ctx, ae) : HOLD_NONE;
    /* A value lent as a guarded copy (#2420). */
    bool guarded_copy = kind == HOLD_NONE && hold != HOLD_NO && ae &&
                        av != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                        !block_is_terminated(ctx->current_block) && operand_guarded_copy(ctx, ae);
    if (guarded_copy) kind = HOLD_LENT;
    /* A part of the variable of a round that nothing else keeps (#3027). */
    if (kind == HOLD_NONE && hold != HOLD_NO && ae && av != IRON_LIR_VALUE_INVALID &&
        ctx->current_block && !block_is_terminated(ctx->current_block) &&
        operand_lent_guarded(ctx, ae) == 0 && operand_kept_in_round(ctx, ae))
        kind = HOLD_LENT;
    /* A copy whose making runs a `copy` block, or whose drop a `drop`
     * block, is not made for an operation whatever the reason it is kept
     * for: a call runs neither block (manual 6.9), and the drop of the copy
     * would run the `drop` block once more for a value the program never
     * made (#2907). What the value owns is kept instead, as for HOLD_PARTS,
     * and the place it was read from is guarded beside the keep. A copy
     * that is a count (a function value, a value of strings and handles)
     * runs neither: the caller's value holds the count it lets go. */
    if (kind == HOLD_COPY &&
        (hold == HOLD_PARTS ||
         (!iron_lir_copy_is_retain(ctx->lir_module, ae->type) &&
          (iron_lir_copy_runs_code(ctx->lir_module, ae->type) ||
           iron_lir_drop_runs_code(ctx->lir_module, ae->type)))))
        kind = HOLD_LENT;
    /* The function this copy is made for, when it is the only reason. */
    const char *for_callee = hold == HOLD_FOR_CALLEE && kind == HOLD_COPY ? ctx->hold_callee : NULL;
    ctx->hold_callee = NULL;
    /* A `heap` or arena binding has the type of its value and is lowered
     * to its handle: there is no value here to copy or pin. */
    IronLIR_GenSource gen_source = IRON_LIR_GEN_HEAP;
    bool fat = false;
    /* The bytes of the value are behind the handle: the guard is taken on
     * the cell the handle points at, which the handle names (#2580). */
    IronLIR_ValueId guard_at = av;
    if (kind != HOLD_NONE && kind != HOLD_RC && fat_handle_value_source(ctx, av, &gen_source)) {
        if ((kind == HOLD_LENT || kind == HOLD_COPY) && ae->type &&
            ae->type->kind == IRON_TYPE_OBJECT) {
            /* A value that owns a `Box` (#2319) in a `heap` or arena
             * binding: the operation would be given the address the
             * handle holds, and read what a function value it runs leaves
             * there. The value is read through the handle, with its
             * check, and those bytes are kept like any other (#2419).
             * So is every other object that is kept by what it owns or by
             * a copy (#2580): nothing was kept for it, and a callee that
             * grew a list of the object through the handle went on to
             * read the buffer the call had been given. */
            IronLIR_Instr *whole = iron_lir_ptr_load(ctx->current_func, ctx->current_block, av,
                                                     gen_source, ae->type, span);
            whole->ptr_load.lent_whole = true;
            av = whole->id;
        } else {
            kind = HOLD_NONE;
            fat = true;
        }
    }
    (void)fat;
    /* A part of the value that nothing keeps is not released where the
     * value lies while the operation runs (#2390). */
    int guarded = hold != HOLD_NO && ae && av != IRON_LIR_VALUE_INVALID &&
                  (kind == HOLD_NONE || kind == HOLD_LENT) && ctx->current_block &&
                  !block_is_terminated(ctx->current_block)
                  ? operand_lent_guarded(ctx, ae) : 0;
    if (kind == HOLD_NONE) {
        if (guarded) {
            bool outer = ctx->guard_records_only;
            ctx->guard_records_only = hold == HOLD_RECORD;
            note_lent_guard(ctx, temps, ae, given, guard_at, IRON_LIR_VALUE_INVALID, span);
            ctx->guard_records_only = outer;
        }
        ptrdiff_t before = arrlen(*temps);
        IronLIR_ValueId s = note_owned_temp(ctx, temps, given, av, span);
        /* A temporary that is dropped after the operation is dropped from
         * its slot, so a callee that takes the address is given the slot:
         * given the address of the value it was stored from, a method
         * that replaced a field of its receiver (`make().bump()`) changed
         * one copy and the drop released the other, the old field a
         * second time and the new one never (#2029). */
        if (arrlen(*temps) == before + 1 && (*temps)[before].is_slot)
            s = (*temps)[before].value;
        if (slot) *slot = s;
        return av;
    }
    Iron_Type *at = ae->type;
    if (slot) *slot = av;
    if (kind == HOLD_RC) {
        emit_rc_retain_for_type(ctx, at, av, span);
        TempOwned to = { av, at, false, false, false, false, NULL, false, false, false };
        arrput(*temps, to);
        return av;
    }
    if (kind == HOLD_PIN) {
        emit_hold_pin(ctx, "$hold_pin", av, span);
        TempOwned to = { av, at, false, false, true, false, NULL, false, false, false };
        arrput(*temps, to);
        return av;
    }
    if (kind == HOLD_PLACE) {
        /* The place is held, not the value: `av` is the read of the place
         * and names it for the hold; the slot is the key of this hold and
         * says what kind of value was read. */
        IronLIR_Instr *href = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$match_hold", NULL, span);
        if (!href) return av;
        /* A narrowed optional binding: the binding is read again, which
         * runs nothing, to name the place; the value in it is the one
         * that is released. */
        IronLIR_ValueId place = av;
        const IronHIR_Expr *whole = narrowed_optional_binding(ae);
        if (!whole && of_element) whole = ae;   /* the element, read where it is */
        if (whole) {
            place = lower_expr(ctx, (IronHIR_Expr *)whole);
            at = whole->type;
            if (place == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                block_is_terminated(ctx->current_block))
                return av;
        }
        /* A place inside an element of a growable list moves with the
         * buffer, and the hold goes by the address: the lists it is read
         * out of are pinned for the operation, so that nothing leaves the
         * hold on an address the value has left. The operation reads the
         * bytes in the key, never the place, so the pin is the one under
         * which a list may grow and its other elements may be inserted
         * and removed, with the hold following the value (#2310,
         * iron_list_grow_pin); clearing the list, removing the element
         * the value is in, replacing or freeing the list stops the
         * program. (The arm of a match on such an element reads the
         * place: its lists are pinned outright, match_subject_lists.) */
        IronHIR_Expr *lists[4];
        /* (An element of a list of interface values is held by its entry
         * in the order of the list, and that hold pins the list itself:
         * nothing in the lists around it has to stay where it is.) */
        int list_count = operand_split_element(ae) ? 0 : hold_subject_lists(ctx, ae, lists, 4);
        for (int li = 0; li < list_count; li++) {
            IronLIR_ValueId lv = lower_expr(ctx, lists[li]);
            if (lv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                block_is_terminated(ctx->current_block))
                return av;
            bool grows = at->kind == IRON_TYPE_INTERFACE ||
                         (at->kind == IRON_TYPE_NULLABLE && at->nullable.inner &&
                          at->nullable.inner->kind == IRON_TYPE_INTERFACE);
            IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", lv, span);
            if (pin) pin->call.pin_grows = grows;
            TempOwned lp = { lv, lists[li]->type, false, false, true, false, NULL, false, grows, false };
            arrput(*temps, lp);
        }
        IronLIR_ValueId key = emit_alloca_in_entry(ctx, at, "__held_at", span);
        /* An element of a list of interface values (#2033) is held by its
         * entry in the order of the list, which `place`, the read of the
         * element, names. The operation is given the bytes in the key of
         * the hold: emit_c.c puts a copy of a large implementor there,
         * which the list lends through a pointer into its column, where
         * another element moves in when this one leaves. The third
         * operand says that the hold is of this kind. */
        if (at->kind == IRON_TYPE_INTERFACE &&
            (operand_split_element(ae) || value_reads_split_element(ctx, place))) {
            iron_lir_store(ctx->current_func, ctx->current_block, key, av, span);
            IronLIR_ValueId eargs[3] = { place, key, av };
            IronLIR_Instr *eheld = iron_lir_call(ctx->current_func, ctx->current_block, NULL,
                                                 href->id, eargs, 3, NULL, span);
            if (eheld) eheld->call.subject_hold = ctx->hold_for_subject;
            TempOwned to = { key, at, false, false, false, true, NULL, false, false, false };
            arrput(*temps, to);
            IronLIR_Instr *lent = iron_lir_load(ctx->current_func, ctx->current_block, key, at, span);
            if (lent) av = lent->id;
            if (slot) *slot = av;
            return av;
        }
        /* An interface value: the hold yields the value the operation is
         * given (#2088). The key takes the bytes of the place, and where
         * the value can lie behind a pointer (a large variant) the key is
         * pointed at a copy of that cell, so the operation reads the value
         * as it was when the hold started whatever its size. The third
         * operand is the value read from the place: the hold stands for it
         * again where it is removed or has no cell to copy
         * (prune_match_holds, emit_c.c). */
        const Iron_Type *kit = at && at->kind == IRON_TYPE_NULLABLE ? at->nullable.inner : at;
        Iron_Type *vt = given ? given->type : NULL;
        bool yields = kit && kit->kind == IRON_TYPE_INTERFACE && vt &&
                      (iron_type_equals(vt, at) || iron_type_equals(vt, kit));
        IronLIR_ValueId hargs[3] = { place, key, av };
        IronLIR_Instr *held = iron_lir_call(ctx->current_func, ctx->current_block, NULL, href->id,
                                            hargs, yields ? 3 : 2, yields ? vt : NULL, span);
        /* A part of a `for` variable that is kept for the round: the
         * operation is given what the variable reads, the value the
         * element had when the round started, and not what the element
         * holds by now (#2326). The round keeps that value alive. */
        if (yields && held && of_element)
            held->call.hold_key_round = for_variable_kept(ctx, given);
        if (held) held->call.subject_hold = ctx->hold_for_subject;
        TempOwned to = { key, at, false, false, false, true, NULL, false, false, false };
        arrput(*temps, to);
        return yields && held ? held->id : av;
    }
    if (kind == HOLD_LENT) {
        /* What the value owns is kept, not the value: the bytes the
         * operation is given are stored in a slot of the operand's type,
         * every counted part is retained and every buffer pinned from
         * them, and the same bytes say what to let go afterwards. */
        IronLIR_ValueId key = emit_alloca_in_entry(ctx, at, "__lent", span);
        iron_lir_store(ctx->current_func, ctx->current_block, key, av, span);
        IronLIR_Instr *kept = emit_lifecycle_glue_call(ctx, "$lent_pin", key, span);
        if (!kept) return av;
        kept->call.own_read = ctx->keep_own_read;
        TempOwned to = { key, at, false, false, false, false, NULL, true, false, false };
        arrput(*temps, to);
        bool is_guarded = false;
        if (guarded) {
            is_guarded = note_lent_guard(ctx, temps, ae, given, guard_at, key, span);
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) return av;
        }
        /* A value lent as a guarded copy (#2420): the keep yields the
         * kept bytes, and a parameter that takes an address is given
         * theirs, as for a value that owns only a `Box`. Without its
         * guard the value is lent where it lies: what it owns stays kept,
         * which stops no program that the guard would not stop. The
         * variable of a `for` loop goes the same way: its keep yields the
         * bytes the variable read, and where the guard is taken out (an
         * element of a list kept in columns) the operation is given the
         * variable as before. */
        if (guarded_copy) {
            if (!is_guarded && type_lent_unkept(ctx, at, 0) != 0) return av;
            /* The record of an object declared `nocopy` names bytes of
             * the place. In an element of a growable list they lie in the
             * buffer of the list: the lists the place is read out of are
             * pinned for the operation with the pin under which a list
             * may grow and its other elements may come and go, the record
             * following the element (#2310). Clearing, replacing or
             * freeing the list releases the object the operation reads a
             * copy of and stops the program, as it did when the value was
             * lent where it lies. */
            if (is_guarded && type_holds_declared_nocopy(at, 0)) {
                IronHIR_Expr *lists[4];
                int list_count = hold_subject_lists(ctx, ae, lists, 4);
                for (int li = 0; li < list_count; li++) {
                    IronLIR_ValueId lv = lower_expr(ctx, lists[li]);
                    if (lv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                        block_is_terminated(ctx->current_block))
                        return av;
                    IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", lv, span);
                    if (pin) pin->call.pin_grows = true;
                    TempOwned lp = { lv, lists[li]->type, false, false, true, false, NULL, false, true, false };
                    arrput(*temps, lp);
                }
            }
            arrput(kept->call.args, av);
            kept->call.arg_count = 2;
            kept->type = at;
            if (slot) *slot = kept->id;
            return kept->id;
        }
        /* A value that holds an interface value: the keep yields the value
         * the operation is given, as the hold of an interface value does
         * (#2088). Where an interface value in it can lie behind a pointer
         * the slot is pointed at a copy of that cell and the operation
         * reads the slot; elsewhere the keep stands for `av` again
         * (prune_iter_pins, emit_settle_lent_holds). */
        if (iron_type_held_interface(at)) {
            arrput(kept->call.args, av);
            kept->call.arg_count = 2;
            kept->type = at;
            return kept->id;
        }
        /* A value a parameter borrows through a pointer because it owns a
         * `Box` (#2319): the pointer would be to the caller's place, and
         * the callee would read what a function value it runs leaves
         * there. The keep yields the kept bytes in the same way, and a
         * parameter that takes an address is given theirs. */
        if (iron_lir_lent_by_copy(ctx->lir_module, at) && of_element) {
            /* The variable of a `for` loop: the bytes it has are those of
             * its round, and a read of the variable may be rendered as a
             * read of the element where the list keeps it, which the body
             * may have written since the round began. The operation is
             * given the kept bytes whether or not the keep stays. */
            if (slot) *slot = key;
            IronLIR_Instr *lent = iron_lir_load(ctx->current_func, ctx->current_block, key, at, span);
            return lent ? lent->id : av;
        }
        if (iron_lir_lent_by_copy(ctx->lir_module, at)) {
            arrput(kept->call.args, av);
            kept->call.arg_count = 2;
            kept->type = at;
            if (slot) *slot = kept->id;
            return kept->id;
        }
        return av;
    }
    if (kind == HOLD_MAP) {
        Iron_Type *token_t = iron_type_make_ptr(ctx->lir_arena,
                                                iron_type_make_primitive(IRON_TYPE_UINT8), true);
        IronLIR_ValueId token = intr_call(ctx, "__hash.pin", NULL, &av, 1, token_t, true, span);
        TempOwned to = { token, NULL, false, false, true, false, NULL, false, false, false };
        arrput(*temps, to);
        return av;
    }
    IronLIR_ValueId ts = emit_alloca_in_entry(ctx, at, "__held", span);
    iron_lir_store(ctx->current_func, ctx->current_block, ts, av, span);
    IronLIR_Instr *copy = emit_lifecycle_glue_call(ctx, "$copy", ts, span);
    if (copy && for_callee) {
        copy->call.hold_for = for_callee;
        ctx->lir_module->has_callee_holds = true;
    } else {
        for_callee = NULL;
    }
    TempOwned to = { ts, at, true, false, false, false, for_callee, false, false, false };
    arrput(*temps, to);
    if (slot) *slot = ts;
    return iron_lir_load(ctx->current_func, ctx->current_block, ts, at, span)->id;
}

/* ── An object converted to an interface at the call (#2572) ─────────────
 * An object of a concrete type that is given to a parameter of interface
 * type is wrapped where the call is written (`<I>_from_<T>(value)` in
 * emit_c.c, also behind the cast to an optional), and the wrapping copies
 * its bytes into the interface value. So the callee reads a copy whatever
 * the keep of the object is: of an object declared `nocopy`, which a
 * parameter of its own type borrows, and of an object that owns a list, a
 * table or a `Box`, which is lent where it lies. That copy is the one a
 * call reads of an interface value read from a place (#2391, #2384), and
 * the same record is made for it: the guard of the bytes the operand was
 * read from is marked `call.converted`, and the emitter records under it
 * the objects declared `nocopy` in those bytes and, for a value that owns
 * a list, a table or a `Box`, the bytes themselves. A method that changes
 * the object where it is kept while the call runs then stops the program,
 * as it does for a variable of the interface type.
 *
 * The operand has such a record when its place has one address the guard
 * can name (lent_guard_place) and the lists it is read out of can be
 * pinned by name, so that the record follows an element (#2310). A `heap`
 * or arena binding, an element of a list in columns, what `get` of a map
 * lends, an element behind an index that runs code, and an element of a
 * bounded vector that owns a list and holds no object declared `nocopy`
 * have none. */
static bool place_in_bounded_vector(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            /* (an array of fixed size is lowered as a bounded vector that
             * is full: its elements stay where they are, and `reverse`
             * takes their records along) */
            if (at && at->kind == IRON_TYPE_ARRAY && at->array.is_bounded && !at->array.was_fixed)
                return true;
            e = e->index.array;
        } else {
            return false;
        }
    }
    return false;
}

/* Whether operand `e` is an element of a list laid out in columns, or a
 * part of one in its bytes (the walk of operand_read_as_copy). */
static bool operand_in_columns(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            const IronHIR_Expr *base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return false;
            e = base;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY) return false;
            if (at->array.size < 0 && !at->array.is_bounded) return at->array.layout_hint == 1;
            e = e->index.array;
        } else {
            return false;
        }
    }
    return false;
}

static bool operand_converts(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *ae, const Iron_Type *pt) {
    if (!ae || !ae->type || ctx->no_lent_guard) return false;
    if (!param_converts_object(pt, ae->type)) return false;
    /* What `get` of a map lends has no address to record, and an element
     * of a list in columns has one address per member. The pin of a list
     * in columns stops the list where its other elements come and go
     * (#2917), so it is taken only for the objects below. */
    if (operand_read_as_copy(ae)) {
        /* An element of a list in columns that is or holds an object
         * declared `nocopy` is recorded member by member, each where its
         * column has it (#2938); the list is pinned for the call, as it
         * is for the guard of such an element (#2580). A value there that
         * only owns a list is not recorded here: what it shares with its
         * copy is the elements of that list (#2876). */
        return operand_in_columns(ae) && type_holds_declared_nocopy(ae->type, 0);
    }
    if (type_holds_declared_nocopy(ae->type, 0)) return true;
    /* The elements of a bounded vector take along, where they move, the
     * records of a part nothing keeps and of a held place, which a value
     * that only owns a list is not: its record would stay at the address
     * and answer for the element that moved in. */
    if (place_in_bounded_vector(ae)) return false;
    return type_is_lent_kind(ae->type) || iron_lir_lent_by_copy(ctx->lir_module, ae->type);
}

/* Each `shared` handle the place lowered to `place` is read through is
 * retained until the operation is done: the callee of a converted operand
 * reads a copy of bytes that share what the object behind the handle
 * owns, and a function it runs that replaces the handle would free that
 * under it (`use(s.t, func() { s = shared Outer() })`). The walk is that
 * of hold_address_place, which keeps the same handles for a parameter
 * that is given the address. */
static void hold_place_handles(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronLIR_ValueId place,
                               Iron_Span span) {
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_ValueId v = place;
    for (int depth = 0; depth < 256; depth++) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return;
        IronLIR_ValueId below;
        if (d->kind == IRON_LIR_GET_INDEX) below = d->index.array;
        else if (d->kind == IRON_LIR_GET_FIELD) below = d->field.object;
        else if (d->kind == IRON_LIR_CAST) below = d->cast.value;
        else return;
        if (below == IRON_LIR_VALUE_INVALID) return;
        IronLIR_Instr *bd = below < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[below] : NULL;
        Iron_Type *bt = bd ? bd->type
                      : below >= 1 && below <= (IronLIR_ValueId)fn->param_count ? fn->params[below - 1].type
                      : NULL;
        if (d->kind == IRON_LIR_GET_FIELD && bt &&
            (bt->kind == IRON_TYPE_RC || type_is_nullable_rc(bt))) {
            emit_rc_retain_for_type(ctx, bt, below, span);
            TempOwned to = { below, bt, false, false, false, false, NULL, false, false, false };
            arrput(*temps, to);
        }
        v = below;
    }
}

/* Each growable list the read `v` went through on the way to its value is
 * pinned until the operation is done, with the pin under which a list may
 * grow (#2310): the buffer is that of the list as it was read. */
static void pin_lists_read(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronLIR_ValueId v, Iron_Span span) {
    IronLIR_Func *fn = ctx->current_func;
    for (int depth = 0; depth < 256; depth++) {
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return;
        if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d->kind == IRON_LIR_CAST) v = d->cast.value;
        else if (d->kind == IRON_LIR_GET_INDEX) {
            v = d->index.array;
            IronLIR_Instr *ld = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                                ? fn->value_table[v] : NULL;
            if (!ld || !ld->type || !match_growable_list(ld->type)) continue;
            IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", v, span);
            if (pin) pin->call.pin_grows = true;
            TempOwned lp = { v, ld->type, false, false, true, false, NULL, false, true, false };
            arrput(*temps, lp);
        } else return;
    }
}

/* The optional place that `v`, the value a null check found in it, was
 * read from, where a `T?` parameter of type `pt` borrows its argument: the
 * parameter is given that place. Wrapped again, the value was a copy of
 * bytes that the caller's place went on to release (#3068). INVALID: `v`
 * is no such read. */
static IronLIR_ValueId lent_optional_place(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v, const Iron_Type *pt) {
    IronLIR_Func *fn = ctx->current_func;
    if (!pt || pt->kind != IRON_TYPE_NULLABLE || v == IRON_LIR_VALUE_INVALID ||
        v >= (IronLIR_ValueId)arrlen(fn->value_table))
        return IRON_LIR_VALUE_INVALID;
    IronLIR_Instr *cast = fn->value_table[v];
    if (!cast || cast->kind != IRON_LIR_CAST || !cast->type || cast->type->kind == IRON_TYPE_NULLABLE)
        return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId from = cast->cast.value;
    const Iron_Type *ft = NULL;
    if (from != IRON_LIR_VALUE_INVALID && from <= (IronLIR_ValueId)fn->param_count)
        ft = fn->params[from - 1].type;
    else if (from != IRON_LIR_VALUE_INVALID && from < (IronLIR_ValueId)arrlen(fn->value_table) &&
             fn->value_table[from])
        ft = fn->value_table[from]->type;
    return ft && iron_type_equals(ft, pt) ? from : IRON_LIR_VALUE_INVALID;
}

static IronLIR_ValueId note_operand_for(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronHIR_Expr *ae,
                                        IronLIR_ValueId av, int hold, IronLIR_ValueId *slot,
                                        const Iron_Type *pt, bool source, Iron_Span span) {
    IronHIR_Expr *place = hold != HOLD_NO && ae ? operand_keep_place(ctx, ae) : NULL;
    /* An array whose elements are or hold an object declared `nocopy`,
     * given to a function that hands out a view of it (#3111): the callee
     * reads the copy it makes on entry, wherever the array lies, so the
     * same record is made as for a converted object. A list on the way that
     * is not a place to read again (`g[next()].rs[0].xs`) is pinned by the
     * read of the argument. */
    bool copied = source && place && !ctx->no_lent_guard && type_holds_declared_nocopy(place->type, 0);
    bool converts = place && av != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block) &&
                    (copied || operand_converts(ctx, place, pt)) &&
                    (place_lists_pinned_by_name(place) ||
                     (place == ae && (copied || place_in_list_behind_value(place))));
    if (!converts) {
        /* (an operand lowered inside the keep of a converted one) */
        bool outer = ctx->operand_converted;
        ctx->operand_converted = false;
        IronLIR_ValueId plain = note_operand_kept(ctx, temps, ae, av, hold, slot, span);
        ctx->operand_converted = outer;
        return plain;
    }
    /* The guard the keep takes for the operand is the one that is marked.
     * Where the keep takes none, one is taken here, on the place the
     * operand was read from. */
    int before = ctx->converted_guards;
    ctx->operand_converted = true;
    IronLIR_ValueId given = note_operand_kept(ctx, temps, ae, av, hold, slot, span);
    bool guarded = ctx->converted_guards != before;
    if (!guarded && ctx->current_block && !block_is_terminated(ctx->current_block))
        guarded = note_lent_guard(ctx, temps, place, ae, av, IRON_LIR_VALUE_INVALID, span);
    ctx->operand_converted = false;
    if (!guarded || !ctx->current_block || block_is_terminated(ctx->current_block)) return given;
    hold_place_handles(ctx, temps, av, span);
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return given;
    /* The record names bytes of the place. In an element of a growable
     * list they lie in the buffer of the list: the lists the place is read
     * out of are pinned for the operation with the pin under which a list
     * may grow and its other elements may come and go, the record
     * following the element (#2310), as for a value lent as a guarded
     * copy (#2420). */
    IronHIR_Expr *lists[4];
    if (!place_lists_pinned_by_name(place)) {
        /* A list behind a value is not named a second time: the lists are
         * those the read of the operand went through. */
        pin_lists_read(ctx, temps, av, span);
        return given;
    }
    int list_count = hold_subject_lists(ctx, place, lists, 4);
    for (int li = 0; li < list_count; li++) {
        IronLIR_ValueId lv = lower_expr(ctx, lists[li]);
        if (lv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return given;
        IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", lv, span);
        if (pin) pin->call.pin_grows = true;
        TempOwned lp = { lv, lists[li]->type, false, false, true, false, NULL, false, true, false };
        arrput(*temps, lp);
    }
    return given;
}

static IronLIR_ValueId note_operand(HIR_to_LIR_Ctx *ctx, TempOwned **temps, IronHIR_Expr *ae,
                                    IronLIR_ValueId av, int hold, IronLIR_ValueId *slot,
                                    Iron_Span span) {
    const Iron_Type *pt = ctx->operand_param_type;
    bool lent = ctx->operand_param_lent;
    ctx->operand_param_type = NULL;
    ctx->operand_param_lent = false;
    bool source = ctx->operand_source;
    ctx->operand_source = false;
    IronLIR_ValueId given = note_operand_for(ctx, temps, ae, av, hold, slot, pt, source, span);
    IronLIR_ValueId place = lent ? lent_optional_place(ctx, given, pt) : IRON_LIR_VALUE_INVALID;
    if (place == IRON_LIR_VALUE_INVALID) return given;
    if (slot) *slot = place;
    return place;
}

/* Whether an argument of type `at` given to a parameter of type `pt` that
 * is lent its argument is an object declared `nocopy` where the parameter
 * is the optional of it (#3180). It is given as to a parameter of its own
 * type: by the address of its place, which says that it is no optional
 * (IRON_LENT_PLAIN_BIT). Wrapped, it was a copy of bytes the callee went
 * on to read after the object had been replaced in its place. */
static bool lends_plain(const Iron_Type *pt, const IronHIR_Expr *ae) {
    return ae && ae->type && iron_type_lends_plain(pt) &&
           iron_type_equals(pt->nullable.inner, ae->type);
}

/* An operand kept when the call is made, and the values its indexes had
 * where it is written. */
typedef struct {
    IronHIR_Expr *expr;
    struct AskedIndexes indexes;
} LateKeep;

/* The reading of an operand that may be kept later: `on` while its
 * computed indexes are being noted. */
typedef struct {
    struct AskedIndexes outer, mine;
    bool on;
    bool again;      /* the place can be read a second time */
} RoundRead;

/* Before operand `e` is lowered. A part of the variable of a round is read
 * a second time when the call is made (keep_round_operands), after the
 * later operands ran: it is the same place then, a binding and fields and
 * elements of it, as long as every index is the value it was here
 * (`d.tails[j]` with a `j` that a later operand changes, `d.tails[next()]`).
 * An index that is not a literal is noted for that reading. */
static RoundRead round_read_begin(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    RoundRead r = { .on = false, .again = false };
    if (!operand_kept_in_round(ctx, e)) return r;
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) {
            r.again = true;
            break;
        }
        if (e->kind == IRON_HIR_EXPR_CAST) {
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX && e->index.index) {
            if (e->index.index->kind != IRON_HIR_EXPR_INT_LIT) {
                if (r.mine.count == (int)(sizeof r.mine.expr / sizeof r.mine.expr[0])) return r;
                r.mine.value[r.mine.count] = IRON_LIR_VALUE_INVALID;
                r.mine.expr[r.mine.count++] = e->index.index;
            }
            e = e->index.array;
        } else {
            return r;
        }
    }
    if (r.again && r.mine.count > 0) {
        r.outer = ctx->asked_indexes;
        ctx->asked_indexes = r.mine;
        r.on = true;
    }
    return r;
}

/* After it was lowered. */
static void round_read_end(HIR_to_LIR_Ctx *ctx, RoundRead *r) {
    if (!r->on) return;
    r->mine = ctx->asked_indexes;
    ctx->asked_indexes = r->outer;
    r->on = false;
    for (int i = 0; i < r->mine.count; i++)
        if (r->mine.value[i] == IRON_LIR_VALUE_INVALID || r->mine.value[i] == ASKED_INDEX_TWICE)
            r->again = false;
}

/* An operand that is a part of the variable of a round
 * (operand_kept_in_round, #3027) and that the callee is given the address
 * of is read by the callee, not where it is written: a later operand that
 * changes the element is seen by it, as it should be. What the value owns
 * is then kept from the bytes it has when the call is made
 * (keep_round_operands): kept before the later operands ran, it stopped
 * `d.show(grow())`, where nothing reads what `grow` moved. Returns whether
 * the keep of `ae` waits for the call. */
static bool round_operand_waits(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *ae, const Iron_Type *pt, bool lent,
                                int hold, const RoundRead *read, LateKeep **late) {
    if (hold == HOLD_NO || !lent || !ae || !ae->type || !pt || !iron_type_equals(pt, ae->type) ||
        operand_lent_guarded(ctx, ae) != 0 || !operand_kept_in_round(ctx, ae) ||
        !read->again)
        return false;
    LateKeep keep = { ae, read->mine };
    arrput(*late, keep);
    return true;
}

/* The operands that waited, kept now: every operand has been evaluated and
 * the call is next. */
static void keep_round_operands(HIR_to_LIR_Ctx *ctx, TempOwned **temps, LateKeep **late,
                                Iron_Span span) {
    for (ptrdiff_t i = 0; i < arrlen(*late); i++) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;
        struct AskedIndexes outer = ctx->asked_indexes;
        ctx->asked_indexes = (*late)[i].indexes;
        ctx->asked_indexes.replay = true;
        IronLIR_ValueId read = lower_expr(ctx, (*late)[i].expr);
        ctx->keep_own_read = true;
        (void)note_operand(ctx, temps, (*late)[i].expr, read, HOLD_YES, NULL, span);
        ctx->keep_own_read = false;
        ctx->asked_indexes = outer;
    }
    arrfree(*late);
}

/* The receiver of a method that does not change it and takes it through a
 * pointer, because it has a part that is never copied, where that receiver
 * is a part of the variable of a round: the method is given the address of
 * the variable, and what the value there owns is kept for the call, as it
 * is for a parameter. */
static void note_round_receiver(HIR_to_LIR_Ctx *ctx, TempOwned **temps, const IronHIR_Func *callee,
                                IronHIR_Expr **ops, int n, int at, bool *by_addr, bool callee_runs,
                                IronLIR_ValueId self_val, const RoundRead *read, LateKeep **late,
                                Iron_Span span) {
    IronHIR_Expr *recv = ops[at];
    if (!callee || !callee->is_lent_receiver_method || self_val == IRON_LIR_VALUE_INVALID ||
        !ctx->current_block || block_is_terminated(ctx->current_block) ||
        operand_lent_guarded(ctx, recv) != 0 || !operand_kept_in_round(ctx, recv))
        return;
    bool saved = by_addr[at];
    by_addr[at] = false;     /* the method cannot write its receiver */
    int hold = operand_needs_hold(ctx, ops, n, at, false, by_addr, callee_runs);
    by_addr[at] = saved;
    if (hold == HOLD_NO || round_operand_waits(ctx, recv, recv->type, true, hold, read, late)) return;
    /* (A place that is not found a second time: `self_val` is the read.) */
    (void)note_operand(ctx, temps, recv, self_val, hold, NULL, span);
}

/* The parts of a value of type `t` that an operand is held by its place
 * for, in the value's own bytes (a field, an element of a tuple, of a
 * fixed array or of a bounded vector, the value of an optional; not behind
 * a list, a table or a box): an interface value, or an enum whose copy
 * makes another value (hold_kind). Such a part read out of a `for`
 * variable and lent to a call, or matched, is held where it is: what is
 * released there is parked and freed when the call returns or the arm
 * ends. That is inside the round, so a round that has pinned the buffers
 * and cells of the part holds its place as well (keep_for_round, #2326).
 * An enum whose copy is a count (payloads of Strings, handles and plain
 * values) is no such part: nothing in it is pinned.
 *
 * ROUND_PARTS_HELD: there is such a part. ROUND_PARTS_UNREACHED: there may
 * be one where the walk of the generated code does not go
 * (emit_parts_holds walks the same kinds in the same way). */
enum { ROUND_PARTS_HELD = 1, ROUND_PARTS_UNREACHED = 2 };

static int round_parts_held_by_place(HIR_to_LIR_Ctx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(int, seen, round_parts_held_by_place(ctx, t, &start));
    if (!t || !iron_type_enter(seen, t)) return 0;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE:
            return t->interface.decl ? ROUND_PARTS_HELD : ROUND_PARTS_UNREACHED;
        case IRON_TYPE_NULLABLE:
            return round_parts_held_by_place(ctx, t->nullable.inner, seen);
        case IRON_TYPE_ARRAY: {
            if (t->array.size < 0 && !t->array.is_bounded) return 0;
            /* Only a bounded vector is walked: an array kept in a field is
             * one. (The same part means another answer there: a walk of
             * its own.) */
            if (!t->array.is_bounded)
                return round_parts_held_by_place(ctx, t->array.elem, NULL) ? ROUND_PARTS_UNREACHED : 0;
            return round_parts_held_by_place(ctx, t->array.elem, seen);
        }
        case IRON_TYPE_TUPLE: {
            int in = 0;
            for (int i = 0; i < t->tuple.elem_count; i++)
                in |= round_parts_held_by_place(ctx, t->tuple.elem_types[i], seen);
            return in;
        }
        case IRON_TYPE_ENUM:
            return t->enu.decl && t->enu.decl->has_payloads &&
                   !iron_lir_copy_is_retain(ctx->lir_module, t) ? ROUND_PARTS_HELD : 0;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od) return 0;
            if (t->object.elem && od->name &&
                (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0 ||
                 strcmp(od->name, "Box") == 0))
                return 0;
            int in = 0;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                in |= round_parts_held_by_place(ctx, ft, seen);
            }
            return in;
        }
        default:
            return 0;
    }
}

/* Whether a value of type `t` may hold, in its own bytes (a field, an
 * element of a tuple, of an array of fixed size or of a bounded vector,
 * the value of an optional, the payload of an enum that is not in a cell;
 * not behind a list, a table, a box or a handle), an object with a `drop`
 * block. An interface value does when an object declared to implement it
 * does; the implementors that are built are known where the code is
 * written, and nothing is written there when none of those has one
 * (emit_type_drop_part). Such a part of the element of a `for` loop is
 * guarded for the round (keep_for_round, #2382). */
static bool round_drop_part(HIR_to_LIR_Ctx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, round_drop_part(ctx, t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE: {
            /* One of the objects declared to implement it has such a part
             * (a generic one is not looked into: it may). */
            const Iron_Program *p = ctx->program;
            const Iron_InterfaceDecl *id = t->interface.decl;
            if (!p || !id || !id->name) return true;
            int n = p->decl_count + p->prelude_decl_count;
            for (int i = 0; i < n; i++) {
                const Iron_Node *d = p->decls[i];
                if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
                const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
                bool names = false;
                for (int j = 0; j < od->implements_count && !names; j++)
                    names = od->implements_names[j] && strcmp(od->implements_names[j], id->name) == 0;
                if (!names) continue;
                if (od->generic_param_count > 0) return true;
                const char *on = od->is_patch && od->target_type_name ? od->target_type_name : od->name;
                const Iron_ObjectDecl *whole = NULL;
                for (int k = 0; on && k < n && !whole; k++) {
                    const Iron_Node *e = p->decls[k];
                    if (!e || e->kind != IRON_NODE_OBJECT_DECL) continue;
                    const Iron_ObjectDecl *eo = (const Iron_ObjectDecl *)e;
                    if (!eo->is_patch && eo->name && strcmp(eo->name, on) == 0) whole = eo;
                }
                if (!whole) return true;
                Iron_Type probe;
                memset(&probe, 0, sizeof(probe));
                probe.kind = IRON_TYPE_OBJECT;
                probe.object.decl = (Iron_ObjectDecl *)whole;
                if (round_drop_part(ctx, &probe, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_NULLABLE:
            return round_drop_part(ctx, t->nullable.inner, seen);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !t->array.is_bounded) return false;
            return round_drop_part(ctx, t->array.elem, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (t->tuple.elem_types && round_drop_part(ctx, t->tuple.elem_types[i], seen))
                    return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
            for (int j = 0; j < ed->variant_count; j++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
                if (!ev || !t->enu.variant_payload_types[j]) continue;
                for (int k = 0; k < ev->payload_count; k++) {
                    if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                        t->enu.payload_is_boxed[j][k])
                        continue;
                    if (round_drop_part(ctx, t->enu.variant_payload_types[j][k], seen))
                        return true;
                }
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return false;
            if (t->object.elem &&
                (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0 ||
                 strcmp(od->name, "Box") == 0))
                return false;
            /* A lock, a channel and a file are released by the runtime,
             * and the round keeps them by what they own (#2381). */
            if ((t->object.elem && (strcmp(od->name, "Mutex") == 0 || strcmp(od->name, "RWLock") == 0 ||
                                    strcmp(od->name, "Channel") == 0)) ||
                strcmp(od->name, "FileHandle") == 0)
                return false;
            ptrdiff_t gi = ctx->lir_module ? shgeti(ctx->lir_module->user_glue, od->name) : -1;
            if (gi >= 0 && (ctx->lir_module->user_glue[gi].value & 1)) return true;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (round_drop_part(ctx, ft, seen)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* ── The variable of a `for` loop, kept for the round (#2136, #2287) ─────
 * The variable of `for s in xs` is the bytes of the element, copied without
 * a retain. Code the round runs may replace the element where it sits: a
 * function the body calls, a method, a function value read out of a field,
 * a method reached through an interface, a foreign function. The list does
 * not change, so the pin of the loop does not stop it, and the variable
 * goes on naming what the replaced element owned. A keep taken at a call
 * (operand_needs_hold_for) ends with the call; the variable is read after
 * it.
 *
 * So the element is kept from the start of the round to its end, on every
 * way out of the round:
 * The keep is the one an operand lent by value gets for a call
 * (operand_hold_kind), taken for the round:
 *   - an interface value, an optional one, or an enum whose copy makes
 *     another value, in an element that is held by its address: the place
 *     is held ($match_hold, with the lists on the way pinned), and what
 *     is released there while the round runs is parked until its end;
 *   - a value that may be copied implicitly and owns no list, map or set
 *     (a String, a function value, an object, tuple, optional or enum
 *     made of these, of handles and of plain values): the copy a `val`
 *     binding would make, in a slot of the round, dropped when the round
 *     ends. A copy that is only a count leaves the variable reading its
 *     own bytes; one that is another value (a recursive enum in a list,
 *     whose cells are copied) is what the variable reads;
 *   - a handle, a list, a map or a set, a value that owns one, and one
 *     whose copy or drop would run a block of the program: what it owns
 *     is kept from its bytes ($lent_pin, #2027): every counted part is
 *     retained and every buffer pinned. Nothing is cloned and no block of
 *     the program runs, and the variable goes on reading what it read
 *     before: a change behind a buffer it shares with the element (an
 *     element of a list the element owns, assigned in the round) is seen
 *     as it always was. A change that only releases counted parts goes
 *     on; one that frees or moves a buffer the variable may read stops
 *     the program with the pin's panic, the run-time end of what E0377
 *     rejects where the checker sees it. A clone for the round was tried
 *     and not taken: it changes what an accepted program prints
 *     (borrow_accept/for_element_near_misses.iron reads through such a
 *     buffer), and what it prints would depend on whether the round
 *     happens to run other code that keeps it.
 *     A value with a part that is never copied (a `Box`, a `nocopy`
 *     object, an interface value with such an implementor) is kept the
 *     same way, the cell of a box pinned like a buffer (#2360).
 * The keep is the same in a build with the borrow checker and in one
 * without: the checker does not follow a function value read out of
 * storage, so it proves nothing about such a round.
 *
 * A round that runs nothing of the kind needs none, and that is most
 * loops. The instructions of each keep carry its number
 * (IronLIR_Instr.round_keep: positive for what starts it, negative for
 * what ends it), and iron_lir_prune_round_keeps takes the whole keep out
 * again where nothing between its start and its ends may change a place
 * that is not a local of the function (shared_change.h): the question a
 * function asks about what it was lent, asked of the round.
 *
 * An object with a `drop` block that lies in the bytes of the element
 * (the element itself, a field, the value of an optional, an element of
 * an array of fixed size) has one owner, and nothing above keeps it: when
 * the round replaces it, its `drop` block runs and the variable would go
 * on reading an object that was dropped (#2382). So the element is
 * guarded where it lies for as long as the keep lasts
 * (`$round_guard(element, slot)`, iron_lent_guard_round): releasing such
 * an object there, or moving it out, stops the program before the block
 * runs, the rule a part of a lent interface value follows (#2320). The
 * guard is a part of the keep: it is taken out with it, ends where it
 * ends, and an element with such a part that has no other keep (a
 * `nocopy` object) has this one. Not guarded: an element that is held by
 * its place (what is released there is parked until the round ends, and
 * the hold guards an interface value itself).
 *
 * Not kept: the variable of a loop over a temporary, which the loop owns;
 * over an array of fixed size or a bounded vector, which the loop reads
 * out of a copy of its own that does not yet own what it copied (#2136);
 * a value that owns nothing; and an interface value kept in the column of
 * its implementor, which has no one address to hold (#2033; the loop
 * holds it itself, #2218).
 *
 * A value that holds a lock, a channel or a file has no keep as an operand
 * (operand_hold_kind: it is lent where it lies). The variable of a loop is
 * the bytes of such an element all the same, and is kept by what it owns:
 * a `Mutex`, an `RWLock` and a `Channel` are counted, and the keep takes a
 * count; a `FileHandle` owns no memory (#2381).
 *
 * A value kept by what it owns that holds, in its own bytes, an interface
 * value or an enum whose copy makes another value has the places of those
 * parts held for the round as well (`$parts_hold`, #2326): a release there
 * is parked until the round ends. Without that, a call or an arm in the
 * round that holds such a place would free the parked value when it ends,
 * under the round's pins on the buffers and cells of that same value. */
/* ── The copy a loop over an array owns (#2136) ───────────────────────────
 * A loop over an array of fixed size or a bounded vector reads every
 * element out of a copy of the array it took when it started: the bytes,
 * with no count taken. Code a round runs may replace an element where the
 * array is kept, and the copy then names what that element owned: the
 * variable of the same round reads freed memory, and so does the variable
 * of a later round whose element an earlier round replaced.
 *
 * So the copy owns what it copied (the decision on #2136), in a slot of
 * the loop, from where the loop starts to every way out of it:
 *   LOOP_COPY_VALUE  the copy a `val` binding would make of the array
 *       (`$copy`: a count for a String, a handle or a function value,
 *       cells of its own for a recursive enum), dropped when the loop is
 *       left. For the elements a round of a loop over a list keeps by a
 *       copy (keep_for_round, HOLD_COPY).
 *   LOOP_COPY_COUNTS  the bytes, with every counted part retained
 *       (`$lent_pin_round`, which runs no block of the program and has
 *       nothing to pin here), released when the loop is left. For an
 *       element that is not copied only because its copy or its drop
 *       would run a `copy` or `drop` block or release a handle: the
 *       block of an element the round replaces runs when it is replaced,
 *       as it did, and the variable reads memory the loop still owns.
 *   LOOP_COPY_PINS  the bytes, with every counted part retained and
 *       every buffer and cell pinned (`$loop_pin`: the walk of
 *       `$lent_pin_round` over every element), for an element that is or
 *       owns a list, a map, a set or a `Box`, or holds a part that is
 *       never copied (a `nocopy` object, a lock, a channel): a copy would
 *       clone a buffer, or may not be made. This is the keep the round of
 *       a loop over a list has on its one element (keep_for_round), taken
 *       for every element the loop has still to read. The end of a round
 *       lets go what the element of that round owns (`$loop_unpin_at`, by
 *       the index of the round) and counts it (`__for_done`), and every
 *       way out of the loop lets go what the elements from that count on
 *       own (`$loop_unpin_rest`). A change that only releases counted
 *       parts goes on, and the variable reads what the element had; one
 *       that frees or moves a buffer or a cell of an element the loop is
 *       reading or has still to read stops the program with the pin's
 *       panic, the run-time end of what E0377 rejects where the checker
 *       sees it; a change of an element the loop has finished with is not
 *       stopped. The count is kept in the code of the function (a load,
 *       an add and a store beside the glue), not written by the glue:
 *       every pass sees what the slot holds.
 * Every round reads its element out of that slot. Nothing else can name
 * it, so the variable needs no hold on the element in the array
 * (for_element_note is not told about it), and what a round does to the
 * array is not seen by the loop, as it was not before.
 *
 *   LOOP_COPY_HOLDS  LOOP_COPY_PINS, for an element that is or holds, in
 *       its own bytes, an interface value or an enum whose copy makes
 *       another value beside a part that is not copied
 *       (round_parts_held_by_place). The loop also holds the place of
 *       every such part of every element where the array keeps it (the
 *       second operand of `$loop_pin` names the array; the holds are those
 *       of `$parts_hold`, #2326, keyed by the part in the slot): what is
 *       released there while the loop runs is parked, and is released when
 *       the round of its element ends or the loop is left, after the pins
 *       on what it owns. So an element that is replaced whole, or whose
 *       part is, goes on being read as it was, as in a round of a loop
 *       over a list. A hold goes by the address of the place. An array in
 *       an element of a list moves when the list grows or its elements
 *       shift: those lists are pinned for the loop by the pin under which
 *       a list may grow and its other elements may be inserted and removed
 *       with the holds following (#2310, iron_list_grow_pin). Removing the
 *       element the array is in, or clearing or freeing its list, stops
 *       the program. A source that is no place the hold can name (a call,
 *       an index that would have to run twice), and a parameter taken by
 *       value, which is the function's own bytes, get LOOP_COPY_PINS alone:
 *       a replacement that frees a buffer or a cell stops with the pin's
 *       panic.
 * Every round reads its element out of that slot, and a call or an arm in
 * the round takes no hold of its own on the element in the array.
 *
 * The copy is a keep like that of a round: its start is marked with the
 * number of the keep, the read of each round out of it with round_aux,
 * and iron_lir_prune_round_keeps takes all of it out where nothing between
 * the start of the loop and its ways out may change a place that is not a
 * local of the function. Such a loop compiles to the code it compiled to
 * before. */
enum { LOOP_COPY_NONE = 0, LOOP_COPY_VALUE, LOOP_COPY_COUNTS, LOOP_COPY_PINS, LOOP_COPY_HOLDS };

static int loop_copy_kind(HIR_to_LIR_Ctx *ctx, Iron_Type *at) {
    Iron_Type *e = at;
    for (int guard = 0; e && guard < 16 && e->kind == IRON_TYPE_ARRAY &&
                        (e->array.size >= 0 || e->array.is_bounded); guard++)
        e = e->array.elem;
    if (!e) return LOOP_COPY_NONE;
    HoldKind kind = hold_kind(ctx, e);
    if (kind == HOLD_RC) return LOOP_COPY_VALUE;    /* a handle: the copy is a count */
    if (!type_needs_drop(e, ctx->program)) return LOOP_COPY_NONE;
    if (kind == HOLD_PLACE && e->kind == IRON_TYPE_ENUM)
        kind = type_is_lent_kind(e) ? HOLD_LENT
             : type_needs_copy_fixup(e, ctx->program) ? HOLD_COPY : HOLD_NONE;
    /* An interface value, and an enum whose copy makes another value in a
     * value that is not copied: what is released at the place of such a
     * part is parked for whatever holds the place. The loop holds those
     * places itself for as long as it runs, so the parked value is let go
     * after the loop's pins on what it owns (#2136). A part the walk of
     * the generated code does not reach is not held, and its loop is as it
     * was. */
    int parts = round_parts_held_by_place(ctx, e, 0);
    if (iron_type_held_interface(e) || parts != 0) {
        if (kind == HOLD_COPY && !iron_type_lent_part(e) && !iron_type_nocopy_part(e) &&
            !type_is_lent_kind(e) && !iron_lir_copy_runs_code(ctx->lir_module, e) &&
            !iron_lir_drop_runs_code(ctx->lir_module, e))
            return LOOP_COPY_VALUE;
        if (parts & ROUND_PARTS_UNREACHED) return LOOP_COPY_NONE;
        return (parts & ROUND_PARTS_HELD) ? LOOP_COPY_HOLDS : LOOP_COPY_PINS;
    }
    /* What a `val` binding would not copy without cloning a buffer, or may
     * not copy at all: a list, a map, a set, a `Box`, a `nocopy` object,
     * a lock, a channel, or a value that holds one. */
    if (kind != HOLD_COPY || iron_type_lent_part(e) || iron_type_nocopy_part(e) || type_is_lent_kind(e))
        return LOOP_COPY_PINS;
    if (!iron_lir_copy_runs_code(ctx->lir_module, e) && !iron_lir_drop_runs_code(ctx->lir_module, e))
        return LOOP_COPY_VALUE;
    /* Kept by what it owns, and all of that is counted. */
    return LOOP_COPY_COUNTS;
}

/* The lists to pin for the holds a loop over the array at `source` takes
 * on the parts of its elements (LOOP_COPY_HOLDS), innermost first. -1 when
 * `source` is no place whose address the holds can go by: it is not a
 * binding, a field or an element all the way down, or one of the lists it
 * lies in cannot be read a second time to be pinned (an index that is
 * computed below it, more lists than are pinned for one place). */
static int loop_hold_lists(IronHIR_Expr *source, IronHIR_Expr **out, int max) {
    if (!source || !operand_place_has_address(source) || narrowed_optional_binding(source)) return -1;
    int growable = 0;
    for (const IronHIR_Expr *e = source; e;) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            const IronHIR_Expr *ix = e->index.index;
            if (!at || at->kind != IRON_TYPE_ARRAY || !ix ||
                (ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT))
                return -1;
            if (at->array.size < 0 && !at->array.is_bounded) {
                /* The columns of a `layout: soa` list do not carry the grow
                 * pin: a hold in one would stop the list's next push. */
                if (at->array.layout_hint == 1) return -1;
                growable++;
            }
            e = e->index.array;
        } else if (e->kind == IRON_HIR_EXPR_IDENT) {
            break;
        } else {
            return -1;
        }
    }
    if (growable > max) return -1;
    int n = match_subject_lists(source, out, max);
    return n == growable ? n : -1;
}

/* Whether `v`, the read of an array, names storage a hold can go by: a
 * load of a slot of the function, or a field or an element reached from
 * one, from a pointer or from a handle (emit_c.c, emit_vid_is_storage_path,
 * which has the last word). A parameter taken by value is the function's
 * own bytes: what its elements own is released where the caller keeps the
 * array, and the caller keeps it for the call. With `narrowed` also through
 * the value of an optional a null check narrowed, which lies in it. */
static bool value_reads_storage_through(IronLIR_Func *fn, IronLIR_ValueId v, int depth, bool narrowed) {
    if (depth > 32 || v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *in = fn->value_table[v];
    if (!in) return false;
    if (in->kind == IRON_LIR_LOAD) {
        IronLIR_ValueId p = in->load.ptr;
        IronLIR_Instr *slot = p != IRON_LIR_VALUE_INVALID && (ptrdiff_t)p < arrlen(fn->value_table)
                              ? fn->value_table[p] : NULL;
        return slot && slot->kind == IRON_LIR_ALLOCA && slot->alloca.alloc_type &&
               slot->alloca.alloc_type->kind != IRON_TYPE_RC &&
               slot->alloca.alloc_type->kind != IRON_TYPE_WEAK_RC &&
               slot->alloca.alloc_type->kind != IRON_TYPE_PTR;
    }
    if (narrowed && in->kind == IRON_LIR_CAST && in->cast.target_type) {
        IronLIR_ValueId of = in->cast.value;
        IronLIR_Instr *od = of != IRON_LIR_VALUE_INVALID && (ptrdiff_t)of < arrlen(fn->value_table)
                            ? fn->value_table[of] : NULL;
        const Iron_Type *ot = od ? od->type : NULL;
        if (!od && of != IRON_LIR_VALUE_INVALID && of >= 1 && of <= (IronLIR_ValueId)fn->param_count)
            ot = fn->params[of - 1].type;
        return ot && ot->kind == IRON_TYPE_NULLABLE &&
               iron_type_equals(ot->nullable.inner, in->cast.target_type) &&
               value_reads_storage_through(fn, of, depth + 1, true);
    }
    if (in->kind == IRON_LIR_GET_FIELD) {
        IronLIR_ValueId obj = in->field.object;
        IronLIR_Instr *od = obj != IRON_LIR_VALUE_INVALID && (ptrdiff_t)obj < arrlen(fn->value_table)
                            ? fn->value_table[obj] : NULL;
        const Iron_Type *ot = od ? od->type : NULL;
        /* A parameter has no instruction: its type is in the signature. */
        if (!od && obj != IRON_LIR_VALUE_INVALID && obj >= 1 && obj <= (IronLIR_ValueId)fn->param_count)
            ot = fn->params[obj - 1].type;
        if (ot && (ot->kind == IRON_TYPE_RC || ot->kind == IRON_TYPE_PTR)) return true;
        if (fn->is_mut_receiver_method && obj == 1) return true;
        return value_reads_storage_through(fn, obj, depth + 1, narrowed);
    }
    if (in->kind == IRON_LIR_GET_INDEX) {
        IronLIR_ValueId arr = in->index.array;
        IronLIR_Instr *ad = arr != IRON_LIR_VALUE_INVALID && (ptrdiff_t)arr < arrlen(fn->value_table)
                            ? fn->value_table[arr] : NULL;
        const Iron_Type *at = ad ? ad->type : NULL;
        if (!at || at->kind != IRON_TYPE_ARRAY) return false;
        if (at->array.size < 0 && !at->array.is_bounded) return true;   /* a list: its buffer */
        return value_reads_storage_through(fn, arr, depth + 1, narrowed);
    }
    return false;
}
static bool value_reads_storage(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    return value_reads_storage_through(fn, v, depth, false);
}

/* A value hold_kind gives no keep because a part of it is never copied (a
 * `Box`, a `nocopy` object, a lock, a channel, a file, an interface value
 * with such an implementor), and that owns something: the keep by what a
 * value owns reaches every part of it (emit_lent_stmt, #2360, #2381). */
static bool round_keeps_nocopy(HIR_to_LIR_Ctx *ctx, Iron_Type *t) {
    const Iron_Type *v = t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    if (!v || v->kind == IRON_TYPE_INTERFACE || v->kind == IRON_TYPE_PTR || v->kind == IRON_TYPE_VIEW)
        return false;
    if (!iron_type_lent_part(t) && !iron_type_nocopy_part(t)) return false;
    return type_needs_drop(t, ctx->program);
}

static void keep_for_round(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, IronLIR_ValueId var_alloca,
                           IronLIR_ValueId elem_val, Iron_Type *t, IronLIR_ValueId list_val,
                           const Iron_Type *lt, IronLIR_ValueId index_val, bool list_pinned,
                           Iron_Span span) {
    if (!t || elem_val == IRON_LIR_VALUE_INVALID ||
        !ctx->current_block || block_is_terminated(ctx->current_block) || ctx->defer_depth <= 0)
        return;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Block *blk = ctx->current_block;
    int from = blk->instr_count;
    IronLIR_ValueId first = fn->next_value_id;
    struct { const char *glue; IronLIR_ValueId on; } ends[8];
    int end_count = 0;

    IronHIR_Expr *var = iron_hir_expr_ident(ctx->hir, vid, iron_hir_var_name(ctx->hir, vid), t, span);
    IronHIR_Expr *place = operand_keep_place(ctx, var);
    /* An element of a list of interface values is held for an operation by
     * a hold of the whole list (#2033), under which a push that moves
     * nothing stops as well (#2310): held for a round, it would stop loops
     * that run today. Its variable is not kept here: the loop holds it by
     * its entry in the order of the list (#2218). */
    if (place != var && operand_split_element(place)) return;
    /* The element of a list that is a part of a `val` of the function
     * (place_is_private, which for_element_note asked of the list, and
     * the binding is not a `var`): the type checker lets nothing change
     * such a list in any build (no assignment, no method that changes it,
     * no `var` argument, no writable view: E0235, E0267), no closure
     * shares it and it is reached through no handle, so no element of it
     * can be replaced. A `var` list is not left out: `setit(mine)` with a
     * `var` parameter, and a writable view taken before the loop and
     * given to a callee, replace an element in a build that accepts them.
     * Nor is a parameter: a list taken by value is the caller's buffer. */
    IronHIR_VarId private_var = IRON_HIR_VAR_INVALID;
    if (place != var && place_is_private(ctx, place, &private_var) &&
        !ctx->hir->name_table[private_var].is_mutable) {
        ptrdiff_t ai = hmgeti(ctx->var_alloca_map, private_var);
        ptrdiff_t vi = hmgeti(ctx->val_binding_map, private_var);
        IronLIR_ValueId def = ai >= 0 ? ctx->var_alloca_map[ai].value
                            : vi >= 0 ? ctx->val_binding_map[vi].value : IRON_LIR_VALUE_INVALID;
        if (def != IRON_LIR_VALUE_INVALID && def > (IronLIR_ValueId)(2 * fn->param_count)) return;
    }
    /* The kind an operand lent by value is kept by, and no keep where it
     * has none (operand_hold_kind). Without an element to name (a view),
     * the kind of the value, and an interface value is not kept: it is
     * held by its place or not at all (#2033). */
    HoldKind kind = place != var ? operand_hold_kind(ctx, place) : hold_kind(ctx, t);
    /* The round of a loop over a view (#2759). It has no element to name,
     * and it keeps one that is or holds an interface value all the same:
     * by what it owns, with the places of those parts held where the view
     * has them (below). */
    bool over_view = lt && lt->kind == IRON_TYPE_VIEW && place == var &&
                     list_val != IRON_LIR_VALUE_INVALID && index_val != IRON_LIR_VALUE_INVALID;
    if (place == var && kind == HOLD_PLACE)
        kind = t->kind != IRON_TYPE_ENUM
                   ? (over_view && type_needs_drop(t, ctx->program) ? HOLD_LENT : HOLD_NONE)
             : type_is_lent_kind(t) ? HOLD_LENT
             : type_needs_copy_fixup(t, ctx->program) ? HOLD_COPY : HOLD_NONE;
    /* An operand with a part that is never copied is lent where it lies
     * and has no keep (hold_kind). The variable of a loop is the bytes of
     * such an element all the same, so the round keeps what it owns: the
     * cell of a `Box` is pinned, a `nocopy` object is walked like any
     * other, as is every implementor of an interface value (#2360), and
     * a lock or a channel is kept by a count (#2381). */
    if (kind == HOLD_NONE && round_keeps_nocopy(ctx, t)) kind = HOLD_LENT;
    /* An object with a `drop` block in the bytes of the element is
     * guarded where the element lies, whatever else keeps the element
     * (#2382). The element is named by the read of it: a view has one
     * too. */
    bool guard = round_drop_part(ctx, t, 0);
    if (kind == HOLD_NONE && !guard) return;
    /* A copy that would run a `copy` block, or whose drop would run a
     * `drop` block, is not made: what the value owns is kept (#2027). */
    if (kind == HOLD_COPY && (iron_type_held_interface(t) || iron_type_lent_part(t) ||
                              iron_type_nocopy_part(t) ||
                              iron_lir_copy_runs_code(ctx->lir_module, t) ||
                              iron_lir_drop_runs_code(ctx->lir_module, t)))
        kind = HOLD_LENT;
    /* A value kept by what it owns, with a part in its own bytes that an
     * operand is held by its place for (round_parts_held_by_place): the
     * round holds those places as well, so what is released there waits
     * for the end of the round and not for the end of a call or of an arm
     * inside it, which would free what the round has pinned (#2326). The
     * holds go by the address the loop read the element at, in the list
     * it has pinned: the buffer stays where it is for as long as the loop
     * runs. The variable of a loop over a view is kept as well, by holds
     * of another kind (below, #2759); one with a part the walk does not
     * reach is not kept. */
    bool held_parts = false;
    if (kind == HOLD_LENT) {
        int parts = round_parts_held_by_place(ctx, t, 0);
        bool unkept = (parts & ROUND_PARTS_UNREACHED) != 0;
        held_parts = !unkept && (parts & ROUND_PARTS_HELD) != 0;
        /* A view pins nothing, and the bytes it covers may move or be
         * freed (#2204). The holds of its round go by the address the view
         * has the element at all the same, and each waits only for the
         * very value the round read there (iron_match_hold_round_view): a
         * release of anything else at that address parks nothing, and what
         * the variable reads is then kept by the pins of the round alone,
         * which stop the program where a buffer or a cell it may read is
         * freed (#2759). */
        if (held_parts && !over_view &&
            (!list_pinned || list_val == IRON_LIR_VALUE_INVALID ||
             index_val == IRON_LIR_VALUE_INVALID || !lt ||
             lt->kind != IRON_TYPE_ARRAY || lt->array.size >= 0 || lt->array.is_bounded ||
             !lt->array.elem || lt->array.elem->kind == IRON_TYPE_INTERFACE))
            unkept = true;
        /* Not kept, and guarded all the same: an object with a `drop`
         * block in the bytes of the element stops the program when it is
         * released under the round (#2382). */
        if (unkept) {
            if (!guard) return;
            kind = HOLD_NONE;
            held_parts = false;
        }
    }
    if (place != var && kind == HOLD_PLACE) {
        TempOwned *temps = NULL;
        ctx->no_lent_guard = true;      /* the round is no operation (#2390) */
        (void)note_operand(ctx, &temps, var, elem_val, HOLD_YES, NULL, span);
        ctx->no_lent_guard = false;
        bool held = false, other = false;
        for (ptrdiff_t i = 0; i < arrlen(temps); i++) {
            if (temps[i].place) held = true;
            else if (!(temps[i].pin && temps[i].type)) other = true;
        }
        if (held && !other && arrlen(temps) <= 8 && ctx->current_block &&
            !block_is_terminated(ctx->current_block)) {
            /* Ended in the order release_owned_temps ends them. */
            for (ptrdiff_t i = arrlen(temps) - 1; i >= 0; i--) {
                ends[end_count].glue = temps[i].place ? "$match_unhold"
                                     : temps[i].grows ? ROUND_GLUE_UNPIN_GROWS : "$hold_unpin";
                ends[end_count++].on = temps[i].value;
            }
            arrfree(temps);
        } else {
            release_owned_temps(ctx, &temps, span);     /* no hold was taken: by the bytes */
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        }
    }
    /* Held by its place: what is released there is parked for the round. */
    if (end_count > 0) guard = false;
    /* The slot of a keep that holds the places of the parts. */
    IronLIR_ValueId held_slot = IRON_LIR_VALUE_INVALID;
    if (end_count == 0 && kind != HOLD_NONE) {
        IronLIR_ValueId slot = emit_alloca_in_entry(ctx, t, "__round", span);
        iron_lir_store(fn, ctx->current_block, slot, elem_val, span);
        if (kind == HOLD_COPY) {
            if (!emit_lifecycle_glue_call(ctx, "$copy", slot, span)) return;
            /* A copy that is a count is the same value: the variable goes
             * on reading the bytes it has. One that is more (an enum with
             * cells of its own) is another value, and the variable reads
             * it. */
            if (!iron_lir_copy_is_retain(ctx->lir_module, t)) {
                IronLIR_ValueId copy = iron_lir_load(fn, ctx->current_block, slot, t, span)->id;
                iron_lir_store(fn, ctx->current_block, var_alloca, copy, span);
            }
            ends[end_count].glue = "$drop";
        } else {
            IronLIR_Instr *kept = emit_lifecycle_glue_call(ctx, "$lent_pin_round", slot, span);
            if (!kept) return;
            /* A value that holds an interface value: the keep yields the
             * bytes the variable reads for the round, as the keep of an
             * operand does (#2088). Where an interface value in it can lie
             * behind a pointer the slot is pointed at a copy of that cell,
             * so a method that changes the value where the element keeps
             * it is not seen by the variable, whatever the size of the
             * implementor and whichever implementors the program
             * constructs (#2359); elsewhere the keep stands for the
             * element again (emit_settle_lent_holds) and the variable is
             * the value it was. */
            if (iron_type_held_interface(t) && var_alloca != IRON_LIR_VALUE_INVALID) {
                arrput(kept->call.args, elem_val);
                kept->call.arg_count = 2;
                kept->type = t;
                iron_lir_store(fn, ctx->current_block, var_alloca, kept->id, span);
            }
            ends[end_count].glue = "$lent_unpin_round";
        }
        ends[end_count++].on = slot;
        if (held_parts) {
            /* The places of the parts, held from the bytes in the slot
             * (`$parts_hold`, emit_parts_holds): the slot says which parts
             * there are, and the address of each in it is the key of its
             * hold. They end after the pins of the round, so what was
             * parked is released when nothing of it is pinned. */
            IronLIR_Instr *href = iron_lir_func_ref(fn, ctx->current_block, "$parts_hold", NULL, span);
            if (!href) return;
            IronLIR_ValueId hargs[3] = { slot, list_val, index_val };
            iron_lir_call(fn, ctx->current_block, NULL, href->id, hargs, 3, NULL, span);
            ends[end_count].glue = "$parts_unhold";
            ends[end_count++].on = slot;
            /* The guard of a round over a view is not told of the holds:
             * one of them may park nothing (see above), and an object with
             * a `drop` block released under the round stops the program as
             * it did before the round held anything. */
            if (!over_view) held_slot = slot;
        }
    }
    if (guard) {
        IronLIR_Instr *gref = iron_lir_func_ref(fn, ctx->current_block, "$round_guard", NULL, span);
        if (gref) {
            /* The guard is named by a slot of its own: the slot of a keep
             * is the key of nothing else, and an element without another
             * keep has none. */
            IronLIR_ValueId gkey = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                                        "__round_guard", span);
            /* With the slot of a keep that holds the places of the enums
             * and interface values in the element: what is released at
             * one of those is parked for this round, and its guard lets
             * it go (iron_lent_guard_round_held). */
            IronLIR_ValueId gargs[3] = { elem_val, gkey, held_slot };
            iron_lir_call(fn, ctx->current_block, NULL, gref->id, gargs,
                          held_slot != IRON_LIR_VALUE_INVALID ? 3 : 2, NULL, span);
            ends[end_count].glue = "$round_unguard";
            ends[end_count++].on = gkey;
        }
    }
    if (end_count == 0) return;
    /* Marked only when the keep is straight-line code of the round's first
     * block: a keep that is not marked is never taken out. */
    int id = 0;
    if (ctx->current_block == blk) {
        id = ++ctx->round_keeps;
        ctx->round_made = id;
        for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->round_keep = id;
        IronLIR_Block *entry = ctx->entry_block;
        for (int i = 0; entry && entry != blk && i < entry->instr_count; i++)
            if (entry->instrs[i]->kind == IRON_LIR_ALLOCA && entry->instrs[i]->id >= first)
                entry->instrs[i]->round_keep = id;
    }
    ptrdiff_t fe = hmgeti(ctx->for_elements, vid);
    if (fe >= 0) ctx->for_elements[fe].value.kept = id ? id : -1;
    /* First on the round's scope, so they run last on every way out. */
    for (int i = end_count - 1; i >= 0; i--) {
        IronLIR_DropEntry de = {0};
        de.alloca_id = ends[i].on;
        de.scope_leave = DROP_ENTRY_ROUND_END;
        de.round_glue = ends[i].glue;
        de.round_id = id;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
    }
}

/* ── The guard of a loop over an array of fixed size or a bounded vector ──
 * (#2398) Such a loop reads every element out of a copy of the array it
 * took when it started, and the copy owns nothing (#2136). An object with
 * a `drop` block that lies in the bytes of an element has one owner, the
 * array: replaced there by code the loop runs, its block ran and a round
 * went on to read the object, the round of that element or a later one.
 * No keep can stand in for it (a second owner would run the block
 * twice), so the elements are guarded where they lie, as the element of a
 * round over a list is (keep_for_round, #2382), and releasing such an
 * object there stops the program before its block runs:
 *
 *   `$loop_guard(array, span)` when the loop starts: every element the
 *       copy has (iron_lent_guard_span); `span` is a slot of the loop;
 *   `$loop_guard_take(key)` and `$loop_guard_skip(span, index, key)` when
 *       a round starts: the element of the round leaves the guard of the
 *       loop and is guarded under `key`, a slot of the round, until the
 *       round is done with its variable;
 *   `$loop_unguard(slot)` ends either.
 *
 * So an element is guarded from the start of the loop until its own round
 * has read its variable for the last time, and one whose round is over
 * may be replaced. The guard of the round is a keep like any other
 * (`$loop_guard_take` is its start): its end is settled by
 * iron_lir_settle_round_ends, and it is taken out where nothing between
 * its start and its ends may change a place that is not a local of the
 * function (iron_lir_prune_round_keeps), which leaves
 * `$loop_guard_skip(span, index)`: the element leaves the guard of the
 * loop and is guarded no longer. The guard of the loop is a keep as well,
 * from before the first round to every way out of the loop, and goes the
 * same way with its skips when the loop runs nothing of the kind.
 *
 * Not guarded: a loop over a temporary, which the loop owns; over a part
 * of a `val` of the function that nothing else can reach (as for
 * keep_for_round); over an array whose elements hold no such object
 * (round_drop_part; what else an element owns is still read after it was
 * released, #2136). */
/* With `track` the same question for the note of where the elements are
 * (loop_track_start): for elements that are or hold an object declared
 * `nocopy`. */
static bool loop_guard_wanted(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *source, bool track) {
    Iron_Type *lt = source ? source->type : NULL;
    if (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size < 0 || !lt->array.elem ||
        !iron_hir_expr_is_place(source) ||
        !(track ? type_holds_declared_nocopy(lt->array.elem, 0) : round_drop_part(ctx, lt->array.elem, 0)))
        return false;
    IronHIR_VarId private_var = IRON_HIR_VAR_INVALID;
    if (place_is_private(ctx, source, &private_var) &&
        !ctx->hir->name_table[private_var].is_mutable) {
        ptrdiff_t ai = hmgeti(ctx->var_alloca_map, private_var);
        ptrdiff_t vi = hmgeti(ctx->val_binding_map, private_var);
        IronLIR_ValueId def = ai >= 0 ? ctx->var_alloca_map[ai].value
                            : vi >= 0 ? ctx->val_binding_map[vi].value : IRON_LIR_VALUE_INVALID;
        if (def != IRON_LIR_VALUE_INVALID &&
            def > (IronLIR_ValueId)(2 * ctx->current_func->param_count))
            return false;
    }
    /* A parameter taken by value (not lent by address, lent_parameter; a
     * receiver that is not changed is one): its
     * bytes are this function's own for the call, a copy the caller made,
     * that nothing assigns to, and nothing is released where they lie.
     * The array must lie in those bytes: an element of a growable list
     * on the way is in the buffer of the caller's list, and is guarded
     * there. (What the caller's place owns while the call runs is the
     * call's to keep, not the loop's: where the call keeps nothing the
     * parameter reads what was released without any loop, #2431.) */
    {
        const IronHIR_Expr *e = source;
        bool own_bytes = true;
        for (int depth = 0; e && own_bytes && depth < 256; depth++) {
            if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
                const Iron_Type *bt = e->field_access.object ? e->field_access.object->type : NULL;
                if (!bt || (bt->kind != IRON_TYPE_OBJECT && bt->kind != IRON_TYPE_TUPLE)) own_bytes = false;
                e = e->field_access.object;
            } else if (e->kind == IRON_HIR_EXPR_INDEX) {
                const Iron_Type *bt = e->index.array ? e->index.array->type : NULL;
                if (!bt || bt->kind != IRON_TYPE_ARRAY || (bt->array.size < 0 && !bt->array.is_bounded))
                    own_bytes = false;
                e = e->index.array;
            } else {
                break;
            }
        }
        if (own_bytes && e && e->kind == IRON_HIR_EXPR_IDENT &&
            hmgeti(ctx->own_byte_params, e->ident.var_id) >= 0 &&
            !ctx->hir->name_table[e->ident.var_id].is_boxed &&
            !ctx->hir->name_table[e->ident.var_id].needs_storage &&
            !var_is_capture(ctx, e->ident.var_id))
            return false;
    }
    return true;
}

/* The growable lists the array `source` of such a loop is read out of, to
 * be pinned for the loop: the guard goes by the address of the elements,
 * and an element of a growable list moves with its buffer. The loop reads
 * its copy and never the place, so the pin is the one under which a list
 * grows and has its other elements inserted and removed, with the guard
 * following the array (iron_list_grow_pin, #2310). False when a list on
 * the way cannot be named a second time (more than `max`, a list a call
 * hands out): the guard could be left on an address the array has left,
 * and no guard is taken. */
static bool match_growable_list(const Iron_Type *t);
static IronHIR_Expr *match_hold_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth);
static bool match_subject_computes_inner_index(const IronHIR_Expr *e);
static IronHIR_Expr *match_subject_index_once(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth);
/* As many as a path the walk follows can have (32 steps). */
#define LOOP_GUARD_LISTS 32
static bool loop_guard_lists(IronHIR_Expr *source, IronHIR_Expr **out, int max, int *count) {
    int steps = 0;
    IronHIR_Expr *e = source;
    for (int depth = 0; e; depth++) {
        if (depth >= 32) return false;
        IronHIR_Expr *list = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = list = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e))
            e = list = e->method_call.object;
        else if (e->kind == IRON_HIR_EXPR_IDENT) break;
        else return false;
        if (list && match_growable_list(list->type)) steps++;
    }
    *count = match_subject_lists(source, out, max);
    return *count == steps;
}

/* Mark the instructions `blk` got since `from`, and the slots made in the
 * entry block since `first`, as the start of a new keep; its number. */
static int round_keep_mark(HIR_to_LIR_Ctx *ctx, IronLIR_Block *blk, int from, IronLIR_ValueId first) {
    int id = ++ctx->round_keeps;
    for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->round_keep = id;
    IronLIR_Block *entry = ctx->entry_block;
    for (int i = 0; entry && entry != blk && i < entry->instr_count; i++)
        if (entry->instrs[i]->kind == IRON_LIR_ALLOCA && entry->instrs[i]->id >= first)
            entry->instrs[i]->round_keep = id;
    return id;
}

/* The guard of the loop, written where the loop took its copy `array`.
 * `held` is the slot of the loop's copy where the loop also holds the
 * places of the interface values and enums in its elements, keyed by the
 * same parts in the copy (LOOP_COPY_HOLDS), else IRON_LIR_VALUE_INVALID:
 * `$loop_guard(array, span, held)`, and what those holds park is not
 * stopped (iron_lent_guard_span_held), the element goes on being read as
 * it was. Returns the slot that names the guard, and opens the scope it
 * ends on. */
static IronLIR_ValueId loop_guard_start(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId array,
                                        IronHIR_Expr **lists, int list_count,
                                        IronLIR_ValueId held, Iron_Span span) {
    if (array == IRON_LIR_VALUE_INVALID || !ctx->current_block || block_is_terminated(ctx->current_block))
        return IRON_LIR_VALUE_INVALID;
    IronLIR_Func *fn = ctx->current_func;
    /* The lists are read again, which runs nothing (match_subject_lists). */
    IronLIR_ValueId pinned[LOOP_GUARD_LISTS];
    for (int li = 0; li < list_count; li++) {
        pinned[li] = lower_expr(ctx, lists[li]);
        if (pinned[li] == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return IRON_LIR_VALUE_INVALID;
    }
    IronLIR_Block *blk = ctx->current_block;
    int from = blk->instr_count;
    IronLIR_ValueId first = fn->next_value_id;
    for (int li = 0; li < list_count; li++) {
        IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", pinned[li], span);
        if (!pin) return IRON_LIR_VALUE_INVALID;
        pin->call.pin_grows = true;
    }
    IronLIR_Instr *gref = iron_lir_func_ref(fn, blk, "$loop_guard", NULL, span);
    if (!gref) return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId gkey = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                                "__loop_guard", span);
    IronLIR_ValueId gargs[3] = { array, gkey, held };
    iron_lir_call(fn, blk, NULL, gref->id, gargs, held != IRON_LIR_VALUE_INVALID ? 3 : 2, NULL, span);
    int id = round_keep_mark(ctx, blk, from, first);
    push_defer_scope(ctx);
    /* Ended last to first: the guard, then the pins. */
    for (int li = 0; li < list_count; li++) {
        IronLIR_DropEntry pe = {0};
        pe.alloca_id = pinned[li];
        pe.scope_leave = DROP_ENTRY_ROUND_END;
        pe.round_glue = ROUND_GLUE_UNPIN_GROWS;
        pe.round_id = id;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], pe);
    }
    IronLIR_DropEntry de = {0};
    de.alloca_id = gkey;
    de.scope_leave = DROP_ENTRY_ROUND_END;
    de.round_glue = "$loop_unguard";
    de.round_id = id;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
    return gkey;
}

/* The guard of the round that reads the element `index` of a loop whose
 * guard is `gkey`; first on the round's scope. */
static void loop_guard_round(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId gkey, IronLIR_ValueId index,
                             Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block) || ctx->defer_depth <= 0) return;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Block *blk = ctx->current_block;
    int from = blk->instr_count;
    IronLIR_ValueId first = fn->next_value_id;
    IronLIR_Instr *tref = iron_lir_func_ref(fn, blk, "$loop_guard_take", NULL, span);
    if (!tref) return;
    IronLIR_ValueId akey = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                                "__round_guard", span);
    IronLIR_ValueId targs[1] = { akey };
    iron_lir_call(fn, blk, NULL, tref->id, targs, 1, NULL, span);
    int id = round_keep_mark(ctx, blk, from, first);
    ctx->round_made = id;
    /* Not a part of the keep: it stays, without its key, when the keep is
     * taken out. After the start, so that the round before does not reach
     * it as a read of the slot. */
    IronLIR_Instr *sref = iron_lir_func_ref(fn, blk, "$loop_guard_skip", NULL, span);
    if (sref) {
        IronLIR_ValueId sargs[3] = { gkey, index, akey };
        iron_lir_call(fn, blk, NULL, sref->id, sargs, 3, NULL, span);
    }
    IronLIR_DropEntry de = {0};
    de.alloca_id = akey;
    de.scope_leave = DROP_ENTRY_ROUND_END;
    de.round_glue = "$loop_unguard";
    de.round_id = id;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
}

/* ── Where the elements of such a loop are (#3042) ────────────────────────
 * A call that is lent the variable by value reads a copy of the element,
 * and an object declared `nocopy` in it is recorded for the call where the
 * array keeps it (#2420), so that changing it there stops the program.
 * The element is not at the index the round has any more once the array
 * was reversed or a bounded vector gained or lost elements in between, and
 * may have been replaced. So the loop notes where its elements are, and
 * the note follows them:
 *
 *   `$loop_guard_track(array, span[, outer])` when the loop starts
 *       (iron_lent_track_span; with `outer`, the slot of the round of a
 *       loop around it whose variable `array` lies in,
 *       iron_lent_track_part);
 *   `$loop_guard_track_take(key)` and `$loop_guard_track_next(span, index,
 *       key)` when a round starts: its element goes to `key`;
 *   `$lent_guard(place, slot, key)` for a call that is lent the variable
 *       or a part of it (note_lent_guard);
 *   `$loop_guard_track_end(slot)` ends either.
 *
 * The note guards and records nothing itself, so it changes nothing for a
 * loop that lends its variable to no call: it is taken out there, and where
 * nothing in between writes a place that is not the function's own
 * (iron_lir_prune_round_keeps). The keep of the round lasts for the round. */
static void loop_track_start(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId array, IronLIR_ValueId outer,
                             IronLIR_ValueId *slot, Iron_Span span) {
    *slot = IRON_LIR_VALUE_INVALID;
    if (array == IRON_LIR_VALUE_INVALID || !ctx->current_block || block_is_terminated(ctx->current_block))
        return;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Block *blk = ctx->current_block;
    int from = blk->instr_count;
    IronLIR_ValueId first = fn->next_value_id;
    IronLIR_Instr *ref = iron_lir_func_ref(fn, blk, "$loop_guard_track", NULL, span);
    if (!ref) return;
    IronLIR_ValueId key = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                               "__loop_track", span);
    IronLIR_ValueId args[3] = { array, key, outer };
    iron_lir_call(fn, blk, NULL, ref->id, args, outer != IRON_LIR_VALUE_INVALID ? 3 : 2, NULL, span);
    int id = round_keep_mark(ctx, blk, from, first);
    push_defer_scope(ctx);
    IronLIR_DropEntry de = {0};
    de.alloca_id = key;
    de.scope_leave = DROP_ENTRY_ROUND_END;
    de.round_glue = "$loop_guard_track_end";
    de.round_id = id;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
    *slot = key;
}

/* The place whose elements such a loop notes: `source`, whose computed
 * index was evaluated (match_subject_index_once). An array in the variable
 * of a loop around this one is where the element of that loop is: `*outer`
 * is the round of the outer loop, for a loop over an array, and the
 * element is read again for a loop over a list. An element that a `get`
 * hands out is named by its index. `named` is another reading of `source`
 * that is lowered anyway, or NULL. */
static IronHIR_Expr *loop_track_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *source, IronHIR_Expr *named,
                                      IronLIR_ValueId *outer) {
    *outer = round_track_of(ctx, source);
    if (*outer != IRON_LIR_VALUE_INVALID) return source;
    IronHIR_Expr *place = match_hold_place(ctx, narrowed_element_place(ctx, source, 0), 0);
    if (place && place != source && place != named && !guard_place_reads_only(place)) return NULL;
    return place;
}

/* Starts the note over `place` (loop_track_place), whose value is `value`
 * where it is `read`, what the loop took. */
static void loop_track_begin(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place, bool read, IronLIR_ValueId value,
                             IronLIR_ValueId outer, IronLIR_ValueId *slot, Iron_Span span) {
    *slot = IRON_LIR_VALUE_INVALID;
    if (!place || !ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_ValueId at = read ? value : lower_expr(ctx, place);
    if (value_reads_storage_through(ctx->current_func, at, 0, true) ||
        (at != IRON_LIR_VALUE_INVALID && at >= 1 &&
         at <= (IronLIR_ValueId)ctx->current_func->param_count))
        loop_track_start(ctx, at, outer, slot, span);
}

/* The round of the variable `vid` that reads the element `index`. With
 * `list` the loop is over a growable list, whose buffer it has pinned: it
 * has no note of its own, and the round notes the element it reads
 * (`$loop_guard_track_at(list, index, key)`, #3106). The list may still be
 * reversed or sorted and its elements replaced in the round. */
static void loop_track_round(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, IronLIR_ValueId loop,
                             bool list, IronLIR_ValueId index, Iron_Span span) {
    if (!ctx->current_block || block_is_terminated(ctx->current_block) || ctx->defer_depth <= 0) return;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Block *blk = ctx->current_block;
    int from = blk->instr_count;
    IronLIR_ValueId first = fn->next_value_id;
    IronLIR_Instr *tref = iron_lir_func_ref(fn, blk, "$loop_guard_track_take", NULL, span);
    if (!tref) return;
    IronLIR_ValueId key = emit_alloca_in_entry(ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                               "__round_track", span);
    IronLIR_ValueId targs[1] = { key };
    iron_lir_call(fn, blk, NULL, tref->id, targs, 1, NULL, span);
    int id = round_keep_mark(ctx, blk, from, first);
    /* Not a part of the keep, as in loop_guard_round. */
    IronLIR_Instr *nref = iron_lir_func_ref(fn, blk, list ? "$loop_guard_track_at"
                                                    : "$loop_guard_track_next", NULL, span);
    if (nref) {
        IronLIR_ValueId nargs[3] = { loop, index, key };
        iron_lir_call(fn, blk, NULL, nref->id, nargs, 3, NULL, span);
    }
    IronLIR_DropEntry de = {0};
    de.alloca_id = key;
    de.scope_leave = DROP_ENTRY_ROUND_END;
    de.round_glue = "$loop_guard_track_end";
    de.round_id = id;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
    struct ForTrack ft = { key, fn };
    hmput(ctx->for_tracks, vid, ft);
}

/* ── Operands given by address (#2008) ───────────────────────────────────
 * A `var` argument and the receiver of a method that changes it are given
 * to the callee as the address of the place. The place is found when the
 * operand is evaluated, and the generated code names it at the call through
 * the values read then: the header of each list the place is an element of,
 * each `shared` handle it is reached through. A later operand of the same
 * call that replaces, grows or frees such a list, or replaces the handle,
 * leaves the address pointing at freed memory, and there is no value to
 * keep: the callee writes through the address.
 *
 * So what the address goes through is kept from the moment the operand is
 * evaluated until the later operands have run:
 *   - each list the place is, or lies in, an element of is pinned
 *     ($hold_pin): a later operand that would move or free its buffer stops
 *     the program with the panic a `for` loop over the list gives, and so
 *     does one that reverses a list of interface values whose element is
 *     the place (LENT_BY_POSITION). The pin
 *     ends before the call itself (`pins`); what the callee does to the list
 *     is the emitter's pin for the call (#543);
 *   - each bounded vector the place is, or lies in, an element of has the
 *     slot of that element pinned ($hold_elem, #3000): a later operand that
 *     takes the element out of the vector, or moves another one into its
 *     slot, stops the program, as the pin the call takes itself (#2483)
 *     does for the callee;
 *   - each `shared` handle the place is reached through is retained until
 *     the call returns (`temps`): the callee writes to the object that was
 *     named, as a receiver that is a handle is kept (#1522).
 * The walk goes down the values the place was lowered to (GET_INDEX,
 * GET_FIELD, an unwrap), which is what emit_place_addr renders at the call.
 *
 * Nothing is kept, each a fact of the source alone, where no later operand
 * runs code (operand_scan), or where the place is private to this function
 * (place_is_private) and no later operand that runs code names its
 * binding. The same holds for one list or one handle on the way: a handle
 * that is a binding of this function (`h.items[0]` with `h` a `val`, a
 * parameter) is not retained when no later operand that runs code names
 * `h`, since nothing else can release that reference. */
static bool later_operand_frees(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                                const IronHIR_Expr *place) {
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    bool is_private = place && place_is_private(ctx, place, &root);
    for (int j = i + 1; j < n; j++) {
        if (!ops[j]) continue;
        OperandScan s = { is_private ? root : IRON_HIR_VAR_INVALID, false, false, ctx, true, false };
        operand_scan(ops[j], &s, 0);
        if (s.runs && (!is_private || s.mentions)) return true;
    }
    return false;
}

static void hold_address_place(HIR_to_LIR_Ctx *ctx, TempOwned **temps, TempOwned **pins,
                               IronHIR_Expr **ops, int n, int i, IronHIR_Expr *e,
                               IronLIR_ValueId place, Iron_Span span) {
    if (!e || place == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return;
    if (!later_operand_frees(ctx, ops, n, i, e)) return;
    /* The source of the value at `v`, while the values and the source go
     * down in step; NULL from the first step where they do not. */
    const IronHIR_Expr *he = e;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_ValueId v = place;
    for (int depth = 0; depth < 256; depth++) {
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return;
        IronLIR_ValueId below;
        if (d->kind == IRON_LIR_GET_INDEX) {
            below = d->index.array;
            he = he && he->kind == IRON_HIR_EXPR_INDEX ? he->index.array : NULL;
        } else if (d->kind == IRON_LIR_GET_FIELD) {
            below = d->field.object;
            he = he && he->kind == IRON_HIR_EXPR_FIELD_ACCESS ? he->field_access.object : NULL;
        } else if (d->kind == IRON_LIR_CAST) {
            below = d->cast.value;
            he = he && he->kind == IRON_HIR_EXPR_CAST ? he->cast.value : NULL;
        } else {
            return;
        }
        if (below == IRON_LIR_VALUE_INVALID) return;
        /* The list or the handle is a binding of this function that no
         * later operand names. */
        bool reachable = !he || !he->type || later_operand_frees(ctx, ops, n, i, he);
        IronLIR_Instr *bd = below < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[below] : NULL;
        Iron_Type *bt = bd ? bd->type
                      : below >= 1 && below <= (IronLIR_ValueId)fn->param_count ? fn->params[below - 1].type
                      : NULL;
        IronLIR_GenSource gen_source = IRON_LIR_GEN_HEAP;
        if (!reachable) {
            /* nothing to keep at this step */
        } else if (d->kind == IRON_LIR_GET_INDEX && bt && bt->kind == IRON_TYPE_ARRAY && bt->array.size < 0 &&
            !bt->array.is_bounded && !fat_handle_value_source(ctx, below, &gen_source)) {
            /* An element of a list of interface values is given by its
             * position in the order of the list, which a reverse gives to
             * another element (#2884). */
            bool row = v == place && bt->array.elem && bt->array.elem->kind == IRON_TYPE_INTERFACE;
            IronLIR_Instr *pin = emit_hold_pin(ctx, "$hold_pin", below, span);
            if (pin) pin->call.pin_row = row;
            TempOwned lp = { below, bt, false, false, true, false, NULL, false, false, false };
            if (row) lp.for_callee = LENT_BY_POSITION;
            arrput(*pins, lp);
        } else if (d->kind == IRON_LIR_GET_INDEX && bt && bt->kind == IRON_TYPE_ARRAY &&
                   bt->array.is_bounded && !bt->array.was_fixed) {
            /* The element lies in the vector itself: the pin is of its
             * slot, and yields the token its end is given. */
            Iron_Type *token_t = iron_type_make_ptr(ctx->lir_arena,
                                                    iron_type_make_primitive(IRON_TYPE_UINT8), true);
            IronLIR_ValueId hargs[2] = { below, d->index.index };
            IronLIR_ValueId token = intr_call(ctx, "$hold_elem", NULL, hargs, 2, token_t, false, span);
            TempOwned lp = { .value = token, .type = token_t, .pin = true };
            arrput(*pins, lp);
        } else if (d->kind == IRON_LIR_GET_FIELD && bt &&
                   (bt->kind == IRON_TYPE_RC || type_is_nullable_rc(bt))) {
            emit_rc_retain_for_type(ctx, bt, below, span);
            TempOwned to = { below, bt, false, false, false, false, NULL, false, false, false };
            arrput(*temps, to);
        }
        v = below;
    }
}

static void hold_address_operand(HIR_to_LIR_Ctx *ctx, TempOwned **temps, TempOwned **pins,
                                 IronHIR_Expr **ops, int n, int i, IronLIR_ValueId place,
                                 Iron_Span span) {
    hold_address_place(ctx, temps, pins, ops, n, i, i >= 0 && i < n ? ops[i] : NULL, place, span);
}

/* An argument that supplies the address of a place to a `*T` or `?*T`
 * parameter (manual 6.4) is given by address as well: the pointer is made
 * when the operand is evaluated, out of the header of each list the place
 * lies in, and the call pins the list only when it is made (emit_c.c, "List
 * element borrows"). A later operand that grows the list left the pointer
 * in the buffer the list had moved out of, and the callee read freed memory
 * (#2791). The place is kept as the place of a `var` argument is: its lists
 * are pinned until the later operands have run, and a later operand that
 * changes one stops the program. */
static void hold_pointer_operand(HIR_to_LIR_Ctx *ctx, TempOwned **temps, TempOwned **pins,
                                 IronHIR_Expr **ops, int n, int i, IronLIR_ValueId pointer,
                                 Iron_Span span) {
    IronHIR_Expr *e = i >= 0 && i < n ? ops[i] : NULL;
    IronLIR_Func *fn = ctx->current_func;
    if (!e || e->kind != IRON_HIR_EXPR_ADDR_OF || !e->addr_of.target ||
        pointer == IRON_LIR_VALUE_INVALID || pointer >= (IronLIR_ValueId)arrlen(fn->value_table))
        return;
    IronLIR_Instr *d = fn->value_table[pointer];
    if (!d || d->kind != IRON_LIR_ADDR_OF) return;
    hold_address_place(ctx, temps, pins, ops, n, i, e->addr_of.target, d->addr_of.target, span);
}

/* A field or element read off an owned temporary (`make_probe().name`,
 * `build()[0]`): the container is dropped once the read is done, so the
 * value read out takes its own copy first and is owned by the reader. */
static IronLIR_ValueId take_from_owned_temp(HIR_to_LIR_Ctx *ctx, TempOwned **temps,
                                            IronLIR_ValueId v, Iron_Type *t,
                                            const char *field, Iron_Span span) {
    if (arrlen(*temps) == 0) return v;
    if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
        if (type_is_rc_like(t)) {
            emit_rc_retain_for_type(ctx, t, v, span);
        } else if (type_is_owned_list(t)) {
            /* Lists are never duplicated (#174): move the list out by
             * leaving an empty one in the temporary for its drop to free.
             * An element list of a temporary list has no slot to move
             * out of; that outer list is left to leak rather than freed
             * under the element. */
            if (!field || !(*temps)[0].is_slot) {
                /* An element list of a temporary list (`grid()[i]`) has no
                 * slot to move out of: the reader takes a copy and the
                 * temporary is released (it was left to leak). */
                if (!t->array.elem || t->array.elem->kind == IRON_TYPE_INTERFACE) {
                    arrfree(*temps);
                    return v;
                }
                const char *suffix = list_elem_suffix(ctx, t->array.elem);
                size_t clen = strlen(suffix) + 32;
                char *cname = (char *)iron_arena_alloc(ctx->lir_arena, clen, 1);
                if (!cname) iron_oom_abort("hir_to_lir.c:take_from_owned_temp clone");
                snprintf(cname, clen, "Iron_List_%s_clone", suffix);
                IronLIR_ValueId *cargs = NULL;
                arrput(cargs, v);
                IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                        cname, NULL, span);
                IronLIR_Instr *ccall = iron_lir_call(ctx->current_func, ctx->current_block,
                                                     NULL, cref->id, cargs, 1, t, span);
                ccall->call.self_by_addr = true;
                arrfree(cargs);
                release_owned_temps(ctx, temps, span);
                return ccall->id;
            }
            IronLIR_ValueId empty = iron_lir_array_lit(ctx->current_func, ctx->current_block,
                                                       t->array.elem, NULL, 0, t, span)->id;
            iron_lir_set_field(ctx->current_func, ctx->current_block,
                               (*temps)[0].value, field, empty, span);
        } else if (type_needs_copy_fixup(t, ctx->program)) {
            IronLIR_ValueId tmp = emit_alloca_in_entry(ctx, t, "__copy", span);
            iron_lir_store(ctx->current_func, ctx->current_block, tmp, v, span);
            emit_lifecycle_glue_call(ctx, "$copy", tmp, span);
            v = iron_lir_load(ctx->current_func, ctx->current_block, tmp, t, span)->id;
        }
    }
    release_owned_temps(ctx, temps, span);
    return v;
}

/* Phase 24 DROP-01 (Plan 24-02): emit drop calls for the drop_stacks entries
 * from scope depth d, in LIFO order (most-recently-bound dropped first).
 *
 * Phase 26 POL-06 (Plan 26-02): IRON_TYPE_RC entries emit IRON_LIR_RC_RELEASE
 * (NOT a direct <Type>_drop call) — iron_rc_release decides whether to
 * invoke the destructor based on refcount, per RESEARCH §249 Anti-Pattern. */
/* The drop of a binding take() may have moved runs only while the binding
 * still holds its value (#1473): branch on its flag. Returns the block to
 * continue in after the drop, or NULL when the entry has no flag. */
static IronLIR_Block *begin_unless_moved(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId flag, Iron_Span span) {
    if (flag == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return NULL;
    Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_ValueId moved = iron_lir_load(ctx->current_func, ctx->current_block, flag, bt, span)->id;
    IronLIR_Block *live_b = new_block(ctx, make_label(ctx, "take_live"));
    IronLIR_Block *join_b = new_block(ctx, make_label(ctx, "take_join"));
    iron_lir_branch(ctx->current_func, ctx->current_block, moved, join_b->id, live_b->id, span);
    switch_block(ctx, live_b);
    return join_b;
}

static void end_unless_moved(HIR_to_LIR_Ctx *ctx, IronLIR_Block *join_b, Iron_Span span) {
    if (!join_b) return;
    if (ctx->current_block && !block_is_terminated(ctx->current_block))
        iron_lir_jump(ctx->current_func, ctx->current_block, join_b->id, span);
    switch_block(ctx, join_b);
}

static IronLIR_Instr *emit_hold_pin(HIR_to_LIR_Ctx *ctx, const char *glue, IronLIR_ValueId list,
                                    Iron_Span span);
static void emit_drop_entry(HIR_to_LIR_Ctx *ctx, IronLIR_DropEntry *entry, Iron_Span span) {
    /* Phase 28 ARENA-04 (Plan 28-04): arena-pop scope marker. Emit
     * IRON_LIR_ARENA_POP so the `in arena {}` block pops the TLS
     * active-arena on this exit edge. Fires from BOTH emit_scope_defers
     * (normal exit) and emit_defer_cleanup (early return), so the pop
     * survives every exit edge (Pitfall 2). */
    if (entry->is_arena_pop) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        iron_lir_arena_pop(ctx->current_func, ctx->current_block, span);
        return;
    }
    if (entry->scope_leave > 0) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        iron_lir_scope_leave(ctx->current_func, ctx->current_block, entry->scope_leave, span);
        return;
    }
    /* The end of a `for` loop's pin on the list it iterates (#734);
     * alloca_id is the list value. */
    if (entry->scope_leave == DROP_ENTRY_MAP_UNPIN) {
        if (ctx->current_block && !block_is_terminated(ctx->current_block))
            intr_call(ctx, "iron_list_iter_unpin", NULL, &entry->alloca_id, 1, NULL, false, span);
        return;
    }
    /* The end of an arm's hold on the subject of its match (#1994);
     * alloca_id is the arm's copy of the subject. */
    if (entry->scope_leave == DROP_ENTRY_MATCH_UNHOLD) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *uref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$match_unhold", NULL, span);
        if (!uref) return;
        IronLIR_ValueId uargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block, NULL, uref->id, uargs, 1, NULL, span);
        return;
    }
    /* The end of the hold a round of a `for` loop has on its element
     * (#2218); alloca_id is the slot that names the round. */
    if (entry->scope_leave == DROP_ENTRY_ROUND_UNHOLD) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *uref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$round_unhold", NULL, span);
        if (!uref) return;
        IronLIR_ValueId uargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block, NULL, uref->id, uargs, 1, NULL, span);
        return;
    }
    /* The end of the keeps of the views a round made of parts of its
     * variable (#2505); round_id is the number of the round, plus one. */
    if (entry->scope_leave == DROP_ENTRY_VIEW_UNKEEP) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->round_id <= 0 || entry->round_id > (int)arrlen(ctx->view_rounds)) return;
        struct ViewRound *vr = &ctx->view_rounds[entry->round_id - 1];
        if (vr->func != ctx->current_func) return;
        if (vr->head == IRON_LIR_VALUE_INVALID) {
            /* No view yet: where the end goes if the round makes one
             * further down (view_round_begin). */
            IronLIR_Block *blk = ctx->current_block;
            struct ViewRoundEnd pe = { blk, blk->instr_count > 0 ? blk->instrs[blk->instr_count - 1] : NULL,
                                       span };
            arrput(vr->pending, pe);
            return;
        }
        view_round_end(ctx, vr, ctx->current_block, span);
        return;
    }
    /* The end of an arm's view of the subject of its type match (#2019);
     * alloca_id is the view's pointer. */
    if (entry->scope_leave == DROP_ENTRY_VIEW_UNHOLD) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *uref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$match_unview", NULL, span);
        if (!uref) return;
        IronLIR_ValueId uargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block, NULL, uref->id, uargs, 1, NULL, span);
        return;
    }
    /* The end of the keep a `for` variable has for the round
     * (keep_for_round); alloca_id is what the glue is given. */
    if (entry->scope_leave == DROP_ENTRY_ROUND_END) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block) || !entry->round_glue)
            return;
        IronLIR_Block *blk = ctx->current_block;
        int from = blk->instr_count;
        if (strcmp(entry->round_glue, "$drop") == 0 || strcmp(entry->round_glue, "$lent_unpin_round") == 0)
            emit_lifecycle_glue_call(ctx, entry->round_glue, entry->alloca_id, span);
        else if (strncmp(entry->round_glue, "$loop_unpin_", 12) == 0) {
            /* The pins of the copy a loop over an array owns: those of the
             * element of the round, by the index the round has, and those
             * of the elements no round has ended for. */
            bool at = entry->round_glue[12] == 'a';
            IronLIR_Func *fn = ctx->current_func;
            Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
            /* The round is given its index and the way out the count of
             * the elements let go; the count is kept in the code of the
             * function, where every pass sees what is stored in it. */
            IronLIR_ValueId given = iron_lir_load(fn, blk, at ? entry->round_index : entry->round_done,
                                                  int_t, span)->id;
            IronLIR_ValueId gargs[2] = { entry->alloca_id, given };
            bool ends_holds = strchr(entry->round_glue, '+') != NULL;
            IronLIR_Instr *gref = iron_lir_func_ref(fn, blk, at ? "$loop_unpin_at" : "$loop_unpin_rest",
                                                    NULL, span);
            if (gref) {
                IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, gref->id, gargs, 2, NULL, span);
                if (call) call->call.self_by_addr = true;
                if (call) call->call.loop_holds = ends_holds;
                if (at) {
                    IronLIR_ValueId one = iron_lir_const_int(fn, blk, 1, int_t, span)->id;
                    IronLIR_ValueId next = iron_lir_binop(fn, blk, IRON_LIR_ADD, given, one, int_t, span)->id;
                    iron_lir_store(fn, blk, entry->round_done, next, span);
                }
            }
        }
        else if (strcmp(entry->round_glue, ROUND_GLUE_UNPIN_GROWS) == 0) {
            IronLIR_Instr *unpin = emit_hold_pin(ctx, "$hold_unpin", entry->alloca_id, span);
            if (unpin) unpin->call.pin_grows = true;
        } else
            emit_hold_pin(ctx, entry->round_glue, entry->alloca_id, span);
        for (int i = from; ctx->current_block == blk && i < blk->instr_count; i++) {
            blk->instrs[i]->round_keep = -entry->round_id;
            blk->instrs[i]->round_at = ctx->round_offer ? -ctx->round_offer : 1;
        }
        return;
    }
    if (entry->scope_leave == DROP_ENTRY_HOLD_UNPIN || entry->scope_leave == DROP_ENTRY_HOLD_UNPIN_GROWS) {
        IronLIR_Instr *unpin = emit_hold_pin(ctx, "$hold_unpin", entry->alloca_id, span);
        if (unpin) unpin->call.pin_grows = entry->scope_leave == DROP_ENTRY_HOLD_UNPIN_GROWS;
        return;
    }
    if (entry->scope_leave == DROP_ENTRY_LENT_UNPIN) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        emit_lifecycle_glue_call(ctx, "$lent_unpin", entry->alloca_id, span);
        return;
    }
    if (entry->scope_leave == DROP_ENTRY_ITER_UNPIN) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *uref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$iter_unpin", NULL, span);
        if (!uref) return;
        IronLIR_ValueId uargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block, NULL, uref->id, uargs, 1, NULL, span);
        return;
    }
    /* Phase 37 rc-balance (M3): capturing-closure env teardown. Emit
     * `<lifted>_env_drop(<closure>.env)` — the companion synthesized by
     * emit_c.c's MAKE_CLOSURE arm releases each rc/weak-rc captured
     * field (pairing the construct-time retains from the
     * IRON_HIR_EXPR_CLOSURE arm) and frees the malloc'd env block.
     * The emitter's CALL arm recognizes the `_env_drop` callee suffix
     * and passes `<arg>.env` for the Iron_Closure argument. */
    /* The frame's share of a mutable capture cell (#210): emit_c's CALL
     * arm passes the slot's address to iron_cell_release. */
    if (entry->is_cell) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        /* A cell holding a closure may be a self cycle (#246). */
        bool holds_closure = entry->object_type && entry->object_type->kind == IRON_TYPE_FUNC;
        IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func,
            ctx->current_block, holds_closure ? "iron_cell_release_closure" : "iron_cell_release",
            NULL, span);
        if (!cref) return;
        IronLIR_ValueId cargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block,
                      NULL, cref->id, cargs, 1, NULL, span);
        return;
    }
    if (entry->env_drop_name) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_Instr *eref = iron_lir_func_ref(ctx->current_func,
            ctx->current_block, entry->env_drop_name, NULL, span);
        if (!eref) return;
        IronLIR_ValueId eargs[1] = { entry->alloca_id };
        iron_lir_call(ctx->current_func, ctx->current_block,
                      NULL, eref->id, eargs, 1, NULL, span);
        return;
    }
    if (!entry->object_type) return;
    /* Phase 26 POL-06 (Plan 26-02): IRON_TYPE_RC scope-exit emits
     * IRON_LIR_RC_RELEASE on the binding value — iron_rc_release runs
     * the <TypeName>_rc_drop trampoline + free at refcount 0.
     * Phase 27 POL-08 (Plan 27-03): IRON_TYPE_WEAK_RC mirrors with
     * IRON_LIR_WEAK_RC_RELEASE (frees the header on the weak 1→0 edge).
     * Phase 37 rc-balance:
     *   (M1) NULLABLE(rc T) — upgrade() results — release the +1 strong
     *        conditionally (emit_c.c guards on .has_value via the
     *        NULLABLE type stamped on the release instruction).
     *   (M4) mutable `var` bindings (is_direct_value == false) hold the
     *        pointer in an alloca slot: LOAD the current value first so
     *        the release sees the latest reassigned pointer. */
    if (type_is_rc_like(entry->object_type)) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        IronLIR_ValueId v = entry->alloca_id;
        if (!entry->is_direct_value) {
            v = iron_lir_load(ctx->current_func, ctx->current_block,
                              v, entry->object_type, span)->id;
        }
        emit_rc_release_for_type(ctx, entry->object_type, v, span);
        return;
    }
    /* An owned list binding frees its list (and drops its elements)
     * unless `return` moved it out. */
    if (type_is_owned_list(entry->object_type)) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* A string binding releases its share of the characters (#182),
     * a closure binding its share of the env (#190), unless `return`
     * moved it out. */
    if (type_is_counted_string(entry->object_type) || type_is_closure(entry->object_type)) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* An interface binding drops its payload (glue switches on the
     * tag) unless `return` moved it out. */
    if (entry->object_type->kind == IRON_TYPE_INTERFACE) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* A recursive enum frees its boxed payloads (#231). */
    if (entry->object_type->kind == IRON_TYPE_ENUM) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* `T?` of an owning T drops its value, if any. */
    if (entry->object_type->kind == IRON_TYPE_NULLABLE) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* A tuple drops its elements (#450) unless `return` moved it out. */
    if (entry->object_type->kind == IRON_TYPE_TUPLE) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    /* A bounded vector / fixed-size array drops the elements it holds
     * inline (#245) unless `return` moved it out. */
    if (entry->object_type->kind == IRON_TYPE_ARRAY && entry->object_type->array.is_bounded) {
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
        if (entry->alloca_id == ctx->moved_slot) return;
        emit_drop_glue_call(ctx, entry->alloca_id, span);
        return;
    }
    if (entry->object_type->kind != IRON_TYPE_OBJECT) return;
    if (entry->alloca_id != ctx->moved_slot)
        emit_owned_drop(ctx, entry->alloca_id, entry->object_type, span);
}

static void emit_drop_entries_at_depth(HIR_to_LIR_Ctx *ctx, int d, Iron_Span span) {
    if (!ctx->drop_stacks || d >= (int)arrlen(ctx->drop_stacks)) return;
    int n = (int)arrlen(ctx->drop_stacks[d]);
    for (int i = n - 1; i >= 0; i--) {
        /* (By value: emitting a drop does not grow this list, but the
         * blocks it opens must not hold a pointer into it.) */
        IronLIR_DropEntry entry = ctx->drop_stacks[d][i];
        IronLIR_Block *join_b = begin_unless_moved(ctx, entry.moved_flag, span);
        emit_drop_entry(ctx, &entry, span);
        end_unless_moved(ctx, join_b, span);
    }
}

/* Emit defers from current scope down to target_depth (exclusive).
 * Used at scope exit (non-return) to run defers for the exiting scope only. */
static void emit_scope_defers(HIR_to_LIR_Ctx *ctx, int target_depth, Iron_Span span) {
    (void)span;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    if (!ctx->defer_stacks || ctx->defer_depth <= target_depth) return;

    for (int d = ctx->defer_depth - 1; d >= target_depth; d--) {
        IronHIR_Block **defer_list = ctx->defer_stacks[d];
        int n = (int)arrlen(defer_list);
        for (int i = n - 1; i >= 0; i--) {
            /* Inline-emit the defer body statements */
            IronHIR_Block *defer_body = defer_list[i];
            if (defer_body) {
                /* The body is a scope of its own: a defer inside it runs
                 * when the body ends, and registering it here must not
                 * append to the list being walked. */
                push_defer_scope(ctx);
                int body_depth = ctx->defer_depth;
                for (int s = 0; s < defer_body->stmt_count; s++) {
                    lower_stmt(ctx, defer_body->stmts[s]);
                    if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;
                }
                emit_scope_defers(ctx, body_depth - 1, span);
                pop_defer_scope(ctx);
            }
        }
        /* Phase 24 DROP-01 (Plan 24-02): emit drop calls for this scope depth
         * AFTER defer-free bodies (DROP-DEFER-04 ordering). */
        emit_drop_entries_at_depth(ctx, d, span);
    }
}

/* Check if current block already has a terminator */
static bool block_is_terminated(IronLIR_Block *block) {
    if (!block || block->instr_count == 0) return false;
    IronLIR_Instr *last = block->instrs[block->instr_count - 1];
    return iron_lir_is_terminator(last->kind);
}

/* Find a LIR function in the module by name */
static IronLIR_Func *find_lir_func(IronLIR_Module *module, const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < module->func_count; i++) {
        if (strcmp(module->funcs[i]->name, name) == 0)
            return module->funcs[i];
    }
    return NULL;
}

/* ── CFG helpers (duplicated from lir_optimize.c — static there) ─────────── */

static IronLIR_Block *hirlir_find_block(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++) {
        if (fn->blocks[i]->id == id) return fn->blocks[i];
    }
    return NULL;
}

/* Rebuild preds/succs arrays by scanning terminators */
static void rebuild_cfg_edges(IronLIR_Func *fn) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        arrfree(blk->succs);
        arrfree(blk->preds);
        blk->succs = NULL;
        blk->preds = NULL;
    }
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            switch ((int)(instr->kind)) {
            case IRON_LIR_JUMP: {
                IronLIR_BlockId t = instr->jump.target;
                arrput(blk->succs, t);
                IronLIR_Block *tb = hirlir_find_block(fn, t);
                if (tb) arrput(tb->preds, blk->id);
                break;
            }
            case IRON_LIR_BRANCH: {
                IronLIR_BlockId th = instr->branch.then_block;
                IronLIR_BlockId el = instr->branch.else_block;
                arrput(blk->succs, th);
                arrput(blk->succs, el);
                IronLIR_Block *tb = hirlir_find_block(fn, th);
                IronLIR_Block *eb = hirlir_find_block(fn, el);
                if (tb) arrput(tb->preds, blk->id);
                if (eb) arrput(eb->preds, blk->id);
                break;
            }
            case IRON_LIR_SWITCH: {
                IronLIR_BlockId def = instr->sw.default_block;
                arrput(blk->succs, def);
                IronLIR_Block *db = hirlir_find_block(fn, def);
                if (db) arrput(db->preds, blk->id);
                for (int ci = 0; ci < instr->sw.case_count; ci++) {
                    IronLIR_BlockId cid = instr->sw.case_blocks[ci];
                    arrput(blk->succs, cid);
                    IronLIR_Block *cb = hirlir_find_block(fn, cid);
                    if (cb) arrput(cb->preds, blk->id);
                }
                break;
            }
            /* -Wswitch-enum opt-out: CFG edge rebuild only cares about
             * terminator kinds (JUMP / BRANCH / SWITCH); every other IronLIR
             * opcode is a non-terminator and intentionally adds no edges. */
            default: break;
            }
        }
    }
}

/* Build reverse post-order from entry */
static IronLIR_BlockId *build_rpo(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    struct { IronLIR_BlockId key; bool value; } *visited = NULL;
    IronLIR_BlockId *postorder = NULL;

    typedef struct { IronLIR_BlockId bid; int succ_idx; } StackFrame;
    StackFrame *stack = NULL;

    IronLIR_BlockId entry_id = fn->blocks[0]->id;
    StackFrame sf;
    sf.bid = entry_id;
    sf.succ_idx = 0;
    arrput(stack, sf);
    hmput(visited, entry_id, true);

    while (arrlen(stack) > 0) {
        StackFrame *top = &stack[arrlen(stack) - 1];
        IronLIR_Block *blk = hirlir_find_block(fn, top->bid);
        if (!blk || top->succ_idx >= (int)arrlen(blk->succs)) {
            arrput(postorder, top->bid);
            (void)arrpop(stack);
        } else {
            IronLIR_BlockId succ_id = blk->succs[top->succ_idx++];
            if (hmgeti(visited, succ_id) < 0) {
                hmput(visited, succ_id, true);
                StackFrame nsf;
                nsf.bid = succ_id;
                nsf.succ_idx = 0;
                arrput(stack, nsf);
            }
        }
    }

    IronLIR_BlockId *rpo = NULL;
    for (int i = (int)arrlen(postorder) - 1; i >= 0; i--) {
        arrput(rpo, postorder[i]);
    }

    hmfree(visited);
    arrfree(postorder);
    arrfree(stack);
    return rpo;
}

/* Build dominator tree: returns stb_ds hashmap BlockId -> idom BlockId */
static HirLir_DomEntry *build_domtree(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    HirLir_DomEntry *idom = NULL;
    IronLIR_BlockId entry_id = fn->blocks[0]->id;

    IronLIR_BlockId *rpo = build_rpo(fn);
    int rpo_len = (int)arrlen(rpo);
    if (rpo_len == 0) { arrfree(rpo); return NULL; }

    struct { IronLIR_BlockId key; int value; } *rpo_idx = NULL;
    for (int i = 0; i < rpo_len; i++) {
        hmput(rpo_idx, rpo[i], i);
    }

    hmput(idom, entry_id, entry_id);

    bool changed = true;
    while (changed) {
        changed = false;
        for (int ri = 1; ri < rpo_len; ri++) {
            IronLIR_BlockId bid = rpo[ri];
            IronLIR_Block *blk  = hirlir_find_block(fn, bid);
            if (!blk) continue;

            IronLIR_BlockId new_idom = 0;
            bool found_first = false;

            for (int pi = 0; pi < (int)arrlen(blk->preds); pi++) {
                IronLIR_BlockId pred = blk->preds[pi];
                if (hmgeti(idom, pred) >= 0) {
                    if (!found_first) {
                        new_idom = pred;
                        found_first = true;
                    } else {
                        IronLIR_BlockId a = new_idom;
                        IronLIR_BlockId b = pred;
                        while (a != b) {
                            ptrdiff_t ai = hmgeti(rpo_idx, a);
                            ptrdiff_t bi2 = hmgeti(rpo_idx, b);
                            int a_pos = (ai >= 0) ? rpo_idx[ai].value : rpo_len;
                            int b_pos = (bi2 >= 0) ? rpo_idx[bi2].value : rpo_len;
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
                                ptrdiff_t bi3 = hmgeti(rpo_idx, b);
                                b_pos = (bi3 >= 0) ? rpo_idx[bi3].value : rpo_len;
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

/* dominates: true if block a dominates block b
 * Used in DF computation and available for future loop analysis. */
static bool hirlir_dominates(HirLir_DomEntry *idom, IronLIR_BlockId a, IronLIR_BlockId b)
    __attribute__((unused));
static bool hirlir_dominates(HirLir_DomEntry *idom, IronLIR_BlockId a, IronLIR_BlockId b) {
    IronLIR_BlockId cur = b;
    int limit = 10000;
    while (limit-- > 0) {
        if (cur == a) return true;
        ptrdiff_t idx = hmgeti(idom, cur);
        if (idx < 0) return false;
        IronLIR_BlockId parent = idom[idx].value;
        if (parent == cur) return (cur == a);
        cur = parent;
    }
    return false;
}

/* ── Compute dominance frontiers ─────────────────────────────────────────── */
/* Returns stb_ds array of arrays: df[block_index] = stb_ds array of BlockId */
/* FIX-03 / AUDIT-04 §6: SAFETY — `df` is calloc'd at the top, populated by a
 * straight-line nested-loop algorithm, then returned to the caller. There
 * is NO early return between the calloc on the next line and the `return
 * df;` at the bottom of the function: `grep -n return` on the post-
 * Phase-67-07 source shows only two returns (`return NULL` on calloc
 * failure and the final `return df`). The caller (`ssa_construct_func` at
 * line ~2609) handles NULL via `hmfree(idom); return;` and cleans up df
 * on the normal path via the arrfree+free loop at lines ~2747-2749. The
 * "correct but fragile if early return" concern in the Phase 65 audit is
 * NOT reachable in current code — adding a future early return here would
 * need to also free df, but that's a future-code contract, not a leak
 * today. Treatment: SAFETY-annotate, no code change needed. */
static IronLIR_BlockId **compute_dominance_frontiers(IronLIR_Func *fn,
                                                       HirLir_DomEntry *idom) {
    int n = fn->block_count;
    IronLIR_BlockId **df = (IronLIR_BlockId **)calloc((size_t)n, sizeof(IronLIR_BlockId *));
    if (!df) return NULL;

    /* DF[n] = { y : exists pred p of y such that n dom p, n does not sdom y } */
    for (int bi = 0; bi < n; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        /* For each predecessor p of blk */
        for (int pi = 0; pi < (int)arrlen(blk->preds); pi++) {
            IronLIR_BlockId pred_id = blk->preds[pi];
            /* Walk up from pred_id to idom[blk], adding blk to DF(runner) */
            IronLIR_BlockId runner = pred_id;
            ptrdiff_t idom_idx = hmgeti(idom, blk->id);
            IronLIR_BlockId blk_idom = (idom_idx >= 0) ? idom[idom_idx].value : blk->id;

            int limit = 10000;
            while (limit-- > 0 && runner != blk_idom) {
                /* Find index of runner in fn->blocks[] */
                int runner_idx = -1;
                for (int ri = 0; ri < fn->block_count; ri++) {
                    if (fn->blocks[ri]->id == runner) { runner_idx = ri; break; }
                }
                if (runner_idx < 0) break;
                /* Add blk->id to df[runner_idx] if not already there */
                bool already = false;
                for (int di = 0; di < (int)arrlen(df[runner_idx]); di++) {
                    if (df[runner_idx][di] == blk->id) { already = true; break; }
                }
                if (!already) arrput(df[runner_idx], blk->id);

                /* Move runner to its idom */
                ptrdiff_t r_idom_idx = hmgeti(idom, runner);
                if (r_idom_idx < 0) break;
                IronLIR_BlockId r_idom = idom[r_idom_idx].value;
                if (r_idom == runner) break; /* reached entry */
                runner = r_idom;
            }
        }
    }
    return df;
}

/* ── Pass 0: Register type declarations from AST program ────────────────── */

/* Monomorphized enum type deduplication entry */
typedef struct { char *key; bool value; } MonoEnumSeen;

/* Register a single monomorphized enum type if not already seen. */
static void register_mono_enum(HIR_to_LIR_Ctx *ctx,
                                MonoEnumSeen **seen,
                                Iron_Type *type) {
    /* An instance reached through another type (`Map[String, Opt[String]]`,
     * `[Opt[Int]]`, `Opt[Int]?`, `rc ...`, a tuple component, a function
     * type, a field of a generic object instance): used nowhere else, it was
     * never declared and the C named its missing struct, list or drop. */
    for (int guard = 0; type && guard < 16; guard++) {
        if (type->kind == IRON_TYPE_ARRAY) { type = type->array.elem; continue; }
        if (type->kind == IRON_TYPE_NULLABLE) { type = type->nullable.inner; continue; }
        if (type->kind == IRON_TYPE_RC) { type = type->rc.inner; continue; }
        if (type->kind == IRON_TYPE_TUPLE) {
            for (int i = 0; i < type->tuple.elem_count; i++)
                register_mono_enum(ctx, seen, type->tuple.elem_types[i]);
            return;
        }
        if (type->kind == IRON_TYPE_FUNC) {
            for (int i = 0; i < type->func.param_count; i++)
                register_mono_enum(ctx, seen, type->func.param_types[i]);
            type = type->func.return_type;
            continue;
        }
        if (type->kind == IRON_TYPE_OBJECT && type->object.elem) {
            register_mono_enum(ctx, seen, type->object.elem2);
            type = type->object.elem;
            continue;
        }
        if (type->kind == IRON_TYPE_OBJECT && type->object.decl &&
            type->object.decl->name) {
            /* The fields of an object (a generic instance holds the
             * concrete types), once per object. */
            char key[300];
            snprintf(key, sizeof(key), "obj:%s", type->object.decl->name);
            if (shgeti(*seen, key) >= 0) return;
            char *k = iron_arena_strdup(ctx->lir_arena, key, strlen(key));
            if (!k) return;
            shput(*seen, k, true);
            Iron_ObjectDecl *od = type->object.decl;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                if (f) register_mono_enum(ctx, seen, f->resolved_type);
            }
            return;
        }
        break;
    }
    if (!type || type->kind != IRON_TYPE_ENUM) return;
    if (!type->enu.mangled_name) return;
    if (shgeti(*seen, type->enu.mangled_name) >= 0) return;
    shput(*seen, (char*)type->enu.mangled_name, true);
    iron_lir_module_add_type_decl(ctx->lir_module, IRON_LIR_TYPE_ENUM,
                                  type->enu.mangled_name, type);
    /* Its payloads may be instances too (`Opt[Opt[String]]` declared
     * Iron_Opt_Opt_String around an undeclared Iron_Opt_String). */
    if (type->enu.decl && type->enu.variant_payload_types) {
        Iron_EnumDecl *ed = type->enu.decl;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (!ev || !type->enu.variant_payload_types[j]) continue;
            for (int k = 0; k < ev->payload_count; k++)
                register_mono_enum(ctx, seen, type->enu.variant_payload_types[j][k]);
        }
    }
}

/* Recursive AST walker to collect monomorphized enum types from a node. */
static void collect_mono_enums_node(HIR_to_LIR_Ctx *ctx, MonoEnumSeen **seen,
                                     Iron_Node *node);

static void collect_mono_enums_node(HIR_to_LIR_Ctx *ctx, MonoEnumSeen **seen,
                                     Iron_Node *node) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_PARAM:
            register_mono_enum(ctx, seen, ((Iron_Param *)node)->resolved_type);
            break;
        case IRON_NODE_ENUM_DECL: {
            /* The payload types of a plain enum (`V0([Mb[String]])`). */
            Iron_EnumDecl *ed = (Iron_EnumDecl *)node;
            if (ed->generic_param_count > 0 || !ctx->global_scope || !ed->name) break;
            Iron_Symbol *es = iron_scope_lookup_any(ctx->global_scope, ed->name);
            Iron_Type *et = es ? es->type : NULL;
            if (!et || et->kind != IRON_TYPE_ENUM || !et->enu.variant_payload_types) break;
            for (int j = 0; j < ed->variant_count; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                if (!ev || !et->enu.variant_payload_types[j]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    register_mono_enum(ctx, seen, et->enu.variant_payload_types[j][k]);
            }
            break;
        }
        case IRON_NODE_OBJECT_DECL: {
            /* Field types (a generic instance's are concrete). */
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)node;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                if (f) register_mono_enum(ctx, seen, f->resolved_type);
            }
            break;
        }
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)node;
            register_mono_enum(ctx, seen, fd->resolved_return_type);
            for (int i = 0; i < fd->param_count; i++)
                collect_mono_enums_node(ctx, seen, fd->params[i]);
            collect_mono_enums_node(ctx, seen, fd->body);
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *md = (Iron_MethodDecl *)node;
            register_mono_enum(ctx, seen, md->resolved_return_type);
            for (int i = 0; i < md->param_count; i++)
                collect_mono_enums_node(ctx, seen, md->params[i]);
            collect_mono_enums_node(ctx, seen, md->body);
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++)
                collect_mono_enums_node(ctx, seen, blk->stmts[i]);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            register_mono_enum(ctx, seen, vd->declared_type);
            collect_mono_enums_node(ctx, seen, vd->init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            register_mono_enum(ctx, seen, vd->declared_type);
            collect_mono_enums_node(ctx, seen, vd->init);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
            register_mono_enum(ctx, seen, ec->resolved_type);
            for (int i = 0; i < ec->arg_count; i++)
                collect_mono_enums_node(ctx, seen, ec->args[i]);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            register_mono_enum(ctx, seen, ce->resolved_type);
            collect_mono_enums_node(ctx, seen, ce->callee);
            for (int i = 0; i < ce->arg_count; i++)
                collect_mono_enums_node(ctx, seen, ce->args[i]);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            register_mono_enum(ctx, seen, mc->resolved_type);
            collect_mono_enums_node(ctx, seen, mc->object);
            for (int i = 0; i < mc->arg_count; i++)
                collect_mono_enums_node(ctx, seen, mc->args[i]);
            break;
        }
        /* For-control statements, use the REAL struct layouts from parser/ast.h
         * (reachable transitively via hir_to_lir.h). The original version of
         * this switch declared local struct typedefs guessing at the layout —
         * that worked by accident for most but was wrong for Iron_IfStmt,
         * which has elif_conds/elif_bodies fields between `body` and
         * `else_body`. The local guess read `else_body` at the elif_conds
         * offset, then recursed into the stb_ds array pointer as if it were
         * an Iron_Node* — crashing on any `if/elif/else` chain whenever the
         * garbage bytes happened to be interpreted as a handled node kind
         * (latent on macOS arm64, deterministic SIGSEGV on x86_64 Linux). */
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *ret = (Iron_ReturnStmt *)node;
            collect_mono_enums_node(ctx, seen, ret->value);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *iff = (Iron_IfStmt *)node;
            collect_mono_enums_node(ctx, seen, iff->condition);
            collect_mono_enums_node(ctx, seen, iff->body);
            for (int i = 0; i < iff->elif_count; i++) {
                collect_mono_enums_node(ctx, seen, iff->elif_conds[i]);
                collect_mono_enums_node(ctx, seen, iff->elif_bodies[i]);
            }
            collect_mono_enums_node(ctx, seen, iff->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *wh = (Iron_WhileStmt *)node;
            collect_mono_enums_node(ctx, seen, wh->condition);
            collect_mono_enums_node(ctx, seen, wh->body);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *mat = (Iron_MatchStmt *)node;
            collect_mono_enums_node(ctx, seen, mat->subject);
            for (int i = 0; i < mat->case_count; i++)
                collect_mono_enums_node(ctx, seen, mat->cases[i]);
            collect_mono_enums_node(ctx, seen, mat->else_body);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            /* An arm's body: an enum instance used only inside a match arm
             * was never declared (C: undeclared Iron_Res_...). */
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            collect_mono_enums_node(ctx, seen, mc->body);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *asgn = (Iron_AssignStmt *)node;
            collect_mono_enums_node(ctx, seen, asgn->target);
            collect_mono_enums_node(ctx, seen, asgn->value);
            break;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
            register_mono_enum(ctx, seen, be->resolved_type);
            collect_mono_enums_node(ctx, seen, be->left);
            collect_mono_enums_node(ctx, seen, be->right);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
            register_mono_enum(ctx, seen, ue->resolved_type);
            collect_mono_enums_node(ctx, seen, ue->operand);
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
            register_mono_enum(ctx, seen, fa->resolved_type);
            collect_mono_enums_node(ctx, seen, fa->object);
            break;
        }
        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)node;
            register_mono_enum(ctx, seen, id->resolved_type);
            break;
        }
        /* AUDIT-02 #5 fix (the motivating bug class): these kinds were
         * silently dropped by the default arm, so collect_mono_enums_node
         * missed monomorphized enums produced inside for / defer / lambda
         * bodies, index / slice / array-lit expressions, and construct /
         * spawn / interp-string / heap / rc / is / await / comptime / free
         * / leak containers. */
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            collect_mono_enums_node(ctx, seen, fs->iterable);
            collect_mono_enums_node(ctx, seen, fs->body);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            collect_mono_enums_node(ctx, seen, ds->expr);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            collect_mono_enums_node(ctx, seen, ss->body);
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            collect_mono_enums_node(ctx, seen, fs->expr);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            collect_mono_enums_node(ctx, seen, ls->expr);
            break;
        }
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;
            register_mono_enum(ctx, seen, le->resolved_type);
            collect_mono_enums_node(ctx, seen, le->body);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ie = (Iron_IndexExpr *)node;
            register_mono_enum(ctx, seen, ie->resolved_type);
            collect_mono_enums_node(ctx, seen, ie->object);
            collect_mono_enums_node(ctx, seen, ie->index);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *se = (Iron_SliceExpr *)node;
            register_mono_enum(ctx, seen, se->resolved_type);
            collect_mono_enums_node(ctx, seen, se->object);
            collect_mono_enums_node(ctx, seen, se->start);
            collect_mono_enums_node(ctx, seen, se->end);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)node;
            register_mono_enum(ctx, seen, al->resolved_type);
            for (int i = 0; i < al->element_count; i++)
                collect_mono_enums_node(ctx, seen, al->elements[i]);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)node;
            register_mono_enum(ctx, seen, ce->resolved_type);
            for (int i = 0; i < ce->arg_count; i++)
                collect_mono_enums_node(ctx, seen, ce->args[i]);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *he = (Iron_HeapExpr *)node;
            register_mono_enum(ctx, seen, he->resolved_type);
            collect_mono_enums_node(ctx, seen, he->arena_expr);
            collect_mono_enums_node(ctx, seen, he->inner);
            break;
        }
        case IRON_NODE_RC: {
            Iron_RcExpr *re = (Iron_RcExpr *)node;
            register_mono_enum(ctx, seen, re->resolved_type);
            collect_mono_enums_node(ctx, seen, re->inner);
            break;
        }
        case IRON_NODE_IS: {
            Iron_IsExpr *is = (Iron_IsExpr *)node;
            register_mono_enum(ctx, seen, is->resolved_type);
            collect_mono_enums_node(ctx, seen, is->expr);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
            register_mono_enum(ctx, seen, ae->resolved_type);
            collect_mono_enums_node(ctx, seen, ae->handle);
            break;
        }
        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
            register_mono_enum(ctx, seen, ce->resolved_type);
            collect_mono_enums_node(ctx, seen, ce->inner);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)node;
            register_mono_enum(ctx, seen, is->resolved_type);
            for (int i = 0; i < is->part_count; i++)
                collect_mono_enums_node(ctx, seen, is->parts[i]);
            break;
        }
        /* -Wswitch-enum opt-out: leaf literals (INT/FLOAT/BOOL/STRING/NULL)
         * and structural helpers (PARAM / FIELD / MATCH_CASE / ENUM_VARIANT
         * / TYPE_ANNOTATION / PATTERN / ERROR / etc.) never carry a
         * monomorphized enum payload. */
        default:
            /* Other node kinds do not carry monomorphized enum types */
            break;
    }
}

static void lower_type_decls_from_ast(HIR_to_LIR_Ctx *ctx) {
    if (!ctx->program) return;

    /* 0a: Interfaces first (vtable dependency) */
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (decl->kind != IRON_NODE_INTERFACE_DECL) continue;
        Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)decl;
        iron_lir_module_add_type_decl(ctx->lir_module, IRON_LIR_TYPE_INTERFACE,
                                      iface->name, NULL);
    }

    /* 0b: Objects.  Skip `patch object T { ... }` entries — those attach
     * methods to an already-declared object and must not register a second
     * type_decl (which would cause the C backend to emit a duplicate struct
     * for T).  PATCH-01 sets is_patch on the AST node; the non-patch object
     * decl for T is registered separately. */
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (decl->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *obj = (Iron_ObjectDecl *)decl;
        if (obj->is_patch) continue;
        Iron_Type *obj_type = iron_type_make_object(ctx->lir_arena, obj);
        iron_lir_module_add_type_decl(ctx->lir_module, IRON_LIR_TYPE_OBJECT,
                                      obj->name, obj_type);
    }

    /* 0c: Enums — look up the Iron_Type from the global scope (created by resolver).
     * Generic base declarations (e.g. enum Option[T] { ... }) are skipped here;
     * monomorphized instances are registered below in the 0d pass. */
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (decl->kind != IRON_NODE_ENUM_DECL) continue;
        Iron_EnumDecl *en = (Iron_EnumDecl *)decl;
        if (en->generic_param_count > 0) continue; /* monomorphized instances registered separately */
        /* Look up the enum type from global scope to get the fully-populated Iron_Type
         * (including variant_payload_types set by the type checker). */
        Iron_Type *enum_type = NULL;
        if (ctx->global_scope) {
            Iron_Symbol *esym = iron_scope_lookup_any(ctx->global_scope, en->name);
            if (esym && esym->type && esym->type->kind == IRON_TYPE_ENUM) {
                enum_type = esym->type;
            }
        }
        iron_lir_module_add_type_decl(ctx->lir_module, IRON_LIR_TYPE_ENUM,
                                      en->name, enum_type);
    }

    /* 0c-mono: Register monomorphized generic enum instances.
     * Walk all function and method declarations to find IRON_NODE_ENUM_CONSTRUCT
     * and variable declaration nodes whose resolved_type is a monomorphized enum
     * (enu.mangled_name != NULL). Register each unique instance as a type_decl. */
    {
        MonoEnumSeen *mono_seen = NULL;
        for (int i = 0; i < ctx->program->decl_count; i++) {
            collect_mono_enums_node(ctx, &mono_seen, ctx->program->decls[i]);
        }
        shfree(mono_seen);
    }

    /* 0d: Extern functions */
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (decl->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
        if (!fd->is_extern) continue;

        Iron_Type *ret_type = fd->resolved_return_type;

        /* Build param types array */
        Iron_Type **param_types = NULL;
        IronLIR_Param *lir_params = NULL;
        if (fd->param_count > 0) {
            param_types = (Iron_Type **)iron_arena_alloc(
                ctx->lir_arena,
                (size_t)fd->param_count * sizeof(Iron_Type *),
                _Alignof(Iron_Type *));
            if (!param_types) iron_oom_abort("hir_to_lir.c:lower_type_decls_from_ast extern_param_types");
            lir_params = (IronLIR_Param *)iron_arena_alloc(
                ctx->lir_arena,
                (size_t)fd->param_count * sizeof(IronLIR_Param),
                _Alignof(IronLIR_Param));
            if (!lir_params) iron_oom_abort("hir_to_lir.c:lower_type_decls_from_ast extern_lir_params");
            for (int p = 0; p < fd->param_count; p++) {
                Iron_Param *ap = (Iron_Param *)fd->params[p];
                Iron_Type *pt = (fd->resolved_param_types && fd->resolved_param_types[p])
                    ? fd->resolved_param_types[p]
                    : iron_type_make_primitive(IRON_TYPE_VOID);
                param_types[p] = pt;
                lir_params[p].name = ap->name;
                lir_params[p].type = pt;
            }
        }

        IronLIR_Func *fn = iron_lir_func_create(ctx->lir_module, fd->name,
                                                  lir_params, fd->param_count,
                                                  ret_type);
        fn->is_extern     = true;
        fn->extern_c_name = fd->extern_c_name;
        iron_lir_module_add_extern(ctx->lir_module, fd->name, fd->extern_c_name,
                                   param_types, fd->param_count, fn->return_type);
    }
}

/* ── HIR BinOp -> LIR InstrKind conversion ───────────────────────────────── */
static IronLIR_InstrKind hir_binop_to_lir(IronHIR_BinOp op) {
    switch (op) {
    case IRON_HIR_BINOP_ADD:  return IRON_LIR_ADD;
    case IRON_HIR_BINOP_SUB:  return IRON_LIR_SUB;
    case IRON_HIR_BINOP_MUL:  return IRON_LIR_MUL;
    case IRON_HIR_BINOP_DIV:  return IRON_LIR_DIV;
    case IRON_HIR_BINOP_MOD:  return IRON_LIR_MOD;
    case IRON_HIR_BINOP_EQ:   return IRON_LIR_EQ;
    case IRON_HIR_BINOP_NEQ:  return IRON_LIR_NEQ;
    case IRON_HIR_BINOP_LT:   return IRON_LIR_LT;
    case IRON_HIR_BINOP_LTE:  return IRON_LIR_LTE;
    case IRON_HIR_BINOP_GT:   return IRON_LIR_GT;
    case IRON_HIR_BINOP_GTE:  return IRON_LIR_GTE;
    case IRON_HIR_BINOP_AND:  return IRON_LIR_AND;
    case IRON_HIR_BINOP_OR:   return IRON_LIR_OR;
    case IRON_HIR_BINOP_SHL:  return IRON_LIR_SHL;
    case IRON_HIR_BINOP_SHR:  return IRON_LIR_SHR;
    case IRON_HIR_BINOP_BAND: return IRON_LIR_BAND;
    case IRON_HIR_BINOP_BOR:  return IRON_LIR_BOR;
    case IRON_HIR_BINOP_BXOR: return IRON_LIR_BXOR;
    default: return IRON_LIR_POISON;
    }
}

/* ── Short-circuit lowering helpers ─────────────────────────────────────── */

/* Lower `left && right` to multi-block branch+phi pattern */
static IronLIR_ValueId lower_short_circuit_and(HIR_to_LIR_Ctx *ctx,
                                                 IronHIR_Expr *expr) {
    Iron_Span span = expr->span;
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);

    /* Evaluate left operand in current block */
    IronLIR_ValueId left_val = lower_expr_region(ctx, expr->binop.left);
    IronLIR_Block   *left_block = ctx->current_block;

    /* Create rhs_block and merge_block */
    IronLIR_Block *rhs_block   = new_block(ctx, make_label(ctx, "and_rhs"));
    IronLIR_Block *merge_block = new_block(ctx, make_label(ctx, "and_merge"));

    /* Branch: if left then rhs_block else merge_block (short-circuit to false) */
    if (!block_is_terminated(ctx->current_block)) {
        iron_lir_branch(ctx->current_func, ctx->current_block, left_val,
                        rhs_block->id, merge_block->id, span);
    }

    /* Evaluate right in rhs_block */
    switch_block(ctx, rhs_block);
    bool outer_conditional = ctx->conditional_operand;
    ctx->conditional_operand = true;
    ptrdiff_t first_temp = arrlen(ctx->statement_temps);
    IronLIR_ValueId right_val = lower_expr_region(ctx, expr->binop.right);
    /* (a keep made in what may be skipped ends in it) */
    view_handles_end(ctx, first_temp, span);
    ctx->conditional_operand = outer_conditional;
    IronLIR_Block   *rhs_end_block = ctx->current_block;
    if (!block_is_terminated(rhs_end_block)) {
        iron_lir_jump(ctx->current_func, rhs_end_block, merge_block->id, span);
    }

    /* Merge block: phi(false from left_block, right from rhs_end_block) */
    switch_block(ctx, merge_block);
    IronLIR_Instr *phi = iron_lir_phi(ctx->current_func, merge_block, bool_type, span);
    IronLIR_Instr *false_const = iron_lir_const_bool(ctx->current_func, ctx->entry_block,
                                                       false, bool_type, span);
    insert_in_entry_before_terminator(ctx, false_const);
    iron_lir_phi_add_incoming(phi, false_const->id, left_block->id);
    iron_lir_phi_add_incoming(phi, right_val, rhs_end_block->id);
    return phi->id;
}

/* Lower `left || right` to multi-block branch+phi pattern */
static IronLIR_ValueId lower_short_circuit_or(HIR_to_LIR_Ctx *ctx,
                                                IronHIR_Expr *expr) {
    Iron_Span span = expr->span;
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);

    IronLIR_ValueId left_val  = lower_expr_region(ctx, expr->binop.left);
    IronLIR_Block   *left_block = ctx->current_block;

    IronLIR_Block *rhs_block   = new_block(ctx, make_label(ctx, "or_rhs"));
    IronLIR_Block *merge_block = new_block(ctx, make_label(ctx, "or_merge"));

    /* Branch: if left then merge_block (short-circuit to true) else rhs_block */
    if (!block_is_terminated(ctx->current_block)) {
        iron_lir_branch(ctx->current_func, ctx->current_block, left_val,
                        merge_block->id, rhs_block->id, span);
    }

    /* Evaluate right in rhs_block */
    switch_block(ctx, rhs_block);
    bool outer_conditional = ctx->conditional_operand;
    ctx->conditional_operand = true;
    ptrdiff_t first_temp = arrlen(ctx->statement_temps);
    IronLIR_ValueId right_val = lower_expr_region(ctx, expr->binop.right);
    /* (a keep made in what may be skipped ends in it) */
    view_handles_end(ctx, first_temp, span);
    ctx->conditional_operand = outer_conditional;
    IronLIR_Block   *rhs_end_block = ctx->current_block;
    if (!block_is_terminated(rhs_end_block)) {
        iron_lir_jump(ctx->current_func, rhs_end_block, merge_block->id, span);
    }

    /* Merge block: phi(true from left_block, right from rhs_end_block) */
    switch_block(ctx, merge_block);
    IronLIR_Instr *phi = iron_lir_phi(ctx->current_func, merge_block, bool_type, span);
    IronLIR_Instr *true_const = iron_lir_const_bool(ctx->current_func, ctx->entry_block,
                                                      true, bool_type, span);
    insert_in_entry_before_terminator(ctx, true_const);
    iron_lir_phi_add_incoming(phi, true_const->id, left_block->id);
    iron_lir_phi_add_incoming(phi, right_val, rhs_end_block->id);
    return phi->id;
}

/* ── Pass 1: Expression lowering ─────────────────────────────────────────── */

/* The name of a Box helper, `Iron_Box_<elemC>_<suffix>` (iron_c_box_name,
 * the name the emitter synthesizes the box under). */
static const char *box_helper_name(HIR_to_LIR_Ctx *ctx, const Iron_Type *elem,
                                   const char *suffix, const Iron_Type **res_elem) {
    *res_elem = NULL;
    if (!elem || elem->kind == IRON_TYPE_VOID || elem->kind == IRON_TYPE_ERROR) return NULL;
    const char *box = iron_c_box_name(elem, ctx->lir_module, ctx->lir_arena);
    size_t n = strlen(box) + strlen(suffix) + 2;
    char *fname = (char *)iron_arena_alloc(ctx->lir_arena, n, 1);
    if (!fname) iron_oom_abort("hir_to_lir.c:box_helper_name");
    snprintf(fname, n, "%s_%s", box, suffix);
    return fname;
}

/* 2026-07 remediation (3.7-arena panic_after_reset — stale-arena-pointer
 * checker selection): walk a value's def chain (ADDR_OF target / GET_FIELD
 * object / GET_INDEX array / PTR_OFFSET base) to its allocation root and
 * report whether it is an IRON_LIR_ARENA_ALLOC. IRON_LIR_GEN_ARENA existed
 * in the enum, the runtime shipped iron_check_arena_pointer_gen, and the
 * GENCHECK expansion routed on the tag — but NO lowering path ever SET it,
 * so every arena-derived pointer was checked with the HEAP helper. The heap
 * helper misreads the 16B IronArenaAllocHdr (arena_gen back-POINTER @0) as
 * an IronAllocHdr and compares that pointer value against the fat ptr's
 * small snapshot integer — so it panics on EVERY arena-pointer deref,
 * valid or stale (the fixture "passed" for the wrong reason; a valid
 * pre-reset deref aborts too). Bounded walk depth guards degenerate chains. */
static bool lir_value_roots_at_alloc(IronLIR_Func *fn, IronLIR_ValueId vid,
                                     IronLIR_InstrKind alloc_kind, int depth) {
    for (; depth < 64; depth++) {
        if (vid == IRON_LIR_VALUE_INVALID ||
            vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
        IronLIR_Instr *def = fn->value_table[vid];
        if (!def) return false;
        switch ((int)(def->kind)) {
        case IRON_LIR_ARENA_ALLOC:
        case IRON_LIR_HEAP_ALLOC:
            return def->kind == alloc_kind;
        case IRON_LIR_ADDR_OF:     vid = def->addr_of.target;  break;
        case IRON_LIR_GET_FIELD:   vid = def->field.object;    break;
        case IRON_LIR_GET_INDEX:   vid = def->index.array;     break;
        case IRON_LIR_PTR_OFFSET:  vid = def->ptr_offset.ptr;  break;
        /* PTR_LOAD materializes a value copy. Its address belongs to the
         * copy's scope, even when the source pointer addresses the heap. */
        case IRON_LIR_PTR_LOAD:    return false;
        case IRON_LIR_LOAD: {
            /* A `var` binding has the requested root only when every store
             * into its slot has that root. This handles both arena and heap
             * handles, including a fresh allocation stored by reassignment. */
            IronLIR_ValueId slot = def->load.ptr;
            IronLIR_Instr *a = (slot != IRON_LIR_VALUE_INVALID &&
                                slot < (IronLIR_ValueId)arrlen(fn->value_table))
                               ? fn->value_table[slot] : NULL;
            if (!a || a->kind != IRON_LIR_ALLOCA || !a->alloca.alloc_type ||
                a->alloca.alloc_type->kind != IRON_TYPE_PTR ||
                a->alloca.alloc_type->ptr.is_unchecked) return false;
            bool any = false;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *st = blk->instrs[ii];
                    if (!st || st->kind != IRON_LIR_STORE || st->store.ptr != slot) continue;
                    if (!lir_value_roots_at_alloc(fn, st->store.value,
                                                  alloc_kind, depth + 1))
                        return false;
                    any = true;
                }
            }
            return any;
        }
        default: return false;
        }
    }
    return false;
}

static bool lir_value_roots_at_arena(IronLIR_Func *fn, IronLIR_ValueId vid) {
    return lir_value_roots_at_alloc(fn, vid, IRON_LIR_ARENA_ALLOC, 0);
}

static bool lir_value_roots_at_heap(IronLIR_Func *fn, IronLIR_ValueId vid) {
    return lir_value_roots_at_alloc(fn, vid, IRON_LIR_HEAP_ALLOC, 0);
}

/* A T value flowing into a T? slot (binding, assignment, return, argument)
 * is wrapped with has_value = true via a CAST to the nullable type; a
 * bare null literal takes the nullable type so it emits as an empty
 * optional. Anything else is returned unchanged. */
static IronLIR_ValueId coerce_to_optional(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v,
                                          Iron_Type *target, Iron_Span span) {
    if (v == IRON_LIR_VALUE_INVALID || !target ||
        target->kind != IRON_TYPE_NULLABLE || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return v;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Instr *vi = ((ptrdiff_t)v < arrlen(fn->value_table)) ? fn->value_table[v] : NULL;
    Iron_Type *vt = NULL;
    if (vi) {
        vt = vi->type;
    } else if ((int)v >= 1 && (int)v <= fn->param_count) {
        vt = fn->params[v - 1].type;
    }
    if (vi && vi->kind == IRON_LIR_CONST_NULL) {
        if (!vt || vt->kind == IRON_TYPE_NULL || vt->kind == IRON_TYPE_VOID)
            vi->type = target;
        return v;
    }
    if (!vt || vt->kind == IRON_TYPE_NULLABLE || vt->kind == IRON_TYPE_NULL ||
        vt->kind == IRON_TYPE_ERROR || vt->kind == IRON_TYPE_VOID)
        return v;
    return iron_lir_cast(fn, ctx->current_block, v, target, span)->id;
}

/* A concrete object handed to a slot of an interface type the emitter does
 * not see (the value of a `Map[K, Shape]`, the element of a
 * `Channel[Shape]`, the content of a lock): converted here, as a call's
 * argument or a store is converted by the emitter. */
static IronLIR_ValueId coerce_to_interface(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v,
                                           Iron_Type *target, Iron_Span span) {
    if (v == IRON_LIR_VALUE_INVALID || !target ||
        target->kind != IRON_TYPE_INTERFACE || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return v;
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Instr *vi = ((ptrdiff_t)v < arrlen(fn->value_table)) ? fn->value_table[v] : NULL;
    Iron_Type *vt = NULL;
    if (vi) {
        vt = vi->type;
    } else if ((int)v >= 1 && (int)v <= fn->param_count) {
        vt = fn->params[v - 1].type;
    }
    if (!vt || vt->kind != IRON_TYPE_OBJECT || !vt->object.decl) return v;
    return iron_lir_cast(fn, ctx->current_block, v, target, span)->id;
}

static IronLIR_ValueId lower_expr_as(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr,
                                     Iron_Type *target) {
    IronLIR_ValueId v = lower_expr(ctx, expr);
    return coerce_to_optional(ctx, v, target, expr ? expr->span : (Iron_Span){0});
}


/* The run-time value of variant `vi` of a plain (payload-free) enum: its
 * explicit value, or one more than the previous variant's, as in the C
 * typedef. Values used to be the variant's position, so `KeyboardKey.SPACE
 * = 32` reached raylib as 48 and `{e}` named the wrong variant (#338).
 * Enums with payloads keep the position: it is the tag. */
static int64_t enum_variant_runtime_value(Iron_Type *et, int vi) {
    if (!et || et->kind != IRON_TYPE_ENUM || !et->enu.decl ||
        et->enu.decl->has_payloads || vi < 0 || vi >= et->enu.decl->variant_count)
        return vi;
    Iron_EnumDecl *ed = et->enu.decl;
    int64_t v = -1;
    for (int j = 0; j <= vi; j++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
        v = ev->has_explicit_value ? (int64_t)ev->explicit_value : v + 1;
    }
    return v;
}


/* Whether the integer constant `v` of a match arm is a value of the subject
 * type `t` (#1599). The checker rejects an arm outside the subject's type
 * (E0292), so for an integer subject this is a second line of defence. On a
 * UInt64 or UInt subject `v` is the arm's 64-bit pattern: an arm above the
 * largest Int arrives negative and is a value of the subject. The same
 * ranges as value_fits_type in analyzer/typecheck.c. A plain enum's variants
 * are C ints, so a constant outside 32 bits equals none of them. Any other
 * kind keeps the table entry. */
static bool match_const_in_subject_range(const Iron_Type *t, int64_t v) {
    if (!t) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_INT8:   return v >= INT8_MIN && v <= INT8_MAX;
        case IRON_TYPE_INT16:  return v >= INT16_MIN && v <= INT16_MAX;
        case IRON_TYPE_INT32:  return v >= INT32_MIN && v <= INT32_MAX;
        case IRON_TYPE_UINT8:  return v >= 0 && v <= UINT8_MAX;
        case IRON_TYPE_UINT16: return v >= 0 && v <= UINT16_MAX;
        case IRON_TYPE_UINT32: return v >= 0 && v <= (int64_t)UINT32_MAX;
        case IRON_TYPE_ENUM:   return v >= INT32_MIN && v <= INT32_MAX;
        /* -Wswitch-enum opt-out: Int, Int64, UInt64, UInt and every other
         * kind keep the entry. */
        default:               return true;
    }
}


/* ── Compiler intrinsics (analyzer/intrinsics.h) ─────────────────────────────
 * An intrinsic method call lowers to calls of the inline helpers in
 * runtime/iron_intrinsics.h. A helper whose name starts with `iron_t_` is a
 * macro that also receives the C type of the result as its first argument
 * (emit_c.c adds it), for the helpers that build a view, list, optional or
 * StringBuilder value. Receivers the helper must address (a String whose
 * bytes are viewed, a list, a StringBuilder) pass by address
 * (self_by_addr), which names the binding's own storage. A tuple result,
 * (high, low) or (value, overflowed), is built from two helper calls on
 * the same operand values; clang merges them after inlining. */

/* The C suffix of a scalar type in the helper names. */
static const char *intr_suffix(const Iron_Type *t) {
    switch ((int)(t ? t->kind : IRON_TYPE_ERROR)) {
        case IRON_TYPE_INT8:    return "i8";
        case IRON_TYPE_INT16:   return "i16";
        case IRON_TYPE_INT32:   return "i32";
        case IRON_TYPE_INT:
        case IRON_TYPE_INT64:   return "i64";
        case IRON_TYPE_UINT8:   return "u8";
        case IRON_TYPE_UINT16:  return "u16";
        case IRON_TYPE_UINT32:  return "u32";
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT64:  return "u64";
        case IRON_TYPE_FLOAT32: return "f32";
        default:                return "f64";
    }
}

static IronLIR_ValueId intr_call(HIR_to_LIR_Ctx *ctx, const char *base, const char *suffix,
                                 IronLIR_ValueId *args, int argc, Iron_Type *type,
                                 bool by_addr, Iron_Span span) {
    char buf[96];
    if (suffix) snprintf(buf, sizeof(buf), "%s_%s", base, suffix);
    else snprintf(buf, sizeof(buf), "%s", base);
    size_t n = strlen(buf);
    char *name = (char *)iron_arena_alloc(ctx->lir_arena, n + 1, 1);
    if (!name) iron_oom_abort("hir_to_lir.c:intr_call");
    memcpy(name, buf, n + 1);
    IronLIR_Instr *fref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                            name, NULL, span);
    IronLIR_Instr *call = iron_lir_call(ctx->current_func, ctx->current_block, NULL,
                                        fref->id, args, argc, type, span);
    call->call.self_by_addr = by_addr;
    return call->id;
}

/* A receiver that owns the borrowed element must live as long as its
 * loan. Ordinarily this is the full expression. For a loop binding or
 * match subject it is the scope containing the body. */
static void keep_getter_temps(HIR_to_LIR_Ctx *ctx, TempOwned *temps, bool scoped, Iron_Span span) {
    for (int i = 0; i < (int)arrlen(temps); i++) {
        if (temps[i].statement_lifetime) continue;
        if (scoped) {
            IronLIR_DropEntry owner = {0};
            owner.alloca_id = temps[i].value;
            owner.object_type = temps[i].type;
            owner.is_direct_value = !temps[i].is_slot;
            arrput(ctx->drop_stacks[ctx->defer_depth - 1], owner);
        } else {
            register_statement_temp(ctx, temps[i].type, temps[i].value, span);
        }
        temps[i].statement_lifetime = true;
    }
}

/* The key of a read by key on a Map or Set (get, get_or, find, has, remove) is
 * lent to the table for the call (#1485): the caller's value is not copied,
 * and a temporary is the caller's to drop. Insertion (put, add) and the
 * default of get_or hand their arguments to the table. */
static bool hash_method_lends_arg(const char *method, int arg_index) {
    return arg_index == 0 && method &&
           (strcmp(method, "get") == 0 || strcmp(method, "get_or") == 0 ||
            strcmp(method, "find") == 0 ||
            strcmp(method, "has") == 0 || strcmp(method, "remove") == 0);
}

static void pin_map_get(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr, IronLIR_ValueId receiver,
                        TempOwned *temps, bool by_addr, Iron_Span span) {
    if (!iron_hir_map_get_lends(expr)) return;
    keep_getter_temps(ctx, temps, expr->method_call.scoped_loan, span);
    Iron_Type *token_t = iron_type_make_ptr(ctx->lir_arena, iron_type_make_primitive(IRON_TYPE_UINT8), true);
    IronLIR_ValueId token = intr_call(ctx, "__hash.pin", NULL, &receiver, 1, token_t, by_addr, span);
    if (expr->method_call.scoped_loan) {
        IronLIR_DropEntry entry = {0};
        entry.alloca_id = token;
        entry.scope_leave = DROP_ENTRY_MAP_UNPIN;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], entry);
    } else {
        register_statement_temp(ctx, NULL, token, span);
    }
}

static IronLIR_ValueId intr_tuple(HIR_to_LIR_Ctx *ctx, Iron_Type *type,
                                  IronLIR_ValueId a, IronLIR_ValueId b, Iron_Span span) {
    IronLIR_ValueId vals[2] = { a, b };
    return iron_lir_construct(ctx->current_func, ctx->current_block, type, vals, 2, span)->id;
}

static void note_nocopy_change(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *place, IronLIR_ValueId pv,
                               bool builder_too, Iron_Span span);

static IronLIR_ValueId lower_intrinsic(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr,
                                       Iron_Type *type, Iron_Span span) {
    int id = expr->method_call.intrinsic;
    IronHIR_Expr *obj = expr->method_call.object;
    Iron_Type *recv_t = obj ? obj->type : NULL;
    bool is_static = (id >= IRON_INTR_SIMD_SPLAT && id <= IRON_INTR_SIMD_LOAD_OR) ||
                     id == IRON_INTR_HINT_PREFETCH || id == IRON_INTR_FROM_BITS || id == IRON_INTR_HINT_LIKELY ||
                     id == IRON_INTR_SIMD_CONCAT || id == IRON_INTR_SIMD_SHUFFLE || id == IRON_INTR_SIMD_CLMUL ||
                     id == IRON_INTR_SIMD_FROM_ARRAY || id == IRON_INTR_SIMD_FROM_BITS || id == IRON_INTR_SIMD_FROM_LANES ||
                     id == IRON_INTR_HINT_UNLIKELY || id == IRON_INTR_TARGET_WIDTH || id == IRON_INTR_TARGET_CACHELINE || id == IRON_INTR_TARGET_HAS || id == IRON_INTR_STRING_FROM_UTF8 ||
                     id == IRON_INTR_SB_NEW || id == IRON_INTR_SB_WITH_CAPACITY;
    IronLIR_ValueId *args = NULL;
    TempOwned *temps = NULL;
    if (!is_static) {
        IronLIR_ValueId self = lower_expr(ctx, obj);
        if (is_nocopy_object(recv_t)) self = note_owned_temp(ctx, &temps, obj, self, span);
        arrput(args, self);
    }
    for (int i = 0; i < expr->method_call.arg_count; i++) {
        IronHIR_Expr *ae = expr->method_call.args[i];
        IronLIR_ValueId av = lower_expr(ctx, ae);
        av = note_operand(ctx, &temps, ae, av,
                          operand_needs_hold(ctx, expr->method_call.args, expr->method_call.arg_count,
                                             i, false, NULL, false),
                          NULL, span);
        arrput(args, av);
    }
    int argc = (int)arrlen(args);
    /* An intrinsic that changes its receiver has no head that asks
     * whether a running call reads a copy of the object declared `nocopy`
     * the receiver is or lies in (#2420): a builder that is pushed to,
     * a list that is grown or committed, a writable view of the bytes of
     * an array. */
    if (!is_static && argc > 0) {
        bool fixed = recv_t && recv_t->kind == IRON_TYPE_ARRAY &&
                     (recv_t->array.size >= 0 || recv_t->array.is_bounded);
        if ((id >= IRON_INTR_SB_PUSH_BYTE && id <= IRON_INTR_SB_FINISH) || id == IRON_INTR_SB_CLEAR ||
            id == IRON_INTR_LIST_SPARE || id == IRON_INTR_LIST_COMMIT ||
            (id == IRON_INTR_LIST_VIEW_MUT && fixed))
            note_nocopy_change(ctx, obj, args[0], true, span);
    }
    const char *sfx = intr_suffix(recv_t);
    IronLIR_ValueId r = IRON_LIR_VALUE_INVALID;
    Iron_Type *t0 = (type && type->kind == IRON_TYPE_TUPLE) ? type->tuple.elem_types[0] : NULL;
    Iron_Type *t1 = (type && type->kind == IRON_TYPE_TUPLE) ? type->tuple.elem_types[1] : NULL;
    bool bvec = recv_t && recv_t->kind == IRON_TYPE_ARRAY && recv_t->array.size >= 0;
    switch (id) {
        case IRON_INTR_SIMD_MIN: r = intr_call(ctx, "iron_simd_min", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_MAX: r = intr_call(ctx, "iron_simd_max", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_ABS: r = intr_call(ctx, "iron_simd_abs", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_BLEND: r = intr_call(ctx, "iron_simd_blend", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REVERSE: r = intr_call(ctx, "iron_simd_reverse", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_PREV: r = intr_call(ctx, "iron_simd_prev", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_LOW: r = intr_call(ctx, "iron_t_simd_low", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_HIGH: r = intr_call(ctx, "iron_t_simd_high", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_TO_ARRAY: r = intr_call(ctx, "iron_t_simd_to_array", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_FROM_ARRAY: r = intr_call(ctx, "iron_t_simd_from_array", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_FROM_BITS: r = intr_call(ctx, (type->simd.lanes == 128 ? "iron_t_simd_from_bits_pair" : "iron_t_simd_from_bits"), NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_FROM_LANES: r = intr_call(ctx, "iron_t_simd_from_lanes", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_ADD: r = intr_call(ctx, "iron_simd_reduce_add", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_MIN: r = intr_call(ctx, "iron_simd_reduce_min", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_MAX: r = intr_call(ctx, "iron_simd_reduce_max", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_AND: r = intr_call(ctx, "iron_simd_reduce_and", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_OR: r = intr_call(ctx, "iron_simd_reduce_or", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_REDUCE_XOR: r = intr_call(ctx, "iron_simd_reduce_xor", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_CONVERT: r = intr_call(ctx, "iron_t_simd_convert", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_BITCAST: r = intr_call(ctx, "iron_t_simd_bitcast", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_NARROW_SAT: r = intr_call(ctx, "iron_t_simd_narrow_sat", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_CONCAT: r = intr_call(ctx, "iron_t_simd_concat", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_SHUFFLE: r = intr_call(ctx, "iron_t_simd_shuffle", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_CLMUL: r = intr_call(ctx, "iron_t_simd_carryless_mul", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_SPLAT: r = intr_call(ctx, "iron_t_simd_splat", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_ZERO: r = intr_call(ctx, "iron_t_simd_zero", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_IOTA: r = intr_call(ctx, "iron_t_simd_iota", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_LOAD: r = intr_call(ctx, "iron_t_simd_load", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_LOAD_OR: r = intr_call(ctx, "iron_t_simd_load_or", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_BITS: r = intr_call(ctx, (type->kind == IRON_TYPE_TUPLE ? "iron_t_simd_bits_pair" : "iron_simd_bits"), NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_ANY: r = intr_call(ctx, "iron_simd_any", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_ALL: r = intr_call(ctx, "iron_simd_all", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_NONE: r = intr_call(ctx, "iron_simd_none", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_COUNT: r = intr_call(ctx, "iron_simd_count", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_WITH: r = intr_call(ctx, "iron_simd_with", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_STORE: r = intr_call(ctx, "iron_simd_store", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_LOOKUP: r = intr_call(ctx, "iron_t_simd_lookup", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_SELECT: r = intr_call(ctx, "iron_simd_select", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_ADD_SAT: r = intr_call(ctx, "iron_simd_add_sat", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SIMD_SUB_SAT: r = intr_call(ctx, "iron_simd_sub_sat", NULL, args, argc, type, false, span); break;
        case IRON_INTR_LEADING_ZEROS:  r = intr_call(ctx, "iron_clz", sfx, args, argc, type, false, span); break;
        case IRON_INTR_TRAILING_ZEROS: r = intr_call(ctx, "iron_ctz", sfx, args, argc, type, false, span); break;
        case IRON_INTR_COUNT_ONES:     r = intr_call(ctx, "iron_popcount", sfx, args, argc, type, false, span); break;
        case IRON_INTR_CLEAR_LOWEST_BIT: r = intr_call(ctx, "iron_clear_lowest", sfx, args, argc, type, false, span); break;
        case IRON_INTR_LOWEST_BIT:     r = intr_call(ctx, "iron_lowest_bit", sfx, args, argc, type, false, span); break;
        case IRON_INTR_ROTATE_LEFT:    r = intr_call(ctx, "iron_rotl", sfx, args, argc, type, false, span); break;
        case IRON_INTR_ROTATE_RIGHT:   r = intr_call(ctx, "iron_rotr", sfx, args, argc, type, false, span); break;
        case IRON_INTR_BYTE_SWAP:      r = intr_call(ctx, "iron_bswap", sfx, args, argc, type, false, span); break;
        case IRON_INTR_PREFIX_XOR:     r = intr_call(ctx, "iron_simd_prefix_xor", sfx, args, argc, type, false, span); break;
        case IRON_INTR_MUL_HIGH:       r = intr_call(ctx, "iron_mul_hi", sfx, args, argc, type, false, span); break;
        case IRON_INTR_MUL_WIDE: {
            IronLIR_ValueId high = intr_call(ctx, "iron_mul_hi", sfx, args, argc, t0, false, span);
            IronLIR_ValueId low = intr_call(ctx, "iron_mul_lo", sfx, args, argc, t1, false, span);
            r = intr_tuple(ctx, type, high, low, span);
            break;
        }
        case IRON_INTR_ADD_OVERFLOW:
        case IRON_INTR_SUB_OVERFLOW:
        case IRON_INTR_MUL_OVERFLOW:
        case IRON_INTR_ADD_CARRY: {
            const char *w = id == IRON_INTR_ADD_OVERFLOW ? "iron_add_wrap"
                          : id == IRON_INTR_SUB_OVERFLOW ? "iron_sub_wrap"
                          : id == IRON_INTR_MUL_OVERFLOW ? "iron_mul_wrap" : "iron_add_carry_wrap";
            const char *o = id == IRON_INTR_ADD_OVERFLOW ? "iron_add_ovf"
                          : id == IRON_INTR_SUB_OVERFLOW ? "iron_sub_ovf"
                          : id == IRON_INTR_MUL_OVERFLOW ? "iron_mul_ovf" : "iron_add_carry_ovf";
            IronLIR_ValueId wrapped = intr_call(ctx, w, sfx, args, argc, t0, false, span);
            IronLIR_ValueId overflow = intr_call(ctx, o, sfx, args, argc, t1, false, span);
            r = intr_tuple(ctx, type, wrapped, overflow, span);
            break;
        }
        case IRON_INTR_TO_BITS: {
            char base[32];
            snprintf(base, sizeof(base), "iron_%s_to_bits", sfx);
            r = intr_call(ctx, base, NULL, args, argc, type, false, span);
            break;
        }
        case IRON_INTR_FROM_BITS: {
            char base[32];
            snprintf(base, sizeof(base), "iron_%s_from_bits", intr_suffix(type));
            r = intr_call(ctx, base, NULL, args, argc, type, false, span);
            break;
        }
        case IRON_INTR_HINT_PREFETCH: r = intr_call(ctx, "iron_hint_prefetch", NULL, args, argc, type, false, span); break;
        case IRON_INTR_TARGET_CACHELINE: r = intr_call(ctx, "iron_target_cacheline", NULL, args, argc, type, false, span); break;
        case IRON_INTR_TARGET_WIDTH: r = intr_call(ctx, "iron_simd_target_width", NULL, args, argc, type, false, span); break;
        case IRON_INTR_TARGET_HAS: r = intr_call(ctx, "iron_simd_target_has", NULL, args, argc, type, false, span); break;
        case IRON_INTR_HINT_LIKELY:   r = intr_call(ctx, "iron_hint_likely", NULL, args, argc, type, false, span); break;
        case IRON_INTR_HINT_UNLIKELY: r = intr_call(ctx, "iron_hint_unlikely", NULL, args, argc, type, false, span); break;

        case IRON_INTR_STRING_BYTES:  r = intr_call(ctx, "iron_string_bytes", NULL, args, argc, type, true, span); break;
        case IRON_INTR_LIST_VIEW:
        case IRON_INTR_LIST_VIEW_MUT:
            r = intr_call(ctx, bvec ? "iron_t_bvec_view" : "iron_t_list_view", NULL,
                          args, argc, type, true, span);
            break;
        case IRON_INTR_LIST_SPARE:    r = intr_call(ctx, "iron_t_list_spare", NULL, args, argc, type, true, span); break;
        case IRON_INTR_LIST_COMMIT:   r = intr_call(ctx, "iron_list_commit", NULL, args, argc, type, true, span); break;
        case IRON_INTR_VIEW_LEN:
            /* A field read the optimizer understands (bounds check ranges). */
            r = iron_lir_get_field(ctx->current_func, ctx->current_block, args[0], "len",
                                   type, span)->id;
            break;
        case IRON_INTR_VIEW_SLICE:    r = intr_call(ctx, "iron_view_slice", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_INDEX_OF: r = intr_call(ctx, "iron_t_view_index_of", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_STARTS_WITH: r = intr_call(ctx, "iron_view_starts_with", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_ENDS_WITH: r = intr_call(ctx, "iron_view_ends_with", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_EQUALS:   r = intr_call(ctx, "iron_view_equals", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_TO_LIST:  r = intr_call(ctx, "iron_t_view_to_list", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_TO_STRING: r = intr_call(ctx, "iron_bytes_to_string", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_FILL:     r = intr_call(ctx, "iron_view_fill", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_COPY_FROM: r = intr_call(ctx, "iron_view_copy_from", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_LOAD_U64_LE_OR: r = intr_call(ctx, "iron_view_load_u64_le_or", NULL, args, argc, type, false, span); break;
        case IRON_INTR_VIEW_AS_READ:  r = intr_call(ctx, "iron_view_as_read", NULL, args, argc, type, false, span); break;
        case IRON_INTR_STRING_FROM_UTF8: r = intr_call(ctx, "iron_t_string_from_utf8", NULL, args, argc, type, false, span); break;

        case IRON_INTR_SB_NEW:        r = intr_call(ctx, "iron_t_sb_new", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SB_WITH_CAPACITY: r = intr_call(ctx, "iron_t_sb_with_capacity", NULL, args, argc, type, false, span); break;
        case IRON_INTR_SB_PUSH_BYTE:  r = intr_call(ctx, "iron_sb_push_byte", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_PUSH_BYTES: r = intr_call(ctx, "iron_sb_push_bytes", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_PUSH_STR:   r = intr_call(ctx, "iron_sb_push_str", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_PUSH_INT:   r = intr_call(ctx, "iron_sb_push_int", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_PUSH_UINT:  r = intr_call(ctx, "iron_sb_push_uint", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_SPARE:      r = intr_call(ctx, "iron_sb_spare_at", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_COMMIT:     r = intr_call(ctx, "iron_sb_commit_at", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_RESERVE:    r = intr_call(ctx, "iron_sb_reserve", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_FINISH:     r = intr_call(ctx, "iron_sb_finish_at", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_LEN:        r = intr_call(ctx, "iron_sb_len", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_CLEAR:      r = intr_call(ctx, "iron_sb_clear", NULL, args, argc, type, true, span); break;
        case IRON_INTR_SB_BYTES:      r = intr_call(ctx, "iron_sb_bytes", NULL, args, argc, type, true, span); break;
        default:
            r = iron_lir_poison(ctx->current_func, ctx->current_block, type, span)->id;
            break;
    }
    release_owned_temps(ctx, &temps, span);
    arrfree(args);
    return r;
}

/* Whether `vid` names an entry of the current lifted body's environment
 * that is the handle of a `heap` or arena binding. */
static bool captured_heap_handle(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid) {
    int cap = iron_hir_var_capture(ctx->hir, vid);
    return cap > 0 && cap <= ctx->cur_capture_count && ctx->cur_captures[cap - 1].is_heap_handle;
}

/* Lambdas, spawned tasks and the turns of a parallel `for` capture the same
 * representation. A heap or arena binding carries the checked handle even
 * though its surface type is T. */
static IronLIR_ValueId *lower_capture_values(HIR_to_LIR_Ctx *ctx, IronHIR_VarId *ids,
                                              IronHIR_CaptureReads reads,
                                              Iron_CaptureEntry *entries, int count,
                                              Iron_Span span) {
    IronLIR_ValueId *values = NULL;
    for (int i = 0; ids && i < count; i++) {
        Iron_CaptureEntry *cap = entries ? &entries[i] : NULL;
        if (reads && reads[i]) {
            arrput(values, lower_expr(ctx, reads[i]));
            continue;
        }
        bool mut = cap && cap->is_mutable;
        ptrdiff_t vi = hmgeti(ctx->val_binding_map, ids[i]);
        ptrdiff_t ai = hmgeti(ctx->var_alloca_map, ids[i]);
        IronLIR_ValueId value = IRON_LIR_VALUE_INVALID;
        bool slot = ai >= 0 && (mut || vi < 0);
        if (slot) value = ctx->var_alloca_map[ai].value;
        else if (!mut && vi >= 0) value = ctx->val_binding_map[vi].value;
        else if (!mut) value = hmget(ctx->param_map, ids[i]);

        IronLIR_Instr *def = value && (ptrdiff_t)value < arrlen(ctx->current_func->value_table)
                             ? ctx->current_func->value_table[value] : NULL;
        Iron_Type *storage = def && slot && def->kind == IRON_LIR_ALLOCA
                             ? def->alloca.alloc_type : def ? def->type : NULL;
        if (cap && cap->type && cap->type->kind != IRON_TYPE_PTR && def &&
            (def->kind == IRON_LIR_HEAP_ALLOC || def->kind == IRON_LIR_ARENA_ALLOC ||
             (storage && storage->kind == IRON_TYPE_PTR && !storage->ptr.is_unchecked)))
            cap->is_heap_handle = true;
        /* A body inside a body: the slot of the outer capture is typed T
         * and only stands for the environment, whose entry is the handle.
         * The inner environment takes that entry as it is (the slot is
         * passed, not a load of the object), so both share one cell. */
        if (cap && slot && captured_heap_handle(ctx, ids[i])) {
            cap->is_heap_handle = true;
            arrput(values, value);
            continue;
        }
        if (slot && !mut) {
            Iron_Type *t = cap && cap->is_heap_handle ? storage : cap ? cap->type : NULL;
            value = iron_lir_load(ctx->current_func, ctx->current_block, value, t, span)->id;
        }
        arrput(values, value);
    }
    return values;
}

static bool lent_parameter(const IronHIR_Func *f, int i) {
    if (!f || i < 0 || i >= f->param_count || f->is_extern) return false;
    if (f->param_is_var && f->param_is_var[i]) return false;
    /* Native methods keep their receiver and collection ABIs. An explicit
     * nocopy object parameter borrows through a const pointer in the shim. */
    if (f->is_runtime_stub)
        return is_nocopy_object(f->params[i].type) && strcmp(f->params[i].name, "self") != 0;
    return !(i == 0 && (f->is_mut_receiver_method || f->is_init)) &&
           iron_type_lent_part(f->params[i].type);
}

/* The type of the object behind the receiver `recv` of a call of `callee`,
 * when the receiver is a `shared` handle or a pointer, the method does not
 * change its receiver and borrows it through a pointer because the object
 * owns a `Box`, and the keep of a lent value answers for every part of the
 * object (iron_lir_lent_by_copy): NULL otherwise (#2419). */
static Iron_Type *receiver_behind_handle(HIR_to_LIR_Ctx *ctx, const IronHIR_Func *callee,
                                         const IronHIR_Expr *recv) {
    if (!callee || !callee->is_lent_receiver_method || !recv || !recv->type) return NULL;
    Iron_Type *t = recv->type;
    Iron_Type *behind = t->kind == IRON_TYPE_RC ? t->rc.inner
                      : t->kind == IRON_TYPE_PTR ? t->ptr.pointee : NULL;
    if (!behind || behind->kind != IRON_TYPE_OBJECT ||
        !iron_lir_lent_by_copy(ctx->lir_module, behind))
        return NULL;
    return behind;
}

/* The type of the object behind a receiver that is a `shared` handle or a
 * pointer, NULL for any other receiver. */
static Iron_Type *receiver_object_behind(const IronHIR_Expr *recv) {
    Iron_Type *t = recv ? recv->type : NULL;
    Iron_Type *behind = !t ? NULL : t->kind == IRON_TYPE_RC ? t->rc.inner
                      : t->kind == IRON_TYPE_PTR ? t->ptr.pointee : NULL;
    return behind && behind->kind == IRON_TYPE_OBJECT ? behind : NULL;
}

/* Whether an operand after operand `i` may run code that changes a place:
 * a value read through a handle before it is then not the one read after
 * it. */
static bool later_operand_runs(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i) {
    for (int j = i + 1; j < n; j++) {
        OperandScan s = { IRON_HIR_VAR_INVALID, false, false, ctx, true, true };
        if (ops[j]) operand_scan(ops[j], &s, 0);
        if (s.runs) return true;
    }
    return false;
}

/* Argument `i` of a call, an object given by value and lowered to `v`, read
 * through its handle where it is written (#2973). A `heap` or arena binding
 * has the type of its value and is lowered to its handle, and a call that is
 * given the handle reads the object when it is made, after the later operands
 * have run. Where nothing is kept of the object (note_operand reads the one
 * that is kept), it is read here when a later operand runs code. So it is
 * where the call itself does not read it: a function value, a method of an
 * interface and the key of a map (`through_value`) and a `T?` parameter were
 * given the handle for the object, and the C did not compile (#2984, #2393).
 * A parameter that is `lent` its argument by address is given the handle,
 * whose address is that of the object, unless it is a `T?`: the optional is
 * made here, of the value. */
static IronLIR_ValueId read_handle_argument(HIR_to_LIR_Ctx *ctx, IronHIR_Expr **ops, int n, int i,
                                            const Iron_Type *pt, bool lent, bool through_value,
                                            IronLIR_ValueId v, Iron_Span span) {
    bool optional = pt && pt->kind == IRON_TYPE_NULLABLE;
    if (lent && !optional) return v;
    Iron_Type *t = ops[i] ? ops[i]->type : NULL;
    IronLIR_GenSource source = IRON_LIR_GEN_HEAP;
    if (!t || t->kind != IRON_TYPE_OBJECT || !ctx->current_block ||
        block_is_terminated(ctx->current_block) || !fat_handle_value_source(ctx, v, &source))
        return v;
    if (!through_value && !optional && !later_operand_runs(ctx, ops, n, i)) return v;
    return iron_lir_ptr_load(ctx->current_func, ctx->current_block, v, source, t, span)->id;
}

/* The type of the object behind the receiver `recv` of a call of `callee`,
 * a method of the program that is given its receiver by value (it does not
 * change it and does not borrow it through a pointer), when the receiver
 * is a `shared` handle or a pointer: NULL otherwise (#2864). */
static Iron_Type *value_receiver_behind(const IronHIR_Func *callee, bool pointer_receiver_callee,
                                        const IronHIR_Expr *recv) {
    if (!callee || pointer_receiver_callee || callee->is_lent_receiver_method ||
        !func_runs_program_code(callee) || lent_parameter(callee, 0))
        return NULL;
    return receiver_object_behind(recv);
}

/* Whether the `shared` handle `v` was read from a place the callee can
 * reach and replace: a field, an element, a global or a variable a closure
 * shares. The generated code retains such a handle around a call that is
 * given it as the address of its receiver (emit_rc_receiver_needs_pin in
 * emit_c.c, which this follows); a call that is given the kept bytes of
 * the object instead has to say so itself (#2419). */
static bool handle_read_from_shared_place(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v, int depth) {
    IronLIR_Func *fn = ctx->current_func;
    if (depth > 16 || v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table))
        return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;                                  /* a parameter */
    switch ((int)d->kind) {
    case IRON_LIR_GET_FIELD:
    case IRON_LIR_GET_INDEX:
        return true;
    case IRON_LIR_LOAD: {
        IronLIR_Instr *a = d->load.ptr != IRON_LIR_VALUE_INVALID &&
                           d->load.ptr < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[d->load.ptr] : NULL;
        if (!a || a->kind != IRON_LIR_ALLOCA) return true;
        return a->alloca.global_name != NULL || a->alloca.is_boxed;
    }
    case IRON_LIR_CAST:
        return handle_read_from_shared_place(ctx, d->cast.value, depth + 1);
    default:
        return false;
    }
}

/* A parameter that keeps its bytes inline (a String, an array of fixed
 * size, a bounded vector) in a function that hands out a view, as its
 * result or through a `var` view parameter (#2781). A view of a parameter
 * comes from the caller's argument (manual 2.3.1), and the bytes of such a
 * value lie in the value: in the callee's copy of it they would end with
 * the call. So the callee is given the address of the caller's place and
 * makes its own copy of the value on entry: every read of the parameter
 * is of that copy, as for any parameter passed by value, and a view is
 * taken at the address. The answer follows from the signature alone
 * (iron_func_type_lends_source for a function value,
 * iron_params_lend_source for a method of an interface). */
static bool source_lent_parameter(const IronHIR_Func *f, int i) {
    if (!f || i < 0 || i >= f->param_count || f->is_extern || f->is_runtime_stub) return false;
    if (f->param_is_var && f->param_is_var[i]) return false;
    if (i == 0 && (f->is_mut_receiver_method || f->is_init)) return false;
    if (!iron_type_keeps_bytes_inline(f->params[i].type)) return false;
    if (f->return_type && f->return_type->kind == IRON_TYPE_VIEW) return true;
    for (int j = 0; j < f->param_count; j++)
        if (f->param_is_var && f->param_is_var[j] && f->params[j].type &&
            f->params[j].type->kind == IRON_TYPE_VIEW)
            return true;
    return false;
}

/* Whether the LIR value `v` is an optional. */
static bool value_is_optional(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v) {
    IronLIR_Func *fn = ctx->current_func;
    const Iron_Type *t = NULL;
    if (v != IRON_LIR_VALUE_INVALID && v >= 1 && v <= (IronLIR_ValueId)fn->param_count)
        t = fn->params[v - 1].type;
    else if (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[v])
        t = fn->value_table[v]->type;
    return t && t->kind == IRON_TYPE_NULLABLE;
}

static void mark_address_argument(HIR_to_LIR_Ctx *ctx, bool **flags, int count, int i) {
    if (!*flags) {
        *flags = iron_arena_alloc(ctx->lir_arena, (size_t)count * sizeof(bool), _Alignof(bool));
        if (!*flags) iron_oom_abort("hir_to_lir: address arguments");
    }
    (*flags)[i] = true;
}

/* The `shared` handle a place is reached through when an expression made
 * that handle for this statement: `f().v`, `m.lock().get().inner.name`,
 * `f().xs[i]`, `handles()[0].v`. The place is behind the handle, not in a
 * temporary: a store to it, a method that changes it and a `var` parameter
 * bound to it must reach the object the handle refers to. Returns where
 * `place` holds that expression, or NULL when the place starts at a
 * binding or goes through no such handle. */
static IronHIR_Expr **place_temp_handle(IronHIR_Expr *place) {
    IronHIR_Expr *e = place;
    for (int guard = 0; e && guard < 64; guard++) {
        IronHIR_Expr **child = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                             : e->kind == IRON_HIR_EXPR_INDEX ? &e->index.array : NULL;
        if (!child || !*child) break;
        IronHIR_Expr *c = *child;
        if (c->type && c->type->kind == IRON_TYPE_RC &&
            c->kind != IRON_HIR_EXPR_FIELD_ACCESS && c->kind != IRON_HIR_EXPR_INDEX &&
            c->kind != IRON_HIR_EXPR_IDENT && rc_expr_transfers_ownership(c))
            return child;
        e = c;
    }
    /* No call made a handle on the way, yet the place may still go through
     * a handle read out of a temporary value (`handles()[0].v`,
     * `make().handle.v`): that read is the reader's own count of the
     * handle, and the place is behind it. The outermost such handle is the
     * one the place is reached through. */
    if (!place || iron_hir_expr_is_place(place)) return NULL;
    e = place;
    for (int guard = 0; e && guard < 64; guard++) {
        IronHIR_Expr **child = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                             : e->kind == IRON_HIR_EXPR_INDEX ? &e->index.array : NULL;
        if (!child || !*child) return NULL;
        IronHIR_Expr *c = *child;
        if (c->type && c->type->kind == IRON_TYPE_RC)
            return (c->kind == IRON_HIR_EXPR_FIELD_ACCESS || c->kind == IRON_HIR_EXPR_INDEX) &&
                   rc_expr_transfers_ownership(c) ? child : NULL;
        e = c;
    }
    return NULL;
}

/* The pointer a call returned that the target of an assignment is read
 * through (`b.unwrap().t = T(9)`): where `place` holds that call, or NULL.
 * The store evaluates the call once; kept in a slot, the pointer names
 * the target a second time for the question the assignment asks about
 * what it replaced (#2938). */
static IronHIR_Expr **place_temp_pointer(IronHIR_Expr *place) {
    IronHIR_Expr *e = place;
    for (int guard = 0; e && guard < 64; guard++) {
        IronHIR_Expr **child = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                             : e->kind == IRON_HIR_EXPR_INDEX ? &e->index.array : NULL;
        if (!child || !*child) return NULL;
        IronHIR_Expr *c = *child;
        if (c->kind == IRON_HIR_EXPR_CALL || c->kind == IRON_HIR_EXPR_METHOD_CALL)
            return c->type && c->type->kind == IRON_TYPE_PTR ? child : NULL;
        e = c;
    }
    return NULL;
}

/* A place reached through a handle an expression made (place_temp_handle)
 * is made to start at a binding for as long as it is lowered: the handle
 * is evaluated once, here, into a slot of its own, and the place names
 * that slot. Lowered as a read instead, the object behind the handle was
 * copied out and the handle released before the operation ran, so a
 * method that changes its receiver, a `var` parameter and a list or map
 * that is added to all worked on the copy: the change was lost, and what
 * the change replaced was released once through the copy and again with
 * the object (#2029).
 *
 * The handle is the caller's until the end of the statement (the scope,
 * for a loan kept for a body), like any temporary something is lent
 * from. place_handle_end puts the expression back: the tree is lowered
 * again where a `defer` runs on another way out. */
typedef struct {
    IronHIR_Expr **at;
    IronHIR_Expr *expr;
    /* The slot of a temporary the caller has to drop when the operation
     * that used the place is done (place_temp_root), or INVALID. */
    IronLIR_ValueId owed;
    Iron_Type *owed_type;
} PlaceHandle;

/* The temporary a place lies in the bytes of: `mkf()[1]` of an array of
 * fixed size or a bounded vector a call returned, `make().one.f`,
 * `Rack(1).fixed[0]`, and whatever is reached from there
 * (`make().one.ws[0]`). The step above the temporary is a field of an
 * object or tuple value or an element of an inline array, so the place has
 * an address once the temporary is in a slot. Lowered as a read instead,
 * each step copied its part out of the temporary and dropped the
 * temporary, so a method ran on a copy: what it replaced was dropped once
 * through the copy and again with a second copy of the same part, and a
 * `nocopy` part was copied by a method that only read it (#2655).
 *
 * Returns where `place` holds the expression of the temporary, or NULL: a
 * place that starts at a binding, one behind a pointer, a view or a handle,
 * an element of a temporary list (its elements are not in the bytes of the
 * list), a temporary that owns nothing (a copy of its part is the part),
 * and a part of a tuple that is being taken apart, which moves. */
static IronHIR_Expr **place_temp_root(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place) {
    if (!place || iron_hir_expr_is_place(place)) return NULL;
    IronHIR_Expr *e = place;
    IronHIR_Expr **at = NULL;
    for (int guard = 0; e && guard < 64; guard++) {
        IronHIR_Expr **child = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                             : e->kind == IRON_HIR_EXPR_INDEX ? &e->index.array
                             : e->kind == IRON_HIR_EXPR_CAST ? &e->cast.value : NULL;
        if (!child) break;
        IronHIR_Expr *c = *child;
        if (!c || !c->type) return NULL;
        Iron_TypeKind ck = c->type->kind;
        if (ck == IRON_TYPE_PTR || ck == IRON_TYPE_VIEW || ck == IRON_TYPE_RC ||
            ck == IRON_TYPE_WEAK_RC)
            return NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS && ck == IRON_TYPE_TUPLE &&
            iron_hir_tuple_temp_moves(c))
            return NULL;
        /* Whether this step stays in the bytes of what it is taken from. */
        bool in_bytes = e->kind == IRON_HIR_EXPR_FIELD_ACCESS
            ? ck == IRON_TYPE_OBJECT || ck == IRON_TYPE_TUPLE
            : e->kind == IRON_HIR_EXPR_INDEX
            ? ck == IRON_TYPE_ARRAY && !type_is_owned_list(c->type)
            : false;
        at = in_bytes ? child : NULL;
        e = c;
    }
    if (!at || *at != e) return NULL;   /* the step above the temporary leaves its bytes */
    if (e->kind == IRON_HIR_EXPR_STRING_LIT || e->kind == IRON_HIR_EXPR_IDENT ||
        e->kind == IRON_HIR_EXPR_DEREF || iron_hir_expr_is_borrowed_elem(e))
        return NULL;
    if (type_is_rc_like(e->type) || !type_needs_drop(e->type, ctx->program)) return NULL;
    return at;
}

/* Whether `place`, or a part of the temporary on the way to it, was
 * evaluated ahead of its statement for a `try` (try_walk): its value waits
 * in a slot of its own and is read from there, as the copy it is. The
 * temporary itself may wait: it is taken from its slot once. */
static bool place_part_waits(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *place,
                             const IronHIR_Expr *root) {
    if (arrlen(ctx->try_hoists) == 0) return false;
    const IronHIR_Expr *e = place;
    for (int guard = 0; e && e != root && guard < 64; guard++) {
        for (ptrdiff_t i = 0; i < arrlen(ctx->try_hoists); i++)
            if (ctx->try_hoists[i].expr == e) return true;
        e = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? e->field_access.object
          : e->kind == IRON_HIR_EXPR_INDEX ? e->index.array
          : e->kind == IRON_HIR_EXPR_CAST ? e->cast.value : NULL;
    }
    return false;
}

/* A value of type `t` has one owner: a copy of its bytes shares a `nocopy`
 * object, a lock or a `Box` with the value it was made of. */
static bool type_is_never_copied(const Iron_Type *t) {
    return iron_type_kept_nocopy_part(t) != NULL || iron_type_lent_part(t) != NULL;
}

typedef enum {
    PLACE_TEMP_NONE,        /* a place in a temporary is read out of it */
    PLACE_TEMP_READ,        /* the temporary is dropped when the read is done */
    PLACE_TEMP_STATEMENT    /* it lasts through the statement */
} PlaceTempUse;

static PlaceHandle place_root_begin(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place, bool scoped,
                                    bool handles, PlaceTempUse temporaries, Iron_Span span) {
    PlaceHandle ph = { NULL, NULL, IRON_LIR_VALUE_INVALID, NULL };
    if (!place || !ctx->current_block || block_is_terminated(ctx->current_block)) return ph;
    IronHIR_Expr **at = handles ? place_temp_handle(place) : NULL;
    if (at && place_part_waits(ctx, place, *at)) return ph;
    bool in_temp = false;
    if (!at && temporaries != PLACE_TEMP_NONE) {
        at = place_temp_root(ctx, place);
        if (at && place_part_waits(ctx, place, *at)) at = NULL;
        in_temp = at != NULL;
    }
    if (!at) return ph;
    IronHIR_Expr *he = *at;
    IronLIR_ValueId hv = lower_expr(ctx, he);
    if (hv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return ph;
    IronLIR_ValueId slot = emit_alloca_in_entry(ctx, he->type, "__place_handle", span);
    iron_lir_store(ctx->current_func, ctx->current_block, slot, hv, span);
    IronHIR_VarId vid = iron_hir_alloc_var(ctx->hir, "__place_handle", he->type, false);
    hmput(ctx->var_alloca_map, vid, slot);
    if (scoped && ctx->drop_stacks && ctx->defer_depth > 0) {
        IronLIR_DropEntry owner = {0};
        owner.alloca_id = in_temp ? slot : hv;
        owner.object_type = he->type;
        owner.is_direct_value = !in_temp;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], owner);
    } else if (!in_temp && temporaries == PLACE_TEMP_READ &&
               !iron_type_lent_part(he->type->rc.inner) &&
               !iron_type_kept_nocopy_part(he->type->rc.inner)) {
        /* A handle a value was read through is released when the read is
         * done, as a temporary a value was read out of is dropped. One to
         * an object that cannot be copied lasts through the statement, as
         * a temporary that is lent by address does (below). */
        ph.owed = hv;
        ph.owed_type = he->type;
    } else if (!in_temp) {
        register_statement_temp(ctx, he->type, hv, span);
    } else if (temporaries == PLACE_TEMP_STATEMENT || type_is_never_copied(he->type)) {
        /* A temporary is dropped where it is kept, with what the
         * operation left in it. One a call was lent a part of lasts
         * through the statement, like any temporary something is lent
         * from: what the call returns may still read it (a view of the
         * part, an element `get` lends, a pinned table). So does one that
         * is lent by address when it is used whole (note_owned_temp), and
         * one that keeps a `nocopy` object in a list or behind an
         * interface: its `drop` block runs after the statement, as it does
         * where the object lies in the bytes of the temporary. */
        register_statement_temp(ctx, he->type, slot, span);
    } else {
        /* One a value was read out of is dropped when the read is done. */
        ph.owed = slot;
        ph.owed_type = he->type;
    }
    ph.at = at;
    ph.expr = he;
    *at = iron_hir_expr_ident(ctx->hir, vid, iron_hir_var_name(ctx->hir, vid), he->type, he->span);
    return ph;
}

static PlaceHandle place_handle_begin(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place, bool scoped,
                                      Iron_Span span) {
    return place_root_begin(ctx, place, scoped, true, PLACE_TEMP_NONE, span);
}

static void place_handle_end(PlaceHandle ph) {
    if (ph.at) *ph.at = ph.expr;
}

/* The operation that used a place in a temporary is done: the temporary
 * is dropped unless it lasts through the statement. */
static void place_temp_done(HIR_to_LIR_Ctx *ctx, PlaceHandle ph, Iron_Span span) {
    if (ph.owed == IRON_LIR_VALUE_INVALID) return;
    if (type_is_rc_like(ph.owed_type)) emit_rc_release_for_type(ctx, ph.owed_type, ph.owed, span);
    else emit_drop_glue_call(ctx, ph.owed, span);
}


/* An argument that is a part of a temporary (`show(mkf()[1])`,
 * `w.take(make().one)`): the temporary is kept in a slot until the
 * statement ends and the argument is the place in it, lent as a part of a
 * local is. Read out of the temporary, the part was copied for the call
 * and the copy dropped after it, which for a part that holds a `nocopy`
 * object ran its `drop` block twice (#2655).
 *
 * The same for a part of the object behind a `shared` handle a call made
 * (`show(get().one)`, #2579): the handle is kept, and the part is lent
 * where the object has it, as `show(h.one)` lends it. A number or a Bool
 * is its own copy, and the handle is released once it is read. */
static bool type_is_plain_number(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t));
}

static PlaceHandle temp_place_lend(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place, Iron_Span span) {
    bool lent = place && !type_is_plain_number(place->type);
    return place_root_begin(ctx, place, false, lent, PLACE_TEMP_STATEMENT, span);
}

/* A value read out of a part of a temporary: the temporary is kept in a
 * slot for the read. With `handles`, also a value read out of the object
 * behind a handle a call made (`get().one.name`, #2579). */
static PlaceHandle temp_place_read(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *place, bool handles,
                                   Iron_Span span) {
    return place_root_begin(ctx, place, false, handles, PLACE_TEMP_READ, span);
}

/* A value nobody keeps: one that is only tested (`make().spare != null`,
 * `make().shape is Square`), or an expression that is a statement
 * (`make().one`). A part of a temporary is looked at where it lies. Read
 * out of the temporary, it was copied for the test and the copy dropped
 * beside the temporary, which ran the `drop` block of a `nocopy` object in
 * it twice (#2819). So is a part of the object behind a handle a call made
 * (`get().shape is Square`, #2579). Between this and tested_place_end the
 * expression is a place, which owns nothing. */
static PlaceHandle tested_place_begin(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *value, Iron_Span span) {
    return temp_place_read(ctx, value, true, span);
}

static void tested_place_end(HIR_to_LIR_Ctx *ctx, PlaceHandle ph, Iron_Span span) {
    place_handle_end(ph);
    place_temp_done(ctx, ph, span);
}

/* A value read out of a place that the reader will own: the copy a read
 * off a temporary takes (take_from_owned_temp). */
static IronLIR_ValueId own_part_read(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v, Iron_Type *t,
                                     Iron_Span span) {
    if (v == IRON_LIR_VALUE_INVALID || !t || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return v;
    if (type_is_rc_like(t)) {
        emit_rc_retain_for_type(ctx, t, v, span);
    } else if (type_needs_copy_fixup(t, ctx->program)) {
        IronLIR_ValueId tmp = emit_alloca_in_entry(ctx, t, "__copy", span);
        iron_lir_store(ctx->current_func, ctx->current_block, tmp, v, span);
        emit_lifecycle_glue_call(ctx, "$copy", tmp, span);
        v = iron_lir_load(ctx->current_func, ctx->current_block, tmp, t, span)->id;
    }
    return v;
}

/* Whether `e` is read through two or more steps (fields, elements). */
static bool place_has_two_steps(const IronHIR_Expr *e) {
    int steps = 0;
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) { steps++; e = e->field_access.object; }
        else if (e->kind == IRON_HIR_EXPR_INDEX) { steps++; e = e->index.array; }
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else break;
    }
    return steps >= 2;
}

/* A var argument supplies storage. Identifiers use the binding's slot,
 * while the C emitter addresses a field or index through its place chain. */
static IronLIR_ValueId lower_storage_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *arg) {
    IronLIR_ValueId place;
    if (arg->kind == IRON_HIR_EXPR_IDENT) {
        if (arg->ident.var_id == IRON_HIR_VAR_INVALID)
            place = global_ident_slot(ctx, arg);
        else
            place = hmget(ctx->var_alloca_map, arg->ident.var_id);
        IronLIR_Instr *slot = place && place < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)
                            ? ctx->current_func->value_table[place] : NULL;
        if (slot && slot->kind == IRON_LIR_ALLOCA && slot->alloca.alloc_type &&
            slot->alloca.alloc_type->kind == IRON_TYPE_PTR && arg->type &&
            arg->type->kind != IRON_TYPE_PTR)
            place = iron_lir_load(ctx->current_func, ctx->current_block, place,
                                  arg->type, arg->span)->id;
    } else if (arg->kind == IRON_HIR_EXPR_FIELD_ACCESS || arg->kind == IRON_HIR_EXPR_INDEX ||
               arg->kind == IRON_HIR_EXPR_CAST) {
        place = lower_expr(ctx, arg);
    } else {
        return IRON_LIR_VALUE_INVALID;
    }

    return place;
}

/* A place that is handed by address to code that may write it (a `var`
 * argument, the receiver of a method that changes it), and that may lie
 * in the bytes of an object declared `nocopy`: `$lent_changed(place)` asks
 * whether a running call reads a copy of that object (#2420,
 * IRON_LENT_CHANGE_CHECK; the emitter finds the object from the read of
 * the place, emit_nocopy_change_check, and writes nothing where there is
 * none). Asked here only where a step above the place has such a type. */
static bool type_declared_nocopy(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->is_nocopy) return false;
    const char *n = t->object.decl->name;
    if (!n || strcmp(n, "FileHandle") == 0) return false;
    return !(t->object.elem && (strcmp(n, "Box") == 0 || strcmp(n, "Mutex") == 0 ||
                                strcmp(n, "RWLock") == 0 || strcmp(n, "Channel") == 0 ||
                                strcmp(n, "Map") == 0 || strcmp(n, "Set") == 0));
}

/* A `StringBuilder`: its methods are intrinsics, which have no head that
 * asks, and they change its bytes (the buffer, the length). */
static bool type_is_builder(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->is_nocopy &&
           t->object.decl->name && !t->object.elem && strcmp(t->object.decl->name, "StringBuilder") == 0;
}

/* `builder_too`: the place may itself be a `StringBuilder` that lies in a
 * value (a field, an element); a builder in a variable of its own is
 * borrowed and never copied. */
static void note_nocopy_change(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *place, IronLIR_ValueId pv,
                               bool builder_too, Iron_Span span) {
    if (!place || pv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return;
    bool self = builder_too && type_is_builder(place->type) &&
                (place->kind == IRON_HIR_EXPR_FIELD_ACCESS || place->kind == IRON_HIR_EXPR_INDEX ||
                 place->kind == IRON_HIR_EXPR_CAST);
    bool inside = self;
    const IronHIR_Expr *e = place;
    for (int guard = 0; e && guard < 256 && !inside; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else break;
        inside = e && type_declared_nocopy(e->type);
    }
    if (!inside) return;
    /* (`_self`: the place itself may be the object) */
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                           self ? "$lent_changed_self" : "$lent_changed", NULL, span);
    if (!ref) return;
    IronLIR_ValueId args[1] = { pv };
    IronLIR_Instr *ask = iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id, args, 1,
                                       NULL, span);
    /* The place is named, not read. */
    if (ask) mark_address_argument(ctx, &ask->call.args_by_addr, 1, 0);
}

/* Whether a value of type `t` holds, in its own bytes, an object declared
 * `nocopy` whose bytes a lent copy records (emit_copy_guard_value). */
static bool type_holds_declared_nocopy(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, type_holds_declared_nocopy(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        return type_holds_declared_nocopy(t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (type_holds_declared_nocopy(t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ARRAY:
        return (t->array.size >= 0 || t->array.is_bounded) &&
               type_holds_declared_nocopy(t->array.elem, seen);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || !t->enu.variant_payload_types[j]) continue;
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    continue;
                if (type_holds_declared_nocopy(t->enu.variant_payload_types[j][k], seen)) return true;
            }
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od) return false;
        if (type_declared_nocopy(t)) return true;
        if (od->is_nocopy || t->object.elem || t->object.elem2) return false;
        for (int i = 0; i < od->field_count; i++) {
            if (od->fields[i] &&
                type_holds_declared_nocopy(field_stored_type((Iron_Field *)od->fields[i]), seen))
                return true;
        }
        return false;
    }
    default:
        return false;
    }
}

/* The index `ix`, lowered here and named by its value: what reads it
 * afterwards runs nothing and sees the value it had here. A number is
 * lowered unless it is a literal (a binding the value of the assignment
 * changes is read before it, #2373); a key of a map only when it runs
 * code. NULL where the block ended. */
static IronHIR_Expr *index_lowered(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *ix) {
    if (!ix || set_operand_constant(ix)) return ix;
    if (!ix->type || !iron_type_is_numeric(ix->type)) {
        OperandScan scan = { IRON_HIR_VAR_INVALID, false, false, ctx, false, false };
        operand_scan(ix, &scan, 0);
        if (!scan.runs) return ix;
    }
    IronLIR_ValueId iv = lower_expr(ctx, ix);
    if (iv == IRON_LIR_VALUE_INVALID || !ctx->current_block || block_is_terminated(ctx->current_block))
        return NULL;
    Iron_Type *it = ix->type ? ix->type : iron_type_make_primitive(IRON_TYPE_INT);
    IronHIR_VarId ivar = iron_hir_alloc_var(ctx->hir, "__index_at", it, false);
    hmput(ctx->val_binding_map, ivar, iv);
    return iron_hir_expr_ident(ctx->hir, ivar, iron_hir_var_name(ctx->hir, ivar), it, ix->span);
}

/* The place `e` with every index on the way to it lowered as
 * index_lowered does, the outermost first, which is the order they are
 * written and run in. */
static IronHIR_Expr *place_indexes_lowered(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 64) return NULL;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *o = place_indexes_lowered(ctx, e->field_access.object, depth + 1);
        if (!o) return NULL;
        return o == e->field_access.object
               ? e : iron_hir_expr_field_access(ctx->hir, o, e->field_access.field, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *a = place_indexes_lowered(ctx, e->index.array, depth + 1);
        IronHIR_Expr *ix = a ? index_lowered(ctx, e->index.index) : NULL;
        if (!a || !ix) return NULL;
        return a == e->index.array && ix == e->index.index
               ? e : iron_hir_expr_index(ctx->hir, a, ix, e->type, e->span);
    }
    return e;
}

/* A question asked for the bytes of the place `pv`, of type `t`:
 * `$lent_changed_whole`, whether a running call reads a copy of an object
 * declared `nocopy` that lies in them (IRON_LENT_REPLACE_CHECK), or
 * `$lent_changed_order`, whether they lie in a value a running call
 * reads a copy of (IRON_LENT_REARRANGE_CHECK). */
static void ask_nocopy_place(HIR_to_LIR_Ctx *ctx, const char *glue, IronLIR_ValueId pv, Iron_Type *t,
                             Iron_Span span) {
    if (pv == IRON_LIR_VALUE_INVALID || !t || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return;
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block, glue, NULL, span);
    if (!ref) return;
    IronLIR_ValueId args[1] = { pv };
    IronLIR_Instr *ask = iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id, args, 1,
                                       t, span);
    if (ask) mark_address_argument(ctx, &ask->call.args_by_addr, 1, 0);
}

/* An assignment that replaces a value holding an object declared `nocopy`
 * as a whole (`h.c = Conn()`, `h = Holder()`, `h.maybe = null`): asked
 * for the bytes of the target, after the store, whether a running call
 * reads a copy of an object that lay in them (#2420,
 * IRON_LENT_REPLACE_CHECK). */
static void note_nocopy_replace(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *target, Iron_Span span) {
    if (!target || !type_holds_declared_nocopy(target->type, 0)) return;
    if (target->kind != IRON_HIR_EXPR_IDENT && target->kind != IRON_HIR_EXPR_FIELD_ACCESS &&
        target->kind != IRON_HIR_EXPR_INDEX)
        return;
    for (const IronHIR_Expr *e = target; e;) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const Iron_Type *at = e->index.array ? e->index.array->type : NULL;
            /* (an element reached through a writable view lies where the
             * view points) */
            if (at && at->kind == IRON_TYPE_VIEW) break;
            /* (an element of a list in columns is asked about member by
             * member, #2938) */
            if (!at || at->kind != IRON_TYPE_ARRAY) return;
            e = e->index.array;
        } else break;
    }
    IronLIR_ValueId pv = lower_storage_place(ctx, target);
    ask_nocopy_place(ctx, "$lent_changed_whole", pv, target->type, span);
}

static IronLIR_ValueId lower_var_argument(HIR_to_LIR_Ctx *ctx, bool is_var, IronHIR_Expr *arg,
                                          int index, int count, bool **by_addr, int **scopes) {
    if (!is_var || !arg) return IRON_LIR_VALUE_INVALID;
    /* A place behind a handle that an expression made is bound through
     * that handle (#2029). */
    PlaceHandle handle = place_handle_begin(ctx, arg, false, arg->span);
    IronLIR_ValueId place = lower_storage_place(ctx, arg);
    place_handle_end(handle);
    if (place != IRON_LIR_VALUE_INVALID) {
        mark_address_argument(ctx, by_addr, count, index);
        if (!*scopes) {
            *scopes = iron_arena_alloc(ctx->lir_arena, (size_t)count * sizeof(int), _Alignof(int));
            if (!*scopes) iron_oom_abort("var parameter scopes");
            for (int i = 0; i < count; i++) (*scopes)[i] = -1;
        }
        (*scopes)[index] = 0;
        note_nocopy_change(ctx, arg, place, true, arg->span);
    }
    return place;
}

/* ── A stage of a list pipeline whose element has to be kept (#2266) ──────
 * `xs.forEach(f)`, `xs.map(f)`, `xs.filter(f)` and `xs.reduce(init, f)`
 * are loops the emitter writes: the function is handed the bytes of each
 * element, and no call of the program is made, so none of the keeps of an
 * operand (above) is taken. A function that replaced the element it was
 * handed where it is (`xs[0] = ...`, in the lambda or in anything it
 * calls) freed what its parameter named. The pin of the list does not
 * stop that: the list itself does not change.
 *
 * A string, a handle and a value whose copy is a retain are held by the
 * function that is run (#2007). For every other element that owns memory
 * (a list, a map, a set, an interface value, an enum whose copy makes
 * another value, an object that owns one of these or has a `copy` or
 * `drop` block) the stage is lowered here as the loop it stands for, in
 * which the function value is called as the program would call it:
 *
 *     for el in xs { f(el) }                         forEach
 *     for el in xs { out.push(f(el)) }               map
 *     for el in xs { if f(el) { out.push(el) } }     filter
 *     for el in xs { acc = f(acc, el) }              reduce
 *
 * so the element is kept for each call as the variable of a `for` loop
 * is (#2136, #2135): what it owns is pinned or retained, or its place is
 * held, by its kind, the list is pinned for the loop, and each keep is
 * taken out again where the function changes nothing. Nothing is done
 * here for a list only this function can reach or for a temporary: no
 * function value can name their elements. */
/* An element no operand keep answers for because a part of it is never
 * copied (hold_kind), and that the function is all the same handed as
 * its bytes, not lent where it lies: the part is an interface value one
 * of whose declared implementors is or holds a `Box`, a lock or a
 * `nocopy` object (iron_type_nocopy_part counts the interface;
 * iron_type_lent_part, which decides that a parameter is a pointer,
 * leaves interfaces out). The stage is lowered as its loop for it too,
 * and the variable of that loop is kept for the round by what the
 * element owns, as the variable of any `for` loop over such a list is
 * (keep_for_round, round_keeps_nocopy): the call itself has no keep to
 * take (#2623). An element with a `Box`, a lock or a `nocopy` object in
 * its own bytes stays with the emitter's loop, which lends it by
 * address: its function reads the element as it is. */
static bool stage_element_kept_for_round(HIR_to_LIR_Ctx *ctx, Iron_Type *et) {
    return et && hold_nocopy_behind_interface(ctx, et) && round_keeps_nocopy(ctx, et);
}

/* A fixed array or a bounded vector that no operand keep answers for
 * because a part of an element is never copied, in the element's own
 * bytes (a `Box`, a lock, a channel, a `nocopy` object) or behind an
 * interface value with such an implementor, also where the element is
 * that interface value: the array is its elements, so nothing is lent
 * where it lies, the loop of the emitter and the loop of the stage both
 * read a copy of the bytes, and a function that replaced an element left
 * that copy naming freed memory. The stage keeps the bytes it read by
 * what they own, for as long as it runs, and loops over them (#2623). */
static bool stage_array_kept_whole(HIR_to_LIR_Ctx *ctx, Iron_Type *lt) {
    return lt && lt->kind == IRON_TYPE_ARRAY && (lt->array.size >= 0 || lt->array.is_bounded) &&
           (hold_kind(ctx, lt) == HOLD_NONE || hold_nocopy_behind_interface(ctx, lt)) &&
           round_keeps_nocopy(ctx, lt);
}

static bool stage_element_is_kept_by_caller(HIR_to_LIR_Ctx *ctx, Iron_Type *et) {
    HoldKind k = hold_kind(ctx, et);
    /* An element nothing is kept of that holds a part whose release runs
     * code is guarded for each call where it lies (#2390); one whose only
     * such part is an interface value is kept for the round (#2623). */
    if (k == HOLD_NONE || hold_nocopy_behind_interface(ctx, et))
        return type_lent_unkept(ctx, et, 0) == 2 || stage_element_kept_for_round(ctx, et);
    if (k == HOLD_RC) return false;
    if (k == HOLD_COPY) return !iron_lir_copy_is_retain(ctx->lir_module, et);
    return true;
}

/* 0: not a reduce; else the index of its start value among the arguments,
 * plus one (`xs.reduce(init, f)`, and `List.reduce(xs, init, f)`). */
static int list_stage_start_arg(const IronHIR_Expr *expr) {
    const char *m = expr->method_call.method;
    if (!m || strcmp(m, "reduce") != 0 || expr->method_call.arg_count < 2) return 0;
    return expr->method_call.arg_count - 1;
}

/* The start value of a reduce, lowered as the accumulator's own value,
 * which is what `var acc = init` makes of it: a value read from a place
 * is copied (a list by its copy(), since nothing else makes a list another
 * value; a handle takes a count of its own), and a temporary is moved in.
 * The stage then owns it: the first result replaces it and ends it, or it
 * is the result over an empty list. Before, the stage took a copy of a
 * temporary and the caller dropped the temporary after the call, so the
 * drop block of the one start value ran twice (#2616). */
static IronLIR_ValueId lower_list_stage_start(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *init_e,
                                              Iron_Type *rt, Iron_Span span) {
    IronHIR_Expr *start = init_e;
    if (iron_hir_expr_is_place(init_e) && type_is_owned_list(init_e->type))
        start = iron_hir_expr_method_call(ctx->hir, init_e, "copy", NULL, 0, init_e->type, span);
    IronLIR_ValueId v = lower_expr(ctx, start);
    if (v == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return v;
    /* A handle read from a binding is another reference to what the
     * binding names: without a count of its own the binding's reference
     * was released in the first round and again where the binding ends
     * (#2623). */
    if (type_is_rc_like(rt)) {
        v = coerce_to_optional(ctx, v, rt, span);
        if (!rc_expr_transfers_ownership(start)) emit_rc_retain_for_type(ctx, rt, v, span);
        return v;
    }
    /* A copied object is fixed up as itself before it is wrapped into a
     * `T?` accumulator (#1121) or converted to an accumulator of an
     * interface type, which the emitter's loop does not do (#2378). */
    Iron_Type *ct = copy_type_before_wrap(start, rt);
    if (rt && rt->kind == IRON_TYPE_INTERFACE && start->type &&
        start->type->kind == IRON_TYPE_OBJECT)
        ct = start->type;
    v = copy_for_new_owner(ctx, start, v, ct, span);
    v = coerce_to_interface(ctx, v, rt, span);
    return coerce_to_optional(ctx, v, rt, span);
}

/* 0: not a stage that is given a function; else the index of the function
 * among the arguments, plus one. */
static int list_stage_function_arg(const IronHIR_Expr *expr) {
    const char *m = expr->method_call.method;
    if (!m) return 0;
    if ((strcmp(m, "forEach") == 0 || strcmp(m, "map") == 0 || strcmp(m, "filter") == 0) &&
        expr->method_call.arg_count == 1)
        return 1;
    if (strcmp(m, "reduce") == 0 && expr->method_call.arg_count == 2) return 2;
    return 0;
}

static bool list_stage_needs_loop(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *expr) {
    int fa = list_stage_function_arg(expr);
    IronHIR_Expr *ro = expr->method_call.object;
    if (!fa || !ro || !ro->type || ro->type->kind != IRON_TYPE_ARRAY || !ro->type->array.elem)
        return false;
    IronHIR_Expr *fe = expr->method_call.args[fa - 1];
    if (!fe || !type_gives_function(fe->type) || fe->type->kind != IRON_TYPE_FUNC) return false;
    if (!stage_element_is_kept_by_caller(ctx, ro->type->array.elem) &&
        !stage_array_kept_whole(ctx, ro->type))
        return false;
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    if (!iron_hir_expr_is_place(ro)) return false;
    /* A function that captures a writable view names the elements of the
     * list the view is of, which may be this one (#2426). */
    if (operand_gives_view(ctx, fe, iron_lir_lent_by_copy(ctx->lir_module, ro->type->array.elem)))
        return true;
    return !place_is_private(ctx, ro, &root);
}

static IronLIR_ValueId lower_list_stage_loop(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr) {
    IronHIR_Module *hir = ctx->hir;
    Iron_Span span = expr->span;
    const char *m = expr->method_call.method;
    bool is_each = strcmp(m, "forEach") == 0, is_map = strcmp(m, "map") == 0;
    bool is_filter = strcmp(m, "filter") == 0, is_reduce = strcmp(m, "reduce") == 0;
    IronHIR_Expr *ro = expr->method_call.object;
    IronHIR_Expr *fn_e = expr->method_call.args[is_reduce ? 1 : 0];
    IronHIR_Expr *init_e = is_reduce ? expr->method_call.args[0] : NULL;
    Iron_Type *lt = ro->type, *et = lt->array.elem, *rt = expr->type;
    Iron_Type *void_t = iron_type_make_primitive(IRON_TYPE_VOID);
    Iron_Type *fn_ret = fn_e->type->func.return_type ? fn_e->type->func.return_type : void_t;
    TempOwned *temps = NULL;

    /* The operands in their order: the list, then the arguments.
     *
     * A list that grows is read first and held while the arguments run,
     * as for every reading call (#1522), and the loop goes over that
     * value through a binding that is not private, which is what a `for`
     * loop over a list another name can reach does (for_element_note):
     * each round reads its element in the pinned buffer, and the element
     * is kept for the call by its kind.
     *
     * A fixed array or a bounded vector is its elements: the loop would
     * read a copy of the bytes, and a later round would read an element
     * that an earlier round replaced (#2136). The stage reads the bytes
     * here, keeps everything they own for the whole stage (the walk of a
     * value that is not copied, #2027: counted parts retained, buffers
     * pinned), and the loop goes over those bytes, which are then the
     * stage's own. No block of the program runs, and a function that
     * replaces any element either reads what the stage was given or is
     * stopped by a pin. */
    int op_count = expr->method_call.arg_count + 1;
    IronHIR_Expr *ops[3] = { ro, expr->method_call.args[0],
                             op_count > 2 ? expr->method_call.args[1] : NULL };
    bool grows = lt->array.size < 0 && !lt->array.is_bounded;
    bool own_bytes = false;
    IronHIR_Expr *iter = ro;
    /* The loop goes over those bytes, so each call is lent an element of
     * them: an object declared `nocopy` in it is recorded for the call
     * where the array has the element (loop_track_start, #3042). */
    IronHIR_Expr *tracked = NULL;
    IronLIR_ValueId track_outer = IRON_LIR_VALUE_INVALID, track = IRON_LIR_VALUE_INVALID;
    int track_scope_depth = 0;
    if (!grows && loop_guard_wanted(ctx, ro, true)) {
        if (match_subject_computes_inner_index(ro)) {
            ro = match_subject_index_once(ctx, ro, 0);
            if (!ctx->current_block || block_is_terminated(ctx->current_block))
                return IRON_LIR_VALUE_INVALID;
            iter = ops[0] = ro;
        }
        tracked = loop_track_place(ctx, ro, NULL, &track_outer);
    }
    {
        IronLIR_ValueId lv = lower_expr(ctx, ro);
        IronLIR_ValueId read = lv;
        if (lv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return IRON_LIR_VALUE_INVALID;
        bool outer_no_copy = ctx->no_guarded_copy;
        ctx->no_guarded_copy = stage_array_kept_whole(ctx, lt);
        int hold = operand_needs_hold(ctx, ops, op_count, 0, false, NULL, false);
        IronLIR_ValueId bytes_slot = IRON_LIR_VALUE_INVALID;
        if (!grows && hold != HOLD_NO) {
            hold = HOLD_PARTS;
            own_bytes = true;
        }
        if (stage_array_kept_whole(ctx, lt)) {
            /* The guard of the place against the release of a part
             * whose release runs code, where the operand has one (#2390:
             * nothing else is kept of such an array there). */
            if (hold != HOLD_NO) lv = note_operand(ctx, &temps, ro, lv, hold, NULL, span);
            ctx->no_guarded_copy = outer_no_copy;
            /* Elements no operand keep answers for, because a part of
             * them is never copied (#2623): the bytes are kept by what
             * they own all the same, by the walk that keeps the variable
             * of a round (keep_for_round), for the whole stage. */
            IronLIR_ValueId key = emit_alloca_in_entry(ctx, lt, "__lent", span);
            iron_lir_store(ctx->current_func, ctx->current_block, key, lv, span);
            IronLIR_Instr *kept = emit_lifecycle_glue_call(ctx, "$lent_pin", key, span);
            if (kept) {
                TempOwned to = { key, lt, false, false, false, false, NULL, true, false, false };
                arrput(temps, to);
                own_bytes = true;
                /* The stage reads the kept bytes in their slot, which
                 * no other code can name: an element lent by its address
                 * is lent an address in the slot, not in the place, which
                 * a function value may have written or freed. Where an
                 * interface value in them can lie behind a pointer the
                 * keep is the one that copies that cell for the slot
                 * (note_operand, #2088). */
                if (iron_type_held_interface(lt)) {
                    arrput(kept->call.args, lv);
                    kept->call.arg_count = 2;
                    kept->type = lt;
                }
                bytes_slot = key;
            }
        } else {
            ctx->no_guarded_copy = outer_no_copy;
            lv = note_operand(ctx, &temps, ro, lv, hold, NULL, span);
        }
        if (tracked && own_bytes) {
            loop_track_begin(ctx, tracked, tracked == ro, read, track_outer, &track, span);
            if (track != IRON_LIR_VALUE_INVALID) track_scope_depth = ctx->defer_depth;
        }
        IronHIR_VarId lvar = iron_hir_alloc_var(hir, own_bytes ? "__stage_bytes" : "__stage_list",
                                                lt, false);
        if (bytes_slot != IRON_LIR_VALUE_INVALID) hmput(ctx->var_alloca_map, lvar, bytes_slot);
        else hmput(ctx->val_binding_map, lvar, lv);
        if (own_bytes) hmput(ctx->owned_vars, lvar, 1);
        iter = iron_hir_expr_ident(hir, lvar, iron_hir_var_name(hir, lvar), lt, span);
    }

    /* The start value of a reduce: the accumulator is a value of its own. */
    IronHIR_VarId out = IRON_HIR_VAR_INVALID;
    IronLIR_ValueId out_slot = IRON_LIR_VALUE_INVALID;
    IronHIR_Expr *out_e = NULL;
    if (!is_each) {
        IronLIR_ValueId first;
        if (is_reduce) {
            first = lower_list_stage_start(ctx, init_e, rt, span);
        } else {
            IronHIR_Expr *empty = iron_hir_expr_array_lit(hir, rt && rt->kind == IRON_TYPE_ARRAY
                                                               ? rt->array.elem : et,
                                                          NULL, 0, rt, span);
            first = lower_expr_as(ctx, empty, rt);
        }
        if (first == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block)) {
            if (track_scope_depth > 0) pop_defer_scope(ctx);
            release_owned_temps(ctx, &temps, span);
            return IRON_LIR_VALUE_INVALID;
        }
        out = iron_hir_alloc_var(hir, is_reduce ? "__stage_acc" : "__stage_out", rt, true);
        out_slot = emit_alloca_in_entry(ctx, rt, iron_hir_var_name(hir, out), span);
        iron_lir_store(ctx->current_func, ctx->current_block, out_slot, first, span);
        hmput(ctx->var_alloca_map, out, out_slot);
        hmput(ctx->owned_vars, out, 1);
        out_e = iron_hir_expr_ident(hir, out, iron_hir_var_name(hir, out), rt, span);
    }

    /* The function value, read once and, when another name can reach the
     * place it is read from, kept for the whole loop: a function that
     * assigns that place goes on running. */
    IronLIR_ValueId fv = lower_expr(ctx, fn_e);
    if (fv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block)) {
        if (track_scope_depth > 0) pop_defer_scope(ctx);
        release_owned_temps(ctx, &temps, span);
        return IRON_LIR_VALUE_INVALID;
    }
    IronHIR_VarId fn_root = IRON_HIR_VAR_INVALID;
    fv = note_operand(ctx, &temps, fn_e, fv,
                      iron_hir_expr_is_place(fn_e) && !place_is_private(ctx, fn_e, &fn_root)
                      ? HOLD_YES : HOLD_NO, NULL, span);
    IronHIR_VarId fvar = iron_hir_alloc_var(hir, "__stage_fn", fn_e->type, false);
    hmput(ctx->val_binding_map, fvar, fv);
    hmput(ctx->owned_vars, fvar, 1);
    IronHIR_Expr *f_ident = iron_hir_expr_ident(hir, fvar, iron_hir_var_name(hir, fvar),
                                                fn_e->type, span);

    IronHIR_VarId el = iron_hir_alloc_var(hir, "__stage_el", et, false);
    IronHIR_Expr *el_e = iron_hir_expr_ident(hir, el, iron_hir_var_name(hir, el), et, span);
    IronHIR_Expr **call_args = NULL;
    if (is_reduce) arrput(call_args, out_e);
    arrput(call_args, el_e);
    IronHIR_Expr *call = iron_hir_expr_call(hir, f_ident, call_args, (int)arrlen(call_args),
                                            fn_ret, span);
    IronHIR_Block *body = iron_hir_block_create(hir);
    if (is_each) {
        iron_hir_block_add_stmt(body, iron_hir_stmt_expr(hir, call, span));
    } else if (is_reduce) {
        iron_hir_block_add_stmt(body, iron_hir_stmt_assign(hir, out_e, call, span));
    } else {
        /* A filter keeps the element as it is after the call, read where
         * it lies: the variable is the bytes the function was handed, and
         * the function may have replaced the element (the keep ends with
         * the call). The loop counts its rounds for that read. Over
         * bytes of the stage's own the variable is good for the whole
         * stage, and is what is kept. */
        IronHIR_Expr *kept = el_e;
        IronHIR_Stmt *step = NULL;
        if (is_filter && !own_bytes) {
            Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
            IronHIR_VarId at = iron_hir_alloc_var(hir, "__stage_at", int_t, true);
            IronLIR_ValueId at_slot = emit_alloca_in_entry(ctx, int_t, iron_hir_var_name(hir, at), span);
            IronLIR_Instr *zero = iron_lir_const_int(ctx->current_func, ctx->current_block, 0,
                                                     int_t, span);
            iron_lir_store(ctx->current_func, ctx->current_block, at_slot, zero->id, span);
            hmput(ctx->var_alloca_map, at, at_slot);
            hmput(ctx->owned_vars, at, 1);
            IronHIR_Expr *at_e = iron_hir_expr_ident(hir, at, iron_hir_var_name(hir, at), int_t, span);
            /* (Through the place itself where reading it runs nothing: the
             * header of a list of interface values that the loop took may
             * be behind the list after an element was replaced.) */
            kept = iron_hir_expr_index(hir, iter,
                                       at_e, et, span);
            step = iron_hir_stmt_assign(
                hir, at_e,
                iron_hir_expr_binop(hir, IRON_HIR_BINOP_ADD, at_e,
                                    iron_hir_expr_int_lit(hir, 1, int_t, span), int_t, span),
                span);
        }
        IronHIR_Expr **push_args = NULL;
        arrput(push_args, is_map ? call
                                 : iron_hir_expr_method_call(hir, kept,
                                                             type_is_owned_list(et) ? "copy" : "$stage_kept",
                                                             NULL, 0, et, span));
        IronHIR_Stmt *push = iron_hir_stmt_expr(
            hir, iron_hir_expr_method_call(hir, out_e, "push", push_args, 1, void_t, span), span);
        if (is_filter) {
            IronHIR_Block *then_body = iron_hir_block_create(hir);
            iron_hir_block_add_stmt(then_body, push);
            iron_hir_block_add_stmt(body, iron_hir_stmt_if(hir, call, then_body, NULL, span));
            if (step) iron_hir_block_add_stmt(body, step);
        } else {
            iron_hir_block_add_stmt(body, push);
        }
    }
    const IronHIR_Expr *outer_stage = ctx->stage_operand;
    const char *outer_callee = ctx->stage_callee;
    IronLIR_ValueId outer_track = ctx->stage_track;
    ctx->stage_track = track;
    ctx->stage_operand = el_e;
    ctx->stage_callee = fn_e->kind == IRON_HIR_EXPR_CLOSURE ? fn_e->closure.lifted_name : NULL;
    lower_stmt(ctx, iron_hir_stmt_for(hir, el, iter, body, span));
    ctx->stage_operand = outer_stage;
    ctx->stage_callee = outer_callee;
    ctx->stage_track = outer_track;
    if (track_scope_depth > 0) {
        emit_scope_defers(ctx, track_scope_depth - 1, span);
        pop_defer_scope(ctx);
    }

    IronLIR_ValueId result = IRON_LIR_VALUE_INVALID;
    if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
        if (!is_each)
            result = iron_lir_load(ctx->current_func, ctx->current_block, out_slot, rt, span)->id;
        release_owned_temps(ctx, &temps, span);
    }
    arrfree(temps);
    return result;
}

static IronLIR_ValueId lower_expr_inner(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr) {
    if (!expr) return IRON_LIR_VALUE_INVALID;
    if (!ctx->current_block) return IRON_LIR_VALUE_INVALID; /* dead code after return */

    /* ADT-match scrutinee interception: inside arm bodies, a reference to the
     * scrutinee HIR node (injected pattern-binding field accesses reuse the
     * exact node pointer) re-loads the already-evaluated __match_scrut slot
     * rather than re-lowering — and thus re-executing — the scrutinee. */
    if (expr == ctx->match_scrut_expr &&
        ctx->match_scrut_alloca != IRON_LIR_VALUE_INVALID) {
        return iron_lir_load(ctx->current_func, ctx->current_block,
                             ctx->match_scrut_alloca, ctx->match_scrut_type,
                             expr->span)->id;
    }

    Iron_Span span  = expr->span;
    Iron_Type *type = expr->type;

    switch (expr->kind) {
    case IRON_HIR_EXPR_INT_LIT:
        return iron_lir_const_int(ctx->current_func, ctx->current_block,
                                   expr->int_lit.value, type, span)->id;

    case IRON_HIR_EXPR_FLOAT_LIT:
        return iron_lir_const_float(ctx->current_func, ctx->current_block,
                                     expr->float_lit.value, type, span)->id;

    case IRON_HIR_EXPR_STRING_LIT:
    {
        IronLIR_Instr *cs = iron_lir_const_string(ctx->current_func, ctx->current_block,
                                                  expr->string_lit.value, type, span);
        cs->const_str.len = expr->string_lit.len;   /* may hold zero bytes (#453) */
        return cs->id;
    }

    case IRON_HIR_EXPR_BOOL_LIT:
        return iron_lir_const_bool(ctx->current_func, ctx->current_block,
                                    expr->bool_lit.value, type, span)->id;

    case IRON_HIR_EXPR_NULL_LIT:
        return iron_lir_const_null(ctx->current_func, ctx->current_block,
                                    type, span)->id;

    case IRON_HIR_EXPR_INTERP_STRING: {
        IronLIR_ValueId *parts = NULL;
        /* The parts are read while the string is built; an owned part (a
         * call result, a concatenation) is released afterwards (#182). */
        TempOwned *part_temps = NULL;
        for (int i = 0; i < expr->interp_string.part_count; i++) {
            IronHIR_Expr *pe = expr->interp_string.parts[i];
            IronLIR_ValueId pv = lower_expr(ctx, pe);
            /* A part read from a place is kept while the later parts run
             * (#1522). */
            pv = note_operand(ctx, &part_temps, pe, pv,
                              operand_needs_hold(ctx, expr->interp_string.parts,
                                                 expr->interp_string.part_count, i, false, NULL, false),
                              NULL, span);
            arrput(parts, pv);
        }
        IronLIR_Instr *instr = iron_lir_interp_string(ctx->current_func, ctx->current_block,
                                                        parts, expr->interp_string.part_count,
                                                        type, span);
        release_owned_temps(ctx, &part_temps, span);
        arrfree(parts);
        return instr->id;
    }

    case IRON_HIR_EXPR_IDENT: {
        IronHIR_VarId vid = expr->ident.var_id;
        /* A FileHandle bound by a match arm is read where it lives, in
         * the matched value: `h.close()` set the descriptor to -1 there,
         * and a copy taken when the arm started would still show it open. */
        ptrdiff_t pai = hmgeti(ctx->payload_aliases, vid);
        if (pai >= 0) {
            PayloadAliasEntry pa = ctx->payload_aliases[pai];
            IronHIR_Expr    *saved_expr   = ctx->match_scrut_expr;
            IronLIR_ValueId  saved_alloca = ctx->match_scrut_alloca;
            IronLIR_ValueId  saved_place  = ctx->match_scrut_place;
            Iron_Type       *saved_type   = ctx->match_scrut_type;
            ctx->match_scrut_expr   = pa.scrut_expr;
            ctx->match_scrut_place  = IRON_LIR_VALUE_INVALID;
            ctx->match_scrut_alloca = pa.scrut_alloca;
            ctx->match_scrut_type   = pa.scrut_type;
            IronLIR_ValueId v = lower_expr(ctx, pa.init);
            ctx->match_scrut_place  = saved_place;
            ctx->match_scrut_expr   = saved_expr;
            ctx->match_scrut_alloca = saved_alloca;
            ctx->match_scrut_type   = saved_type;
            return v;
        }
        /* A view of a parameter that keeps its bytes inline is taken in
         * the caller's place (source_lent_parameter). */
        if (ctx->source_ctx > 0) {
            ptrdiff_t si = hmgeti(ctx->source_slots, vid);
            if (si >= 0)
                return iron_lir_load(ctx->current_func, ctx->current_block,
                                     ctx->source_slots[si].value, type, span)->id;
        }
        /* Check val binding first (immutable, no alloca) */
        ptrdiff_t vi = hmgeti(ctx->val_binding_map, vid);
        if (vi >= 0) {
            IronLIR_ValueId bound = ctx->val_binding_map[vi].value;
            /* A binding that is the read of a place (the variable of a
             * `for` loop is the read of its element) and is given to a
             * callee that takes a view of it: the address the callee gets
             * is of the binding, which holds what was read when it was
             * bound, not of that place, which a later operand or the
             * callee may have changed by the time the view is read
             * (#2781). The binding has a variable of its own for this. */
            if (expr == ctx->source_root && value_reads_place(ctx, bound) &&
                ctx->current_block && !block_is_terminated(ctx->current_block)) {
                IronLIR_ValueId own = emit_alloca_in_entry(ctx, type, "__source", span);
                iron_lir_store(ctx->current_func, ctx->current_block, own, bound, span);
                return iron_lir_load(ctx->current_func, ctx->current_block, own, type, span)->id;
            }
            return bound;
        }
        /* PARM-02: honored var params read through their alloca slot, NOT
         * the direct param_map short-circuit below. The short-circuit made
         * every read of a mutated var param observe the stale entry value
         * (the assignment stored to the alloca, but no read ever loaded it)
         * AND handed interpolation a typeless synthetic ValueId (empty
         * output). The LOAD gives SSA a renameable use: pre-assignment
         * reads resolve to the entry copy, post-assignment reads to the
         * stored value. */
        ptrdiff_t vpi = hmgeti(ctx->var_param_ids, vid);
        if (vpi >= 0) {
            ptrdiff_t vai = hmgeti(ctx->var_alloca_map, vid);
            if (vai >= 0) {
                IronLIR_Instr *vload = iron_lir_load(ctx->current_func,
                                                     ctx->current_block,
                                                     ctx->var_alloca_map[vai].value,
                                                     type, span);
                return vload->id;
            }
        }
        /* Check param map */
        ptrdiff_t pi2 = hmgeti(ctx->param_map, vid);
        if (pi2 >= 0) return ctx->param_map[pi2].value;
        /* Check var alloca (mutable) — emit LOAD */
        ptrdiff_t ai = hmgeti(ctx->var_alloca_map, vid);
        if (ai >= 0) {
            IronLIR_ValueId alloca_id = ctx->var_alloca_map[ai].value;
            /* A variable given to a callee that takes a view of it stays
             * a variable in memory (#2781): the address the callee gets
             * is of the variable, not of the place its value was read
             * from (the element the variable of a `for` loop was read
             * out of, which a later operand or the callee may change). */
            if (expr == ctx->source_root && alloca_id != IRON_LIR_VALUE_INVALID &&
                (ptrdiff_t)alloca_id < arrlen(ctx->current_func->value_table) &&
                ctx->current_func->value_table[alloca_id] &&
                ctx->current_func->value_table[alloca_id]->kind == IRON_LIR_ALLOCA)
                ctx->current_func->value_table[alloca_id]->alloca.source_lent = true;
            IronLIR_Instr *load = iron_lir_load(ctx->current_func, ctx->current_block,
                                                  alloca_id, type, span);
            return load->id;
        }
        /* Module global (2026-07 remediation): marker ident — LOAD through
         * the per-function slot (renders as a read of the file-scope static). */
        {
            IronLIR_ValueId slot = global_ident_slot(ctx, expr);
            if (slot != IRON_LIR_VALUE_INVALID) {
                IronLIR_Instr *gload = iron_lir_load(ctx->current_func,
                                                     ctx->current_block,
                                                     slot, type, span);
                return gload->id;
            }
        }
        /* Unknown variable — emit poison */
        return iron_lir_poison(ctx->current_func, ctx->current_block, type, span)->id;
    }

    case IRON_HIR_EXPR_BINOP: {
        IronHIR_BinOp op = expr->binop.op;
        /* Short-circuit operators */
        if (op == IRON_HIR_BINOP_AND) return lower_short_circuit_and(ctx, expr);
        if (op == IRON_HIR_BINOP_OR)  return lower_short_circuit_or(ctx, expr);

        IronLIR_ValueId left  = lower_expr(ctx, expr->binop.left);
        /* A left operand read from a place is kept while the right one
         * runs (#1522). */
        TempOwned *left_temps = NULL;
        {
            IronHIR_Expr *bops[2] = { expr->binop.left, expr->binop.right };
            if (operand_needs_hold(ctx, bops, 2, 0, false, NULL, false))
                left = note_operand(ctx, &left_temps, expr->binop.left, left, true, NULL, span);
        }
        IronLIR_ValueId right = lower_expr(ctx, expr->binop.right);
        if (!ctx->current_block) { arrfree(left_temps); return IRON_LIR_VALUE_INVALID; }
        if (type && type->kind == IRON_TYPE_SIMD) {
            arrfree(left_temps);
            /* Vector comparisons produce masks. Scalar LIR comparisons
             * always have a Bool result, including after folding. */
            static const char *const helpers[] = {
                [IRON_HIR_BINOP_ADD] = "iron_simd_add",
                [IRON_HIR_BINOP_SUB] = "iron_simd_sub",
                [IRON_HIR_BINOP_MUL] = "iron_simd_mul",
                [IRON_HIR_BINOP_DIV] = "iron_simd_div",
                [IRON_HIR_BINOP_EQ] = "iron_t_simd_eq",
                [IRON_HIR_BINOP_NEQ] = "iron_t_simd_neq",
                [IRON_HIR_BINOP_LT] = "iron_t_simd_lt",
                [IRON_HIR_BINOP_LTE] = "iron_t_simd_lte",
                [IRON_HIR_BINOP_GT] = "iron_t_simd_gt",
                [IRON_HIR_BINOP_GTE] = "iron_t_simd_gte",
                [IRON_HIR_BINOP_BAND] = "iron_simd_band",
                [IRON_HIR_BINOP_BOR] = "iron_simd_bor",
                [IRON_HIR_BINOP_BXOR] = "iron_simd_bxor",
            };
            Iron_Type *lt = expr->binop.left->type, *rt = expr->binop.right->type;
            if (op == IRON_HIR_BINOP_SHL || op == IRON_HIR_BINOP_SHR) {
                bool vector = rt->kind == IRON_TYPE_SIMD;
                const char *helper = op == IRON_HIR_BINOP_SHL
                    ? (vector ? "iron_simd_shl_vector" : "iron_simd_shl_scalar")
                    : (vector ? "iron_simd_shr_vector" : "iron_simd_shr_scalar");
                IronLIR_ValueId args[] = {left, right};
                return intr_call(ctx, helper, NULL, args, 2, type, false, span);
            }
            if (lt->kind != IRON_TYPE_SIMD)
                left = intr_call(ctx, "iron_t_simd_splat", NULL, &left, 1, rt, false, span);
            if (rt->kind != IRON_TYPE_SIMD)
                right = intr_call(ctx, "iron_t_simd_splat", NULL, &right, 1, lt, false, span);
            IronLIR_ValueId args[] = {left, right};
            return intr_call(ctx, helpers[op], NULL, args, 2, type, false, span);
        }
        IronLIR_InstrKind kind = hir_binop_to_lir(op);
        IronLIR_ValueId res = iron_lir_binop(ctx->current_func, ctx->current_block,
                                             kind, left, right, type, span)->id;
        /* `w.upgrade() != null`: an rc operand that hands over a reference
         * (an upgrade, a call result) has no owner once compared; it was
         * never released, so the object leaked and its drop never ran. */
        {
            TempOwned *temps = NULL;
            IronHIR_Expr *ops[2] = { expr->binop.left, expr->binop.right };
            IronLIR_ValueId vals[2] = { left, right };
            /* Likewise an owned string (or other droppable value) built
             * just to be compared (`s == s + "x"`, `a.upper() < b`) was
             * never released. */
            for (int i = 0; i < 2; i++) {
                if (!ops[i] || !ops[i]->type) continue;
                if (type_is_rc_like(ops[i]->type) ? rc_expr_transfers_ownership(ops[i])
                                                  : !iron_hir_expr_is_place(ops[i]))
                    note_owned_temp(ctx, &temps, ops[i], vals[i], span);
            }
            release_owned_temps(ctx, &temps, span);
        }
        release_owned_temps(ctx, &left_temps, span);
        return res;
    }

    case IRON_HIR_EXPR_UNOP: {
        IronLIR_ValueId operand = lower_expr(ctx, expr->unop.operand);
        if (!ctx->current_block) return IRON_LIR_VALUE_INVALID;
        if (type && type->kind == IRON_TYPE_SIMD)
            return intr_call(ctx, expr->unop.op == IRON_HIR_UNOP_NEG ? "iron_simd_neg" : "iron_simd_not",
                             NULL, &operand, 1, type, false, span);
        IronLIR_InstrKind kind;
        switch (expr->unop.op) {
        case IRON_HIR_UNOP_NEG:  kind = IRON_LIR_NEG;  break;
        case IRON_HIR_UNOP_NOT:  kind = IRON_LIR_NOT;  break;
        case IRON_HIR_UNOP_BNOT: kind = IRON_LIR_BNOT; break;
        default:                 kind = IRON_LIR_POISON; break;
        }
        return iron_lir_unop(ctx->current_func, ctx->current_block,
                              kind, operand, type, span)->id;
    }

    case IRON_HIR_EXPR_CALL: {
        /* Special case: len(array) -> GET_FIELD .count
         * The builtin len() accepts both String and [T]; for arrays emit .count access. */
        if (expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_FUNC_REF &&
            strcmp(expr->call.callee->func_ref.func_name, "len") == 0 &&
            expr->call.arg_count == 1) {
            Iron_Type *arg_type = expr->call.args[0] ? expr->call.args[0]->type : NULL;
            if (arg_type && arg_type->kind == IRON_TYPE_ARRAY) {
                IronLIR_ValueId arr_val = lower_expr(ctx, expr->call.args[0]);
                Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
                /* A fresh list (`len(xs.filter(f))`) is freed once its
                 * count is read. */
                TempOwned *len_temps = NULL;
                note_owned_temp(ctx, &len_temps, expr->call.args[0], arr_val, span);
                IronLIR_ValueId n;
                if (arg_type->array.elem && arg_type->array.elem->kind == IRON_TYPE_INTERFACE &&
                    arg_type->array.size < 0 && !arg_type->array.is_bounded) {
                    /* An interface list is a split collection with no
                     * `count` member: ask it, as `xs.len()` does. */
                    const char *sfx = list_elem_suffix(ctx, arg_type->array.elem);
                    size_t clen = 16 + strlen(sfx) + 1;
                    char *lname = (char *)iron_arena_alloc(ctx->lir_arena, clen, 1);
                    if (!lname) iron_oom_abort("hir_to_lir.c:len split list");
                    snprintf(lname, clen, "Iron_List_%s_len", sfx);
                    IronLIR_Instr *lref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                            lname, NULL, span);
                    IronLIR_ValueId largs[1] = { arr_val };
                    n = iron_lir_call(ctx->current_func, ctx->current_block, NULL, lref->id,
                                      largs, 1, int_type, span)->id;
                } else {
                    n = iron_lir_get_field(ctx->current_func, ctx->current_block,
                                           arr_val, "count", int_type, span)->id;
                }
                release_owned_temps(ctx, &len_temps, span);
                return n;
            }
        }

        /* Constructor call: TypeName(args...) -> CONSTRUCT
         * When the callee is a FUNC_REF whose own type is IRON_TYPE_OBJECT,
         * the callee name IS a type constructor (e.g. Point, Rect), not a
         * regular function. Emit LIR CONSTRUCT rather than CALL.
         * This is distinct from a function that happens to *return* an object
         * type — for that case, callee->type is IRON_TYPE_FUNC. */
        if (expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_FUNC_REF &&
            expr->call.callee->type && expr->call.callee->type->kind == IRON_TYPE_OBJECT) {
            IronLIR_ValueId *field_vals = lower_construct_fields(ctx, type,
                expr->call.args, expr->call.arg_count, span);
            IronLIR_Instr *instr = iron_lir_construct(ctx->current_func, ctx->current_block,
                                                        type,
                                                        field_vals, expr->call.arg_count,
                                                        span);
            arrfree(field_vals);
            return instr->id;
        }

        /* PARM-02: resolve the callee's HIR decl up front — `var` params
         * take their argument by ADDRESS (mutable-reference semantics), so
         * matching args must pass the caller binding's alloca instead of a
         * loaded value. Lifted "__" functions are never honored (their
         * indirect call sites cannot see param modifiers). */
        IronHIR_Func *callee_hf = NULL;
        if (expr->call.callee &&
            expr->call.callee->kind == IRON_HIR_EXPR_FUNC_REF &&
            expr->call.callee->func_ref.func_name && ctx->hir &&
            strncmp(expr->call.callee->func_ref.func_name, "__", 2) != 0) {
            const char *cal_name = expr->call.callee->func_ref.func_name;
            for (int fi = 0; fi < ctx->hir->func_count; fi++) {
                IronHIR_Func *tf = ctx->hir->funcs[fi];
                if (!tf || !tf->name || tf->is_extern) continue;
                if (strcmp(tf->name, cal_name) == 0) { callee_hf = tf; break; }
            }
        }
        bool *by_addr_flags = NULL;
        bool *plain_flags = NULL;
        bool any_source = false;
        int *var_scopes = NULL;

        /* Lower callee expression to get callee info */
        IronLIR_ValueId *args = NULL;
        TempOwned *temps = NULL;
        /* The lists pinned for an operand given by address while the later
         * operands run (#2008): unpinned before the call. */
        TempOwned *addr_pins = NULL;
        LateKeep *late_keeps = NULL;   /* kept when the call is made (round_operand_waits) */
        /* A closure read from a field (`o.f(x)`, lowered as `(o.f)(x)`) is
         * evaluated before the arguments, as a method call's receiver is;
         * read off a temporary receiver it is an owned temporary released
         * after the call. */
        IronLIR_ValueId field_callee = IRON_LIR_VALUE_INVALID;
        /* The operands in the order they are evaluated, for the ones to
         * keep for the call (#1522): a callee read from a field, then the
         * arguments. A call of a function value runs code not seen here. */
        bool callee_is_value = expr->call.callee && expr->call.callee->kind != IRON_HIR_EXPR_FUNC_REF;
        /* Any other callee that is an expression (`pick()(xs[0], 1)`,
         * `fs[next()](x)`) is evaluated after the arguments: it is the last
         * operand, and what it runs can free what an argument was read
         * from as a later argument can (#2767). */
        /* What `get` of a list lends is the element where it lies (#2542). */
        for (int i = 0; i < expr->call.arg_count; i++)
            expr->call.args[i] = argument_lent_place(ctx, expr->call.args[i], false, 0);
        int op_count = expr->call.arg_count + 2;
        IronHIR_Expr **ops = NULL;
        arrsetlen(ops, op_count);
        ops[0] = expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_FIELD_ACCESS
                 ? expr->call.callee : NULL;
        ops[op_count - 1] = expr->call.callee && expr->call.callee->kind != IRON_HIR_EXPR_FIELD_ACCESS &&
                            expr->call.callee->kind != IRON_HIR_EXPR_FUNC_REF &&
                            expr->call.callee->kind != IRON_HIR_EXPR_IDENT
                            ? expr->call.callee : NULL;
        bool *op_by_addr = NULL;
        arrsetlen(op_by_addr, op_count);
        op_by_addr[0] = false;
        op_by_addr[op_count - 1] = false;
        for (int i = 0; i < expr->call.arg_count; i++) {
            ops[i + 1] = expr->call.args[i];
            op_by_addr[i + 1] = callee_hf && callee_hf->param_is_var && i < callee_hf->param_count &&
                                callee_hf->param_is_var[i];
        }
        if (expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            field_callee = lower_expr(ctx, expr->call.callee);
            field_callee = note_operand(ctx, &temps, expr->call.callee, field_callee,
                                        operand_needs_hold(ctx, ops, op_count, 0, true, NULL, false), NULL, span);
        }
        for (int i = 0; i < expr->call.arg_count; i++) {
            bool is_var = callee_hf && callee_hf->param_is_var && i < callee_hf->param_count &&
                          callee_hf->param_is_var[i];
            IronLIR_ValueId av = lower_var_argument(ctx, is_var, expr->call.args[i], i,
                                                    expr->call.arg_count, &by_addr_flags, &var_scopes);
            if (av != IRON_LIR_VALUE_INVALID) {
                hold_address_operand(ctx, &temps, &addr_pins, ops, op_count, i + 1, av, span);
                arrput(args, av);
                continue;
            }
            /* A part of a temporary is lent where it lies (#2655). */
            PlaceHandle arg_temp = temp_place_lend(ctx, expr->call.args[i], expr->call.args[i]->span);
            /* An owned temporary is noted with its own type, before it is
             * wrapped for a T? parameter: the drop slot was typed T and
             * stored the optional (C type error for an object argument). */
            Iron_Type *ct = expr->call.callee ? expr->call.callee->type : NULL;
            Iron_Type *pt = ct && ct->kind == IRON_TYPE_FUNC && i < ct->func.param_count
                            ? ct->func.param_types[i] : NULL;
            bool indirect = expr->call.callee && expr->call.callee->kind != IRON_HIR_EXPR_FUNC_REF;
            /* The callee may take a view of this argument: it is given the
             * address of the place the argument is read from (#2781). */
            bool source = source_lent_parameter(callee_hf, i) ||
                          (indirect && iron_func_type_lends_source(ct, i));
            RoundRead round_read = round_read_begin(ctx, expr->call.args[i]);
            av = source ? lower_source_argument(ctx, expr->call.args[i])
                        : lower_expr(ctx, expr->call.args[i]);
            round_read_end(ctx, &round_read);
            any_source = any_source || source;
            IronLIR_ValueId source_value = av;
            bool lent = source || lent_parameter(callee_hf, i) || (indirect && iron_type_lent_part(pt));
            IronLIR_ValueId slot = av;
            /* A parameter that is lent its argument takes the address too. */
            if (lent) hold_address_operand(ctx, &temps, &addr_pins, ops, op_count, i + 1, av, span);
            hold_pointer_operand(ctx, &temps, &addr_pins, ops, op_count, i + 1, av, span);
            ctx->operand_param_type = pt;
            ctx->operand_param_lent = lent;
            int hold = operand_needs_hold_for(ctx, ops, op_count, i + 1, callee_is_value, op_by_addr,
                                              func_runs_program_code(callee_hf),
                                              callee_hf && !callee_hf->is_library_decl
                                              ? callee_hf->name : NULL);
            bool plain = lent && lends_plain(pt, expr->call.args[i]);
            Iron_Type *given_to = plain ? pt->nullable.inner : pt;
            if (round_operand_waits(ctx, expr->call.args[i], given_to, lent, hold, &round_read, &late_keeps))
                hold = HOLD_NO;
            ctx->operand_source = source;
            av = note_operand(ctx, &temps, expr->call.args[i], av, hold, &slot, span);
            place_handle_end(arg_temp);
            /* (A narrowed optional is given as the optional it is.) */
            if (plain && value_is_optional(ctx, slot)) plain = false;
            else if (plain) mark_address_argument(ctx, &plain_flags, expr->call.arg_count, i);
            av = read_handle_argument(ctx, ops, op_count, i + 1, plain ? given_to : pt, lent, indirect, av, span);
            IronLIR_ValueId wrapped = coerce_to_optional(ctx, av, plain ? given_to : pt, span);
            if (lent) mark_address_argument(ctx, &by_addr_flags, expr->call.arg_count, i);
            av = lent && wrapped == av ? slot : wrapped;
            /* The place itself, also where the value is kept for the call:
             * a view the callee returns is of the caller's place, and a
             * call that changes that place is an error of every build
             * (borrow_operands.c, operand_lends_source). */
            if (source) av = source_value;
            /* Phase 37 rc-balance (M2): rc arguments are BORROWED for the
             * call duration — the caller keeps ownership and its own
             * scope-exit release; the callee never releases parameters
             * (flatten_func registers no drop entries for params).
             * The previous convention retained here ("callee receives a
             * counted reference") but was never balanced by a callee-side
             * release, so every `f(rc_val)` leaked exactly +1. METHOD_CALL
             * never retained its receiver/args either — borrow makes both
             * call forms consistent. Sound single-threaded because the
             * caller's reference outlives the call; a callee that stores
             * the argument into a binding retains via the LET alias path. */
            arrput(args, av);
        }
        /* For direct calls: callee is an IDENT or FUNC_REF → look up func_decl */
        Iron_FuncDecl *func_decl = NULL;
        IronLIR_ValueId func_ptr = IRON_LIR_VALUE_INVALID;

        if (expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_FUNC_REF) {
            const char *fname = expr->call.callee->func_ref.func_name;

            /* Builtin rewrite: fill(count, value) -> __builtin_fill(count, value)
             * The emitter handles __builtin_fill specially to generate an Iron_List_T. */
            if (strcmp(fname, "fill") == 0 && expr->call.arg_count == 2) {
                fname = "__builtin_fill";
            }

            /* Build a minimal func_decl pointer lookup via LIR module */
            /* We emit FUNC_REF instruction and use indirect call */
            IronLIR_Instr *fref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                      fname, expr->call.callee->type, span);
            func_ptr = fref->id;
        } else if (expr->call.callee && expr->call.callee->kind == IRON_HIR_EXPR_IDENT) {
            /* Could be a function reference via identifier */
            func_ptr = lower_expr(ctx, expr->call.callee);
            /* A closure in a var that closures share (a capture cell, or a
             * capture of the enclosing lambda) may be replaced while it
             * runs (`f = func() { f = other ... }`), which released the
             * running closure's env under it. The call holds a reference
             * of its own until it returns. */
            IronHIR_VarId cv = expr->call.callee->ident.var_id;
            Iron_Type *ct = expr->call.callee->type;
            /* Likewise one in a global, a loop variable or any other
             * binding that code outside this function can reach (#1542). */
            IronHIR_VarId callee_root = IRON_HIR_VAR_INVALID;
            if (ct && ct->kind == IRON_TYPE_FUNC && ctx->current_block &&
                !block_is_terminated(ctx->current_block) &&
                (iron_hir_var_is_boxed(ctx->hir, cv) || var_is_capture(ctx, cv) ||
                 !place_is_private(ctx, expr->call.callee, &callee_root))) {
                IronLIR_ValueId ts = emit_alloca_in_entry(ctx, ct, "__callee", span);
                iron_lir_store(ctx->current_func, ctx->current_block, ts, func_ptr, span);
                emit_lifecycle_glue_call(ctx, "$copy", ts, span);
                func_ptr = iron_lir_load(ctx->current_func, ctx->current_block, ts, ct, span)->id;
                TempOwned to = { ts, ct, true, false, false, false, NULL, false, false, false };
                arrput(temps, to);
            }
        } else if (field_callee != IRON_LIR_VALUE_INVALID) {
            func_ptr = field_callee;
        } else {
            func_ptr = lower_expr(ctx, expr->call.callee);
            /* A closure produced by the callee expression itself
             * (`mk()()`) is an owned temporary released after the call
             * (#203). One read from a place (`fs[0]()`) is kept for the
             * call: it may replace the place it is in (#1542). */
            IronHIR_Expr *cops[1] = { expr->call.callee };
            func_ptr = note_operand(ctx, &temps, expr->call.callee, func_ptr,
                                    operand_needs_hold(ctx, cops, 1, 0, true, NULL, false), NULL, span);
        }

        release_owned_temps(ctx, &addr_pins, span);
        keep_round_operands(ctx, &temps, &late_keeps, span);
        IronLIR_Instr *call = iron_lir_call(ctx->current_func, ctx->current_block,
                                              func_decl, func_ptr,
                                              args, expr->call.arg_count,
                                              type, span);
        /* PARM-02: record which args pass their binding's address. */
        call->call.args_by_addr = by_addr_flags;
        call->call.args_plain = plain_flags;
        call->call.lends_source = any_source;
        call->call.var_scopes = var_scopes;
        arrfree(args);
        arrfree(ops);
        arrfree(op_by_addr);
        release_owned_temps(ctx, &temps, span);
        return call->id;
    }

    case IRON_HIR_EXPR_METHOD_CALL: {
        if (expr->method_call.intrinsic)
            return lower_intrinsic(ctx, expr, type, span);
        /* `x.copy()` on an object: its value with the copy glue applied
         * (rc fields retained, list fields cloned, the copy block run). A
         * receiver that is already a fresh value needs nothing. */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$copy") == 0) {
            IronHIR_Expr *src = expr->method_call.object;
            IronLIR_ValueId v = lower_expr(ctx, src);
            ctx->last_copy_glue = NULL;
            IronLIR_ValueId copied = copy_for_new_owner(ctx, src, v, expr->type, span);
            /* The copy of a whole parameter (#2034, keep_move.c). */
            uint8_t wp = whole_param_index(ctx, src);
            if (wp && ctx->last_copy_glue && v == (IronLIR_ValueId)wp)
                ctx->last_copy_glue->call.param_copy = wp;
            ctx->last_copy_glue = NULL;
            /* A copy no glue made is still a value of its own: a view of
             * it is not one of the place (#3223). */
            if (copied == v && value_names_place(ctx, v) && type_keeps_array_inline(expr->type, NULL) &&
                ctx->current_block && !block_is_terminated(ctx->current_block)) {
                IronLIR_ValueId own = emit_alloca_in_entry(ctx, expr->type, "__copy", span);
                iron_lir_store(ctx->current_func, ctx->current_block, own, v, span);
                copied = iron_lir_load(ctx->current_func, ctx->current_block, own, expr->type, span)->id;
            }
            return copied;
        }
        /* `make().expect(message)` that moves (#2245): the receiver is a
         * Result nothing else owns. On an Err the program stops with the
         * message, as the prelude's `__result_expect` stops it; on an Ok
         * the value leaves the Result as it is, with no copy, and the
         * Result, which then holds nothing, is not dropped. The message is
         * evaluated after the receiver, as an argument is. */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$expect") == 0) {
            IronHIR_Expr *op = expr->method_call.object;
            IronHIR_Expr *msg = expr->method_call.arg_count == 1 ? expr->method_call.args[0] : NULL;
            Iron_Type *rt = op ? op->type : NULL;
            int ok_i = try_variant_index(rt, "Ok"), err_i = try_variant_index(rt, "Err");
            if (!msg || ok_i < 0 || err_i < 0 || enum_has_boxed_payload(rt) ||
                !iron_hir_expr_is_owned_temporary(op) || iron_hir_expr_is_place(op) ||
                !type || type->kind == IRON_TYPE_VOID) {
                expect_unsupported(ctx, span);
                return IRON_LIR_VALUE_INVALID;
            }
            IronLIR_ValueId rv = lower_expr(ctx, op);
            if (!ctx->current_block || block_is_terminated(ctx->current_block))
                return IRON_LIR_VALUE_INVALID;
            IronLIR_ValueId subj = emit_alloca_in_entry(ctx, rt, "__expect_subj", span);
            iron_lir_store(ctx->current_func, ctx->current_block, subj, rv, span);
            IronLIR_ValueId mv = lower_expr(ctx, msg);
            if (!ctx->current_block || block_is_terminated(ctx->current_block))
                return IRON_LIR_VALUE_INVALID;
            TempOwned *temps = NULL;
            note_owned_temp(ctx, &temps, msg, mv, span);
            Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
            Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
            IronLIR_ValueId loaded = iron_lir_load(ctx->current_func, ctx->current_block,
                                                   subj, rt, span)->id;
            IronLIR_ValueId tag = iron_lir_get_field(ctx->current_func, ctx->current_block,
                                                     loaded, "tag", int_type, span)->id;
            IronLIR_ValueId okv = iron_lir_const_int(ctx->current_func, ctx->current_block,
                                                     enum_variant_runtime_value(rt, ok_i),
                                                     int_type, span)->id;
            IronLIR_ValueId is_ok = iron_lir_binop(ctx->current_func, ctx->current_block,
                                                   IRON_LIR_EQ, tag, okv, bool_type, span)->id;
            IronLIR_Instr *aref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                    "assert", NULL, span);
            IronLIR_ValueId aargs[2] = { is_ok, mv };
            iron_lir_call(ctx->current_func, ctx->current_block, NULL, aref->id, aargs, 2,
                          iron_type_make_primitive(IRON_TYPE_VOID), span);
            release_owned_temps(ctx, &temps, span);
            IronLIR_ValueId ol = iron_lir_load(ctx->current_func, ctx->current_block,
                                               subj, rt, span)->id;
            return iron_lir_get_field(ctx->current_func, ctx->current_block, ol,
                                      "data.Ok._0", type, span)->id;
        }
        /* The value of a match arm that is the arm's one payload, moved out
         * of a subject held for the match alone (#2245): the payload as it
         * is, with no copy, and the subject's binding holds nothing: its
         * flag says so and its scope-exit drop does not run. A subject
         * with no flag has no drop to skip. */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$take_payload") == 0) {
            IronHIR_Expr *owner = expr->method_call.arg_count == 1 ? expr->method_call.args[0] : NULL;
            if (!owner || owner->kind != IRON_HIR_EXPR_IDENT ||
                hmgeti(ctx->owned_vars, owner->ident.var_id) < 0) {
                expect_unsupported(ctx, span);
                return IRON_LIR_VALUE_INVALID;
            }
            IronLIR_ValueId v = lower_expr(ctx, expr->method_call.object);
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) return v;
            /* A payload whose binding is a copy of its own (a tuple or an
             * enum that owns a list is copied into the binding, which then
             * drops it, and so has a flag): the copy is what moves, and the
             * subject keeps and drops the original. */
            const IronHIR_Expr *pb = expr->method_call.object;
            IronHIR_VarId moved = owner->ident.var_id;
            if (pb && pb->kind == IRON_HIR_EXPR_IDENT &&
                hmgeti(ctx->take_flags, pb->ident.var_id) >= 0)
                moved = pb->ident.var_id;
            ptrdiff_t tfi = hmgeti(ctx->take_flags, moved);
            if (tfi >= 0) {
                Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
                IronLIR_Instr *yes = iron_lir_const_bool(ctx->current_func, ctx->current_block,
                                                         true, bt, span);
                iron_lir_store(ctx->current_func, ctx->current_block,
                               ctx->take_flags[tfi].value, yes->id, span);
            }
            return v;
        }
        /* The element a filter keeps (lower_list_stage_loop): a copy of
         * the value in the place with an owner of its own, whatever its
         * type (an element that is a list is `copy()`, its clone). */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$stage_kept") == 0) {
            IronLIR_ValueId v = lower_expr(ctx, expr->method_call.object);
            if (v == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                block_is_terminated(ctx->current_block))
                return v;
            IronLIR_ValueId tmp = emit_alloca_in_entry(ctx, type, "__kept", span);
            iron_lir_store(ctx->current_func, ctx->current_block, tmp, v, span);
            emit_lifecycle_glue_call(ctx, "$copy", tmp, span);
            return iron_lir_load(ctx->current_func, ctx->current_block, tmp, type, span)->id;
        }
        /* `x.take()` that moves a value out of its place (#1473): the
         * value as it is, with no copy, and the place holds nothing. With
         * no argument the place is a local binding that ends: its storage
         * is zeroed (a stale unchecked pointer to it then reads zeroes, not
         * the value that moved) and its flag, if it has a scope-exit drop,
         * says so. */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$take") == 0) {
            IronHIR_Expr *src = expr->method_call.object;
            IronLIR_ValueId v = lower_expr(ctx, src);
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) return v;
            const IronHIR_Expr *binding = src->kind == IRON_HIR_EXPR_CAST ? src->cast.value : src;
            if (binding && binding->kind == IRON_HIR_EXPR_IDENT) {
                IronHIR_VarId tv = binding->ident.var_id;
                /* The `var` parameter of the prelude's `__opt_take`: the
                 * place is the caller's, and an operation that reads the
                 * value there must have ended (IRON_TAKE_CHECK). */
                if (hmgeti(ctx->var_param_ids, tv) >= 0) {
                    IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                            "$take_check", NULL, span);
                    if (cref) {
                        IronLIR_ValueId cargs[1] = { v };
                        iron_lir_call(ctx->current_func, ctx->current_block, NULL, cref->id,
                                      cargs, 1, NULL, span);
                    }
                }
                ptrdiff_t tai = hmgeti(ctx->var_alloca_map, tv);
                if (tai >= 0) {
                    IronLIR_ValueId slot = ctx->var_alloca_map[tai].value;
                    IronLIR_Instr *sd = slot < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)
                        ? ctx->current_func->value_table[slot] : NULL;
                    Iron_Type *st = sd && sd->kind == IRON_LIR_ALLOCA && sd->alloca.alloc_type
                        ? sd->alloca.alloc_type : binding->type;
                    IronLIR_Instr *z = iron_lir_const_null(ctx->current_func, ctx->current_block,
                                                           st, span);
                    iron_lir_store(ctx->current_func, ctx->current_block, slot, z->id, span);
                }
                ptrdiff_t tfi = hmgeti(ctx->take_flags, tv);
                if (tfi >= 0) {
                    Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
                    IronLIR_Instr *yes = iron_lir_const_bool(ctx->current_func, ctx->current_block,
                                                             true, bt, span);
                    iron_lir_store(ctx->current_func, ctx->current_block,
                                   ctx->take_flags[tfi].value, yes->id, span);
                }
                return v;
            }
            return v;
        }
        /* `$opt_to_string(p, v.to_string())` (hir_lower, #451): an
         * interpolated T? of an object. p is evaluated once; when it is not
         * null, v is bound to its payload and the call gives the text,
         * otherwise the text is "null". */
        if (expr->method_call.method &&
            strcmp(expr->method_call.method, "$opt_to_string") == 0 &&
            expr->method_call.arg_count == 1 && expr->method_call.args[0] &&
            expr->method_call.args[0]->kind == IRON_HIR_EXPR_METHOD_CALL &&
            expr->method_call.args[0]->method_call.object &&
            expr->method_call.args[0]->method_call.object->kind == IRON_HIR_EXPR_IDENT) {
            IronHIR_Expr *opt = expr->method_call.object;
            IronHIR_Expr *call = expr->method_call.args[0];
            IronHIR_Expr *recv = call->method_call.object;
            IronLIR_ValueId ov = lower_expr(ctx, opt);
            TempOwned *opt_temps = NULL;
            note_owned_temp(ctx, &opt_temps, opt, ov, span);
            IronLIR_ValueId has = iron_lir_is_not_null(ctx->current_func, ctx->current_block,
                                                       ov, span)->id;
            IronLIR_Block *some_b  = new_block(ctx, make_label(ctx, "opt_text_some"));
            IronLIR_Block *none_b  = new_block(ctx, make_label(ctx, "opt_text_null"));
            IronLIR_Block *merge_b = new_block(ctx, make_label(ctx, "opt_text_merge"));
            if (!block_is_terminated(ctx->current_block))
                iron_lir_branch(ctx->current_func, ctx->current_block, has,
                                some_b->id, none_b->id, span);
            switch_block(ctx, some_b);
            IronLIR_ValueId payload = iron_lir_cast(ctx->current_func, ctx->current_block, ov,
                                                    recv->type, span)->id;
            hmput(ctx->val_binding_map, recv->ident.var_id, payload);
            IronLIR_ValueId text = lower_expr(ctx, call);
            IronLIR_Block *some_end = ctx->current_block;
            if (!block_is_terminated(some_end))
                iron_lir_jump(ctx->current_func, some_end, merge_b->id, span);
            switch_block(ctx, none_b);
            IronLIR_Instr *null_text = iron_lir_const_string(ctx->current_func, none_b,
                                                             "null", expr->type, span);
            iron_lir_jump(ctx->current_func, none_b, merge_b->id, span);
            switch_block(ctx, merge_b);
            IronLIR_Instr *phi = iron_lir_phi(ctx->current_func, merge_b, expr->type, span);
            iron_lir_phi_add_incoming(phi, text, some_end->id);
            iron_lir_phi_add_incoming(phi, null_text->id, none_b->id);
            release_owned_temps(ctx, &opt_temps, span);
            return phi->id;
        }
        /* Phase 25 UNCK-06 (Plan 25-02): Ptr.offset / Ptr.diff compiler builtins.
         * `Ptr.offset(p, n)` parses as IRON_NODE_METHOD_CALL (uppercase "Ptr" +
         * lowercase "offset" heuristic) and lowers to IRON_HIR_EXPR_METHOD_CALL
         * with object = FUNC_REF("Ptr") and method = "offset" | "diff".
         * Option C: re-run by-name predicate; no flag stored on the HIR node. */
        if (expr->method_call.object &&
            expr->method_call.object->kind == IRON_HIR_EXPR_FUNC_REF &&
            expr->method_call.object->func_ref.func_name &&
            strcmp(expr->method_call.object->func_ref.func_name, "Ptr") == 0 &&
            expr->method_call.method) {
            bool hir_is_ptr_offset = strcmp(expr->method_call.method, "offset") == 0;
            bool hir_is_ptr_diff   = strcmp(expr->method_call.method, "diff")   == 0;

            if (hir_is_ptr_offset && expr->method_call.arg_count == 2 &&
                expr->method_call.args[0] && expr->method_call.args[1]) {
                /* emit IRON_LIR_PTR_OFFSET: result_ptr = ptr + n */
                IronLIR_ValueId ptr_v = lower_expr(ctx, expr->method_call.args[0]);
                IronLIR_ValueId off_v = lower_expr(ctx, expr->method_call.args[1]);
                IronLIR_Instr *oi = iron_lir_ptr_offset(
                    ctx->current_func, ctx->current_block,
                    ptr_v, off_v, 0, type, span);
                return oi->id;
            }

            if (hir_is_ptr_diff && expr->method_call.arg_count == 2 &&
                expr->method_call.args[0] && expr->method_call.args[1]) {
                /* emit IRON_LIR_PTR_DIFF: count = (a - b) / sizeof(T) */
                IronLIR_ValueId a_v = lower_expr(ctx, expr->method_call.args[0]);
                IronLIR_ValueId b_v = lower_expr(ctx, expr->method_call.args[1]);
                IronLIR_Instr *di = iron_lir_ptr_diff(
                    ctx->current_func, ctx->current_block,
                    a_v, b_v, 0, type, span);
                return di->id;
            }
        }

        /* Use the same storage path as a var argument, including fields and indices. */
        if (expr->method_call.object && expr->method_call.object->kind == IRON_HIR_EXPR_FUNC_REF &&
            !strcmp(expr->method_call.object->func_ref.func_name, "Ptr") &&
            !strcmp(expr->method_call.method, "of") && expr->method_call.arg_count == 1) {
            IronLIR_ValueId place = lower_storage_place(ctx, expr->method_call.args[0]);
            /* A pointer into an object declared `nocopy` writes it with
             * no question asked: taking it is the change (#2420). */
            note_nocopy_change(ctx, expr->method_call.args[0], place, true, span);
            IronLIR_ValueId call = intr_call(ctx, "iron_ptr_of", NULL, &place, 1, type, false, span);
            mark_address_argument(ctx, &ctx->current_func->value_table[call]->call.args_by_addr, 1, 0);
            return call;
        }

        /* Phase 33 OQ-02 (Plan 33-07): Box CONSTRUCTOR lowering — `Box.new(v)`
         * / `Box.null()`. The object is FUNC_REF("Box"). Lowers to a CALL to
         * the per-T synthesized helper Iron_Box_<elemC>_{new,null_val}; the
         * result `type` is the Box object type (object.elem set), so the CALL
         * result renders via emit_type_to_c -> emit_ensure_box (typedef +
         * helpers). Mirrors the Ptr.offset/diff builtin shape above. */
        if (expr->method_call.object &&
            expr->method_call.object->kind == IRON_HIR_EXPR_FUNC_REF &&
            expr->method_call.object->func_ref.func_name &&
            strcmp(expr->method_call.object->func_ref.func_name, "Box") == 0 &&
            expr->method_call.method && type &&
            type->kind == IRON_TYPE_OBJECT && type->object.elem) {
            const char *suffix = NULL;
            if (strcmp(expr->method_call.method, "new") == 0)  suffix = "new";
            else if (strcmp(expr->method_call.method, "null") == 0) suffix = "null_val";
            const Iron_Type *box_elem = NULL;
            const char *fname = suffix
                ? box_helper_name(ctx, type->object.elem, suffix, &box_elem) : NULL;
            if (fname) {
                IronLIR_ValueId *bargs = NULL;
                for (int i = 0; i < expr->method_call.arg_count; i++) {
                    IronHIR_Expr *ae = expr->method_call.args[i];
                    IronLIR_ValueId av = lower_expr(ctx, ae);
                    /* The cell owns its value (and drops it with the cell):
                     * a value copied out of a binding is retained or cloned
                     * first, as Map.put does. */
                    if (ae && ae->type) {
                        if (type_is_rc_like(ae->type)) {
                            if (!rc_expr_transfers_ownership(ae))
                                emit_rc_retain_for_type(ctx, ae->type, av, span);
                        } else {
                            av = copy_for_new_owner(ctx, ae, av, ae->type, span);
                        }
                    }
                    /* `Box[Int?](5)` / `Box[Int?](null)`: the value becomes
                     * the element type the cell holds. */
                    av = coerce_to_optional(ctx, av, type->object.elem, span);
                    av = coerce_to_interface(ctx, av, type->object.elem, span);
                    arrput(bargs, av);
                }
                int bargc = (int)arrlen(bargs);
                IronLIR_Instr *bref = iron_lir_func_ref(ctx->current_func,
                    ctx->current_block, fname, NULL, span);
                bref->func_ref.res_elem = box_elem;
                IronLIR_Instr *bcall = iron_lir_call(ctx->current_func,
                    ctx->current_block, NULL, bref->id, bargs, bargc, type, span);
                arrfree(bargs);
                return bcall->id;
            }
        }

        /* Phase 33 OQ-02 (Plan 33-07): Box RECEIVER-form lowering —
         * `boxed.unwrap()` / `boxed.is_null()` / `boxed.free()`. The receiver
         * resolves to the Box object type (object.elem set). Lowers to a CALL
         * to Iron_Box_<elemC>_{unwrap,is_null,free} passing &box (self_by_addr,
         * matching the collection-method ABI: helpers take Box* / const Box*). */
        if (expr->method_call.object && expr->method_call.object->type &&
            expr->method_call.object->type->kind == IRON_TYPE_OBJECT &&
            expr->method_call.object->type->object.decl &&
            expr->method_call.object->type->object.decl->name &&
            strcmp(expr->method_call.object->type->object.decl->name, "Box") == 0 &&
            expr->method_call.object->type->object.elem &&
            expr->method_call.method) {
            const char *m = expr->method_call.method;
            bool b_unwrap = strcmp(m, "unwrap")  == 0;
            bool b_isnull = strcmp(m, "is_null") == 0;
            bool b_free   = strcmp(m, "free")    == 0;
            if (b_unwrap || b_isnull || b_free) {
                const char *suffix = b_unwrap ? "unwrap"
                                   : b_isnull ? "is_null" : "free";
                const Iron_Type *box_elem = NULL;
                const char *fname = box_helper_name(ctx,
                    expr->method_call.object->type->object.elem, suffix, &box_elem);
                if (fname) {
                    /* 2026-07 remediation (Box explicit-free double-free):
                     * when the receiver is a BINDING with a promoted drop
                     * alloca, pass the ALLOCA itself (self_by_addr renders
                     * `&<slot>`) instead of re-lowering the ident. The ident
                     * path materializes a LOAD that store-to-load forwarding
                     * rewires to the ORIGINAL init value — a DIFFERENT copy
                     * of the Box struct than the slot the scope-exit drop
                     * reads. `b.free()` then nulled the dead copy while the
                     * scope-exit `Iron_Box_<T>_free(&slot)` saw a non-null
                     * inner and freed AGAIN (observed: element dtor on freed
                     * memory → SIGSEGV/stale-pointer abort). Routing every
                     * receiver-form Box helper through the slot makes the
                     * explicit free consume the binding (glue nulls
                     * inner.addr) so scope exit is a guarded no-op, and
                     * unwrap/is_null observe the live slot state. */
                    IronLIR_ValueId self_val = IRON_LIR_VALUE_INVALID;
                    if (expr->method_call.object->kind == IRON_HIR_EXPR_IDENT) {
                        ptrdiff_t ai = hmgeti(ctx->var_alloca_map,
                            expr->method_call.object->ident.var_id);
                        if (ai >= 0) self_val = ctx->var_alloca_map[ai].value;
                    }
                    TempOwned *temps = NULL;
                    if (self_val == IRON_LIR_VALUE_INVALID) {
                        self_val = lower_expr(ctx, expr->method_call.object);
                        self_val = note_owned_temp(ctx, &temps, expr->method_call.object, self_val, span);
                    }
                    IronLIR_ValueId *bargs = NULL;
                    arrput(bargs, self_val);
                    int bargc = (int)arrlen(bargs);
                    IronLIR_Instr *bref = iron_lir_func_ref(ctx->current_func,
                        ctx->current_block, fname, NULL, span);
                    bref->func_ref.res_elem = box_elem;
                    IronLIR_Instr *bcall = iron_lir_call(ctx->current_func,
                        ctx->current_block, NULL, bref->id, bargs, bargc,
                        type, span);
                    bcall->call.self_by_addr = true;  /* helpers take Box* */
                    release_owned_temps(ctx, &temps, span);
                    arrfree(bargs);
                    return bcall->id;
                }
            }
        }

        /* Phase 33 STDLIB-07/08/09 (Plan 33-05): nocopy resource-type
         * CONSTRUCTOR lowering — Mutex.new / Channel.new / FileHandle.open.
         * The object is FUNC_REF("<Namespace>"). Lowers to a CALL to the
         * per-T (or non-generic) synthesized helper. The result `type` is the
         * resource object type (object.elem set for the generic ones), so the
         * CALL result renders via emit_type_to_c -> emit_ensure_* (typedef +
         * helpers). Mirrors the Box constructor lowering above. */
        if (expr->method_call.object &&
            expr->method_call.object->kind == IRON_HIR_EXPR_FUNC_REF &&
            expr->method_call.object->func_ref.func_name &&
            expr->method_call.method && type &&
            type->kind == IRON_TYPE_OBJECT && type->object.decl &&
            type->object.decl->name) {
            const char *ns = expr->method_call.object->func_ref.func_name;
            const char *on = type->object.decl->name;
            const char *fname = NULL;
            const Iron_Type *res_elem = NULL;   /* see emit_resolve_resource_calls */
            /* Mutex.new(v) -> Iron_Mutex_<T>_new ; Channel.new(cap) ->
             * Iron_Channel_<T>_new ; FileHandle.open(path) ->
             * Iron_FileHandle_adopt. */
            if ((strcmp(ns, "Map") == 0 || strcmp(ns, "Set") == 0) &&
                strcmp(expr->method_call.method, "new") == 0 && strcmp(on, ns) == 0 &&
                type->object.elem) {
                /* Resolved to <Iron_Map_K_V>_create by emit_resolve_hash_calls,
                 * which knows the C names of the element types. */
                fname = "__hash.create";
            } else if (strcmp(ns, "Mutex") == 0 && strcmp(expr->method_call.method, "new") == 0 &&
                strcmp(on, "Mutex") == 0 && type->object.elem) {
                fname = "Iron_Mutex_%s_new";
                res_elem = type->object.elem;
            } else if (strcmp(ns, "Channel") == 0 && strcmp(expr->method_call.method, "new") == 0 &&
                       strcmp(on, "Channel") == 0) {
                /* Channel.new(capacity) is element-agnostic: it constructs an
                 * opaque Iron_Channel* via the runtime create. The per-T glue
                 * is only needed for send/recv, so no elem is required here. */
                fname = "Iron_channel_create_i64";
            } else if (strcmp(ns, "RWLock") == 0 && strcmp(expr->method_call.method, "new") == 0 &&
                       strcmp(on, "RWLock") == 0 && type->object.elem) {
                fname = "Iron_RWLock_%s_new";
                res_elem = type->object.elem;
            } else if (strcmp(ns, "FileHandle") == 0 &&
                       strcmp(expr->method_call.method, "_adopt") == 0 &&
                       strcmp(on, "FileHandle") == 0) {
                /* The handle for a descriptor the runtime just opened
                 * (FileHandle.open in filehandle.iron). */
                fname = "Iron_FileHandle_adopt";
            }
            if (fname) {
                /* FileHandle._adopt takes a number. Mutex / RWLock take
                 * ownership of their value. */
                bool borrows = strcmp(fname, "Iron_FileHandle_adopt") == 0;
                TempOwned *ftemps = NULL;
                IronLIR_ValueId *cargs = NULL;
                for (int i = 0; i < expr->method_call.arg_count; i++) {
                    IronHIR_Expr *ae = expr->method_call.args[i];
                    IronLIR_ValueId av = lower_expr(ctx, ae);
                    if (borrows) note_owned_temp(ctx, &ftemps, ae, av, span);
                    /* Mutex(v) / RWLock(v) own their value from now on: a
                     * copy out of a place is retained or fixed up, a
                     * temporary moves in (as Map.put does). */
                    if (res_elem && ae && ae->type) {
                        if (type_is_rc_like(ae->type)) {
                            if (!rc_expr_transfers_ownership(ae))
                                emit_rc_retain_for_type(ctx, ae->type, av, span);
                        } else {
                            av = copy_for_new_owner(ctx, ae, av, ae->type, span);
                        }
                    }
                    /* `Mutex[Int?](null)`, `RWLock[Shape](Circle())`: the
                     * value becomes the element type the lock guards. */
                    if (res_elem) {
                        av = coerce_to_optional(ctx, av, type->object.elem, span);
                        av = coerce_to_interface(ctx, av, type->object.elem, span);
                    }
                    arrput(cargs, av);
                }
                int cargc = (int)arrlen(cargs);
                IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func,
                    ctx->current_block, fname, NULL, span);
                cref->func_ref.res_elem = res_elem;
                IronLIR_Instr *ccall = iron_lir_call(ctx->current_func,
                    ctx->current_block, NULL, cref->id, cargs, cargc, type, span);
                release_owned_temps(ctx, &ftemps, span);
                arrfree(cargs);
                return ccall->id;
            }
        }

        /* Phase 33 STDLIB-07/08/09 (Plan 33-05): nocopy resource-type
         * RECEIVER-form lowering — m.lock() / guard.get() / guard.set(v) /
         * ch.send(v) / ch.recv() / fh.close(). The receiver resolves to the
         * resource object type. Lowers to a CALL to the synthesized helper,
         * passing the receiver by address (self_by_addr) so the helpers can
         * mutate the by-value resource-pointer slot. Mirrors the Box receiver
         * lowering above. */
        /* A Map / Set method through an rc handle (#193): the handle is the
         * table pointer the functions take, so it is passed as it is. */
        if (expr->method_call.object && expr->method_call.object->type &&
            expr->method_call.object->type->kind == IRON_TYPE_RC &&
            expr->method_call.object->type->rc.inner &&
            expr->method_call.object->type->rc.inner->kind == IRON_TYPE_OBJECT &&
            expr->method_call.object->type->rc.inner->object.decl &&
            expr->method_call.object->type->rc.inner->object.decl->name &&
            expr->method_call.object->type->rc.inner->object.elem &&
            (strcmp(expr->method_call.object->type->rc.inner->object.decl->name, "Map") == 0 ||
             strcmp(expr->method_call.object->type->rc.inner->object.decl->name, "Set") == 0) &&
            expr->method_call.method) {
            const char *m = expr->method_call.method;
            /* A map lends values holding an interface or nocopy part. */
            const char *tm = strcmp(m, "copy") == 0 ? "clone"
                           : iron_hir_map_get_lends(expr) ? "lend"
                               : strcmp(m, "find") == 0 ? "lookup" : m;
            size_t nl = strlen(tm) + 8;
            char *fn = (char *)iron_arena_alloc(ctx->lir_arena, nl, 1);
            if (!fn) iron_oom_abort("hir_to_lir.c:rc_hash_method_name");
            snprintf(fn, nl, "__hash.%s", tm);
            TempOwned *htemps = NULL;
            IronLIR_ValueId self_val = lower_expr(ctx, expr->method_call.object);
            /* The handle is the table: one read from a place is kept while
             * the arguments run, as the receiver of any method is (#1522,
             * #2008). */
            {
                int hop_count = expr->method_call.arg_count + 1;
                IronHIR_Expr **hops = NULL;
                arrsetlen(hops, hop_count);
                hops[0] = expr->method_call.object;
                for (int i = 0; i < expr->method_call.arg_count; i++)
                    hops[i + 1] = expr->method_call.args[i];
                /* `clear` ends every entry while it still has the table to
                 * give its storage back to, and the drop glue of an entry
                 * may run code of the program (#2009): code that lets the
                 * last handle go would free the table under the method.
                 * The handle is kept for such a call as for a call of code
                 * nobody sees. */
                bool glue_runs = strcmp(m, "clear") == 0 &&
                    iron_lir_drop_runs_code(ctx->lir_module, expr->method_call.object->type->rc.inner);
                note_operand(ctx, &htemps, expr->method_call.object, self_val,
                             operand_needs_hold(ctx, hops, hop_count, 0, glue_runs, NULL, false),
                             NULL, span);
                arrfree(hops);
            }
            IronLIR_ValueId *cargs = NULL;
            arrput(cargs, self_val);
            for (int i = 0; i < expr->method_call.arg_count; i++) {
                IronHIR_Expr *ae = expr->method_call.args[i];
                IronLIR_ValueId av = lower_expr(ctx, ae);
                if (hash_method_lends_arg(m, i)) {
                    /* The key of a lookup is lent while a later argument
                     * runs (the default of `get_or`, #1522). */
                    av = note_operand(ctx, &htemps, ae, av,
                                      operand_needs_hold(ctx, expr->method_call.args,
                                                         expr->method_call.arg_count, i, false, NULL, false),
                                      NULL, span);
                    av = read_handle_argument(ctx, expr->method_call.args, expr->method_call.arg_count,
                                              i, NULL, false, true, av, span);
                } else if (ae && ae->type) {
                    if (type_is_rc_like(ae->type)) {
                        if (!rc_expr_transfers_ownership(ae))
                            emit_rc_retain_for_type(ctx, ae->type, av, span);
                    } else {
                        av = copy_for_new_owner(ctx, ae, av, ae->type, span);
                    }
                }
                /* A concrete object for an interface slot, or a T for a
                 * `T?` slot, is converted as it is for a table held by
                 * value (the C call was given the bare object). */
                {
                    Iron_Type *ht = expr->method_call.object->type->rc.inner;
                    bool is_map = strcmp(ht->object.decl->name, "Map") == 0;
                    Iron_Type *slot_t = is_map && i > 0 ? ht->object.elem2 : ht->object.elem;
                    av = coerce_to_optional(ctx, av, slot_t, span);
                    av = coerce_to_interface(ctx, av, slot_t, span);
                }
                arrput(cargs, av);
            }
            int cargc = (int)arrlen(cargs);
            IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func, ctx->current_block, fn, NULL, span);
            IronLIR_Instr *ccall = iron_lir_call(ctx->current_func, ctx->current_block, NULL,
                                                 cref->id, cargs, cargc, type, span);
            ccall->call.self_by_addr = false;   /* the rc handle is the table pointer */
            pin_map_get(ctx, expr, self_val, htemps, false, span);
            release_owned_temps(ctx, &htemps, span);
            arrfree(cargs);
            return ccall->id;
        }

        /* A channel or lock behind a `shared` handle (#1400): the same
         * function, given the value the handle points to. So is the close
         * of a file behind one (#2209): FileHandle.open gives a
         * `shared FileHandle`, and its close was a call of a function
         * that does not exist. */
        Iron_Type *res_recv_t = expr->method_call.object ? expr->method_call.object->type : NULL;
        bool res_through_handle = false;
        if (res_recv_t && res_recv_t->kind == IRON_TYPE_RC && res_recv_t->rc.inner &&
            res_recv_t->rc.inner->kind == IRON_TYPE_OBJECT && res_recv_t->rc.inner->object.decl &&
            res_recv_t->rc.inner->object.decl->name &&
            (strcmp(res_recv_t->rc.inner->object.decl->name, "Channel") == 0 ||
             strcmp(res_recv_t->rc.inner->object.decl->name, "Mutex") == 0 ||
             strcmp(res_recv_t->rc.inner->object.decl->name, "RWLock") == 0 ||
             (strcmp(res_recv_t->rc.inner->object.decl->name, "FileHandle") == 0 &&
              expr->method_call.method && strcmp(expr->method_call.method, "close") == 0))) {
            res_recv_t = res_recv_t->rc.inner;
            res_through_handle = true;
        }
        if (res_recv_t && res_recv_t->kind == IRON_TYPE_OBJECT &&
            res_recv_t->object.decl &&
            res_recv_t->object.decl->name &&
            expr->method_call.method) {
            const char *rn = res_recv_t->object.decl->name;
            const char *m  = expr->method_call.method;
            Iron_Type *elem = res_recv_t->object.elem;
            const char *fname = NULL;
            const Iron_Type *res_elem = NULL;   /* see emit_resolve_resource_calls */
            if ((strcmp(rn, "Map") == 0 || strcmp(rn, "Set") == 0) && elem) {
                /* Map / Set methods (#193): `__hash.<m>` is resolved to the
                 * per-type table function once the emitter knows the C names
                 * (emit_resolve_hash_calls). copy() is the table's clone. */
                const char *tm = strcmp(m, "copy") == 0 ? "clone"
                               : iron_hir_map_get_lends(expr) ? "lend"
                               : strcmp(m, "find") == 0 ? "lookup" : m;
                size_t nl = strlen(tm) + 8;
                char *fn = (char *)iron_arena_alloc(ctx->lir_arena, nl, 1);
                if (!fn) iron_oom_abort("hir_to_lir.c:hash_method_name");
                snprintf(fn, nl, "__hash.%s", tm);
                fname = fn;
            } else if (strcmp(rn, "Mutex") == 0 && strcmp(m, "lock") == 0 && elem) {
                fname = "Iron_MutexGuard_%s_lock";
                res_elem = elem;
            } else if (strcmp(rn, "MutexGuard") == 0 &&
                       (strcmp(m, "get") == 0 || strcmp(m, "set") == 0) && elem) {
                fname = strcmp(m, "get") == 0 ? "Iron_MutexGuard_%s_get" : "Iron_MutexGuard_%s_set";
                res_elem = elem;
            } else if (strcmp(rn, "Channel") == 0 &&
                       (strcmp(m, "send") == 0 || strcmp(m, "recv") == 0) && elem) {
                fname = strcmp(m, "send") == 0 ? "Iron_Channel_%s_send" : "Iron_Channel_%s_recv";
                res_elem = elem;
            } else if (strcmp(rn, "FileHandle") == 0 && strcmp(m, "close") == 0) {
                fname = "Iron_FileHandle_close";
            } else if (strcmp(rn, "RWLock") == 0 &&
                       (strcmp(m, "read") == 0 || strcmp(m, "write") == 0) && elem) {
                fname = strcmp(m, "read") == 0 ? "Iron_RWReadGuard_%s_read"
                                               : "Iron_RWWriteGuard_%s_write";
                res_elem = elem;
            } else if ((strcmp(rn, "RWReadGuard") == 0 ||
                        strcmp(rn, "RWWriteGuard") == 0) &&
                       (strcmp(m, "get") == 0 || strcmp(m, "set") == 0) && elem) {
                bool rd = strcmp(rn, "RWReadGuard") == 0;
                if (strcmp(m, "get") == 0)
                    fname = rd ? "Iron_RWReadGuard_%s_get" : "Iron_RWWriteGuard_%s_get";
                else
                    fname = rd ? "Iron_RWReadGuard_%s_set" : "Iron_RWWriteGuard_%s_set";
                res_elem = elem;
            }
            if (fname) {
                bool is_hash = strncmp(fname, "__hash.", 7) == 0;
                TempOwned *htemps = NULL;
                TempOwned *hpins = NULL;
                IronLIR_ValueId self_val = lower_expr(ctx, expr->method_call.object);
                /* The table, lock or channel is given by address: what the
                 * address goes through is kept while the arguments run
                 * (#2008). */
                {
                    int hop_count = expr->method_call.arg_count + 1;
                    IronHIR_Expr **hops = NULL;
                    arrsetlen(hops, hop_count);
                    hops[0] = expr->method_call.object;
                    for (int i = 0; i < expr->method_call.arg_count; i++)
                        hops[i + 1] = expr->method_call.args[i];
                    if (!res_through_handle) {
                        hold_address_operand(ctx, &htemps, &hpins, hops, hop_count, 0, self_val, span);
                        self_val = note_owned_temp(ctx, &htemps, expr->method_call.object, self_val, span);
                    } else {
                        /* A `shared` handle is the address: one read from a
                         * place is kept like any receiver that is a handle. */
                        IronLIR_ValueId slot = self_val;
                        note_operand(ctx, &htemps, expr->method_call.object, self_val,
                                     operand_needs_hold(ctx, hops, hop_count, 0, false, NULL, false),
                                     &slot, span);
                        self_val = slot;
                    }
                    arrfree(hops);
                }
                IronLIR_ValueId *cargs = NULL;
                arrput(cargs, self_val);
                for (int i = 0; i < expr->method_call.arg_count; i++) {
                    IronHIR_Expr *ae = expr->method_call.args[i];
                    IronLIR_ValueId av = lower_expr(ctx, ae);
                    /* A key or value a Map / Set method stores (put, add,
                     * the default of get_or) is owned by the table from
                     * then on: a copy out of a place is fixed up, a
                     * temporary moves in. The key of a read is lent
                     * (hash_method_lends_arg): nothing is copied, and a
                     * temporary key is dropped after the call. */
                    /* A value handed to `g.set(v)` or `ch.send(v)` is owned by
                     * the lock or the channel from then on, likewise. */
                    bool lends = is_hash && hash_method_lends_arg(m, i);
                    bool takes = (is_hash && !lends) ||
                                 (res_elem && (strcmp(m, "set") == 0 || strcmp(m, "send") == 0));
                    if (lends) {
                        av = note_operand(ctx, &htemps, ae, av,
                                          operand_needs_hold(ctx, expr->method_call.args,
                                                             expr->method_call.arg_count, i, false, NULL, false),
                                          NULL, span);
                        av = read_handle_argument(ctx, expr->method_call.args,
                                                  expr->method_call.arg_count, i, NULL, false, true,
                                                  av, span);
                    }
                    if (takes && ae && ae->type) {
                        if (type_is_rc_like(ae->type)) {
                            if (!rc_expr_transfers_ownership(ae))
                                emit_rc_retain_for_type(ctx, ae->type, av, span);
                        } else {
                            av = copy_for_new_owner(ctx, ae, av, ae->type, span);
                        }
                    }
                    /* A `T?` key, value or channel element: a T value or a
                     * null literal becomes an Iron_Optional_<T>. */
                    {
                        Iron_Type *slot_t = NULL;
                        Iron_Type *e2 = res_recv_t->object.elem2;
                        if (is_hash && strcmp(rn, "Map") == 0)
                            slot_t = i == 0 ? elem : e2;
                        else if (is_hash)
                            slot_t = elem;
                        else if (strcmp(rn, "Channel") == 0 || strcmp(rn, "MutexGuard") == 0 ||
                                 strcmp(rn, "RWWriteGuard") == 0)
                            slot_t = elem;
                        av = coerce_to_optional(ctx, av, slot_t, span);
                        av = coerce_to_interface(ctx, av, slot_t, span);
                    }
                    arrput(cargs, av);
                }
                int cargc = (int)arrlen(cargs);
                release_owned_temps(ctx, &hpins, span);
                IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func,
                    ctx->current_block, fname, NULL, span);
                cref->func_ref.res_elem = res_elem;
                IronLIR_Instr *ccall = iron_lir_call(ctx->current_func,
                    ctx->current_block, NULL, cref->id, cargs, cargc, type, span);
                /* helpers take T* / Iron_***; a `shared` handle is that
                 * address already */
                ccall->call.self_by_addr = !res_through_handle;
                if (is_hash) pin_map_get(ctx, expr, self_val, htemps, true, span);
                release_owned_temps(ctx, &htemps, span);
                arrfree(cargs);
                return ccall->id;
            }
        }

        /* Determine receiver type name for mangling */
        const char *type_name = "Unknown";
        bool is_static_call = false;
        if (expr->method_call.object && expr->method_call.object->type) {
            Iron_Type *obj_type = expr->method_call.object->type;
            /* `rc T` is an allocation policy applied to T, not a separate method
             * namespace: a call on an rc-allocated receiver dispatches to T's
             * method. Unwrap before the kind dispatch below, which otherwise
             * matches no arm, leaves type_name as "Unknown", and emits a call to
             * the nonexistent Iron_unknown_<method> — breaking every method call
             * on an rc value. weak rc is deliberately NOT unwrapped: it cannot be
             * dereferenced (E0299), and upgrade/downgrade lower to their own LIR
             * ops rather than reaching this mangling path. */
            if (obj_type->kind == IRON_TYPE_RC && obj_type->rc.inner) {
                obj_type = obj_type->rc.inner;
            }
            /* A call through a pointer (`p.m()`, p: *T) dispatches to T's
             * method; the emitter reads the receiver through the pointer. */
            if (obj_type->kind == IRON_TYPE_PTR && obj_type->ptr.pointee &&
                obj_type->ptr.pointee->kind != IRON_TYPE_PTR) {
                /* (a String or number method through a pointer too, #575) */
                obj_type = obj_type->ptr.pointee;
            }
            if (obj_type->kind == IRON_TYPE_OBJECT && obj_type->object.decl) {
                type_name = obj_type->object.decl->name;
                /* Check if method name is actually a func-typed field on the object.
                 * If so, dispatch through the closure field rather than a static method. */
                Iron_ObjectDecl *od = obj_type->object.decl;
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *fld = (Iron_Field *)od->fields[fi];
                    if (!fld || strcmp(fld->name, expr->method_call.method) != 0) continue;
                    if (!fld->type_ann ||
                        fld->type_ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)fld->type_ann;
                    if (!ta->is_func) continue;
                    /* The method is a func-typed field: `o.f(args)` is the
                     * call `(o.f)(args)`. Lowered as that call, the field
                     * read off a temporary receiver (`m.get(k).f()`,
                     * `mk().f()`) takes its own reference to the closure
                     * and drops the receiver, the call releases that
                     * reference, and the arguments get what any call's
                     * get: an owned temporary is dropped after the call,
                     * a value passed for a T? parameter is wrapped. The
                     * field's own func type: the call site casts to its
                     * exact prototype (#191, #196). */
                    Iron_Type *closure_type = (fld->resolved_type &&
                                               fld->resolved_type->kind == IRON_TYPE_FUNC)
                        ? fld->resolved_type
                        : iron_type_make_func(ctx->lir_arena, NULL, 0, type);
                    IronHIR_Expr *callee = iron_hir_expr_field_access(
                        ctx->hir, expr->method_call.object, fld->name, closure_type, span);
                    IronHIR_Expr *call = iron_hir_expr_call(
                        ctx->hir, callee, expr->method_call.args,
                        expr->method_call.arg_count, type, span);
                    return lower_expr(ctx, call);
                }
            } else if (obj_type->kind == IRON_TYPE_STRING) {
                /* String: "string" is already lowercase — lowercasing loop is a no-op.
                 * Result: snprintf → "string_upper" → mangle_func_name → "Iron_string_upper" */
                type_name = "string";
            } else if (obj_type->kind == IRON_TYPE_INT) {
                /* Phase 78 FMT-01: Int (signed 64-bit) receiver methods dispatch
                 * to Iron_int_<method>. Currently the only in-scope method is
                 * to_string — runtime shim at src/runtime/iron_fmt.c exports
                 * Iron_int_to_string(int64_t). */
                type_name = "int";
            } else if (obj_type->kind == IRON_TYPE_INT32) {
                /* Phase 78 FMT-02: Int32 receiver methods dispatch to
                 * Iron_int32_<method>. Runtime exports Iron_int32_to_string(int32_t). */
                type_name = "int32";
            } else if (obj_type->kind == IRON_TYPE_FLOAT) {
                /* Phase 78 FMT-03: Float (double) receiver methods dispatch to
                 * Iron_float_<method>. Runtime exports Iron_float_to_string(double). */
                type_name = "float";
            } else if (obj_type->kind == IRON_TYPE_ARRAY) {
                /* 2026-07 UNCHK-IDX: per-site unchecked indexing intrinsics.
                 * `xs.get_unchecked(i)` / `xs.set_unchecked(i, v)` lower to the
                 * same GET_INDEX/SET_INDEX the `xs[i]` surface produces —
                 * routing them onto the emitter's existing raw fast paths
                 * (stack-array / bounded-vector / dynamic-List direct) — with
                 * index.bounds_unchecked set so emit_c wraps the index in
                 * IRON_UNCHECKED_IDX (raw in normal builds; guard kept with a
                 * distinct "unchecked site" panic under --debug-build). The
                 * arity guards mirror typecheck's E0216 contract; a mis-arity
                 * call never reaches lowering (check errors stop the build),
                 * the guard here only keeps malformed IR out of the fallback
                 * Iron_List_* name path. */
                /* `xs.set(i, v)` on a list is `xs[i] = v`: the list owns
                 * the stored value from then on and the element it replaces
                 * is dropped. As a plain method call the argument was
                 * released after the call while the list kept its bits (a
                 * use after free for any element owning memory) and the old
                 * element leaked. set_unchecked takes the same road unless
                 * the element is a plain number or Bool, which owns nothing.
                 * So do both on an array of fixed size and a bounded vector,
                 * whose elements are stored inline: as a bare element store
                 * the replaced element leaked (its `drop` block never ran)
                 * and the vector kept the bits of a stored binding the
                 * binding went on to free (#2373). There set_unchecked keeps
                 * its unchecked index. */
                {
                    const char *sm = expr->method_call.method;
                    Iron_Type *se = obj_type->array.elem;
                    bool inline_elems = obj_type->array.size >= 0 || obj_type->array.is_bounded;
                    bool is_set = sm && strcmp(sm, "set") == 0;
                    bool is_setu = sm && strcmp(sm, "set_unchecked") == 0 && se &&
                                   !iron_type_is_numeric(se) && se->kind != IRON_TYPE_BOOL;
                    if ((is_set || is_setu) && expr->method_call.arg_count == 2 && se &&
                        (inline_elems || se->kind != IRON_TYPE_INTERFACE)) {
                        IronHIR_Expr *recv = expr->method_call.object;
                        IronHIR_Expr *at = expr->method_call.args[0];
                        IronHIR_Expr *nv = expr->method_call.args[1];
                        if (!set_operand_constant(nv) &&
                            !(set_operand_quiet(nv, 0) && set_operand_quiet(at, 0) &&
                              set_operand_quiet(recv, 0))) {
                            recv = place_indexes_lowered(ctx, recv, 0);
                            at = recv ? index_lowered(ctx, at) : NULL;
                            if (!recv || !at) return IRON_LIR_VALUE_INVALID;
                        }
                        IronHIR_Expr *tgt = iron_hir_expr_index(ctx->hir, recv, at, se, span);
                        tgt->index.unchecked = is_setu && inline_elems;
                        /* (A `try` in the operands was evaluated ahead of
                         * the statement this call stands in.) */
                        ctx->try_ahead_done = true;
                        lower_stmt(ctx, iron_hir_stmt_assign(ctx->hir, tgt,
                            expr->method_call.args[1], span));
                        ctx->try_ahead_done = false;
                        return IRON_LIR_VALUE_INVALID;
                    }
                }
                if (expr->method_call.method &&
                    (strcmp(expr->method_call.method, "get_unchecked") == 0 ||
                     (strcmp(expr->method_call.method, "get") == 0 && iron_type_holds_interface(type))) &&
                    expr->method_call.arg_count == 1) {
                    IronLIR_ValueId u_arr, u_idx;
                    bool u_pinned;
                    lower_get_operands(ctx, expr->method_call.object, expr->method_call.args[0],
                                       &u_arr, &u_idx, &u_pinned, span);
                    IronLIR_Instr *u_get = iron_lir_get_index(ctx->current_func,
                        ctx->current_block, u_arr, u_idx, type, span);
                    u_get->index.bounds_unchecked = strcmp(expr->method_call.method, "get_unchecked") == 0;
                    if (u_pinned) emit_hold_pin(ctx, "$hold_unpin", u_arr, span);
                    if (iron_type_holds_interface(type)) {
                        TempOwned *temps = NULL;
                        note_owned_temp(ctx, &temps, expr->method_call.object, u_arr, span);
                        keep_getter_temps(ctx, temps, expr->method_call.scoped_loan, span);
                        arrfree(temps);
                    }
                    return u_get->id;
                }
                if (expr->method_call.method &&
                    strcmp(expr->method_call.method, "set_unchecked") == 0 &&
                    expr->method_call.arg_count == 2) {
                    /* Index the referenced array in its caller’s slot. */
                    IronLIR_ValueId u_arr = IRON_LIR_VALUE_INVALID;
                    IronHIR_Expr *u_obj = expr->method_call.object;
                    if (u_obj && u_obj->kind == IRON_HIR_EXPR_IDENT &&
                        hmgeti(ctx->var_param_ids, u_obj->ident.var_id) >= 0) {
                        ptrdiff_t u_ai = hmgeti(ctx->var_alloca_map,
                                                u_obj->ident.var_id);
                        if (u_ai >= 0) u_arr = ctx->var_alloca_map[u_ai].value;
                    }
                    /* The receiver is found after an index or a value
                     * that runs code (#2892). */
                    bool u_failed = false;
                    IronHIR_Expr *u_after = u_arr == IRON_LIR_VALUE_INVALID
                        ? store_target_after(ctx, u_obj, expr->method_call.args[0],
                                             expr->method_call.args[1], &u_failed)
                        : NULL;
                    if (u_failed) return IRON_LIR_VALUE_INVALID;
                    if (u_arr == IRON_LIR_VALUE_INVALID && !u_after) {
                        u_arr = lower_expr(ctx, u_obj);
                    }
                    IronLIR_ValueId u_idx = lower_expr(ctx, expr->method_call.args[0]);
                    IronLIR_ValueId u_val = lower_expr(ctx, expr->method_call.args[1]);
                    if (u_after) u_arr = lower_expr(ctx, u_after);
                    IronLIR_Instr *u_set = iron_lir_set_index(ctx->current_func,
                        ctx->current_block, u_arr, u_idx, u_val, span);
                    u_set->index.bounds_unchecked = true;
                    return IRON_LIR_VALUE_INVALID;
                }
                /* 2026-07 task #24: checked `bv.get(i)` / `bv.set(i, v)` on a
                 * bounded-vector receiver. The Iron_List_<elem>_<method>
                 * fallback below is a dynamic-List call — passing the inline
                 * Iron_BVec struct where an Iron_List is expected reinterprets
                 * .data[0] as the items pointer (segfault), and &receiver is
                 * the address of an SSA copy, so a .set write would vanish
                 * even with matching layout. Route to the same GET_INDEX /
                 * SET_INDEX the `bv[i]` / `bv[i] = x` surface produces,
                 * landing on the emitter's bvec fast path (checked .len guard
                 * via iron_panic_bvec_oob + LOAD→alloca peel). Arity guards
                 * keep malformed calls on the legacy lenient fallback, same
                 * as the intrinsics above. */
                if (obj_type->array.is_bounded && expr->method_call.method &&
                    strcmp(expr->method_call.method, "get") == 0 &&
                    expr->method_call.arg_count == 1) {
                    IronLIR_ValueId b_arr, b_idx;
                    bool b_pinned;
                    lower_get_operands(ctx, expr->method_call.object, expr->method_call.args[0],
                                       &b_arr, &b_idx, &b_pinned, span);
                    IronLIR_Instr *b_get = iron_lir_get_index(ctx->current_func,
                        ctx->current_block, b_arr, b_idx, type, span);
                    return b_get->id;
                }
                /* (`bv.set(i, v)` is `bv[i] = v`, above.) */
                /* `xs.set(i, v)` on an interface list is `xs[i] = v`: the
                 * split list's set helper handles it (#180). */
                if (obj_type->array.elem && obj_type->array.elem->kind == IRON_TYPE_INTERFACE &&
                    expr->method_call.method &&
                    strcmp(expr->method_call.method, "set") == 0 &&
                    expr->method_call.arg_count == 2) {
                    IronLIR_ValueId s_arr = IRON_LIR_VALUE_INVALID;
                    IronHIR_Expr *s_obj = expr->method_call.object;
                    if (s_obj && s_obj->kind == IRON_HIR_EXPR_IDENT &&
                        hmgeti(ctx->var_param_ids, s_obj->ident.var_id) >= 0) {
                        ptrdiff_t s_ai = hmgeti(ctx->var_alloca_map, s_obj->ident.var_id);
                        if (s_ai >= 0) s_arr = ctx->var_alloca_map[s_ai].value;
                    }
                    bool s_failed = false;
                    IronHIR_Expr *s_after = s_arr == IRON_LIR_VALUE_INVALID
                        ? store_target_after(ctx, s_obj, expr->method_call.args[0],
                                             expr->method_call.args[1], &s_failed)
                        : NULL;
                    if (s_failed) return IRON_LIR_VALUE_INVALID;
                    if (s_arr == IRON_LIR_VALUE_INVALID && !s_after) s_arr = lower_expr(ctx, s_obj);
                    IronLIR_ValueId s_idx = lower_expr(ctx, expr->method_call.args[0]);
                    IronLIR_ValueId s_val = lower_expr(ctx, expr->method_call.args[1]);
                    if (s_after) s_arr = lower_expr(ctx, s_after);
                    s_val = copy_for_new_owner(ctx, expr->method_call.args[1], s_val,
                                               obj_type->array.elem, span);
                    iron_lir_set_index(ctx->current_func, ctx->current_block,
                                       s_arr, s_idx, s_val, span);
                    return IRON_LIR_VALUE_INVALID;
                }
                /* A stage that hands a function an element nothing else
                 * keeps is the loop it stands for (#2266). */
                if (!is_static_call && list_stage_needs_loop(ctx, expr))
                    return lower_list_stage_loop(ctx, expr);
                /* Collection: build the full "Iron_List_<elem_suffix>_<method>" name
                 * directly and return early. mangle_func_name() skips names that
                 * already start with "Iron_", so no double-prefixing. */
                const char *elem_suffix = list_elem_suffix(ctx, obj_type->array.elem);
                const char *coll_method = expr->method_call.method;
                /* list.copy() is the runtime's element-aware _clone. */
                if (strcmp(coll_method, "copy") == 0) coll_method = "clone";
                /* An interface list is a split collection with its own
                 * clone / take (the emitter handles its other methods). */
                bool split_own = obj_type->array.elem &&
                    obj_type->array.elem->kind == IRON_TYPE_INTERFACE &&
                    (strcmp(coll_method, "clone") == 0 || strcmp(coll_method, "take") == 0);
                size_t clen = 15 + strlen(elem_suffix) + 1 + strlen(coll_method) + 1;
                char *full_name = (char *)iron_arena_alloc(ctx->lir_arena, clen, 1);
                if (!full_name) iron_oom_abort("hir_to_lir.c:lower_expr list_method_full_name");
                snprintf(full_name, clen, "%s_%s_%s",
                         split_own ? "Iron_SplitList" : "Iron_List", elem_suffix, coll_method);

                /* Build args and return early — skip the generic mangling path below */
                IronLIR_ValueId *coll_args = NULL;
                TempOwned *coll_temps = NULL;
                TempOwned *coll_pins = NULL;   /* the receiver is given by address (#2008) */
                int coll_op_count = expr->method_call.arg_count + 1;
                IronHIR_Expr **coll_ops = NULL;
                arrsetlen(coll_ops, coll_op_count);
                coll_ops[0] = is_static_call ? NULL : expr->method_call.object;
                for (int i = 0; i < expr->method_call.arg_count; i++)
                    coll_ops[i + 1] = expr->method_call.args[i];
                if (!is_static_call) {
                    IronLIR_ValueId self_val = lower_expr(ctx, expr->method_call.object);
                    arrput(coll_args, self_val);
                    hold_address_operand(ctx, &coll_temps, &coll_pins, coll_ops, coll_op_count, 0,
                                         self_val, span);
                    /* A list in an object declared `nocopy`: its length
                     * lies in the bytes of that object (#2420). */
                    if (strcmp(coll_method, "push") == 0 || strcmp(coll_method, "pop") == 0 ||
                        strcmp(coll_method, "insert") == 0 || strcmp(coll_method, "remove") == 0 ||
                        strcmp(coll_method, "clear") == 0 || strcmp(coll_method, "take") == 0)
                        note_nocopy_change(ctx, expr->method_call.object, self_val, false, span);
                    /* A fresh list receiver (`make().len()`) is freed after a
                     * reading call. (A modifying call on a temporary could
                     * reallocate it under the saved copy, so it is left.) */
                    bool reads_only =
                        strcmp(coll_method, "push") != 0 && strcmp(coll_method, "pop") != 0 &&
                        strcmp(coll_method, "insert") != 0 && strcmp(coll_method, "remove") != 0 &&
                        strcmp(coll_method, "clear") != 0 && strcmp(coll_method, "set") != 0 &&
                        strcmp(coll_method, "sort") != 0 && strcmp(coll_method, "reverse") != 0 &&
                        strcmp(coll_method, "take") != 0 && strcmp(coll_method, "set_unchecked") != 0;
                    /* The elements of an array of fixed size or of a bounded
                     * vector lie in those bytes too. */
                    const Iron_Type *crt = expr->method_call.object->type;
                    if (crt && crt->kind == IRON_TYPE_ARRAY && (crt->array.size >= 0 || crt->array.is_bounded) &&
                        (strcmp(coll_method, "set") == 0 || strcmp(coll_method, "sort") == 0 ||
                         strcmp(coll_method, "reverse") == 0 || strcmp(coll_method, "set_unchecked") == 0))
                        note_nocopy_change(ctx, expr->method_call.object, self_val, false, span);
                    /* An array of fixed size or a bounded vector whose
                     * elements are or hold an object declared `nocopy`,
                     * with no store the emitter sees. `clear` releases
                     * every element, as an assignment to each would: asked
                     * whether a recorded object lies in the array. A
                     * method that moves or removes elements (`push` adds
                     * one and touches none) is asked whether the array
                     * lies in a value a call reads a copy of, which would
                     * go on reading the array as it was arranged. Where
                     * the array only holds such a value in an element, the
                     * element moves as a whole with its records, and one
                     * that is removed stops as the element of a list does. */
                    if (crt && !reads_only && iron_hir_expr_is_place(expr->method_call.object) &&
                        type_holds_declared_nocopy(crt, 0)) {
                        if (strcmp(coll_method, "clear") == 0)
                            ask_nocopy_place(ctx, "$lent_changed_whole", self_val, (Iron_Type *)crt, span);
                        else if (strcmp(coll_method, "push") != 0)
                            ask_nocopy_place(ctx, "$lent_changed_order", self_val, (Iron_Type *)crt, span);
                    }
                    /* Record every fresh receiver as owned. The C emitter
                     * removes this drop when the receiver is an eliminated
                     * fusion intermediate, and moves it after the fused loop
                     * when it remains the chain's materialized source. */
                    IronHIR_Expr *ro = expr->method_call.object;
                    /* A reading call is given the list as it was read: it
                     * is held while the arguments run and while a function
                     * given to the call runs (#1522). A modifying call is
                     * given the place and sees what the arguments left. */
                    if (reads_only && ro)
                        note_operand(ctx, &coll_temps, ro, self_val,
                                     operand_needs_hold(ctx, coll_ops, coll_op_count, 0, false, NULL, false),
                                     NULL, span);
                }
                /* push / insert store their element argument: the list owns
                 * it from then on (an rc element takes its own reference
                 * unless the argument hands one over; a copy out of a place
                 * is fixed up; a temporary moves in). Other arguments are
                 * borrowed, and owned temporaries among them are released
                 * after the call. */
                bool stores_elem = strcmp(coll_method, "push") == 0 ||
                                   strcmp(coll_method, "insert") == 0;
                int stage_fn_arg = list_stage_function_arg(expr);
                int stage_start_arg = list_stage_start_arg(expr);
                for (int i = 0; i < expr->method_call.arg_count; i++) {
                    IronHIR_Expr *ae = expr->method_call.args[i];
                    /* The start value of a reduce is the accumulator's
                     * own, as in the loop of lower_list_stage_loop: the
                     * stage takes it over and the caller does not drop
                     * it after the call (#2616). */
                    if (i + 1 == stage_start_arg && ae) {
                        arrput(coll_args, lower_list_stage_start(ctx, ae, expr->type, span));
                        continue;
                    }
                    IronLIR_ValueId av = lower_expr(ctx, ae);
                    bool is_elem = stores_elem && ae && ae->type &&
                                   i == expr->method_call.arg_count - 1;
                    if (is_elem && type_is_rc_like(ae->type)) {
                        if (!rc_expr_transfers_ownership(ae))
                            emit_rc_retain_for_type(ctx, ae->type, av, span);
                    } else if (is_elem) {
                        av = copy_for_new_owner(ctx, ae, av, ae->type, span);
                    } else {
                        int hold = operand_needs_hold(ctx, coll_ops, coll_op_count, i + 1,
                                                      false, NULL, false);
                        /* The function a stage runs (#2377): the loop is
                         * the emitter's, so no call of the program keeps
                         * the function value, and a function that assigns
                         * the place it was read from released the
                         * environment it was running with. It is read
                         * once and kept for the stage, as the loop of
                         * lower_list_stage_loop keeps it. */
                        if (!is_static_call && i + 1 == stage_fn_arg && ae &&
                            type_gives_function(ae->type) && iron_hir_expr_is_place(ae)) {
                            IronHIR_VarId fn_root = IRON_HIR_VAR_INVALID;
                            if (!place_is_private(ctx, ae, &fn_root)) hold = HOLD_YES;
                        }
                        av = note_operand(ctx, &coll_temps, ae, av, hold, NULL, span);
                    }
                    /* A `T?` list's element argument: a T value or a null
                     * literal becomes an Iron_Optional_<T>. */
                    if ((stores_elem || strcmp(coll_method, "set") == 0 ||
                         strcmp(coll_method, "contains") == 0) &&
                        i == expr->method_call.arg_count - 1)
                        av = coerce_to_optional(ctx, av, obj_type->array.elem, span);
                    arrput(coll_args, av);
                }
                int coll_argc = (int)arrlen(coll_args);
                release_owned_temps(ctx, &coll_pins, span);
                /* Phase 49: fusibility is determined by name matching (Iron_List_*_{map,filter,...})
                 * in the C emitter, corresponding to @fusible annotations on stdlib declarations. */
                IronLIR_Instr *coll_fref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                               full_name, NULL, span);
                IronLIR_Instr *coll_call = iron_lir_call(ctx->current_func, ctx->current_block,
                                                           NULL, coll_fref->id,
                                                           coll_args, coll_argc, type, span);
                /* Collection methods take the list/map/set by pointer on the
                 * C side (Iron_List_<T>_* etc.); the LIR passes it by value.
                 * Flag the call so emit_c.c wraps args[0] with '&'. Applies
                 * to both instance-style calls (xs.len()) and static-style
                 * (List.len(xs)) — the C signature is the same either way. */
                coll_call->call.self_by_addr = true;
                /* The copy of a whole list parameter (#2034, keep_move.c). */
                if (!is_static_call && !split_own && coll_argc == 1 &&
                    strcmp(coll_method, "clone") == 0) {
                    uint8_t wp = whole_param_index(ctx, expr->method_call.object);
                    if (wp && coll_args[0] == (IronLIR_ValueId)wp) coll_call->call.param_copy = wp;
                }
                release_owned_temps(ctx, &coll_temps, span);
                arrfree(coll_args);
                arrfree(coll_ops);
                return coll_call->id;
            } else if (obj_type->kind == IRON_TYPE_ENUM && obj_type->enu.decl) {
                type_name = obj_type->enu.decl->name;
            } else if (obj_type->kind == IRON_TYPE_INTERFACE && obj_type->interface.decl) {
                type_name = obj_type->interface.decl->name;
            }
        }
        /* Detect static method calls: receiver is a type reference, not an instance.
         * Static calls like Time.now_ms() have the object as a FUNC_REF or IDENT
         * referring to the type name itself, with no instance value to pass.
         *
         * Phase 59 P05: also recognise builtin-type receivers (String, Int,
         * Float, Bool). For these the type_name was already lowercased (e.g.
         * "string" for IRON_TYPE_STRING) so a strict strcmp against the IDENT
         * name "String" fails. Compare case-insensitively for the builtin
         * path so `String.from_byte(b)` correctly resolves as a static call.
         */
        if (expr->method_call.object) {
            IronHIR_ExprKind ok = expr->method_call.object->kind;

            /* FUNC_REF(TypeName) — most common for type-level method calls */
            if (ok == IRON_HIR_EXPR_FUNC_REF) {
                const char *ref_name = expr->method_call.object->func_ref.func_name;
                if (ref_name && strcmp(ref_name, type_name) == 0) {
                    is_static_call = true;
                }
                /* Builtin-type case: type_name is lowercased ("string") but
                 * the FUNC_REF still carries the source name ("String"). */
                if (!is_static_call && ref_name) {
                    size_t i = 0;
                    bool match = true;
                    for (; ref_name[i] && type_name[i]; i++) {
                        char a = ref_name[i];
                        char b = type_name[i];
                        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
                        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
                        if (a != b) { match = false; break; }
                    }
                    if (match && ref_name[i] == '\0' && type_name[i] == '\0') {
                        is_static_call = true;
                    }
                }
            }
            /* IDENT(TypeName) — alternative representation */
            else if (ok == IRON_HIR_EXPR_IDENT) {
                IronHIR_VarId vid = expr->method_call.object->ident.var_id;
                const char *obj_name = NULL;
                if (vid != IRON_HIR_VAR_INVALID && ctx->hir &&
                    (ptrdiff_t)vid < arrlen(ctx->hir->name_table)) {
                    obj_name = ctx->hir->name_table[vid].name;
                }
                if (obj_name && strcmp(obj_name, type_name) == 0) {
                    is_static_call = true;
                }
                /* Fallback: IDENT with no alloca/val/param mapping = type ref.
                 * EXCEPT a module-global marker ident (2026-07 remediation):
                 * that is an instance receiver backed by a file-scope static. */
                if (!is_static_call) {
                    ptrdiff_t ai = hmgeti(ctx->var_alloca_map, vid);
                    ptrdiff_t vi = hmgeti(ctx->val_binding_map, vid);
                    ptrdiff_t pi = hmgeti(ctx->param_map, vid);
                    bool is_global_recv =
                        vid == IRON_HIR_VAR_INVALID &&
                        find_module_global(ctx,
                            expr->method_call.object->ident.name) != NULL;
                    if (ai < 0 && vi < 0 && pi < 0 && !is_global_recv) {
                        is_static_call = true;
                    }
                }
            }
        }

        /* Interface receiver: the callee is a generated dispatcher, not a
         * HIR func. It takes the tagged union by POINTER when the interface
         * signature is mutating (not readonly/pure) — see the dispatcher
         * emitter in emit_c.c — so the receiver must be passed by address
         * exactly like a concrete pointer-receiver method. */
        Iron_FuncDecl *iface_sig = NULL;
        /* (through a pointer to an interface value too, #575, and through
         * a `shared` handle to one, #1202) */
        Iron_Type *iface_recv_t = expr->method_call.object ? expr->method_call.object->type : NULL;
        bool iface_through_handle = false;
        if (iface_recv_t && iface_recv_t->kind == IRON_TYPE_PTR && iface_recv_t->ptr.pointee)
            iface_recv_t = iface_recv_t->ptr.pointee;
        else if (iface_recv_t && iface_recv_t->kind == IRON_TYPE_RC && iface_recv_t->rc.inner &&
                 iface_recv_t->rc.inner->kind == IRON_TYPE_INTERFACE) {
            iface_recv_t = iface_recv_t->rc.inner;
            iface_through_handle = true;
        }
        if (!is_static_call &&
            iface_recv_t &&
            iface_recv_t->kind == IRON_TYPE_INTERFACE &&
            iface_recv_t->interface.decl &&
            expr->method_call.method) {
            Iron_InterfaceDecl *idecl = iface_recv_t->interface.decl;
            for (int mi = 0; mi < idecl->method_count; mi++) {
                Iron_Node *msig = idecl->method_sigs[mi];
                if (!msig || msig->kind != IRON_NODE_FUNC_DECL) continue;
                Iron_FuncDecl *fd = (Iron_FuncDecl *)msig;
                if (!fd->name || strcmp(fd->name, expr->method_call.method) != 0) continue;
                iface_sig = fd;
                break;
            }
        }

        /* Build mangled name with lowercase type name to match C convention
         * (Iron_time_now_ms, not Iron_Time_now_ms). We compute this early so
         * we can look up the target HIR function and decide whether to
         * synthesise a zero-init self for a static call into a method whose
         * body carries an implicit self param (Phase 59 P05). */
        size_t mlen = strlen(type_name) + 1 + strlen(expr->method_call.method) + 1;
        char *method_name = (char *)iron_arena_alloc(ctx->lir_arena, mlen, 1);
        if (!method_name) iron_oom_abort("hir_to_lir.c:lower_expr method_mangled_name");
        snprintf(method_name, mlen, "%s_%s", type_name, expr->method_call.method);
        /* Lowercase the entire type name portion (e.g. IO → io, Time → time) */
        for (size_t ci = 0; method_name[ci] && method_name[ci] != '_'; ci++) {
            if (method_name[ci] >= 'A' && method_name[ci] <= 'Z')
                method_name[ci] = (char)(method_name[ci] + ('a' - 'A'));
        }
        const char *mangled = method_name;

        /* A dispatcher is named after the interface and the method, in a
         * form no function or method can have: in the form of a method
         * (`load_sum`), a function or a method of that name was called in
         * its place, or gave the C two definitions of one name (#1693). */
        if (iface_sig && iron_iface_sig_dispatchable(iface_sig))
            mangled = iron_lir_dispatcher_name(ctx->lir_arena,
                                               iface_recv_t->interface.decl->name,
                                               iface_sig->name);

        /* Phase 59 P05: a static call (e.g. `Url.parse("...")`) may resolve
         * to a method declared with a body — hir_lower.c prepends `self` as
         * the first param for any method whose body is non-empty. Without
         * extra help, the call would short one argument and the emitted C
         * would not type-check. Look up the target HIR func by mangled name
         * and, if its first param is named "self", synthesise a zero-init
         * receiver value so the ABI matches. Pure-Iron stdlib modules like
         * stdlib/url.iron rely on this to expose `Url.parse`, `Url.build`,
         * `Url.percent_encode` etc. without forcing every helper to be a
         * free function. */
        bool synth_self = false;
        Iron_Type *synth_self_type = NULL;
        int tf_param_count = -1;
        if (is_static_call && ctx->hir) {
            for (int fi = 0; fi < ctx->hir->func_count; fi++) {
                IronHIR_Func *tf = ctx->hir->funcs[fi];
                if (!tf || !tf->name) continue;
                if (strcmp(tf->name, mangled) != 0) continue;
                tf_param_count = tf->param_count;
                if (tf->param_count > 0 && tf->params[0].name &&
                    strcmp(tf->params[0].name, "self") == 0) {
                    synth_self = true;
                    synth_self_type = tf->params[0].type;
                }
                break;
            }
        }

        /* Auto-static UFCS shape: `T.method(x, ...)` where the first explicit
         * argument has type T is really `x.method(...)`. This applies only
         * when the callee's declared arity equals the call-site arg count
         * (i.e. the synth self slot is filled by x, not by a zero init).
         * For true static methods like `func Url.build(u: Url)`, the callee
         * has (self, u) and the call has (u), so parity doesn't match and
         * we fall through to the synth_self path. */
        bool ufcs_static = false;
        if (is_static_call && synth_self && synth_self_type &&
            tf_param_count == expr->method_call.arg_count &&
            expr->method_call.arg_count > 0 &&
            expr->method_call.args[0] &&
            expr->method_call.args[0]->type &&
            iron_type_equals(expr->method_call.args[0]->type, synth_self_type)) {
            ufcs_static = true;
        }

        /* Phase 80 MUT-07 lookup, hoisted before the args build (2026-07
         * remediation) so a module-global receiver can be routed through its
         * slot when the callee takes the receiver by pointer. */
        bool callee_is_mut_receiver = false;
        IronHIR_Func *callee_tf = NULL;
        if (ctx->hir) {
            for (int fi = 0; fi < ctx->hir->func_count; fi++) {
                IronHIR_Func *tf = ctx->hir->funcs[fi];
                if (!tf || !tf->name) continue;
                if (strcmp(tf->name, mangled) != 0) continue;
                callee_tf = tf;
                if (tf->is_mut_receiver_method) {
                    callee_is_mut_receiver = true;
                }
                break;
            }
        }
        if (iface_sig && !callee_is_mut_receiver)
            callee_is_mut_receiver = !(iface_sig->is_readonly || iface_sig->is_pure);
        /* Build args: instance methods pass self as first arg, static methods
         * don't — except for the synth_self case above. */
        TempOwned *temps = NULL;
        TempOwned *addr_pins = NULL;   /* as for a function call (#2008) */
        LateKeep *late_keeps = NULL;   /* kept when the call is made (round_operand_waits) */
        IronLIR_ValueId *args = NULL;
        /* The operands in the order they are evaluated, and which of them
         * the callee is given the address of, for the ones to keep for the
         * call (#1522). */
        /* What `get` of a list lends is the element where it lies (#2542).
         * Not the receiver written as the first argument of
         * `Type.method(x)`. */
        for (int i = ufcs_static ? 1 : 0; i < expr->method_call.arg_count; i++)
            expr->method_call.args[i] = argument_lent_place(ctx, expr->method_call.args[i], false, 0);
        if (!is_static_call) {
            ctx->by_value_receiver = !callee_is_mut_receiver &&
                                     !(callee_tf && callee_tf->is_lent_receiver_method) &&
                                     (callee_tf ? func_runs_program_code(callee_tf) : iface_sig != NULL);
            expr->method_call.object = argument_lent_place(ctx, expr->method_call.object, true, 0);
            ctx->by_value_receiver = false;
        }
        int mop_count = expr->method_call.arg_count + 1;
        /* A method of the program or of a library, or one reached through
         * an interface: it may change what it was lent (#2007). */
        bool method_runs = callee_tf ? func_runs_program_code(callee_tf) : iface_sig != NULL;
        IronHIR_Expr **mops = NULL;
        bool *mop_by_addr = NULL;
        arrsetlen(mops, mop_count);
        arrsetlen(mop_by_addr, mop_count);
        mops[0] = is_static_call ? NULL : expr->method_call.object;
        mop_by_addr[0] = !is_static_call && callee_is_mut_receiver;
        {
            int base = (!is_static_call || ufcs_static || synth_self) ? 1 : 0;
            for (int i = 0; i < expr->method_call.arg_count; i++) {
                int pi = base + i - (ufcs_static ? 1 : 0);
                bool is_var = callee_tf && callee_tf->param_is_var && pi >= 0 &&
                              pi < callee_tf->param_count && callee_tf->param_is_var[pi];
                if (!callee_tf && iface_sig && pi > 0 && pi <= iface_sig->param_count)
                    is_var = ((Iron_Param *)iface_sig->params[pi - 1])->is_var;
                mops[i + 1] = expr->method_call.args[i];
                mop_by_addr[i + 1] = is_var || (ufcs_static && i == 0 && callee_is_mut_receiver);
            }
        }
        if (!is_static_call) {
            IronLIR_ValueId self_val = IRON_LIR_VALUE_INVALID;
            RoundRead round_read = round_read_begin(ctx, expr->method_call.object);
            /* Module-global receiver + pointer-receiver callee (2026-07
             * remediation): for a global holding its value in place, pass
             * the SLOT so the callee mutates the static in place (lowering
             * the ident yields a struct COPY and the mutation would vanish).
             * A global `shared` / `weak` handle or pointer takes the LOAD
             * below, which is the handle the callee wants and keeps the
             * receiver pinned for the call (#1531). */
            bool pointer_receiver_callee =
                callee_is_mut_receiver ||
                strcmp(mangled, "timer_update") == 0 ||
                strcmp(mangled, "timer_reset") == 0;
            /* A method that does not change its receiver takes it through
             * a pointer all the same when the receiver owns a `Box`
             * (is_lent_receiver_method). Given the address of the place,
             * it would read what a function value it runs leaves there:
             * where the receiver is kept for the call it is given the
             * address of the kept bytes, like an argument (#2319). */
            if (callee_tf && callee_tf->is_lent_receiver_method &&
                (iron_lir_lent_by_copy(ctx->lir_module, expr->method_call.object->type) ||
                 operand_guarded_copy(ctx, expr->method_call.object))) {
                mop_by_addr[0] = false;
                int hold_recv = operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr,
                                                   method_runs);
                if (hold_recv != HOLD_NO) {
                    self_val = lower_expr(ctx, expr->method_call.object);
                    IronLIR_ValueId lowered_self = self_val;
                    IronLIR_ValueId kept_at = self_val;
                    note_operand(ctx, &temps, expr->method_call.object, self_val, hold_recv,
                                 &kept_at, span);
                    self_val = kept_at;
                    hold_address_operand(ctx, &temps, &addr_pins, mops, mop_count, 0, lowered_self,
                                         span);
                } else {
                    mop_by_addr[0] = true;
                }
            }
            if (self_val == IRON_LIR_VALUE_INVALID && pointer_receiver_callee) {
                self_val = global_value_place(ctx, expr->method_call.object);
            }
            /* Pointer-receiver callee + receiver is a mutable binding with a
             * value-typed alloca (local `var`, honored `var` param, or a
             * var capture inside a lifted lambda): pass the ALLOCA itself so
             * self_by_addr renders `&<slot>` and the callee mutates the
             * binding in place. Lowering the ident instead yields a LOAD
             * that materializes as a struct COPY (`_vN = slot;` then
             * `&_vN`), so every field write landed in a dead temporary:
             * the caller never saw that write. Same
             * approach as the Box receiver-form path above. Pointer-shaped
             * slots (rc / heap / arena, alloca type wrapped as IRON_TYPE_RC)
             * keep the LOAD: the loaded value already IS the pointer and
             * emit_c.c passes it verbatim. */
            if (self_val == IRON_LIR_VALUE_INVALID && pointer_receiver_callee &&
                expr->method_call.object->kind == IRON_HIR_EXPR_IDENT) {
                IronHIR_VarId recv_vid = expr->method_call.object->ident.var_id;
                ptrdiff_t ai = hmgeti(ctx->var_alloca_map, recv_vid);
                /* Mirror IDENT lowering priority: a non-var parameter (the
                 * enclosing method's `self` included) resolves through
                 * param_map, and its Phase B alloca is a param alias that
                 * emit_c never declares — leave those on the lower_expr
                 * path (a pointer-receiver `self` is already `T *_v1`). */
                bool is_plain_param =
                    hmgeti(ctx->param_map, recv_vid) >= 0 &&
                    hmgeti(ctx->var_param_ids, recv_vid) < 0;
                if (ai >= 0 && !is_plain_param) {
                    IronLIR_ValueId slot = ctx->var_alloca_map[ai].value;
                    IronLIR_Instr *slot_in =
                        (slot < (IronLIR_ValueId)arrlen(ctx->current_func->value_table))
                            ? ctx->current_func->value_table[slot] : NULL;
                    if (slot_in && slot_in->kind == IRON_LIR_ALLOCA &&
                        slot_in->alloca.alloc_type &&
                        slot_in->alloca.alloc_type->kind != IRON_TYPE_RC &&
                        slot_in->alloca.alloc_type->kind != IRON_TYPE_WEAK_RC &&
                        slot_in->alloca.alloc_type->kind != IRON_TYPE_PTR) {
                        self_val = slot;
                    }
                }
            }
            if (self_val == IRON_LIR_VALUE_INVALID) {
                self_val = lower_expr(ctx, expr->method_call.object);
                IronLIR_ValueId lowered_self = self_val;
                /* A temporary receiver (`build().len()`) is released after
                 * the call like any owned argument. A receiver read from a
                 * place is kept for the call where a later operand could
                 * free it (#1522): a handle whatever the method, a value
                 * when the method is given the value and not its place. */
                ptrdiff_t handle_temps = arrlen(temps);
                int hold_recv =
                    !pointer_receiver_callee ||
                    hold_kind(ctx, expr->method_call.object->type) == HOLD_RC
                    ? operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr, method_runs)
                    : HOLD_NO;
                IronLIR_ValueId slot = self_val;
                IronLIR_ValueId held = note_operand(ctx, &temps, expr->method_call.object, self_val,
                                                    hold_recv, &slot, span);
                self_val = pointer_receiver_callee ? slot : held;
                if (pointer_receiver_callee || lent_parameter(callee_tf, 0))
                    hold_address_operand(ctx, &temps, &addr_pins, mops, mop_count, 0, lowered_self, span);
                /* A method that does not change its receiver, which owns a
                 * `Box`, called through a `shared` handle or a pointer
                 * (#2419): the method would be given the address the
                 * handle or the pointer holds. The object behind it is
                 * read here, after the handle is kept as above, and is an
                 * operand like the receiver of #2319: where it is kept,
                 * the method is given the address of the kept bytes. */
                Iron_Type *behind = receiver_behind_handle(ctx, callee_tf, expr->method_call.object);
                /* A method that is given its receiver by value (#2864): the
                 * generated call read the object through the handle where
                 * the call is made, after the later arguments had run, and
                 * nothing kept what the object owns while the method ran.
                 * The object is an operand in the same way: it is read
                 * where the receiver is written when a later operand runs
                 * code, and where it is kept the method is given the bytes
                 * that are kept, as it is for a receiver that is a
                 * variable. */
                bool value_behind = false;
                if (!behind) {
                    behind = value_receiver_behind(callee_tf, pointer_receiver_callee,
                                                   expr->method_call.object);
                    value_behind = behind != NULL;
                }
                if (value_behind && self_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)) {
                    IronHIR_Expr *whole = iron_hir_expr_deref(ctx->hir, expr->method_call.object,
                                                              IRON_HIR_GEN_STACK, behind, span);
                    mops[0] = whole;
                    bool saved_no_guard = ctx->no_lent_guard;
                    ctx->no_lent_guard = true;   /* the guard is taken below, by the handle */
                    int hold_whole = operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr,
                                                        method_runs);
                    bool later_runs = later_operand_runs(ctx, mops, mop_count, 0);
                    if (hold_whole != HOLD_NO || later_runs) {
                        IronLIR_Instr *whole_read = iron_lir_ptr_load(ctx->current_func,
                                                                      ctx->current_block, self_val,
                                                                      IRON_LIR_GEN_STACK, behind, span);
                        IronLIR_ValueId read = whole_read->id;
                        ptrdiff_t whole_temps = arrlen(temps);
                        self_val = hold_whole != HOLD_NO
                                   ? note_operand(ctx, &temps, whole, read, hold_whole, NULL, span)
                                   : read;
                        /* What keeps the handle is let go after the keep
                         * of the object, as above. */
                        ptrdiff_t end = arrlen(temps);
                        bool pinned = false;
                        for (ptrdiff_t k = whole_temps; k < end; k++) pinned = pinned || temps[k].lent;
                        for (ptrdiff_t k = handle_temps; k < whole_temps && whole_temps < end; k++) {
                            TempOwned moved = temps[handle_temps];
                            arrdel(temps, handle_temps);
                            arrput(temps, moved);
                        }
                        /* The keep is the pin of what the object owns
                         * (a temporary that names the slot the read was
                         * stored in): a handle that only the
                         * method itself could replace (`g.rd()` where `rd`
                         * assigns `g`) is retained until the pin has
                         * ended, so that the last release of the handle
                         * ends the object after the call, as it does where
                         * the handle is an argument. The generated code
                         * retains such a handle only around a call that is
                         * given it as an address. Where the pin is removed
                         * the retain goes with it (prune_iter_pins). */
                        Iron_Type *ht = expr->method_call.object->type;
                        if (pinned) {
                            whole_read->ptr_load.lent_value = true;
                            whole_read->ptr_load.read_at_call = !later_runs && self_val == read;
                        }
                        if (pinned && hold_recv == HOLD_NO && ht->kind == IRON_TYPE_RC &&
                            handle_read_from_shared_place(ctx, lowered_self, 0) &&
                            ctx->current_block && !block_is_terminated(ctx->current_block)) {
                            IronLIR_Instr *ret = iron_lir_rc_retain(ctx->current_func,
                                                                    ctx->current_block, lowered_self, span);
                            if (ret) {
                                ret->rc_retain.for_kept_receiver = true;
                                ret->rc_retain.kept_read = read;
                                TempOwned to = { read, ht, false, false, false, false,
                                                 KEPT_RECEIVER_HANDLE, false, false, false };
                                arrput(temps, to);
                            }
                        }
                    }
                    ctx->no_lent_guard = saved_no_guard;
                    mops[0] = expr->method_call.object;
                    behind = NULL;
                }
                /* The same for a `heap` or an arena binding, which has the
                 * type of its value and is lowered to its handle: where
                 * nothing is kept of the object (note_operand reads the
                 * one that is kept), it is read here when a later operand
                 * runs code. */
                IronLIR_GenSource recv_source = IRON_LIR_GEN_HEAP;
                Iron_Type *recv_type = expr->method_call.object->type;
                if (!pointer_receiver_callee && callee_tf && !callee_tf->is_lent_receiver_method &&
                    func_runs_program_code(callee_tf) && !lent_parameter(callee_tf, 0) &&
                    recv_type && recv_type->kind == IRON_TYPE_OBJECT && self_val == lowered_self &&
                    fat_handle_value_source(ctx, self_val, &recv_source) &&
                    later_operand_runs(ctx, mops, mop_count, 0) && ctx->current_block &&
                    !block_is_terminated(ctx->current_block))
                    self_val = iron_lir_ptr_load(ctx->current_func, ctx->current_block, self_val,
                                                 recv_source, recv_type, span)->id;
                if (behind && self_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)) {
                    IronHIR_Expr *whole = iron_hir_expr_deref(ctx->hir, expr->method_call.object,
                                                              IRON_HIR_GEN_STACK, behind, span);
                    mops[0] = whole;
                    int hold_whole = operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr,
                                                        method_runs);
                    if (hold_whole != HOLD_NO) {
                        mop_by_addr[0] = false;   /* the method cannot write the object */
                        IronLIR_Instr *whole_read = iron_lir_ptr_load(ctx->current_func,
                                                                      ctx->current_block, self_val,
                                                                      IRON_LIR_GEN_STACK, behind, span);
                        whole_read->ptr_load.lent_whole = true;
                        IronLIR_ValueId read = whole_read->id;
                        IronLIR_ValueId kept_at = read;
                        ptrdiff_t whole_temps = arrlen(temps);
                        note_operand(ctx, &temps, whole, read, hold_whole, &kept_at, span);
                        self_val = kept_at;
                        /* What keeps the handle is let go after the keep of
                         * the object: the last release of the handle frees
                         * the cell of the `Box`, which is pinned until
                         * then. (The temporaries end in the order they are
                         * noted, release_owned_temps.) */
                        ptrdiff_t end = arrlen(temps);
                        for (ptrdiff_t k = handle_temps; k < whole_temps && whole_temps < end; k++) {
                            TempOwned moved = temps[handle_temps];
                            arrdel(temps, handle_temps);
                            arrput(temps, moved);
                        }
                        /* A handle that only the method itself could
                         * replace is not kept above: the generated code
                         * retains it around a call that is given it, and
                         * this call is given the kept bytes. It is
                         * retained here until the keep has ended. */
                        Iron_Type *ht = expr->method_call.object->type;
                        if (hold_recv == HOLD_NO && whole_temps < end && ht->kind == IRON_TYPE_RC &&
                            handle_read_from_shared_place(ctx, lowered_self, 0) &&
                            ctx->current_block && !block_is_terminated(ctx->current_block)) {
                            IronLIR_Instr *ret = iron_lir_rc_retain(ctx->current_func,
                                                                    ctx->current_block, lowered_self, span);
                            if (ret) {
                                ret->rc_retain.for_kept_receiver = true;
                                ret->rc_retain.kept_read = read;
                                /* (the temporary names the read, which
                                 * says which keep the release belongs to) */
                                TempOwned to = { read, ht, false, false, false, false,
                                                 KEPT_RECEIVER_HANDLE, false, false, false };
                                arrput(temps, to);
                            }
                        }
                    }
                    mops[0] = expr->method_call.object;
                }
                /* The receiver of a method that changes it, in an object
                 * declared `nocopy` (#2420). */
                if (callee_is_mut_receiver && !(callee_tf && callee_tf->is_lent_receiver_method))
                    note_nocopy_change(ctx, expr->method_call.object, lowered_self, false, span);
                /* A method that does not change its receiver, called
                 * through a `shared` handle or a pointer, is given the
                 * bytes of the object behind it (#2580). The receiver
                 * expression has the type of the handle, so nothing asked
                 * whether a part of the object that nothing keeps (an
                 * object with a `drop` block, a `nocopy` object, a lock)
                 * is released while the method runs. The object is an
                 * operand of the call, written as the read through the
                 * handle, and the cell the handle points at is guarded
                 * where the object would be were it a variable. */
                Iron_Type *unkept_behind =
                    behind || pointer_receiver_callee
                    ? NULL : receiver_object_behind(expr->method_call.object);
                if (unkept_behind && type_lent_unkept(ctx, unkept_behind, 0) &&
                    self_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)) {
                    IronHIR_Expr *whole = iron_hir_expr_deref(ctx->hir, expr->method_call.object,
                                                              IRON_HIR_GEN_STACK, unkept_behind, span);
                    mops[0] = whole;
                    int hold_whole = operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr,
                                                        method_runs);
                    ctx->hold_callee = NULL;
                    if (hold_whole != HOLD_NO && operand_lent_guarded(ctx, whole)) {
                        /* The guard ends before the handle is let go: the
                         * last release of the handle (a temporary one, or
                         * one the method replaced where it was read from)
                         * drops the object, which is no release under the
                         * method. The key of the guard of a `shared`
                         * handle is a slot that holds the handle: the
                         * emitter retains it there with the guard and
                         * releases it when the guard has ended, so the
                         * pair goes where the guard is taken out. */
                        Iron_Type *ht = expr->method_call.object->type;
                        IronLIR_ValueId key = IRON_LIR_VALUE_INVALID;
                        if (ht->kind == IRON_TYPE_RC) {
                            key = emit_alloca_in_entry(ctx, ht, "__guard_handle", span);
                            iron_lir_store(ctx->current_func, ctx->current_block, key, lowered_self, span);
                        }
                        note_lent_guard(ctx, &temps, whole, whole, lowered_self, key, span);
                    }
                    mops[0] = expr->method_call.object;
                }
                /* A String or number method called through a pointer takes
                 * the pointee: a checked load through the pointer (#575). */
                Iron_Type *rt = expr->method_call.object->type;
                if (rt && rt->kind == IRON_TYPE_PTR && rt->ptr.pointee &&
                    rt->ptr.pointee->kind != IRON_TYPE_OBJECT &&
                    rt->ptr.pointee->kind != IRON_TYPE_PTR &&
                    /* a mutating interface method takes the union by
                     * address: pass the pointer itself */
                    !(rt->ptr.pointee->kind == IRON_TYPE_INTERFACE && callee_is_mut_receiver) &&
                    self_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)) {
                    self_val = iron_lir_ptr_load(ctx->current_func, ctx->current_block, self_val,
                                                 IRON_LIR_GEN_STACK, rt->ptr.pointee, span)->id;
                }
            }
            round_read_end(ctx, &round_read);
            note_round_receiver(ctx, &temps, callee_tf, mops, mop_count, 0, mop_by_addr, method_runs,
                                self_val, &round_read, &late_keeps, span);
            /* A method that does not change its receiver and is given its
             * address, called on the variable of a loop or on a part of it
             * (#3106): it reads the loop's copy of an object declared
             * `nocopy`, as a parameter that is lent the variable does. */
            if (pointer_receiver_callee &&
                (!callee_is_mut_receiver || (callee_tf && callee_tf->is_lent_receiver_method)) &&
                operand_is_loop_copy(ctx, expr->method_call.object) &&
                !iron_lir_lent_by_guarded_copy(ctx->lir_module, expr->method_call.object->type) &&
                self_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                !block_is_terminated(ctx->current_block)) {
                int hold_copy = operand_needs_hold(ctx, mops, mop_count, 0, false, mop_by_addr,
                                                   method_runs);
                ctx->hold_callee = NULL;
                if (hold_copy != HOLD_NO) {
                    IronLIR_ValueId read = lower_expr(ctx, expr->method_call.object);
                    bool outer = ctx->guard_records_only;
                    ctx->guard_records_only = true;     /* (nothing was guarded for it) */
                    note_lent_guard(ctx, &temps, operand_keep_place(ctx, expr->method_call.object),
                                    expr->method_call.object, read, IRON_LIR_VALUE_INVALID, span);
                    ctx->guard_records_only = outer;
                }
            }
            arrput(args, self_val);
        } else if (ufcs_static) {
            /* args[0] IS the receiver — skip synth_self, consume it here and
             * let the loop below start at i=1. */
            IronHIR_Expr *recv = expr->method_call.args[0];
            RoundRead round_read = round_read_begin(ctx, recv);
            IronLIR_ValueId self_val = lower_expr(ctx, recv);
            round_read_end(ctx, &round_read);
            /* A method that borrows its receiver through a pointer because
             * the receiver owns a `Box`, written `T.m(x)`: the receiver is
             * kept as the receiver of `x.m()` is, and the method is given
             * the address of the kept bytes (#2319, #2419). The same for
             * a receiver that is lent as a guarded copy (#2420). */
            int hold_lent_recv = HOLD_NO;
            if (callee_tf && callee_tf->is_lent_receiver_method && recv->type &&
                self_val != IRON_LIR_VALUE_INVALID &&
                (iron_lir_lent_by_copy(ctx->lir_module, recv->type) ||
                 operand_guarded_copy(ctx, recv))) {
                mop_by_addr[1] = false;
                hold_lent_recv = operand_needs_hold(ctx, mops, mop_count, 1, false, mop_by_addr,
                                                    method_runs);
                if (hold_lent_recv == HOLD_NO) mop_by_addr[1] = true;
            }
            if (hold_lent_recv != HOLD_NO) {
                IronLIR_ValueId lowered_self = self_val;
                IronLIR_ValueId kept_at = self_val;
                note_operand(ctx, &temps, recv, self_val, hold_lent_recv, &kept_at, span);
                self_val = kept_at;
                hold_address_operand(ctx, &temps, &addr_pins, mops, mop_count, 1, lowered_self, span);
            } else if (is_nocopy_object(recv->type)) {
                self_val = note_owned_temp(ctx, &temps, recv, self_val, span);
            } else if (callee_tf && callee_tf->is_lent_receiver_method &&
                       self_val != IRON_LIR_VALUE_INVALID && !iron_hir_expr_is_place(recv)) {
                /* A temporary: dropped after the call from the slot the
                 * method is given the address of, as in `make().m()`
                 * (it was never dropped, #2870). */
                IronLIR_ValueId given_at = self_val;
                note_operand(ctx, &temps, recv, self_val, HOLD_NO, &given_at, span);
                self_val = given_at;
            } else if (!callee_is_mut_receiver && self_val != IRON_LIR_VALUE_INVALID) {
                /* A receiver the method is lent by value is an operand of
                 * the call as the receiver of `x.m()` is: kept, and
                 * guarded, while the later operands and the method run
                 * (#2390). */
                self_val = note_operand(ctx, &temps, recv, self_val,
                                        operand_needs_hold_for(ctx, mops, mop_count, 1, false,
                                                               mop_by_addr, method_runs,
                                                               callee_tf && !callee_tf->is_library_decl
                                                               ? callee_tf->name : NULL),
                                        NULL, span);
                if (callee_tf && func_runs_program_code(callee_tf))
                    self_val = read_handle_argument(ctx, mops, mop_count, 1, NULL,
                                                    lent_parameter(callee_tf, 0), false, self_val, span);
            }
            note_round_receiver(ctx, &temps, callee_tf, mops, mop_count, 1, mop_by_addr, method_runs,
                                self_val, &round_read, &late_keeps, span);
            arrput(args, self_val);
        } else if (synth_self) {
            /* The legacy stdlib ABI takes a receiver even at a type-qualified
             * call. A fresh stack slot has no value until it is initialized. */
            IronLIR_Instr *zero = iron_lir_const_null(ctx->current_func, ctx->current_block,
                                                      synth_self_type, span);
            zero->const_null.synthetic_receiver = true;
            arrput(args, zero->id);
        }
        /* Arguments are borrowed; owned temporaries are released after the
         * call. (List push / insert take ownership on the collection path
         * above.) */
        bool *m_by_addr = NULL;
        bool *m_plain = NULL;
        bool m_any_source = false;
        int *var_scopes = NULL;
        int first_arg = ufcs_static ? 1 : 0;
        int total_args = (int)arrlen(args) + expr->method_call.arg_count - first_arg;
        if (arrlen(args) && lent_parameter(callee_tf, 0))
            mark_address_argument(ctx, &m_by_addr, total_args, 0);
        for (int i = first_arg; i < expr->method_call.arg_count; i++) {
            IronHIR_Expr *ae = expr->method_call.args[i];
            int pi = (int)arrlen(args);
            bool is_var = callee_tf && callee_tf->param_is_var && pi < callee_tf->param_count &&
                          callee_tf->param_is_var[pi];
            if (!callee_tf && iface_sig && pi > 0 && pi <= iface_sig->param_count)
                is_var = ((Iron_Param *)iface_sig->params[pi - 1])->is_var;
            IronLIR_ValueId av = lower_var_argument(ctx, is_var, ae, pi, total_args, &m_by_addr, &var_scopes);
            if (av != IRON_LIR_VALUE_INVALID) {
                hold_address_operand(ctx, &temps, &addr_pins, mops, mop_count, i + 1, av, span);
                arrput(args, av);
                continue;
            }
            /* A part of a temporary is lent where it lies (#2655). */
            PlaceHandle arg_temp = temp_place_lend(ctx, ae, ae->span);
            /* The callee may take a view of this argument (#2781). */
            bool source = callee_tf ? source_lent_parameter(callee_tf, pi) :
                          iface_sig && pi > 0 &&
                          iron_params_lend_source(iface_sig->params, iface_sig->param_count,
                                                  iface_sig->resolved_return_type, pi - 1);
            RoundRead round_read = round_read_begin(ctx, ae);
            av = source ? lower_source_argument(ctx, ae) : lower_expr(ctx, ae);
            round_read_end(ctx, &round_read);
            m_any_source = m_any_source || source;
            IronLIR_ValueId source_value = av;
            IronLIR_ValueId slot = av;
            bool lent = source || (callee_tf ? lent_parameter(callee_tf, pi) :
                        iface_sig && pi > 0 && pi <= iface_sig->param_count &&
                        iron_type_lent_part(((Iron_Param *)iface_sig->params[pi - 1])->resolved_type));
            if (lent)
                hold_address_operand(ctx, &temps, &addr_pins, mops, mop_count, i + 1, av, span);
            hold_pointer_operand(ctx, &temps, &addr_pins, mops, mop_count, i + 1, av, span);
            ctx->operand_param_lent = lent;
            ctx->operand_param_type =
                callee_tf ? (pi < callee_tf->param_count ? callee_tf->params[pi].type : NULL)
                : iface_sig && pi >= 1 && pi - 1 < iface_sig->param_count && iface_sig->params[pi - 1]
                  ? ((Iron_Param *)iface_sig->params[pi - 1])->resolved_type : NULL;
            int hold = operand_needs_hold_for(ctx, mops, mop_count, i + 1, false, mop_by_addr,
                                              method_runs,
                                              callee_tf && !callee_tf->is_library_decl
                                              ? callee_tf->name : NULL);
            bool plain = lent && lends_plain(ctx->operand_param_type, ae);
            const Iron_Type *waits_as = plain ? ctx->operand_param_type->nullable.inner : ctx->operand_param_type;
            if (round_operand_waits(ctx, ae, waits_as, lent, hold, &round_read, &late_keeps))
                hold = HOLD_NO;
            ctx->operand_source = source;
            av = note_operand(ctx, &temps, ae, av, hold, &slot, span);
            place_handle_end(arg_temp);
            const Iron_Type *given_to =
                callee_tf ? (pi < callee_tf->param_count ? callee_tf->params[pi].type : NULL)
                : iface_sig && pi >= 1 && pi - 1 < iface_sig->param_count && iface_sig->params[pi - 1]
                  ? ((Iron_Param *)iface_sig->params[pi - 1])->resolved_type : NULL;
            if (plain && value_is_optional(ctx, slot)) plain = false;
            else if (plain) mark_address_argument(ctx, &m_plain, total_args, pi);
            if (plain) given_to = given_to->nullable.inner;
            av = read_handle_argument(ctx, mops, mop_count, i + 1, given_to, lent,
                                      !callee_tf && iface_sig, av, span);
            IronLIR_ValueId original = av;
            /* A `T?` parameter takes a T argument (or null) wrapped, as a
             * function call does: `w.show("x")` and `T("t")` through an
             * init passed the bare String to an Iron_Optional_Iron_String.
             * The callee's params include self when args do, so the
             * argument's position is its parameter's index. */
            if (plain)
                ;
            else if (callee_tf && pi < callee_tf->param_count && callee_tf->params[pi].type)
                av = coerce_to_optional(ctx, av, callee_tf->params[pi].type, span);
            else if (!callee_tf && iface_sig && pi >= 1 && pi - 1 < iface_sig->param_count &&
                     iface_sig->params[pi - 1])
                /* The interface dispatcher: self, then the signature's. */
                av = coerce_to_optional(ctx, av,
                                        ((Iron_Param *)iface_sig->params[pi - 1])->resolved_type,
                                        span);
            if (lent) {
                mark_address_argument(ctx, &m_by_addr, total_args, pi);
                if (av == original) av = slot;
            }
            /* The place itself, as for a function (lower of a call). */
            if (source) av = source_value;
            arrput(args, av);
        }
        int arg_count = (int)arrlen(args);

        release_owned_temps(ctx, &addr_pins, span);
        keep_round_operands(ctx, &temps, &late_keeps, span);
        IronLIR_Instr *fref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                  mangled, NULL, span);
        IronLIR_Instr *call = iron_lir_call(ctx->current_func, ctx->current_block,
                                              NULL, fref->id,
                                              args, arg_count, type, span);
        /* Pointer-receiver stdlib methods — the C impl takes the receiver by
         * pointer (Iron_Timer *) while the Iron method signature takes it by
         * value. Only the mutating Timer methods need this; Iron_timer_done
         * takes value in both places so it stays off-list.
         *
         * Applies to both instance-style (t.update(dt)) and static-style
         * (Timer.update(t, dt)) calls — the C signature is the same.
         *
         * Phase 80 MUT-07 additive gate: if the callee is a user-defined
         * receiver-form method whose receiver was declared `mut` (flag set
         * in hir_lower.c), ALSO fire self_by_addr so field mutations through
         * the receiver persist to the caller's binding. (Lookup hoisted
         * above the args build — 2026-07 remediation — so module-global
         * receivers can route through their slot.) */
        if (strcmp(mangled, "timer_update") == 0 ||
            strcmp(mangled, "timer_reset")  == 0 ||
            callee_is_mut_receiver) {
            call->call.self_by_addr = true;
        }
        /* A `shared` handle is the address of the interface value: a
         * mutating method's dispatcher takes it as it is (self_by_addr
         * above), a readonly or pure one takes the value it points to. */
        if (iface_through_handle && iface_sig && !callee_is_mut_receiver)
            call->call.self_through_handle = true;
        /* A String or number method through a `shared` handle takes the
         * value the handle points to (#1305), like one through a pointer. */
        {
            Iron_Type *rt = expr->method_call.object ? expr->method_call.object->type : NULL;
            if (!is_static_call && !call->call.self_by_addr && rt && rt->kind == IRON_TYPE_RC &&
                rt->rc.inner && rt->rc.inner->kind != IRON_TYPE_OBJECT &&
                rt->rc.inner->kind != IRON_TYPE_INTERFACE && rt->rc.inner->kind != IRON_TYPE_PTR &&
                rt->rc.inner->kind != IRON_TYPE_ENUM && rt->rc.inner->kind != IRON_TYPE_ARRAY &&
                rt->rc.inner->kind != IRON_TYPE_NULLABLE)
                call->call.self_through_handle = true;
        }
        call->call.args_by_addr = m_by_addr;
        call->call.args_plain = m_plain;
        call->call.lends_source = m_any_source;
        call->call.var_scopes = var_scopes;
        arrfree(args);
        arrfree(mops);
        arrfree(mop_by_addr);
        release_owned_temps(ctx, &temps, span);
        return call->id;
    }

    case IRON_HIR_EXPR_FIELD_ACCESS: {
        TempOwned *temps = NULL;
        IronLIR_ValueId obj = lower_expr(ctx, expr->field_access.object);
        note_owned_temp(ctx, &temps, expr->field_access.object, obj, span);
        IronLIR_ValueId fv = iron_lir_get_field(ctx->current_func, ctx->current_block,
                                                obj, expr->field_access.field, type, span)->id;
        return take_from_owned_temp(ctx, &temps, fv, type, expr->field_access.field, span);
    }

    case IRON_HIR_EXPR_INDEX: {
        TempOwned *temps = NULL;
        /* An array of fixed size or a bounded vector read from a place is
         * read after an index that runs code, where the element then lies
         * (#2899): read before it, the array was a copy of its elements,
         * out of which the element was taken after the index had replaced
         * it. */
        const IronHIR_Expr *after_ops[1] = { expr->index.index };
        if (inline_array_read_after(ctx, expr->index.array, after_ops, 1, false)) {
            IronHIR_Expr *place = inline_array_place_after(ctx, expr->index.array, 0);
            if (!place) return IRON_LIR_VALUE_INVALID;
            IronLIR_ValueId idx = lower_expr(ctx, expr->index.index);
            IronLIR_ValueId arr = lower_expr(ctx, place);
            IronLIR_Instr *elem = iron_lir_get_index(ctx->current_func, ctx->current_block,
                                                     arr, idx, type, span);
            if (expr->index.unchecked) elem->index.bounds_unchecked = true;
            return elem->id;
        }
        IronLIR_ValueId arr = lower_expr(ctx, expr->index.array);
        note_owned_temp(ctx, &temps, expr->index.array, arr, span);
        /* A list read from a place is held while its index runs (#1522):
         * `xs[f(xs)]` read the element through the list as it was before
         * `f` changed it. */
        IronHIR_Expr *iops[2] = { expr->index.array, expr->index.index };
        bool hold_list = arrlen(temps) == 0 && expr->index.array &&
                         type_is_owned_list(expr->index.array->type) &&
                         operand_needs_hold(ctx, iops, 2, 0, false, NULL, false);
        if (hold_list) emit_hold_pin(ctx, "$hold_pin", arr, span);
        IronLIR_ValueId idx = lower_expr(ctx, expr->index.index);
        if (expr->index.array->type && expr->index.array->type->kind == IRON_TYPE_SIMD) {
            IronLIR_ValueId args[] = {arr, idx};
            return intr_call(ctx, "iron_simd_lane", NULL, args, 2, type, false, span);
        }
        IronLIR_Instr *elem = iron_lir_get_index(ctx->current_func, ctx->current_block,
                                                 arr, idx, type, span);
        if (expr->index.unchecked) elem->index.bounds_unchecked = true;
        IronLIR_ValueId ev = elem->id;
        if (hold_list) emit_hold_pin(ctx, "$hold_unpin", arr, span);
        return take_from_owned_temp(ctx, &temps, ev, type, NULL, span);
    }

    case IRON_HIR_EXPR_SLICE: {
        /* The same for the bounds of a slice of such an array (#2899). */
        const IronHIR_Expr *bounds[2] = { expr->slice.start, expr->slice.end };
        if (inline_array_read_after(ctx, expr->slice.array, bounds, 2, false)) {
            IronHIR_Expr *place = inline_array_place_after(ctx, expr->slice.array, 0);
            if (!place) return IRON_LIR_VALUE_INVALID;
            IronLIR_ValueId start = lower_expr(ctx, expr->slice.start);
            IronLIR_ValueId end   = lower_expr(ctx, expr->slice.end);
            IronLIR_ValueId arr   = lower_expr(ctx, place);
            return iron_lir_slice(ctx->current_func, ctx->current_block,
                                   arr, start, end, type, span)->id;
        }
        IronLIR_ValueId arr   = lower_expr(ctx, expr->slice.array);
        /* A list read from a place is held while its bounds run, as the
         * list of a subscript is while its index runs (#2892): a bound
         * that replaced the element the list lies in left the slice
         * reading the buffer that was freed. */
        IronHIR_Expr *sops[3] = { expr->slice.array, expr->slice.start, expr->slice.end };
        bool hold_list = expr->slice.array && type_is_owned_list(expr->slice.array->type) &&
                         operand_needs_hold(ctx, sops, 3, 0, false, NULL, false);
        if (hold_list) emit_hold_pin(ctx, "$hold_pin", arr, span);
        IronLIR_ValueId start = lower_expr(ctx, expr->slice.start);
        IronLIR_ValueId end   = lower_expr(ctx, expr->slice.end);
        IronLIR_ValueId sl = iron_lir_slice(ctx->current_func, ctx->current_block,
                                            arr, start, end, type, span)->id;
        if (hold_list) emit_hold_pin(ctx, "$hold_unpin", arr, span);
        return sl;
    }

    case IRON_HIR_EXPR_CLOSURE: {
        /* The lambda body is lifted to a top-level HIR function by hir_lower.c
         * (lower_lift_pending_hir). flatten_func() in Pass 1 converts it to LIR.
         * Here we emit MAKE_CLOSURE referencing the lifted name with capture ValueIds. */
        const char *lifted_name = expr->closure.lifted_name;
        if (!lifted_name) {
            /* Fallback: should not happen with properly constructed HIR */
            lifted_name = "__lambda_unknown";
        }

        /* A captured list stays owned by its binding and is freed at that
         * scope's end: the type checker (E0328) only lets a lambda passed
         * directly as an argument, or a spawn awaited in the same block,
         * capture one, so the borrow never outlives the list. */
        int cap_count = expr->closure.capture_count;
        IronLIR_ValueId *cap_vals = lower_capture_values(ctx, expr->closure.capture_var_ids,
                                                        expr->closure.capture_reads,
                                                        expr->closure.captures, cap_count, span);

        /* Phase 26 OQ-03 + Phase 27 OQ-04: closure capture retain emission.
         * For each val-captured field whose type is rc OR weak rc, emit a
         * corresponding RETAIN opcode BEFORE iron_lir_make_closure. The pairing
         * release lives in the synthesized <func_name>_env_drop companion
         * emitted by the IRON_LIR_MAKE_CLOSURE arm in emit_c.c (Approach A —
         * companion-in-lifted_funcs). var captures (is_mutable=true) are skipped:
         * they are pointer-to-binding, not weak/strong refs themselves.
         *
         * The capture path (this arm) does NOT go through IRON_LIR_STORE --
         * captures are loaded into cap_vals[] and packed into the env at
         * MAKE_CLOSURE emission time (emit_c.c:4280-4360). Therefore Plan
         * 26-02's STORE+IRON_TYPE_RC retain does NOT cover closure capture;
         * we emit an explicit retain opcode per rc/weak-rc val capture.
         *
         * Pitfall 3 (double-retain) is N/A because STORE is not on this
         * code path. 1:1 balance is verified by
         * test_oq03_closure_rc_retain_release (Phase 26) and
         * test_oq04_closure_weak_rc_retain_release (Phase 27). */
        if (expr->closure.captures && cap_count > 0 &&
            ctx->current_block && !block_is_terminated(ctx->current_block)) {
            for (int ci = 0; ci < cap_count; ci++) {
                /* Only val captures of rc/weak rc T need a retain; var
                 * captures carry a pointer to the outer alloca and are not
                 * refcount events on the rc payload. */
                if (expr->closure.captures[ci].is_mutable) continue;
                Iron_Type *cap_ty = expr->closure.captures[ci].type;
                if (!cap_ty || !cap_vals ||
                    cap_vals[ci] == IRON_LIR_VALUE_INVALID) continue;
                if (cap_ty->kind == IRON_TYPE_RC) {
                    iron_lir_rc_retain(ctx->current_func,
                                       ctx->current_block,
                                       cap_vals[ci], span);
                } else if (cap_ty->kind == IRON_TYPE_WEAK_RC) {
                    /* Phase 27 OQ-04: mirror of Phase 26 OQ-03 for weak rc
                     * closure capture. Construction-time retain emitted
                     * ONCE per closure-instance creation; paired with
                     * iron_weak_rc_release in the synthesized env_drop
                     * companion. See docs/dev/RC-LAYOUT.md §9 + Major #5
                     * hardened invariant. */
                    iron_lir_weak_rc_retain(ctx->current_func,
                                            ctx->current_block,
                                            cap_vals[ci], span);
                }
            }
        }

        IronLIR_Instr *mc = iron_lir_make_closure(ctx->current_func, ctx->current_block,
                                                    lifted_name, cap_vals, cap_count,
                                                    type, span);
        mc->make_closure.capture_metadata = expr->closure.captures;
        return mc->id;
    }

    case IRON_HIR_EXPR_PARALLEL_FOR: {
        /* The pfor body is lifted to a top-level HIR function by hir_lower.c.
         * flatten_func() in Pass 1 converts it to LIR.
         * Here we emit PARALLEL_FOR with the stored lifted name and capture values. */
        const char *chunk_name = expr->parallel_for.lifted_name;
        if (!chunk_name) chunk_name = "__pfor_unknown";

        /* Evaluate range */
        IronLIR_ValueId range_val = lower_expr(ctx, expr->parallel_for.range);

        /* Get var name for loop variable */
        const char *var_name = iron_hir_var_name(ctx->hir, expr->parallel_for.var_id);

        /* Evaluate capture values from the outer scope */
        int pfor_cap_count = expr->parallel_for.capture_count;
        Iron_CaptureEntry *pfor_cap_meta = expr->parallel_for.captures;
        IronLIR_ValueId *pfor_cap_vals = lower_capture_values(
            ctx, expr->parallel_for.capture_var_ids, expr->parallel_for.capture_reads,
            pfor_cap_meta, pfor_cap_count, span);

        IronLIR_ValueId pool = expr->parallel_for.pool ? lower_expr(ctx, expr->parallel_for.pool)
                                                       : IRON_LIR_VALUE_INVALID;
        TempOwned *pool_temp = NULL;
        note_owned_temp(ctx, &pool_temp, expr->parallel_for.pool, pool, span);
        IronLIR_ValueId result = iron_lir_parallel_for(ctx->current_func, ctx->current_block,
                                      var_name ? var_name : "i",
                                      range_val, chunk_name, pool,
                                      pfor_cap_vals, pfor_cap_count, pfor_cap_meta,
                                      span)->id;
        release_owned_temps(ctx, &pool_temp, span);
        if (pfor_cap_vals) arrfree(pfor_cap_vals);
        return result;
    }

    case IRON_HIR_EXPR_COMPTIME:
        /* Comptime: lower inner expression directly */
        return lower_expr(ctx, expr->comptime.inner);

    case IRON_HIR_EXPR_HEAP: {
        IronHIR_Expr *value = expr->heap.inner;
        IronLIR_ValueId inner = lower_expr(ctx, value);
        /* The allocation owns a copy of a value read from a place, as a
         * `shared` cell does: `heap v` gave it the bytes of `v`, whose
         * lists and maps `v` and the allocation then both freed (#2934). */
        if (value && value->type)
            inner = copy_for_new_owner(ctx, value, inner, value->type, span);
        return iron_lir_heap_alloc(ctx->current_func, ctx->current_block,
                                    inner, expr->heap.auto_free, expr->heap.escapes,
                                    type, span)->id;
    }

    case IRON_HIR_EXPR_RC: {
        IronHIR_Expr *value = expr->rc.inner;
        IronLIR_ValueId inner = lower_expr(ctx, value);
        /* The cell owns a copy of a value read from a place: an object, an
         * interface value (its implementor's fields), an enum, a tuple
         * (#1280: an interface parameter's implementor shared its count
         * with the caller's temporary, which freed it). */
        if (value && value->type)
            inner = copy_for_new_owner(ctx, value, inner, value->type, span);
        return iron_lir_rc_alloc(ctx->current_func, ctx->current_block,
                                  inner, type, span)->id;
    }

    /* Phase 28 ARENA-03/05 (Plan 28-04): arena allocation. Mirror the heap/rc
     * arms. arena == NULL → IRON_LIR_VALUE_INVALID (emit_c emits
     * iron_arena_rt_current()). The result is an Iron_FatPtr; deref-routing is
     * driven by the IRON_LIR_GEN_ARENA tag (the LET-binding pump below excludes
     * arena allocs from the scope-exit drop stack — the arena owns the memory
     * and frees it in bulk at reset / arena-drop). */
    case IRON_HIR_EXPR_ARENA_ALLOC: {
        IronHIR_Expr *value = expr->arena_alloc.inner;
        IronLIR_ValueId inner = lower_expr(ctx, value);
        /* (a copy of a value read from a place, as for `heap`, #2934) */
        if (value && value->type)
            inner = copy_for_new_owner(ctx, value, inner, value->type, span);
        IronLIR_ValueId arena_val = IRON_LIR_VALUE_INVALID;
        if (expr->arena_alloc.arena) {
            arena_val = lower_expr(ctx, expr->arena_alloc.arena);
        }
        return iron_lir_arena_alloc(ctx->current_func, ctx->current_block,
                                     inner, arena_val,
                                     expr->arena_alloc.allow_drop_skip,
                                     type, span)->id;
    }

    /* Phase 27 POL-08 (Plan 27-02): `weak rc null` lowers to a literal
     * NULL pointer. The C emit for IRON_LIR_CONST_NULL emits a typed NULL
     * which works for any weak rc T (alias-typed payload pointer). */
    case IRON_HIR_EXPR_WEAK_RC_NULL: {
        return iron_lir_const_null(ctx->current_func, ctx->current_block,
                                    type, span)->id;
    }

    /* Phase 27 POL-08 (Plan 27-02): rc_val.downgrade() → IRON_LIR_WEAK_RC_DOWNGRADE. */
    case IRON_HIR_EXPR_WEAK_RC_DOWNGRADE: {
        IronHIR_Expr *se = expr->weak_rc_downgrade.strong_rc_val;
        IronLIR_ValueId src = lower_expr(ctx, se);
        IronLIR_ValueId res = iron_lir_weak_rc_downgrade(ctx->current_func,
            ctx->current_block, src, type, span)->id;
        /* A temporary handle (`make().downgrade()`) has no other owner: its
         * reference is released once the weak one is taken (it leaked). */
        if (se && se->type && rc_expr_transfers_ownership(se) &&
            ctx->current_block && !block_is_terminated(ctx->current_block))
            emit_rc_release_for_type(ctx, se->type, src, span);
        return res;
    }

    /* Phase 27 POL-09 (Plan 27-02): weak_val.upgrade() → IRON_LIR_WEAK_RC_UPGRADE. */
    case IRON_HIR_EXPR_WEAK_RC_UPGRADE: {
        IronHIR_Expr *we = expr->weak_rc_upgrade.weak_rc_val;
        IronLIR_ValueId src = lower_expr(ctx, we);
        IronLIR_ValueId res = iron_lir_weak_rc_upgrade(ctx->current_func,
            ctx->current_block, src, type, span)->id;
        /* A temporary weak handle (`r.downgrade().upgrade()`, `f().upgrade()`)
         * is released once upgraded (it leaked the allocation). */
        if (we && we->type && rc_expr_transfers_ownership(we) &&
            ctx->current_block && !block_is_terminated(ctx->current_block))
            emit_rc_release_for_type(ctx, we->type, src, span);
        return res;
    }

    case IRON_HIR_EXPR_CONSTRUCT: {
        /* Lower field values, build field_vals array in declaration order */
        IronLIR_ValueId *field_vals = lower_construct_fields(ctx,
            expr->construct.type, expr->construct.field_values,
            expr->construct.field_count, span);
        IronLIR_Instr *instr = iron_lir_construct(ctx->current_func, ctx->current_block,
                                                    expr->construct.type,
                                                    field_vals, expr->construct.field_count,
                                                    span);
        arrfree(field_vals);
        return instr->id;
    }

    case IRON_HIR_EXPR_ARRAY_LIT: {
        IronLIR_ValueId *elements = NULL;
        Iron_Type *lit_et = expr->array_lit.elem_type;
        for (int i = 0; i < expr->array_lit.element_count; i++) {
            IronHIR_Expr *ee = expr->array_lit.elements[i];
            IronLIR_ValueId ev = lower_expr(ctx, ee);
            /* The list owns its elements (see push). */
            if (lit_et && type_is_rc_like(lit_et)) {
                if (!rc_expr_transfers_ownership(ee))
                    emit_rc_retain_for_type(ctx, lit_et, ev, span);
            } else if (lit_et) {
                ev = copy_for_new_owner(ctx, ee, ev,
                                        copy_type_before_wrap(ee, lit_et), span);
            }
            ev = coerce_to_optional(ctx, ev, lit_et, span);
            arrput(elements, ev);
        }
        IronLIR_Instr *instr = iron_lir_array_lit(ctx->current_func, ctx->current_block,
                                                    expr->array_lit.elem_type,
                                                    elements, expr->array_lit.element_count,
                                                    type, span);
        instr->array_lit.elems_need_cleanup =
            type_is_rc_like(lit_et) || type_needs_drop(lit_et, ctx->program);
        arrfree(elements);
        return instr->id;
    }

    case IRON_HIR_EXPR_AWAIT: {
        IronLIR_ValueId handle = lower_expr(ctx, expr->await_expr.handle);
        TempOwned *temps = NULL;
        note_owned_temp(ctx, &temps, expr->await_expr.handle, handle, span);
        IronLIR_ValueId result = iron_lir_await(ctx->current_func, ctx->current_block,
                                                handle, type, span)->id;
        release_owned_temps(ctx, &temps, span);
        return result;
    }

    case IRON_HIR_EXPR_CAST: {
        IronLIR_ValueId val = lower_expr(ctx, expr->cast.value);
        return iron_lir_cast(ctx->current_func, ctx->current_block,
                              val, expr->cast.target_type, span)->id;
    }

    case IRON_HIR_EXPR_IS_NULL:
    case IRON_HIR_EXPR_IS_NOT_NULL: {
        IronHIR_Expr *v = expr->null_check.value;
        PlaceHandle tested = tested_place_begin(ctx, v, span);
        IronLIR_ValueId val = lower_expr(ctx, v);
        IronLIR_ValueId res = expr->kind == IRON_HIR_EXPR_IS_NULL
            ? iron_lir_is_null(ctx->current_func, ctx->current_block, val, span)->id
            : iron_lir_is_not_null(ctx->current_func, ctx->current_block, val, span)->id;
        /* `w.upgrade() != null` tested a handle nothing owned afterwards:
         * the reference upgrade() handed over was never released, so the
         * object leaked and its drop never ran. Likewise an owned value
         * built just to be tested (`find(k) == null` with a String? or
         * object result) was never dropped. */
        if (v && v->type &&
            (type_is_rc_like(v->type) ? rc_expr_transfers_ownership(v)
                                      : !iron_hir_expr_is_place(v))) {
            TempOwned *temps = NULL;
            note_owned_temp(ctx, &temps, v, val, span);
            release_owned_temps(ctx, &temps, span);
        }
        tested_place_end(ctx, tested, span);
        return res;
    }

    case IRON_HIR_EXPR_FUNC_REF: {
        return iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                  expr->func_ref.func_name, type, span)->id;
    }

    case IRON_HIR_EXPR_IS: {
        /* Type test (#179): a `$is:<O|I>:<Name>` pseudo-call the emitter
         * renders as a tag test on an interface value, or a constant on a
         * concrete one. */
        PlaceHandle tested = tested_place_begin(ctx, expr->is_check.value, span);
        IronLIR_ValueId val = lower_expr(ctx, expr->is_check.value);
        Iron_Type *ct = expr->is_check.check_type;
        const char *tn = NULL;
        char kind = 'O';
        if (ct && ct->kind == IRON_TYPE_OBJECT && ct->object.decl) tn = ct->object.decl->name;
        if (ct && ct->kind == IRON_TYPE_INTERFACE && ct->interface.decl) {
            tn = ct->interface.decl->name;
            kind = 'I';
        }
        if (!tn || val == IRON_LIR_VALUE_INVALID) {
            tested_place_end(ctx, tested, span);
            return iron_lir_const_bool(ctx->current_func, ctx->current_block, false,
                                       type, span)->id;
        }
        size_t nl = strlen(tn) + 8;
        char *fname = (char *)iron_arena_alloc(ctx->lir_arena, nl, 1);
        if (!fname) iron_oom_abort("hir_to_lir.c:is type test name");
        snprintf(fname, nl, "$is:%c:%s", kind, tn);
        IronLIR_Instr *fr = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                              fname, NULL, span);
        IronLIR_ValueId args[1] = { val };
        IronLIR_ValueId res = iron_lir_call(ctx->current_func, ctx->current_block, NULL, fr->id,
                                            args, 1, type, span)->id;
        /* A value made only to be tested (`if mk()[1] is Square`,
         * `if shape(1) is Square`) is owned by nothing after the test: it
         * was never dropped (#2913), as a null test's was not. A part of a
         * temporary is tested where it lies (tested_place_begin). One that
         * is still read out (an element of a list that is the temporary,
         * #2550) and holds a `nocopy` object shares it with its owner,
         * which drops it: that copy is left alone. */
        IronHIR_Expr *v = expr->is_check.value;
        if (v && v->type &&
            (type_is_rc_like(v->type) ? rc_expr_transfers_ownership(v)
                                      : !iron_hir_expr_is_place(v)) &&
            !((v->kind == IRON_HIR_EXPR_FIELD_ACCESS || v->kind == IRON_HIR_EXPR_INDEX ||
               v->kind == IRON_HIR_EXPR_CAST) &&
              iron_type_kept_nocopy_part(v->type))) {
            TempOwned *temps = NULL;
            note_owned_temp(ctx, &temps, v, val, span);
            release_owned_temps(ctx, &temps, span);
        }
        tested_place_end(ctx, tested, span);
        return res;
    }

    case IRON_HIR_EXPR_ENUM_CONSTRUCT: {
        /* Build field_vals: [tag_const_int, payload_arg_0, payload_arg_1, ...] */
        IronLIR_ValueId *field_vals = NULL;
        Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);

        /* Tag value as constant integer */
        IronLIR_ValueId tag_const = iron_lir_const_int(ctx->current_func, ctx->current_block,
                                                         enum_variant_runtime_value(
                                                             expr->enum_construct.type,
                                                             expr->enum_construct.variant_index),
                                                         int_type, span)->id;
        arrput(field_vals, tag_const);

        /* Payload arguments: the enum owns them (#258), like an object owns
         * its fields: an rc payload takes its own reference unless the
         * argument hands one over, a value copied out of a place is fixed
         * up for its new owner, a temporary moves in. */
        Iron_Type *et = expr->enum_construct.type;
        int vi = expr->enum_construct.variant_index;
        for (int i = 0; i < expr->enum_construct.arg_count; i++) {
            IronHIR_Expr *ae = expr->enum_construct.args[i];
            IronLIR_ValueId av = lower_expr(ctx, ae);
            Iron_Type *pt = (et && et->kind == IRON_TYPE_ENUM && et->enu.variant_payload_types &&
                             vi >= 0 && et->enu.variant_payload_types[vi])
                            ? et->enu.variant_payload_types[vi][i] : NULL;
            if (!pt && ae) pt = ae->type;
            /* A plain T or null into a T? payload is wrapped like a T? field
             * or argument: the C stored `5` into the Optional's value with
             * has_value false and failed to compile on null (#598). */
            av = coerce_to_optional(ctx, av, pt, span);
            if (pt && type_is_rc_like(pt)) {
                if (!rc_expr_transfers_ownership(ae))
                    emit_rc_retain_for_type(ctx, pt, av, span);
            } else if (pt) {
                av = copy_for_new_owner(ctx, ae, av, pt, span);
            }
            arrput(field_vals, av);
        }

        int fc = (int)arrlen(field_vals);
        IronLIR_Instr *instr = iron_lir_construct(ctx->current_func, ctx->current_block,
                                                    expr->enum_construct.type,
                                                    field_vals, fc, span);
        arrfree(field_vals);
        return instr->id;
    }

    case IRON_HIR_EXPR_TRY:
        /* Every `try` is evaluated ahead of its statement (try_walk) and
         * read from its slot; one that arrives here stands where that is
         * not done. */
        try_unsupported(ctx, span);
        return iron_lir_poison(ctx->current_func, ctx->current_block, type, span)->id;

    case IRON_HIR_EXPR_PATTERN:
        /* Patterns are used as match arm conditions, not standalone expressions.
         * If somehow reached as an expression, emit poison. */
        return iron_lir_poison(ctx->current_func, ctx->current_block, type, span)->id;

    /* Phase 20 PTR-04/06/08/09 (Plan 20-02b): pointer ops.
     *
     * IRON_HIR_EXPR_ADDR_OF lowers to IRON_LIR_ADDR_OF carrying the
     * gen_source tag (HEAP / STACK) derived during HIR lowering. The LIR
     * instruction's `target` operand is the result-id of the operand
     * expression — emit_c.c assembles the Iron_FatPtr compound literal
     * `{ .addr = &<lvalue>, .gen = <source-gen> }` from this.
     *
     * IRON_HIR_EXPR_DEREF lowers to IRON_LIR_PTR_LOAD by default; the
     * IRON_HIR_STMT_ASSIGN handler upstream is responsible for the
     * OQ-A write-half DEREF -> PTR_STORE rewrite when the deref appears
     * on the LHS of an assignment.
     *
     * Both kinds propagate gen_source unchanged from HIR to LIR via the
     * isomorphic enum mapping (IRON_HIR_GEN_HEAP <-> IRON_LIR_GEN_HEAP). */
    case IRON_HIR_EXPR_ADDR_OF: {
        IronLIR_ValueId target = lower_expr(ctx, expr->addr_of.target);
        if (!ctx->current_block) return IRON_LIR_VALUE_INVALID;
        /* `&b` of a `val b = a`: the val has no slot of its own, its value
         * is the load of a's, so the emitter took the address of `a` and
         * the pointer saw every later write to a. Give the pointer the
         * val's own copy. */
        if (expr->addr_of.target &&
            expr->addr_of.target->kind == IRON_HIR_EXPR_IDENT &&
            hmgeti(ctx->val_binding_map, expr->addr_of.target->ident.var_id) >= 0 &&
            target != IRON_LIR_VALUE_INVALID &&
            (ptrdiff_t)target < arrlen(ctx->current_func->value_table) &&
            ctx->current_func->value_table[target] &&
            (ctx->current_func->value_table[target]->kind == IRON_LIR_LOAD ||
             ctx->current_func->value_table[target]->kind == IRON_LIR_GET_FIELD ||
             ctx->current_func->value_table[target]->kind == IRON_LIR_GET_INDEX) &&
            expr->addr_of.gen_source != IRON_HIR_GEN_HEAP) {
            Iron_Type *vt = expr->addr_of.target->type;
            if (vt && vt->kind != IRON_TYPE_RC && vt->kind != IRON_TYPE_PTR) {
                IronLIR_ValueId slot = emit_alloca_in_entry(ctx, vt, "__val_view", span);
                /* The view lives as long as the val: its declaring scope. */
                {
                    ptrdiff_t si = hmgeti(ctx->var_scope_map, expr->addr_of.target->ident.var_id);
                    IronLIR_Instr *sa = ctx->current_func->value_table[slot];
                    if (sa) sa->alloca.scope_id = si >= 0 ? ctx->var_scope_map[si].value : 0;
                }
                iron_lir_store(ctx->current_func, ctx->current_block, slot, target, span);
                target = iron_lir_load(ctx->current_func, ctx->current_block, slot, vt, span)->id;
            }
        }
        IronLIR_GenSource gs =
            (expr->addr_of.gen_source == IRON_HIR_GEN_HEAP)
                ? IRON_LIR_GEN_HEAP : IRON_LIR_GEN_STACK;
        /* 2026-07 remediation: HIR only distinguishes HEAP/STACK sources.
         * A pointer taken into an ARENA allocation must carry the ARENA tag
         * so the GENCHECK expansion selects iron_check_arena_pointer_gen
         * (see lir_value_roots_at_arena above). */
        if (lir_value_roots_at_arena(ctx->current_func, target)) {
            gs = IRON_LIR_GEN_ARENA;
        } else if (lir_value_roots_at_heap(ctx->current_func, target)) {
            gs = IRON_LIR_GEN_HEAP;
        }
        return iron_lir_addr_of(ctx->current_func, ctx->current_block,
                                target, gs, type, span)->id;
    }

    case IRON_HIR_EXPR_DEREF: {
        IronLIR_ValueId fp = lower_expr(ctx, expr->deref.target);
        if (!ctx->current_block) return IRON_LIR_VALUE_INVALID;
        IronLIR_GenSource gs =
            (expr->deref.gen_source == IRON_HIR_GEN_HEAP)
                ? IRON_LIR_GEN_HEAP : IRON_LIR_GEN_STACK;
        /* 2026-07 remediation: a deref through a pointer produced by an
         * arena-rooted ADDR_OF must keep the ARENA tag so its GENCHECK uses
         * the arena checker. Inherit from the ADDR_OF when its source is
         * ARENA (heap/stack tags keep the HIR-derived value — behavior
         * unchanged for non-arena pointers). */
        if (fp != IRON_LIR_VALUE_INVALID &&
            fp < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
            ctx->current_func->value_table[fp] &&
            ctx->current_func->value_table[fp]->kind == IRON_LIR_ADDR_OF) {
            /* The pointer's own ADDR_OF knows where it points. */
            gs = ctx->current_func->value_table[fp]->addr_of.gen_source;
        }
        return iron_lir_ptr_load(ctx->current_func, ctx->current_block,
                                 fp, gs, type, span)->id;
    }

    default:
        return iron_lir_poison(ctx->current_func, ctx->current_block, type, span)->id;
    }
}

/* A scalar read or an explicit copy has consumed its operand. Release the
 * pins from that operand before a sibling expression can mutate the map.
 * A pin for an outer argument remains live across the consuming call. */
/* ── try (#2037) ─────────────────────────────────────────────────────────
 * `try r` gives the value of an Ok and returns an Err to the caller. The
 * return leaves in the middle of an expression, and the expressions
 * around it keep what they have evaluated so far in places only they know
 * (an argument waiting for its call, the fields of an object not built
 * yet, a pinned list). Nothing here reaches into them. Instead every `try`
 * of a statement is evaluated before the statement starts:
 *
 *   val c = Config(name(), try port(text), try limit(text))
 *
 * runs name(), port(text) and its test, limit(text) and its test, in that
 * order, each into a slot of its own, and then lowers the statement as it
 * is written, with the three expressions reading their slots (lower_expr
 * hands a waiting value out in place of lowering the expression again).
 * So when a `try` returns early, the only values in flight are the ones
 * waiting in slots (try_hoists) and the statement's temporaries, both
 * known here, and the scopes, which a `return` unwinds already.
 *
 * What is evaluated ahead (try_walk): each `try`, and each operand that is
 * evaluated before a `try` of the same expression and runs code (a call,
 * a construction). The order of evaluation of a program stays the one it
 * is written in, with one exception: a binding, field or element read by
 * an operation that also has a later `try` operand is read when the
 * operation runs, after the `try`, unless it is a number or a Bool, which
 * is copied in order (`f(s, try g())` gives f the text s has after g()).
 *
 * `a and try b()` evaluates its right side only sometimes: an `and` / `or`
 * with a `try` inside is evaluated ahead as a whole, and each of its sides
 * is a region of its own.
 *
 * A position this does not cover is an error (IRON_ERR_LOWER_UNSUPPORTED),
 * never a guess: a `try` reached by ordinary lowering, a value that waited
 * and was not used exactly once, an operand kind whose order is not known
 * here. */

static bool block_is_terminated(IronLIR_Block *block);
static void emit_defer_cleanup(HIR_to_LIR_Ctx *ctx, IronLIR_Block *after_block,
                               Iron_Span span);

static void try_unsupported(HIR_to_LIR_Ctx *ctx, Iron_Span span) {
    if (!ctx->diags) return;
    /* Once per line: the statement and the 'try' in it are both met. */
    for (int i = ctx->diags->count - 1; i >= 0; i--) {
        const Iron_Diagnostic *d = &ctx->diags->items[i];
        if (d->code == IRON_ERR_TRY_POSITION && d->span.line == span.line &&
            d->span.filename && span.filename && strcmp(d->span.filename, span.filename) == 0)
            return;
    }
    iron_diag_emit(ctx->diags, ctx->lir_arena, IRON_DIAG_ERROR, IRON_ERR_TRY_POSITION, span,
                   "'try' is not supported in this position",
                   "bind the value first: `val x = try ...` on a line of its own, then use x");
}

/* An operand to the left of a `try` that is read after it. */
static void try_order_error(HIR_to_LIR_Ctx *ctx, Iron_Span span) {
    if (!ctx->diags) return;
    for (int i = ctx->diags->count - 1; i >= 0; i--) {
        const Iron_Diagnostic *d = &ctx->diags->items[i];
        if (d->code == IRON_ERR_TRY_POSITION && d->span.line == span.line &&
            d->span.filename && span.filename && strcmp(d->span.filename, span.filename) == 0)
            return;
    }
    iron_diag_emit(ctx->diags, ctx->lir_arena, IRON_DIAG_ERROR, IRON_ERR_TRY_POSITION, span,
                   "this is evaluated before a 'try' in the same statement, and the tried "
                   "expression may change it",
                   "bind it to a `val` before this statement, or bind the value of the 'try' "
                   "first: `val x = try ...`");
}

/* The operands of `e` in the order they are evaluated (an stb_ds array
 * the caller frees). *ordered is false for a kind whose order of
 * evaluation is not relied on here. */
static IronHIR_Expr **try_operands(IronHIR_Expr *e, bool *ordered) {
    IronHIR_Expr **out = NULL;
    *ordered = true;
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_INTERP_STRING:
        for (int i = 0; i < e->interp_string.part_count; i++) arrput(out, e->interp_string.parts[i]);
        break;
    case IRON_HIR_EXPR_BINOP:
        arrput(out, e->binop.left);
        arrput(out, e->binop.right);
        break;
    case IRON_HIR_EXPR_UNOP: arrput(out, e->unop.operand); break;
    case IRON_HIR_EXPR_CALL: {
        /* A callee read from a field comes before the arguments, any
         * other callee expression after them (see the CALL arm). */
        IronHIR_Expr *callee = e->call.callee;
        bool field = callee && callee->kind == IRON_HIR_EXPR_FIELD_ACCESS;
        if (field) arrput(out, callee);
        for (int i = 0; i < e->call.arg_count; i++) arrput(out, e->call.args[i]);
        if (callee && !field) arrput(out, callee);
        break;
    }
    case IRON_HIR_EXPR_METHOD_CALL:
        arrput(out, e->method_call.object);
        for (int i = 0; i < e->method_call.arg_count; i++) arrput(out, e->method_call.args[i]);
        break;
    case IRON_HIR_EXPR_FIELD_ACCESS: arrput(out, e->field_access.object); break;
    case IRON_HIR_EXPR_INDEX:
        arrput(out, e->index.array);
        arrput(out, e->index.index);
        break;
    case IRON_HIR_EXPR_SLICE:
        arrput(out, e->slice.array);
        arrput(out, e->slice.start);
        arrput(out, e->slice.end);
        break;
    case IRON_HIR_EXPR_HEAP: arrput(out, e->heap.inner); break;
    case IRON_HIR_EXPR_RC: arrput(out, e->rc.inner); break;
    case IRON_HIR_EXPR_ARENA_ALLOC:
        *ordered = false;
        arrput(out, e->arena_alloc.inner);
        arrput(out, e->arena_alloc.arena);
        break;
    case IRON_HIR_EXPR_WEAK_RC_DOWNGRADE: arrput(out, e->weak_rc_downgrade.strong_rc_val); break;
    case IRON_HIR_EXPR_WEAK_RC_UPGRADE: arrput(out, e->weak_rc_upgrade.weak_rc_val); break;
    case IRON_HIR_EXPR_CONSTRUCT:
        for (int i = 0; i < e->construct.field_count; i++) arrput(out, e->construct.field_values[i]);
        break;
    case IRON_HIR_EXPR_ARRAY_LIT:
        for (int i = 0; i < e->array_lit.element_count; i++) arrput(out, e->array_lit.elements[i]);
        break;
    case IRON_HIR_EXPR_ENUM_CONSTRUCT:
        for (int i = 0; i < e->enum_construct.arg_count; i++) arrput(out, e->enum_construct.args[i]);
        break;
    case IRON_HIR_EXPR_AWAIT: arrput(out, e->await_expr.handle); break;
    case IRON_HIR_EXPR_CAST: arrput(out, e->cast.value); break;
    case IRON_HIR_EXPR_IS_NULL: case IRON_HIR_EXPR_IS_NOT_NULL:
        arrput(out, e->null_check.value);
        break;
    case IRON_HIR_EXPR_IS: arrput(out, e->is_check.value); break;
    case IRON_HIR_EXPR_PARALLEL_FOR:
        *ordered = false;
        arrput(out, e->parallel_for.pool);
        arrput(out, e->parallel_for.range);
        break;
    case IRON_HIR_EXPR_COMPTIME: arrput(out, e->comptime.inner); break;
    case IRON_HIR_EXPR_ADDR_OF:
        *ordered = false;
        arrput(out, e->addr_of.target);
        break;
    case IRON_HIR_EXPR_DEREF:
        *ordered = false;
        arrput(out, e->deref.target);
        break;
    case IRON_HIR_EXPR_TRY: arrput(out, e->try_expr.operand); break;
    default:
        /* Literals, names, function values: no operand evaluated here. */
        break;
    }
    return out;
}

/* Is a `try` evaluated as part of `e`? */
static bool expr_has_try(IronHIR_Expr *e) {
    if (!e) return false;
    if (e->try_state) return e->try_state == 2;
    bool has = e->kind == IRON_HIR_EXPR_TRY;
    if (!has) {
        bool ordered;
        IronHIR_Expr **ops = try_operands(e, &ordered);
        for (int i = 0; i < (int)arrlen(ops) && !has; i++) has = expr_has_try(ops[i]);
        arrfree(ops);
    }
    e->try_state = has ? 2 : 1;
    return has;
}

static bool try_is_short_circuit(const IronHIR_Expr *e) {
    return e->kind == IRON_HIR_EXPR_BINOP &&
           (e->binop.op == IRON_HIR_BINOP_AND || e->binop.op == IRON_HIR_BINOP_OR);
}

/* Record `v`, the value of `e`, as waiting for the expression that uses
 * `e`. The slot has the type the value has in LIR (a `heap` value is its
 * handle there, not the HIR type). */
static void try_wait(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, IronLIR_ValueId v,
                     Iron_Type *type, bool owned, bool required, Iron_Span span) {
    TryHoist h = { e, IRON_LIR_VALUE_INVALID, type, owned, required, false };
    if (v != IRON_LIR_VALUE_INVALID && type && type->kind != IRON_TYPE_VOID &&
        ctx->current_block && !block_is_terminated(ctx->current_block)) {
        h.slot = emit_alloca_in_entry(ctx, type, "__try_wait", span);
        iron_lir_store(ctx->current_func, ctx->current_block, h.slot, v, span);
    } else {
        h.owned = false;
    }
    arrput(ctx->try_hoists, h);
}

/* Evaluate `e` now and let its value wait. */
static void try_hoist_value(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_HEAP: case IRON_HIR_EXPR_ARENA_ALLOC: case IRON_HIR_EXPR_SLICE:
    case IRON_HIR_EXPR_PARALLEL_FOR: case IRON_HIR_EXPR_ADDR_OF: case IRON_HIR_EXPR_DEREF:
    case IRON_HIR_EXPR_CLOSURE: case IRON_HIR_EXPR_PATTERN:
        try_unsupported(ctx, e->span);
        return;
    default: break;
    }
    IronLIR_ValueId v = lower_expr(ctx, e);
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    Iron_Type *vt = e->type;
    if (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
        ctx->current_func->value_table[v] && ctx->current_func->value_table[v]->type)
        vt = ctx->current_func->value_table[v]->type;
    /* Whoever uses the value treats it by the expression's kind, as it
     * would the expression lowered in place: this decides only what an
     * early return does with it while it waits. */
    bool owned = e->type && (type_is_rc_like(e->type)
                                 ? rc_expr_transfers_ownership(e)
                                 : (!iron_hir_expr_is_place(e) &&
                                    e->kind != IRON_HIR_EXPR_STRING_LIT &&
                                    (type_needs_drop(e->type, ctx->program) ||
                                     resource_destroy_helper(ctx, e->type, &(const Iron_Type *){NULL}))));
    /* The value as stored must be what the drop is given. */
    if (owned && vt != e->type && !iron_type_equals(vt, e->type)) {
        try_unsupported(ctx, e->span);
        return;
    }
    try_wait(ctx, e, v, vt, owned, true, e->span);
}

/* Drop what waits and the statement's temporaries, then return `ret_slot`
 * as a `return` statement at this point would. */
static void try_emit_return(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId ret_slot, Iron_Type *ret_type,
                            Iron_Span span) {
    for (ptrdiff_t i = arrlen(ctx->try_hoists); i-- > 0;) {
        TryHoist *h = &ctx->try_hoists[i];
        if (!h->owned || h->used || h->slot == IRON_LIR_VALUE_INVALID) continue;
        if (type_is_rc_like(h->type)) {
            IronLIR_ValueId hv = iron_lir_load(ctx->current_func, ctx->current_block,
                                               h->slot, h->type, span)->id;
            emit_rc_release_for_type(ctx, h->type, hv, span);
        } else {
            emit_owned_drop(ctx, h->slot, h->type, span);
        }
    }
    for (ptrdiff_t i = arrlen(ctx->statement_temps); i-- > 0;)
        finish_statement_temp(ctx, ctx->statement_temps[i], span);
    for (ptrdiff_t i = arrlen(ctx->try_carried); i-- > 0;)
        finish_statement_temp(ctx, ctx->try_carried[i], span);
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_Block *exit_block = new_block(ctx, make_label(ctx, "try_return"));
    ctx->moved_slot = IRON_LIR_VALUE_INVALID;
    emit_defer_cleanup(ctx, exit_block, span);
    switch_block(ctx, exit_block);
    if (!block_is_terminated(ctx->current_block)) {
        IronLIR_ValueId rv = iron_lir_load(ctx->current_func, ctx->current_block,
                                           ret_slot, ret_type, span)->id;
        iron_lir_return(ctx->current_func, ctx->current_block, rv, false, ret_type, span);
    }
}

static int try_variant_index(const Iron_Type *t, const char *name) {
    const Iron_EnumDecl *ed = t && t->kind == IRON_TYPE_ENUM ? t->enu.decl : NULL;
    for (int i = 0; ed && i < ed->variant_count; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
        if (ev && ev->name && strcmp(ev->name, name) == 0) return i;
    }
    return -1;
}

/* Evaluate `try operand`: the value of the Ok waits; on an Err the
 * function returns it. Every `try` inside the operand was evaluated
 * before (try_walk), so lowering the operand here leaves nothing behind
 * that this does not know. */
static void try_eval(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    Iron_Span span = e->span;
    IronHIR_Expr *op = e->try_expr.operand;
    Iron_Type *rt = op ? op->type : NULL;                 /* Result[T, E] */
    Iron_Type *ft = ctx->current_func->return_type;       /* Result[U, E] */
    int ok_i = try_variant_index(rt, "Ok"), err_i = try_variant_index(rt, "Err");
    int ret_err_i = try_variant_index(ft, "Err");
    if (ok_i < 0 || err_i < 0 || ret_err_i < 0 || !rt->enu.variant_payload_types ||
        !rt->enu.variant_payload_types[err_i] ||
        enum_has_boxed_payload(rt) || enum_has_boxed_payload(ft)) {
        try_unsupported(ctx, span);
        return;
    }
    Iron_Type *err_t = rt->enu.variant_payload_types[err_i][0];
    Iron_Type *ok_t = e->type && e->type->kind != IRON_TYPE_VOID ? e->type : NULL;
    if (!err_t) { try_unsupported(ctx, span); return; }

    IronLIR_ValueId rv = lower_expr(ctx, op);
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    /* A Result read from a place is copied: the place keeps its own, and
     * the value and the error leave the copy. */
    rv = copy_for_new_owner(ctx, op, rv, rt, span);
    IronLIR_ValueId subj = emit_alloca_in_entry(ctx, rt, "__try_subj", span);
    iron_lir_store(ctx->current_func, ctx->current_block, subj, rv, span);
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    IronLIR_ValueId loaded = iron_lir_load(ctx->current_func, ctx->current_block, subj, rt, span)->id;
    IronLIR_ValueId tag = iron_lir_get_field(ctx->current_func, ctx->current_block,
                                             loaded, "tag", int_type, span)->id;
    IronLIR_Block *err_b = new_block(ctx, make_label(ctx, "try_err"));
    IronLIR_Block *ok_b = new_block(ctx, make_label(ctx, "try_ok"));
    int64_t *case_values = NULL;
    IronLIR_BlockId *case_blocks = NULL;
    arrput(case_values, enum_variant_runtime_value(rt, err_i));
    arrput(case_blocks, err_b->id);
    iron_lir_switch(ctx->current_func, ctx->current_block, tag, ok_b->id,
                    case_values, case_blocks, 1, span);
    arrfree(case_values);
    arrfree(case_blocks);

    /* Err: the error moves out of the operand into the function's result. */
    switch_block(ctx, err_b);
    {
        IronLIR_ValueId el = iron_lir_load(ctx->current_func, ctx->current_block, subj, rt, span)->id;
        IronLIR_ValueId ev = iron_lir_get_field(ctx->current_func, ctx->current_block, el,
                                                "data.Err._0", err_t, span)->id;
        IronLIR_ValueId vals[2];
        vals[0] = iron_lir_const_int(ctx->current_func, ctx->current_block,
                                     enum_variant_runtime_value(ft, ret_err_i), int_type, span)->id;
        vals[1] = ev;
        IronLIR_ValueId res = iron_lir_construct(ctx->current_func, ctx->current_block,
                                                 ft, vals, 2, span)->id;
        IronLIR_ValueId ret_slot = emit_alloca_in_entry(ctx, ft, "__try_ret", span);
        iron_lir_store(ctx->current_func, ctx->current_block, ret_slot, res, span);
        try_emit_return(ctx, ret_slot, ft, span);
    }

    /* Ok: the value moves out of the operand and waits for its user. */
    switch_block(ctx, ok_b);
    IronLIR_ValueId ov = IRON_LIR_VALUE_INVALID;
    if (ok_t) {
        IronLIR_ValueId ol = iron_lir_load(ctx->current_func, ctx->current_block, subj, rt, span)->id;
        ov = iron_lir_get_field(ctx->current_func, ctx->current_block, ol,
                                "data.Ok._0", ok_t, span)->id;
    }
    bool owned = ok_t && (type_is_rc_like(ok_t) || type_needs_drop(ok_t, ctx->program) ||
                          resource_destroy_helper(ctx, ok_t, &(const Iron_Type *){NULL}));
    try_wait(ctx, e, ov, ok_t, owned, true, span);
}

/* Evaluate now, in the order of the program, what `e` evaluates up to and
 * including its last `try`; with `whole`, everything of `e` that runs
 * code. */
static bool type_view_needed(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid);

/* How often `e` names the binding `vid`. */
static int try_names(IronHIR_Expr *e, IronHIR_VarId vid, int depth) {
    if (!e || depth > 256) return 2;
    if (e->kind == IRON_HIR_EXPR_IDENT) return e->ident.var_id == vid ? 1 : 0;
    bool ordered;
    IronHIR_Expr **ops = try_operands(e, &ordered);
    int n = 0;
    for (int i = 0; i < (int)arrlen(ops) && n < 2; i++) n += try_names(ops[i], vid, depth + 1);
    arrfree(ops);
    return n > 2 ? 2 : n;
}

/* `e` runs no code and is read where it is used, after the `try`s to its
 * right. Program order (manual 7.5.1) holds when it reads the same value
 * there: a literal, a binding that nothing but a statement naming it can
 * change and that the rest of the statement does not name, or a value
 * built from such parts. A field or an element can be reached through a
 * handle or a pointer the tried call does not name, as for a value match
 * (E0399), so it is not one. */
static bool try_stable(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e) return true;
    if (depth > 64) return false;
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_INT_LIT: case IRON_HIR_EXPR_FLOAT_LIT: case IRON_HIR_EXPR_STRING_LIT:
    case IRON_HIR_EXPR_BOOL_LIT: case IRON_HIR_EXPR_NULL_LIT: case IRON_HIR_EXPR_FUNC_REF:
        return true;
    case IRON_HIR_EXPR_IDENT: {
        IronHIR_VarId vid = e->ident.var_id;
        if (vid == IRON_HIR_VAR_INVALID) {
            const IronHIR_Global *g = find_module_global(ctx, e->ident.name);
            return g && !g->is_mutable;
        }
        if ((ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
        if (type_view_needed(ctx, vid)) return false;
        if (!ctx->hir->name_table[vid].is_mutable) return true;
        return ctx->try_root && try_names(ctx->try_root, vid, 0) == 1;
    }
    default: break;
    }
    if (iron_hir_expr_is_place(e)) return false;
    bool ordered;
    IronHIR_Expr **ops = try_operands(e, &ordered);
    bool stable = ordered && arrlen(ops) > 0;
    for (int i = 0; i < (int)arrlen(ops) && stable; i++) stable = try_stable(ctx, ops[i], depth + 1);
    arrfree(ops);
    return stable;
}

static void try_walk_operand(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, bool whole, bool as_place);

static void try_walk(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, bool whole) {
    try_walk_operand(ctx, e, whole, false);
}

/* `as_place`: the expression is a receiver, an indexed list or the object
 * of a field read, which is a place, read when the call or the read runs. */
static void try_walk_operand(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, bool whole, bool as_place) {
    if (!e || !ctx->current_block || block_is_terminated(ctx->current_block)) return;
    bool has = expr_has_try(e);
    if (!has && !whole) return;
    if (e->kind == IRON_HIR_EXPR_TRY) {
        try_walk(ctx, e->try_expr.operand, false);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) try_eval(ctx, e);
        return;
    }
    if (has && try_is_short_circuit(e)) {
        try_hoist_value(ctx, e);   /* each side is a region of its own */
        return;
    }
    bool place = iron_hir_expr_is_place(e);
    /* A part of a temporary is read where it lies once the temporary waits
     * in its slot: nothing else can name the temporary, so the part is the
     * same after the `try`. A receiver, an indexed list and the object of a
     * field read are such places, as they are without a `try`, and so is a
     * value that has one owner, which could only wait as a second one: its
     * `drop` block ran twice (#2819). */
    bool in_temp = !place && (as_place || type_is_never_copied(e->type)) &&
                   place_temp_root(ctx, e) != NULL;
    /* A part of the object behind a handle a call made is a place once the
     * handle waits (#2579): where a place is read when the operation runs
     * (a receiver, an indexed list), only the handle is evaluated now.
     * Anywhere else the value read now is a copy that waits, and one that
     * cannot be copied is refused as the same part of a named handle is:
     * the tried expression may change the object. */
    bool behind = !place && !in_temp && place_temp_handle(e) != NULL;
    if (!has) {
        OperandScan scan = { IRON_HIR_VAR_INVALID, false, false, ctx, false, false };
        operand_scan(e, &scan, 0);
        if (!scan.runs) {
            bool scalar = e->type && (e->type->kind == IRON_TYPE_BOOL || iron_type_is_numeric(e->type));
            if (try_stable(ctx, e, 0)) return;
            if (scalar && place) {
                /* A number or a Bool read from a place is copied in order. */
                IronLIR_ValueId v = lower_expr(ctx, e);
                if (ctx->current_block && !block_is_terminated(ctx->current_block))
                    try_wait(ctx, e, v, e->type, false, false, e->span);
            } else if (scalar) {
                /* Arithmetic over places: its value is taken in order. */
                try_hoist_value(ctx, e);
            } else if (!as_place) {
                /* A string, a list or an object that could change before
                 * it is read: refused rather than read out of order. */
                try_order_error(ctx, e->span);
            }
            return;
        }
        if (behind && !as_place && type_is_never_copied(e->type)) {
            try_order_error(ctx, e->span);
            return;
        }
        if (!place && !in_temp && !(behind && as_place)) {
            try_hoist_value(ctx, e);
            return;
        }
        /* A read through a list, a table or a pointer: what it evaluates
         * on the way runs now, the read itself where it is used. */
    }
    bool ordered;
    IronHIR_Expr **ops = try_operands(e, &ordered);
    int n = (int)arrlen(ops), last = -1;
    for (int i = 0; i < n; i++)
        if (expr_has_try(ops[i])) last = i;
    if (!ordered) {
        try_unsupported(ctx, e->span);
    } else {
        for (int i = 0; i < n; i++) {
            bool object = i == 0 &&
                          (e->kind == IRON_HIR_EXPR_METHOD_CALL || e->kind == IRON_HIR_EXPR_FIELD_ACCESS ||
                           e->kind == IRON_HIR_EXPR_INDEX || e->kind == IRON_HIR_EXPR_SLICE ||
                           (e->kind == IRON_HIR_EXPR_CALL && e->call.callee == ops[0]));
            try_walk_operand(ctx, ops[i], whole || i < last, object);
        }
        if (whole && has && !place && !in_temp && !(behind && as_place) && ctx->current_block &&
            !block_is_terminated(ctx->current_block)) {
            if (behind && type_is_never_copied(e->type)) try_order_error(ctx, e->span);
            else try_hoist_value(ctx, e);
        }
    }
    arrfree(ops);
}

/* The values evaluated ahead since `mark` have been used by now. */
static void try_region_end(HIR_to_LIR_Ctx *ctx, ptrdiff_t mark, Iron_Span span) {
    bool live = ctx->current_block && !block_is_terminated(ctx->current_block);
    for (ptrdiff_t i = mark; i < arrlen(ctx->try_hoists); i++)
        if (live && ctx->try_hoists[i].required && !ctx->try_hoists[i].used) {
            try_unsupported(ctx, ctx->try_hoists[i].expr ? ctx->try_hoists[i].expr->span : span);
            break;
        }
    if (mark < arrlen(ctx->try_hoists)) arrsetlen(ctx->try_hoists, mark);
}

/* Lower `e` as a region of its own: one side of an `and` / `or`. */
static IronLIR_ValueId lower_expr_region(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    if (!ctx->hir->try_count || !expr_has_try(e)) return lower_expr(ctx, e);
    ptrdiff_t mark = arrlen(ctx->try_hoists);
    IronHIR_Expr *outer_root = ctx->try_root;
    ctx->try_root = e;
    try_walk(ctx, e, false);
    ctx->try_root = outer_root;
    IronLIR_ValueId v = IRON_LIR_VALUE_INVALID;
    if (ctx->current_block && !block_is_terminated(ctx->current_block)) v = lower_expr(ctx, e);
    try_region_end(ctx, mark, e->span);
    return v;
}

/* The expression of `stmt` that is evaluated once, first, when the
 * statement starts. */
static IronHIR_Expr *try_stmt_root(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt) {
    switch ((int)stmt->kind) {
    case IRON_HIR_STMT_LET:    return stmt->let.init;
    case IRON_HIR_STMT_RETURN: return stmt->return_stmt.value;
    case IRON_HIR_STMT_EXPR:   return stmt->expr_stmt.expr;
    case IRON_HIR_STMT_IF:     return stmt->if_else.condition;
    case IRON_HIR_STMT_ASSIGN: {
        /* The target is found after the value here; one that runs code
         * would run it after the `try`. */
        OperandScan scan = { IRON_HIR_VAR_INVALID, false, false, ctx, false, false };
        if (expr_has_try(stmt->assign.value)) operand_scan(stmt->assign.target, &scan, 0);
        if (scan.runs) { try_unsupported(ctx, stmt->span); return NULL; }
        return stmt->assign.value;
    }
    case IRON_HIR_STMT_MATCH:
    case IRON_HIR_STMT_FOR: {
        IronHIR_Expr *e = stmt->kind == IRON_HIR_STMT_MATCH ? stmt->match_stmt.scrutinee
                                                            : stmt->for_loop.iterable;
        /* A loan kept for the arms or the body belongs to their scope. */
        if (expr_has_try(e) && iron_hir_scope_map_loans(e)) { try_unsupported(ctx, stmt->span); return NULL; }
        return e;
    }
    default: return NULL;
    }
}

/* ── The views a round makes of parts of its variable (#2505) ────────────
 * The variable of a `for` loop over interface values is no value of its
 * own for the round: once a method has changed the element where it lies
 * the variable is given the element again (#2218, #2327), and a round that
 * runs under a method of its element reads the element itself (#2473). A
 * view is two words and keeps nothing, so one made of a String or of a
 * list in the variable (`x.tag.bytes()`, `x.pts.view()`, a function that
 * returns a view of such an argument) pointed into what the element owned
 * at that moment, and the next change in place released it under the view:
 * a default build read freed memory, whatever the route of the change (a
 * statement of the method the round runs under, a function, a function
 * value). With the checker on such a program is E0377.
 *
 * So the call that makes such a view keeps what it is given, from the very
 * value it is given, until the round ends: `$view_keep(slot, value)` right
 * before the call, the String retained and the buffer of a list pinned
 * (iron_view_keep_string, iron_view_keep_list), and `$view_unkeep(slot)`
 * on every way out of the round. A view that is read after its String was
 * replaced reads the text it was made of; a list that is replaced, or
 * grows out of its buffer, under a view made in the round stops the
 * program at the pin, as it does under the variable of a loop over
 * objects (keep_for_round).
 *
 * The round a place belongs to: the variable itself, or a binding that
 * views it (the binding of an arm of a type match, of a pattern), read
 * through fields, elements and conversions. A binding with a value of its
 * own (`val y = x`) owns what a view of it points into. */
static bool view_keep_source_type(const Iron_Type *t);
static bool view_keep_builder_receiver(const IronHIR_Expr *call);
static struct ViewRound *view_keep_round_of(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    if (ctx->view_rounds_open == 0) return NULL;
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) {
            ptrdiff_t ri = e->ident.var_id != IRON_HIR_VAR_INVALID
                         ? hmgeti(ctx->view_keep_rounds, e->ident.var_id) : -1;
            struct ViewRound *vr = ri >= 0 ? &ctx->view_rounds[ctx->view_keep_rounds[ri].value - 1] : NULL;
            if (vr && vr->open && vr->func == ctx->current_func) return vr;
            /* What a lambda or a task captured is the enclosing function's. */
            return ctx->view_round_func && var_is_capture(ctx, e->ident.var_id)
                       ? &ctx->view_rounds[ctx->view_round_func - 1] : NULL;
        }
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->type && e->type->kind == IRON_TYPE_VIEW &&
                 (e->kind == IRON_HIR_EXPR_METHOD_CALL || e->kind == IRON_HIR_EXPR_CALL)) {
            /* A view: what it was made of (`x.names.view()`, a slice of
             * one, a function that returns a view of its argument). An
             * element read out of it is a part of the variable as well
             * (`v[0].bytes()`, `g[0].view()`). */
            const IronHIR_Expr *from = NULL;
            int n = 0;
            if (e->kind == IRON_HIR_EXPR_METHOD_CALL) {
                const IronHIR_Expr *o = e->method_call.object;
                if (o && o->type && (view_keep_source_type(o->type) || o->type->kind == IRON_TYPE_VIEW ||
                                     o->type->kind == IRON_TYPE_ARRAY || view_keep_builder_receiver(e))) {
                    from = o;
                    n++;
                }
            }
            int argc = e->kind == IRON_HIR_EXPR_METHOD_CALL ? e->method_call.arg_count : e->call.arg_count;
            IronHIR_Expr **argv = e->kind == IRON_HIR_EXPR_METHOD_CALL ? e->method_call.args : e->call.args;
            for (int i = 0; i < argc; i++) {
                const IronHIR_Expr *a = argv[i];
                if (a && a->type && (view_keep_source_type(a->type) || a->type->kind == IRON_TYPE_VIEW)) {
                    from = a;
                    n++;
                }
            }
            if (n != 1) return NULL;
            e = from;
        }
        else break;
    }
    return NULL;
}

/* The binding of an arm of a match, or the subject a match was lent, where
 * no round has it yet: the views of the builders in it are kept until the
 * scope of the binding ends (#3091). Opened after the holds of the binding
 * are taken, so it ends before them: what they parked is released then. */
static void view_round_open_binding(HIR_to_LIR_Ctx *ctx, const IronHIR_Stmt *let) {
    ptrdiff_t ri = hmgeti(ctx->view_keep_rounds, let->let.var_id);
    if (ri >= 0 && ctx->view_rounds[ctx->view_keep_rounds[ri].value - 1].open) return;
    if (ctx->defer_depth <= 0 || !iron_type_reaches_builder(let->let.type)) return;
    hmput(ctx->view_keep_rounds, let->let.var_id, view_round_open(ctx, true, false));
}

/* The views of the builders in what a function was lent are kept in the
 * function (#3091): a parameter, `self`, and what the body of a lambda or
 * of a task captured. Such a builder lies where the caller has it (behind a
 * list of the operand, a `Box`, a handle, or it is the operand itself), and
 * may be changed there by what the function runs. The caller cannot tell a
 * change that is unsafe from one that is not: only a view that is still to
 * be read makes it one, and the function that makes the view knows. */
static void view_round_open_func(HIR_to_LIR_Ctx *ctx, const IronHIR_Func *func) {
    ctx->view_round_func = 0;
    for (int p = 0; p < func->param_count; p++) {
        if (!iron_type_reaches_builder(func->params[p].type)) continue;
        if (!ctx->view_round_func) ctx->view_round_func = view_round_open(ctx, true, false);
        hmput(ctx->view_keep_rounds, func->params[p].var_id, ctx->view_round_func);
    }
    for (int c = 0; c < ctx->cur_capture_count && !ctx->view_round_func; c++)
        if (!ctx->cur_captures[c].type || iron_type_reaches_builder(ctx->cur_captures[c].type))
            ctx->view_round_func = view_round_open(ctx, true, false);
}

/* `$view_unkeep(slot)` at the end of `blk`: an end of the keeps of `vr`. */
static void view_round_end(HIR_to_LIR_Ctx *ctx, struct ViewRound *vr, IronLIR_Block *blk, Iron_Span span) {
    IronLIR_Instr *uref = iron_lir_func_ref(vr->func, blk, "$view_unkeep", NULL, span);
    if (!uref) return;
    IronLIR_ValueId uargs[1] = { vr->head };
    IronLIR_Instr *end = iron_lir_call(vr->func, blk, NULL, uref->id, uargs, 1, NULL, span);
    /* The slot is given by its address: it holds a pointer, whatever
     * values the function is seen to store in it (value_range.c). */
    if (end) end->call.self_by_addr = true;
    (void)ctx;
}

/* The first view of the round: its slot, emptied once when the function
 * is entered (every way out of a round leaves it empty), and the end on
 * each way out of the round that was lowered before this view. A round
 * that makes no such view has none of this, and its function is the code
 * it was before. */
static void view_round_begin(HIR_to_LIR_Ctx *ctx, struct ViewRound *vr, Iron_Span span) {
    IronLIR_Func *fn = ctx->current_func;
    IronLIR_Block *entry = ctx->entry_block;
    Iron_Type *slot_type = iron_type_make_primitive(IRON_TYPE_INT);
    vr->head = emit_alloca_in_entry(ctx, slot_type, "__view_keeps", span);
    IronLIR_Instr *none = iron_lir_const_int(fn, entry, 0, slot_type, span);
    IronLIR_Instr *init = iron_lir_store(fn, entry, vr->head, none->id, span);
    /* First in the entry block: the view may be made in that block. */
    IronLIR_Instr *first[3] = { fn->value_table[vr->head], none, init };
    for (int k = 2; k >= 0; k--) {
        for (int i = entry->instr_count - 1; i >= 0; i--) {
            if (entry->instrs[i] != first[k]) continue;
            arrdel(entry->instrs, i);
            arrins(entry->instrs, 0, first[k]);
            break;
        }
    }
    for (ptrdiff_t p = 0; p < arrlen(vr->pending); p++) {
        struct ViewRoundEnd *pe = &vr->pending[p];
        int at = 0;
        if (pe->after) {
            at = -1;
            for (int i = 0; i < pe->blk->instr_count; i++)
                if (pe->blk->instrs[i] == pe->after) { at = i + 1; break; }
        }
        int from = pe->blk->instr_count;
        if (at < 0) { vr->broken = true; continue; }
        view_round_end(ctx, vr, pe->blk, pe->span);
        if (pe->blk->instr_count != from + 2) { vr->broken = true; continue; }
        IronLIR_Instr *call = arrpop(pe->blk->instrs);
        IronLIR_Instr *ref = arrpop(pe->blk->instrs);
        arrins(pe->blk->instrs, at, ref);
        arrins(pe->blk->instrs, at + 1, call);
    }
    arrfree(vr->pending);
    vr->pending = NULL;
}

static bool view_keep_source_type(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_STRING || type_is_owned_list(t));
}

/* A builder is a source as the receiver of the method that makes a view
 * of its buffer (`x.out.bytes()`, #2883): adding to it moves that buffer
 * and finish() gives it away. As an argument it is none: no function
 * returns a view of a builder parameter (E0369), so `f(x.out, x.tag)`
 * returns a view of the String. */
static bool view_keep_builder_receiver(const IronHIR_Expr *call) {
    const IronHIR_Expr *o = call && call->kind == IRON_HIR_EXPR_METHOD_CALL ? call->method_call.object : NULL;
    return o && o->type && o->type->kind == IRON_TYPE_OBJECT && type_is_builder(o->type);
}

/* `expr` was lowered to `result`. Where it is a call that makes a view of
 * a String or a list in the variable of a round, the keep goes in before
 * the call instruction, on the value the call is given. */
static void view_keep_note(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr, IronLIR_ValueId result) {
    if (ctx->view_rounds_open == 0 || !expr || !expr->type || expr->type->kind != IRON_TYPE_VIEW)
        return;
    struct ViewRound *round = NULL;
    if (expr->kind == IRON_HIR_EXPR_METHOD_CALL) {
        IronHIR_Expr *o = expr->method_call.object;
        if (o && (view_keep_source_type(o->type) || view_keep_builder_receiver(expr)))
            round = view_keep_round_of(ctx, o);
        for (int i = 0; !round && i < expr->method_call.arg_count; i++) {
            IronHIR_Expr *a = expr->method_call.args[i];
            if (a && view_keep_source_type(a->type)) round = view_keep_round_of(ctx, a);
        }
    } else if (expr->kind == IRON_HIR_EXPR_CALL) {
        for (int i = 0; !round && i < expr->call.arg_count; i++) {
            IronHIR_Expr *a = expr->call.args[i];
            if (a && view_keep_source_type(a->type)) round = view_keep_round_of(ctx, a);
        }
    }
    if (!round || !ctx->current_block || block_is_terminated(ctx->current_block)) return;
    if (round->only_builders && !view_keep_builder_receiver(expr)) return;
    IronLIR_Func *fn = ctx->current_func;
    /* The call, and the one String or list it is given (a function that
     * returns a view has one such parameter, E0369). */
    IronLIR_Instr *call = result != IRON_LIR_VALUE_INVALID &&
                          (ptrdiff_t)result < arrlen(fn->value_table) ? fn->value_table[result] : NULL;
    IronLIR_Block *at = NULL;
    int pos = -1;
    IronLIR_ValueId given = IRON_LIR_VALUE_INVALID;
    bool of_builder = view_keep_builder_receiver(expr);
    if (call && call->kind == IRON_LIR_CALL) {
        int sources = 0;
        for (int i = 0; i < call->call.arg_count; i++) {
            IronLIR_ValueId a = call->call.args[i];
            IronLIR_Instr *ai = a != IRON_LIR_VALUE_INVALID && (ptrdiff_t)a < arrlen(fn->value_table)
                              ? fn->value_table[a] : NULL;
            /* (A parameter has no instruction: its values are the first.) */
            const Iron_Type *at_type = ai ? ai->type
                                     : a >= 1 && a <= (IronLIR_ValueId)fn->param_count ? fn->params[a - 1].type
                                                                                       : NULL;
            if (at_type && (view_keep_source_type(at_type) ||
                            (of_builder && at_type->kind == IRON_TYPE_OBJECT && type_is_builder(at_type)))) {
                given = a;
                sources++;
            }
        }
        if (sources != 1) given = IRON_LIR_VALUE_INVALID;
        for (int b = fn->block_count - 1; given != IRON_LIR_VALUE_INVALID && b >= 0 && !at; b--) {
            IronLIR_Block *blk = fn->blocks[b];
            for (int i = blk->instr_count - 1; i >= 0; i--)
                if (blk->instrs[i] == call) { at = blk; pos = i; break; }
        }
    }
    Iron_Span span = expr->span;
    if (round->head == IRON_LIR_VALUE_INVALID) {
        view_round_begin(ctx, round, span);
        /* The call may have been in the entry block, or in a block that
         * was given an end: where it is now. */
        at = NULL;
        for (int b = fn->block_count - 1; given != IRON_LIR_VALUE_INVALID && b >= 0 && !at; b--) {
            IronLIR_Block *blk = fn->blocks[b];
            for (int i = blk->instr_count - 1; i >= 0; i--)
                if (blk->instrs[i] == call) { at = blk; pos = i; break; }
        }
    }
    if (round->broken) at = NULL;
    IronLIR_Block *cur = ctx->current_block;
    int from = cur->instr_count;
    IronLIR_Instr *ref = iron_lir_func_ref(fn, cur, "$view_keep", NULL, span);
    if (!ref) return;
    /* A keep that cannot be placed is written with one operand, and the
     * emitter fails the build there: a view without its keep is a read of
     * freed memory. */
    IronLIR_ValueId args[2] = { round->head, given };
    IronLIR_Instr *keep = iron_lir_call(fn, cur, NULL, ref->id, args, at ? 2 : 1, NULL, span);
    /* The slot is given by its address: it holds a pointer, whatever
     * values the function is seen to store in it (value_range.c). */
    if (keep) keep->call.self_by_addr = true;
    if (!keep || !at || cur->instr_count != from + 2) return;
    /* Before the call: both instructions move up to where it is. After it
     * where it is `spare(n)`, which may move the buffer itself: the view is
     * of the buffer it leaves (view_keeps_settle finds the call there). */
    if (of_builder && expr->type->view.is_mut) pos++;
    (void)arrpop(cur->instrs);
    (void)arrpop(cur->instrs);
    cur->instr_count -= 2;
    arrins(at->instrs, pos, ref);
    arrins(at->instrs, pos + 1, keep);
    at->instr_count += 2;
    round->sites++;
}

/* The keeps of a round end with the round, and before that where no view
 * made in it is read any more: a list that is changed after the last read
 * of its view is no stop (`val v = x.pts.view()`, `sum(v)`, then a call
 * that grows the list, which every mode accepts). After each statement of
 * a block of the round an end is offered, `$view_unkeep(slot, slot)`, and
 * iron_lir_prune_view_keeps takes out the offers under which a view made
 * in the round, or a view made of one, may still be read. An end
 * offered inside an expression (after an operation on a view), or in the
 * arms of a match whose subject may be read out of a view (the bindings
 * of its patterns may point into the subject), is held to more: an
 * operand read out of a view may be waiting for its operation. */
static void view_keep_offer(HIR_to_LIR_Ctx *ctx, Iron_Span span, bool in_expr) {
    if ((!in_expr && ctx->view_keep_no_offer > 0) || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return;
    /* In the arms of a match whose subject may be read out of a view the
     * bindings of the patterns may point into the subject: every end
     * offered there is held to what an end inside an expression is. */
    if (ctx->view_keep_match_hold > 0) in_expr = true;
    for (ptrdiff_t i = 0; i < arrlen(ctx->view_rounds); i++) {
        struct ViewRound *ro = &ctx->view_rounds[i];
        if (!ro->open || ro->func != ctx->current_func || ro->sites == 0) continue;
        IronLIR_Instr *uref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                "$view_unkeep", NULL, span);
        if (!uref) return;
        /* An offer inside an expression is written with the slot three
         * times: it is held to more (view_keeps_settle). */
        IronLIR_ValueId uargs[3] = { ro->head, ro->head, ro->head };
        IronLIR_Instr *end = iron_lir_call(ctx->current_func, ctx->current_block, NULL, uref->id,
                                           uargs, in_expr ? 3 : 2, NULL, span);
        if (end) end->call.self_by_addr = true;
    }
}

/* Whether `stmt` is a match whose subject is read out of a view: an
 * element of one, or a part of such an element. */
static bool view_keep_match_of_view(const IronHIR_Stmt *stmt) {
    if (!stmt || stmt->kind != IRON_HIR_STMT_MATCH) return false;
    const IronHIR_Expr *e = stmt->match_stmt.scrutinee;
    /* A number or a Bool has no part a pattern could bind. */
    if (e && e->type && (e->type->kind == IRON_TYPE_BOOL || iron_type_is_numeric(e->type)))
        return false;
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->type && e->type->kind == IRON_TYPE_VIEW) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else return e->kind != IRON_HIR_EXPR_IDENT;     /* not a place: taken to be one */
    }
    return true;
}

/* A statement of a block, and the offer after it. */
static void lower_stmt_offering(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt) {
    if (ctx->view_rounds_open == 0) {
        lower_stmt(ctx, stmt);
        return;
    }
    bool held = view_keep_match_of_view(stmt);
    if (held) ctx->view_keep_match_hold++;
    lower_stmt(ctx, stmt);
    if (held) ctx->view_keep_match_hold--;
    if (ctx->current_block) view_keep_offer(ctx, stmt->span, false);
}

/* Whether `expr` is an operation on a view that gives something else: a
 * call or a method that is given one, an element read out of one. After
 * it an end is offered too, so that a view read in a condition, or in one
 * operand of a statement, is not kept while the rest of the statement
 * runs (`if sum(x.pts.view()) > 0 { grow() }`, which every mode accepts
 * and which reads nothing of the view after the sum). */
static bool view_keep_reads_view(const IronHIR_Expr *expr) {
    if (!expr || !expr->type || expr->type->kind == IRON_TYPE_VIEW) return false;
    if (expr->kind == IRON_HIR_EXPR_METHOD_CALL) {
        const IronHIR_Expr *o = expr->method_call.object;
        if (o && o->type && o->type->kind == IRON_TYPE_VIEW) return true;
        for (int i = 0; i < expr->method_call.arg_count; i++) {
            const IronHIR_Expr *a = expr->method_call.args[i];
            if (a && a->type && a->type->kind == IRON_TYPE_VIEW) return true;
        }
    } else if (expr->kind == IRON_HIR_EXPR_CALL) {
        for (int i = 0; i < expr->call.arg_count; i++) {
            const IronHIR_Expr *a = expr->call.args[i];
            if (a && a->type && a->type->kind == IRON_TYPE_VIEW) return true;
        }
    } else if (expr->kind == IRON_HIR_EXPR_INDEX) {
        const IronHIR_Expr *o = expr->index.array;
        return o && o->type && o->type->kind == IRON_TYPE_VIEW;
    }
    return false;
}

/* ── The handle a view operand was read through (#2982) ──────────────────
 * A view is a pointer and a length and retains nothing. `show(gx.items.view(),
 * f)` with `gx` a `shared` handle reads the handle, takes the address of the
 * list in the object and lets the handle go: when `f` gave `gx` another
 * handle the object ended and `show` read the list of a freed object. A
 * handle that is itself the operand is retained for the operation (#1522),
 * and a program the checker does not check must not read freed memory
 * either (manual 6.9.7).
 *
 * So the handle a view was read through, the nearest one on the way to what
 * the view is of, is retained where the view is made and released when the
 * operation on the view is done. That is the first expression around the
 * view whose value is its own (a number, the result of a call): one that
 * gives another view, or a value that is read where the list keeps it (an
 * element of the view), hands the keep on. What is left ends with the
 * statement. A view through a handle cannot be bound to a name (E0370), so
 * no view outlives the statement it is made in.
 *
 * Nothing is kept where the handle is a binding of this function that
 * nothing can assign or move out of, and one an expression made is kept by
 * the statement already. A keep under which nothing may change a place is
 * taken out again (iron_lir_prune_view_handles). It keeps the object, not
 * the buffer of the list: a list that is changed where it is (`push`,
 * `clear`) moves or ends its buffer all the same. */

/* The nearest handle on the way to the place `e`, NULL when there is none:
 * the place lies in a binding, behind a pointer or in an element of a view
 * (what that view was read through is kept where it was made). */
static IronHIR_Expr *view_source_handle(IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->type && (e->type->kind == IRON_TYPE_RC || type_is_nullable_rc(e->type))) return e;
        if (e->type && (e->type->kind == IRON_TYPE_VIEW || e->type->kind == IRON_TYPE_PTR)) return NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (iron_hir_expr_is_borrowed_elem(e)) e = e->method_call.object;
        else return NULL;
    }
    return NULL;
}

/* A `val` or a parameter taken by value of this function: it holds its
 * handle until the function is done, whatever runs meanwhile. */
static bool view_handle_is_held(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *h) {
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    if (h->kind != IRON_HIR_EXPR_IDENT || !place_is_private(ctx, h, &root)) return false;
    return !ctx->hir->name_table[root].is_mutable && !ctx->hir->name_table[root].is_taken;
}

/* ── The arena a view operand lies in (#3157) ──────────────────────────────
 * The elements of an array of fixed size and of a bounded vector, and the
 * bytes of a short String, lie in the bytes of the value they are a field of.
 * When that value is in an arena, `show(d.three, a)` with a `show` that resets
 * the arena read the value the arena handed the memory to next: the view
 * knows no generation, so no check stopped it. A value given where the
 * parameter is no view is copied for the call, and a receiver or a `var`
 * argument has its generation pinned.
 *
 * So the memory the view lies in is kept, from where the view is made until
 * the operation on it is done, as the handle of #2982 is and by the same
 * rules: `$arena_keep(handle)` gives a token and `$arena_unkeep(token)` takes
 * it. An arena that is reset, restored or ended meanwhile goes on in other
 * memory (iron_arena_rt.c), and the view reads what it was given.
 *
 * Asked of the nearest heap or arena binding or pointer on the way to what
 * the view is of. Only the generation says at run time whether it points into
 * an arena; for any other storage the keep is a test of two words. */
static bool view_source_in_cell(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_STRING ||
                 (t->kind == IRON_TYPE_ARRAY && (t->array.size >= 0 || t->array.is_bounded)));
}

static bool type_is_ptr_like(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_PTR ||
                 (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
                  t->nullable.inner->kind == IRON_TYPE_PTR));
}

/* The value the nearest such handle on the way to the place `e` was read as,
 * INVALID when there is none: the place is in a binding of its own, in a
 * list or behind a `shared` handle. */
static IronLIR_ValueId view_source_cell(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    if (!e || !view_source_in_cell(e->type)) return IRON_LIR_VALUE_INVALID;
    for (int guard = 0; e && guard < 256; guard++) {
        ptrdiff_t ri = hmgeti(ctx->view_handle_reads, (const IronHIR_Expr *)e);
        bool rc = e->type && (e->type->kind == IRON_TYPE_RC || type_is_nullable_rc(e->type));
        if (rc || (e->type && e->type->kind == IRON_TYPE_VIEW)) break;
        if (ri >= 0)
            return ctx->view_handle_reads[ri].value.func == ctx->current_func
                       ? ctx->view_handle_reads[ri].value.value : IRON_LIR_VALUE_INVALID;
        if (type_is_ptr_like(e->type)) break;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (iron_hir_expr_is_borrowed_elem(e)) e = e->method_call.object;
        else break;
        /* An element of a growable list or of a map lies in its buffer. */
        const Iron_Type *t = e ? e->type : NULL;
        if (t && ((t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded))) break;
    }
    return IRON_LIR_VALUE_INVALID;
}

static void view_cell_keep_source(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *source, Iron_Span span) {
    IronLIR_ValueId hv = view_source_cell(ctx, source);
    if (hv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return;
    const IronLIR_Instr *def = hv < (IronLIR_ValueId)arrlen(ctx->current_func->value_table)
                                   ? ctx->current_func->value_table[hv] : NULL;
    if (def && def->kind == IRON_LIR_HEAP_ALLOC) return;
    IronLIR_Block *blk = ctx->current_block;
    int id = ++ctx->view_handle_keeps, from = blk->instr_count;
    Iron_Type *token_t = iron_type_make_ptr(ctx->lir_arena,
                                            iron_type_make_primitive(IRON_TYPE_UINT8), true);
    IronLIR_ValueId token = intr_call(ctx, "$arena_keep", NULL, &hv, 1, token_t, false, span);
    for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->view_handle = id;
    StatementTemp temp = { token, NULL, IRON_LIR_VALUE_INVALID, id };
    arrput(ctx->statement_temps, temp);
}

static void view_handle_keep_source(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *source, Iron_Span span) {
    IronHIR_Expr *h = view_source_handle(source);
    if (!h) view_cell_keep_source(ctx, source, span);
    if (!h || view_handle_is_held(ctx, h)) return;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    ptrdiff_t ri = hmgeti(ctx->view_handle_reads, (const IronHIR_Expr *)h);
    IronLIR_ValueId hv = ri >= 0 && ctx->view_handle_reads[ri].value.func == ctx->current_func
                         ? ctx->view_handle_reads[ri].value.value : IRON_LIR_VALUE_INVALID;
    /* One the statement owns, a call result or a read out of a temporary. */
    if (rc_expr_transfers_ownership(h) && !iron_hir_expr_is_borrowed_elem(h)) return;
    if (hv == IRON_LIR_VALUE_INVALID) hv = lower_expr(ctx, h);
    if (hv == IRON_LIR_VALUE_INVALID || !ctx->current_block || block_is_terminated(ctx->current_block))
        return;
    IronLIR_Block *blk = ctx->current_block;
    int id = ++ctx->view_handle_keeps, from = blk->instr_count;
    emit_rc_retain_for_type(ctx, h->type, hv, span);
    for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->view_handle = id;
    StatementTemp temp = { hv, h->type, IRON_LIR_VALUE_INVALID, id };
    arrput(ctx->statement_temps, temp);
}

/* `expr` of a view type was lowered: keep the handles that what it is made
 * of was read through. A view it is made of has its own keep. */
static void view_handle_keep(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr) {
    IronHIR_Expr **args = NULL;
    int argc = 0;
    if (expr->kind == IRON_HIR_EXPR_METHOD_CALL) {
        view_handle_keep_source(ctx, expr->method_call.object, expr->span);
        args = expr->method_call.args;
        argc = expr->method_call.arg_count;
    } else if (expr->kind == IRON_HIR_EXPR_CALL) {
        args = expr->call.args;
        argc = expr->call.arg_count;
    } else if (expr->kind == IRON_HIR_EXPR_SLICE) {
        view_handle_keep_source(ctx, expr->slice.array, expr->span);
    }
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] ? args[i]->type : NULL;
        /* A number or a Bool is a copy: no view is of it. */
        if (!t || t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t)) continue;
        view_handle_keep_source(ctx, args[i], expr->span);
    }
}

/* Whether the value of `expr` is its own: nothing in it is read out of a
 * view that was an operand of it. */
static bool view_handles_done(const IronHIR_Expr *expr) {
    const Iron_Type *t = expr->type;
    if (!t || t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t)) return true;
    if (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_FUNC ||
        (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner && t->nullable.inner->kind == IRON_TYPE_PTR))
        return false;
    if (expr->kind == IRON_HIR_EXPR_METHOD_CALL) {
        /* `get` lends the element. */
        return !(expr->method_call.method && strncmp(expr->method_call.method, "get", 3) == 0 &&
                 !(expr->method_call.object && expr->method_call.object->type &&
                   expr->method_call.object->type->kind == IRON_TYPE_OBJECT &&
                   !iron_hir_map_get_lends(expr)));
    }
    return expr->kind == IRON_HIR_EXPR_CALL || expr->kind == IRON_HIR_EXPR_INTERP_STRING ||
           expr->kind == IRON_HIR_EXPR_CONSTRUCT || expr->kind == IRON_HIR_EXPR_BINOP;
}

/* End the keeps of handles made since `first`. */
static void view_handles_end(HIR_to_LIR_Ctx *ctx, ptrdiff_t first, Iron_Span span) {
    for (ptrdiff_t i = arrlen(ctx->statement_temps); i-- > first;) {
        StatementTemp temp = ctx->statement_temps[i];
        if (temp.view_handle == 0) continue;
        arrdel(ctx->statement_temps, i);
        finish_statement_temp(ctx, temp, span);
    }
}

static IronLIR_ValueId lower_expr_once(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr);
static IronLIR_ValueId lower_expr(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr) {
    /* An index of the target of an assignment, kept for the second
     * reading of the target (asked_indexes). */
    for (int i = 0; i < ctx->asked_indexes.count; i++) {
        if (ctx->asked_indexes.expr[i] != expr) continue;
        if (ctx->asked_indexes.replay) return ctx->asked_indexes.value[i];
        struct AskedIndexes mine = ctx->asked_indexes;
        ctx->asked_indexes.count = 0;
        IronLIR_ValueId v = lower_expr_once(ctx, expr);
        ctx->asked_indexes = mine;
        /* (lowered a second time by the store itself: not one value) */
        ctx->asked_indexes.value[i] = ctx->asked_indexes.value[i] == IRON_LIR_VALUE_INVALID
                                      ? v : ASKED_INDEX_TWICE;
        return v;
    }
    return lower_expr_once(ctx, expr);
}

static IronLIR_ValueId lower_expr_once(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *expr) {
    /* A value evaluated ahead of its statement (try_walk). */
    for (ptrdiff_t i = arrlen(ctx->try_hoists); i-- > 0;) {
        TryHoist *h = &ctx->try_hoists[i];
        if (h->expr != expr) continue;
        if (h->used && h->required) try_unsupported(ctx, expr->span);
        h->used = true;
        if (h->slot == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return IRON_LIR_VALUE_INVALID;
        return iron_lir_load(ctx->current_func, ctx->current_block, h->slot, h->type,
                             expr->span)->id;
    }
    /* The receiver of a method is a place: one behind a handle that an
     * expression made is reached through that handle (#2029). */
    PlaceHandle recv_handle = { NULL, NULL, IRON_LIR_VALUE_INVALID, NULL };
    if (expr && expr->kind == IRON_HIR_EXPR_METHOD_CALL) {
        /* So is one in the bytes of a temporary (#2655), for a method of
         * the program or the library: an operation lowering wrote
         * (`$expect`, `$take`, `$copy`) reads its receiver as the value
         * it is. */
        bool written = !expr->method_call.method || expr->method_call.method[0] == '$';
        recv_handle = place_root_begin(ctx, expr->method_call.object,
                                       expr->method_call.scoped_loan, true,
                                       written ? PLACE_TEMP_NONE : PLACE_TEMP_STATEMENT,
                                       expr->span);
    }
    /* A value read through several steps off a temporary (`make().one.f.n`,
     * `mkf()[1].tok.n`) is read where it lies in the temporary, which is
     * kept until the statement ends, and the reader owns a copy of that
     * value alone. Step by step, each part on the way was copied out of
     * the temporary before it, `nocopy` parts included, and dropped again
     * (#2655). A list that is read off a temporary moves out of it and
     * keeps the lowering it has. */
    bool part_read = false;
    if (expr && !recv_handle.at &&
        (expr->kind == IRON_HIR_EXPR_FIELD_ACCESS || expr->kind == IRON_HIR_EXPR_INDEX) &&
        expr->type && !type_is_owned_list(expr->type) && place_has_two_steps(expr)) {
        recv_handle = temp_place_read(ctx, expr, true, expr->span);
        part_read = recv_handle.at != NULL;
    }
    /* A list read through several steps off a temporary
     * (`make().one.items`, `mkf()[1].tok.buf`) moves out of where it lies
     * in the temporary, which is left with an empty list to drop: lists
     * are never duplicated (take_from_owned_temp does the same for a
     * field of the temporary itself). */
    if (expr && !recv_handle.at && expr->type && type_is_owned_list(expr->type) &&
        (expr->kind == IRON_HIR_EXPR_FIELD_ACCESS || expr->kind == IRON_HIR_EXPR_INDEX)) {
        bool field = expr->kind == IRON_HIR_EXPR_FIELD_ACCESS;
        IronHIR_Expr *base = field ? expr->field_access.object : expr->index.array;
        Iron_TypeKind bk = base && base->type ? base->type->kind : IRON_TYPE_ERROR;
        bool in_bytes = field ? bk == IRON_TYPE_OBJECT
                              : bk == IRON_TYPE_ARRAY && !type_is_owned_list(base->type);
        PlaceHandle from = { NULL, NULL, IRON_LIR_VALUE_INVALID, NULL };
        if (in_bytes) from = temp_place_read(ctx, base, false, expr->span);
        if (from.at) {
            IronLIR_ValueId bv = lower_expr(ctx, base);
            IronLIR_ValueId lv = IRON_LIR_VALUE_INVALID;
            if (bv != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                !block_is_terminated(ctx->current_block)) {
                IronLIR_ValueId idx = field ? IRON_LIR_VALUE_INVALID
                                            : lower_expr(ctx, expr->index.index);
                if (field || (idx != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                              !block_is_terminated(ctx->current_block))) {
                    lv = field
                        ? iron_lir_get_field(ctx->current_func, ctx->current_block, bv,
                                             expr->field_access.field, expr->type, expr->span)->id
                        : iron_lir_get_index(ctx->current_func, ctx->current_block, bv, idx,
                                             expr->type, expr->span)->id;
                    IronLIR_ValueId empty =
                        iron_lir_array_lit(ctx->current_func, ctx->current_block,
                                           expr->type->array.elem, NULL, 0, expr->type,
                                           expr->span)->id;
                    if (field)
                        iron_lir_set_field(ctx->current_func, ctx->current_block, bv,
                                           expr->field_access.field, empty, expr->span);
                    else
                        iron_lir_set_index(ctx->current_func, ctx->current_block, bv, idx,
                                           empty, expr->span);
                }
            }
            place_handle_end(from);
            place_temp_done(ctx, from, expr->span);
            return lv;
        }
    }
    /* A list of the object behind a handle a call made (`get().items`,
     * `get().one.items`) stays where the object has it: the reader gets
     * the list `copy()` makes of it, and nothing else on the way is
     * copied (#2579). */
    if (expr && !recv_handle.at && expr->type && type_is_owned_list(expr->type) &&
        (expr->kind == IRON_HIR_EXPR_FIELD_ACCESS || expr->kind == IRON_HIR_EXPR_INDEX) &&
        place_temp_handle(expr)) {
        PlaceHandle from = temp_place_read(ctx, expr, true, expr->span);
        if (from.at) {
            IronHIR_Expr *copy = iron_hir_expr_method_call(ctx->hir, expr, "copy", NULL, 0,
                                                           expr->type, expr->span);
            IronLIR_ValueId lv = lower_expr(ctx, copy);
            place_handle_end(from);
            place_temp_done(ctx, from, expr->span);
            return lv;
        }
    }
    ptrdiff_t first = arrlen(ctx->statement_temps);
    /* What a view is made of is read where the caller keeps it. */
    bool view_expr = expr && expr->type && expr->type->kind == IRON_TYPE_VIEW;
    if (view_expr) ctx->source_ctx++;
    if (view_expr) ctx->view_exprs++;
    ctx->view_keep_no_offer++;
    long view_reads_before = ctx->view_keep_reads;
    IronLIR_ValueId result = lower_expr_inner(ctx, expr);
    ctx->view_keep_no_offer--;
    if (view_expr) ctx->source_ctx--;
    if (view_expr) ctx->view_exprs--;
    IronLIR_GenSource cell_source;
    bool cell_capture = ctx->view_exprs > 0 && expr && expr->kind == IRON_HIR_EXPR_IDENT &&
                        captured_heap_handle(ctx, expr->ident.var_id) &&
                        hmgeti(ctx->var_alloca_map, expr->ident.var_id) >= 0;
    if (ctx->view_exprs > 0 && result != IRON_LIR_VALUE_INVALID && expr && expr->type &&
        (expr->type->kind == IRON_TYPE_RC || type_is_nullable_rc(expr->type) || cell_capture ||
         type_is_ptr_like(expr->type) || fat_handle_value_source(ctx, result, &cell_source))) {
        struct ViewHandleValue read = { ctx->current_func, result };
        /* (A captured heap or arena binding is read through its entry of
         * the environment, which is the handle: the slot stands for it.) */
        if (cell_capture && !type_is_ptr_like(expr->type) && expr->type->kind != IRON_TYPE_RC &&
            !type_is_nullable_rc(expr->type))
            read.value = hmget(ctx->var_alloca_map, expr->ident.var_id);
        hmput(ctx->view_handle_reads, (const IronHIR_Expr *)expr, read);
    }
    view_keep_note(ctx, expr, result);
    if (view_expr) view_handle_keep(ctx, expr);
    place_handle_end(recv_handle);
    if (ctx->view_rounds_open > 0 && expr) {
        /* After an operation on a view, and after each read or call made
         * of what it gave (`v[0].pts[0]`, `v[0].tag.len()`). */
        bool reads = view_keep_reads_view(expr);
        bool part = ctx->view_keep_reads != view_reads_before && expr->type &&
                    expr->type->kind != IRON_TYPE_VIEW &&
                    (expr->kind == IRON_HIR_EXPR_FIELD_ACCESS || expr->kind == IRON_HIR_EXPR_INDEX ||
                     expr->kind == IRON_HIR_EXPR_CALL || expr->kind == IRON_HIR_EXPR_METHOD_CALL);
        if (reads) ctx->view_keep_reads++;
        if (reads || part) view_keep_offer(ctx, expr->span, true);
    }
    if (part_read) result = own_part_read(ctx, result, expr->type, expr->span);
    if (recv_handle.at) place_temp_done(ctx, recv_handle, expr->span);
    if (arrlen(ctx->statement_temps) > first && expr && view_handles_done(expr))
        view_handles_end(ctx, first, expr->span);
    if (part_read) return result;
    if (arrlen(ctx->statement_temps) <= first || !expr || !expr->type) return result;
    bool copy = expr->kind == IRON_HIR_EXPR_METHOD_CALL && expr->method_call.method &&
                strcmp(expr->method_call.method, "$copy") == 0;
    if (copy || expr->type->kind == IRON_TYPE_BOOL || iron_type_is_numeric(expr->type)) {
        for (ptrdiff_t i = arrlen(ctx->statement_temps); i-- > first;) {
            StatementTemp temp = ctx->statement_temps[i];
            if (temp.type) continue;
            arrdel(ctx->statement_temps, i);
            finish_statement_temp(ctx, temp, expr->span);
        }
    }
    return result;
}

/* ── Emit defer cleanup blocks ───────────────────────────────────────────── */
static void emit_defer_cleanup(HIR_to_LIR_Ctx *ctx, IronLIR_Block *after_block,
                                Iron_Span span) {
    /* Emit deferred bodies in LIFO order into cleanup blocks.
     * Each cleanup block handles one defer body and jumps to the next. */
    if (!ctx->defer_stacks || ctx->defer_depth == 0) {
        /* No defers — jump directly to after_block */
        if (!block_is_terminated(ctx->current_block)) {
            iron_lir_jump(ctx->current_func, ctx->current_block, after_block->id, span);
        }
        return;
    }

    /* Walk the defer stack in LIFO order (innermost scope first) */
    IronLIR_Block *entry_block   = ctx->current_block; /* block to jump from */
    IronLIR_Block *cleanup_entry = NULL;
    IronLIR_Block *prev_cleanup  = NULL;

    for (int d = ctx->defer_depth - 1; d >= 0; d--) {
        IronHIR_Block **defer_list = ctx->defer_stacks[d];
        int n = (int)arrlen(defer_list);
        for (int i = n - 1; i >= 0; i--) {
            IronHIR_Block *defer_body = defer_list[i];
            IronLIR_Block *cleanup_blk = new_block(ctx, make_label(ctx, "defer_cleanup"));
            if (!cleanup_entry) cleanup_entry = cleanup_blk;

            if (prev_cleanup && !block_is_terminated(prev_cleanup)) {
                iron_lir_jump(ctx->current_func, prev_cleanup, cleanup_blk->id, span);
            }

            switch_block(ctx, cleanup_blk);
            /* Lower the body in a scope of its own, as emit_scope_defers
             * does: a defer inside it otherwise appended to defer_list,
             * reallocating it under this loop (heap use after free). */
            push_defer_scope(ctx);
            int body_depth = ctx->defer_depth;
            lower_block_stmts(ctx, defer_body);
            emit_scope_defers(ctx, body_depth - 1, span);
            pop_defer_scope(ctx);
            prev_cleanup = ctx->current_block;
        }
        /* Phase 24 DROP-01 (Plan 24-02): emit drop calls for this scope depth
         * AFTER defer-free bodies at the same depth (DROP-DEFER-04 ordering).
         * Drop entries are emitted in the LAST cleanup block for this depth, or
         * directly in the entry block chain if no defer blocks exist. */
        if (ctx->drop_stacks && d < (int)arrlen(ctx->drop_stacks) &&
            arrlen(ctx->drop_stacks[d]) > 0) {
            IronLIR_Block *drop_blk = new_block(ctx, make_label(ctx, "drop_cleanup"));
            if (!cleanup_entry) cleanup_entry = drop_blk;
            IronLIR_Block *prev_blk = prev_cleanup ? prev_cleanup : entry_block;
            if (prev_blk && !block_is_terminated(prev_blk)) {
                iron_lir_jump(ctx->current_func, prev_blk, drop_blk->id, span);
            }
            switch_block(ctx, drop_blk);
            emit_drop_entries_at_depth(ctx, d, span);
            prev_cleanup = ctx->current_block;
        }
    }

    /* Final cleanup block jumps to after_block */
    if (prev_cleanup && !block_is_terminated(prev_cleanup)) {
        iron_lir_jump(ctx->current_func, prev_cleanup, after_block->id, span);
    }

    /* Connect entry block to cleanup chain entry (or directly to after_block
     * if no defers were actually present despite depth > 0) */
    if (cleanup_entry) {
        if (!block_is_terminated(entry_block)) {
            iron_lir_jump(ctx->current_func, entry_block, cleanup_entry->id, span);
        }
    } else {
        /* No cleanup blocks created — jump directly to after_block */
        if (!block_is_terminated(entry_block)) {
            iron_lir_jump(ctx->current_func, entry_block, after_block->id, span);
        }
        /* Ensure current_block is set correctly for the caller */
        ctx->current_block = entry_block;
    }
}

/* ── Pass 1: Statement lowering ──────────────────────────────────────────── */

/* 2026-07 remediation (ARENA-10 arena-OOM panic name): when a LET binds the
 * result of an Arena ctor stub call (Iron_arena_new / synchronized, LIR names
 * arena_new / arena_synchronized, mangled with the Iron_ prefix at emit), record the
 * binding name on the CALL instruction. The emit CALL arm then stores it
 * into the runtime handle (`_vN->name = "<binding>"`; iron_arena_rt_new
 * already stores + forwards a name — see iron_arena_rt.h:78/91) so
 * iron_panic_arena_oom reports `arena "<binding>"`. A `heap Arena.new(...)`
 * init arrives wrapped in HEAP_ALLOC — unwrap one level to reach the CALL. */
static void tag_arena_ctor_binding(HIR_to_LIR_Ctx *ctx,
                                   IronLIR_ValueId init_val,
                                   IronHIR_VarId vid) {
    if (!ctx || !ctx->current_func || init_val == IRON_LIR_VALUE_INVALID) return;
    IronLIR_Func *fn = ctx->current_func;
    if (init_val >= (IronLIR_ValueId)arrlen(fn->value_table)) return;
    IronLIR_Instr *def = fn->value_table[init_val];
    if (!def) return;
    if (def->kind == IRON_LIR_HEAP_ALLOC) {
        IronLIR_ValueId inner = def->heap_alloc.inner_val;
        if (inner == IRON_LIR_VALUE_INVALID ||
            inner >= (IronLIR_ValueId)arrlen(fn->value_table)) return;
        def = fn->value_table[inner];
        if (!def) return;
    }
    if (def->kind != IRON_LIR_CALL) return;
    IronLIR_ValueId fp = def->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID ||
        fp >= (IronLIR_ValueId)arrlen(fn->value_table)) return;
    IronLIR_Instr *fref = fn->value_table[fp];
    if (!fref || fref->kind != IRON_LIR_FUNC_REF ||
        !fref->func_ref.func_name) return;
    const char *fname = fref->func_ref.func_name;
    if (strcmp(fname, "arena_new") != 0 &&
        strcmp(fname, "arena_synchronized") != 0) return;
    const char *bname = iron_hir_var_name(ctx->hir, vid);
    if (!bname || !bname[0]) return;
    def->call.arena_binding_name = bname;
}

/* A place that evaluating again does nothing but read: a binding, a field
 * of one, an element at a constant or a binding. */
static bool match_place_reads_only(const IronHIR_Expr *e) {
    for (int depth = 0; e && depth < 32; depth++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const IronHIR_Expr *ix = e->index.index;
            if (!ix || (ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT))
                return false;
            e = e->index.array;
        } else {
            return false;
        }
    }
    return false;
}

static bool match_growable_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded;
}

/* The list a `for` loop reads when its iterable is a view of a list made
 * where the loop starts: `xs` for `xs.view()`, `xs.view_mut()` and
 * `xs.view_mut().as_view()`; else the iterable itself. Such a view is the
 * buffer and the count of the list as they are when the loop starts, which
 * is what a loop over the list takes, so the two loops read the same
 * elements. Lowered as a loop over the view, the loop pinned nothing and
 * had no place for the element its variable is a copy of: the list could
 * grow or lose elements under it with no stop at run time, and nothing the
 * generated code does to keep the variable of a loop over a list (the pin,
 * the hold of the element, the keep for the round) was done (#2357).
 * A slice of such a view made there as well (`xs.view().slice(a, b)`) is
 * the same list read from `a` to `b`: the bounds are given in `from` and
 * `to`, and the loop checks them against the count of the list as the
 * slice does and then runs over the list from the one to the other. Only
 * where the bounds do nothing but read (`header_slice`, which
 * iron_for_header_slice decided on the source), so that the list is as
 * the view found it when the loop pins it; one slice, not a slice of a
 * slice.
 * Not a list of interface values, which is stored by implementor and is
 * read in another order by its own loop; not an array of fixed size or a
 * bounded vector, which a loop copies and a view reads in place. A view
 * that is not made in the loop header (a binding, a parameter, the result
 * of a call) names no list here and is read as a view. */
static IronHIR_Expr *for_view_list(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *iterable, bool header_slice,
                                   IronHIR_Expr **from, IronHIR_Expr **to) {
    IronHIR_Expr *e = iterable;
    IronHIR_Expr *lo = NULL, *hi = NULL;
    *from = *to = NULL;
    for (int depth = 0; depth < 8 && e && e->kind == IRON_HIR_EXPR_METHOD_CALL &&
                        e->method_call.intrinsic == IRON_INTR_VIEW_AS_READ &&
                        e->method_call.arg_count == 0; depth++)
        e = e->method_call.object;
    if (e && e->kind == IRON_HIR_EXPR_METHOD_CALL &&
        e->method_call.intrinsic == IRON_INTR_VIEW_SLICE && e->method_call.arg_count == 2) {
        lo = e->method_call.args[0];
        hi = e->method_call.args[1];
        if (!header_slice || !lo || !hi) return iterable;
        e = e->method_call.object;
        for (int depth = 0; depth < 8 && e && e->kind == IRON_HIR_EXPR_METHOD_CALL &&
                            e->method_call.intrinsic == IRON_INTR_VIEW_AS_READ &&
                            e->method_call.arg_count == 0; depth++)
            e = e->method_call.object;
    }
    if (!e || e->kind != IRON_HIR_EXPR_METHOD_CALL || e->method_call.arg_count != 0 ||
        (e->method_call.intrinsic != IRON_INTR_LIST_VIEW &&
         e->method_call.intrinsic != IRON_INTR_LIST_VIEW_MUT))
        return iterable;
    IronHIR_Expr *list = e->method_call.object;
    const Iron_Type *lt = list ? list->type : NULL;
    if (!match_growable_list(lt) || !lt->array.elem ||
        lt->array.elem->kind == IRON_TYPE_INTERFACE)
        return iterable;
    const Iron_Type *vt = iterable->type;
    if (!vt || vt->kind != IRON_TYPE_VIEW || !iron_type_equals(vt->view.elem, lt->array.elem))
        return iterable;
    /* A `heap` list (`val h = heap [1, 2]`, also in an arena) has the type
     * of the list and is a handle to it: a view of it reads through the
     * handle, a loop over it does not build. Only a binding holds one: the
     * value of the allocation, the slot of a `var` (typed as a pointer),
     * or a `val` that copied the handle out of such a slot. */
    if (list->kind == IRON_HIR_EXPR_IDENT) {
        IronHIR_VarId id = list->ident.var_id;
        ptrdiff_t vi = hmgeti(ctx->val_binding_map, id);
        ptrdiff_t ai = hmgeti(ctx->var_alloca_map, id);
        IronLIR_ValueId value = ai >= 0 ? ctx->var_alloca_map[ai].value
                              : vi >= 0 ? ctx->val_binding_map[vi].value
                              : IRON_LIR_VALUE_INVALID;
        IronLIR_Instr *def = value != IRON_LIR_VALUE_INVALID &&
                             (ptrdiff_t)value < arrlen(ctx->current_func->value_table)
                             ? ctx->current_func->value_table[value] : NULL;
        const Iron_Type *storage = def && def->kind == IRON_LIR_ALLOCA ? def->alloca.alloc_type
                                 : def ? def->type : NULL;
        if (def && (def->kind == IRON_LIR_HEAP_ALLOC || def->kind == IRON_LIR_ARENA_ALLOC ||
                    def->kind == IRON_LIR_RC_ALLOC ||
                    !storage || storage->kind != IRON_TYPE_ARRAY))
            return iterable;
        if (def && def->kind == IRON_LIR_LOAD) {
            IronLIR_ValueId slot = def->load.ptr;
            IronLIR_Instr *a = slot != IRON_LIR_VALUE_INVALID &&
                               (ptrdiff_t)slot < arrlen(ctx->current_func->value_table)
                               ? ctx->current_func->value_table[slot] : NULL;
            if (!a || a->kind != IRON_LIR_ALLOCA || !a->alloca.alloc_type ||
                a->alloca.alloc_type->kind != IRON_TYPE_ARRAY)
                return iterable;
        }
    }
    *from = lo;
    *to = hi;
    return list;
}

/* The growable lists the subject of a match is read out of: `xs` for
 * `xs[i]`, `xs.get(i)` and `xs[i].state`, both lists for `gs[i].rows[k]`.
 * Innermost first; at most `max`. A list that is not a place to read
 * again (the result of a call, an element at a computed index) is left
 * out: a temporary belongs to the match, and the rest is not pinned. */
static int match_subject_lists(IronHIR_Expr *e, IronHIR_Expr **out, int max) {
    int n = 0;
    for (int depth = 0; e && depth < 32 && n < max; depth++) {
        IronHIR_Expr *list = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_CAST) {
            e = e->cast.value;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            list = e->index.array;
            e = list;
        } else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e)) {
            list = e->method_call.object;
            e = list;
        } else {
            break;
        }
        if (list && match_growable_list(list->type) && match_place_reads_only(list)) out[n++] = list;
    }
    return n;
}

/* Does this arm of a match bind a payload it views where the subject
 * keeps it (the `borrows` bindings lowered as views below)? */
static bool match_arm_views_payload(const IronHIR_MatchArm *arm) {
    const IronHIR_Block *body = arm->body;
    for (int k = 0; body && k < body->stmt_count; k++) {
        const IronHIR_Stmt *st = body->stmts[k];
        if (!st || st->kind != IRON_HIR_STMT_LET || !st->let.borrows) continue;
        Iron_Type *t = st->let.type;
        if (iron_type_pattern_views_payload(t) ||
            (t && t->kind == IRON_TYPE_ENUM && enum_has_boxed_payload(t)))
            return true;
    }
    return false;
}

/* Whether the subject of a match is held while an arm that views its
 * payload runs (#1994). The arm reads the payload where the subject keeps
 * it, so a release of the subject under the arm (an assignment through
 * another handle or pointer, through a `var` parameter given the same
 * variable, by a function value, of an object the subject lies in) would
 * free what the arm reads. The place is held for the arm instead
 * (iron_match_hold): a release there parks the value until the arm ends.
 *
 * Not held, each a fact of the source alone:
 *   - a subject that is no place (a call's result: the match owns it);
 *   - a private place (place_is_private): only a statement of this
 *     function that names the binding can change it, and reading the
 *     payload after such a statement is E0377 on every build;
 *   - a part of a view (a binding of an outer arm) reached through no
 *     handle or pointer: it lies in the place the view was read out of,
 *     and the hold of that place covers it. A `for` variable is a view of
 *     an element that nothing holds: the callers ask about that element
 *     (for_element_place, #2136). The variable itself, when it is asked
 *     about, is one of a loop that has no element to name
 *     (for_element_note) or whose element has no one address and is
 *     not held by its entry either (operand_keep_place), and is left
 *     alone as before. A part of such a variable that lies in a list of
 *     the element (`x.items[0]` in a loop over a view or an array) is no
 *     part of the bytes that were copied: it lies in the buffer of that
 *     list, at one address whoever names it, and is held there (#2653). */
static bool match_subject_needs_hold(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *subject) {
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    if (!subject || !iron_hir_expr_is_place(subject)) return false;
    if (place_is_private(ctx, subject, &root)) return false;
    const IronHIR_Expr *e = subject;
    bool in_list = false;       /* in the buffer of a list on the way */
    for (int guard = 0; e && guard < 256; guard++) {
        const IronHIR_Expr *base = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return true;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            base = e->index.array;
            if (!base || !base->type || base->type->kind != IRON_TYPE_ARRAY) return true;
            if (match_growable_list(base->type)) in_list = true;
        } else {
            break;
        }
        e = base;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return true;
    IronHIR_VarId vid = e->ident.var_id;
    if (vid == IRON_HIR_VAR_INVALID) return true;
    if (hmgeti(ctx->loop_vars, vid) >= 0) return in_list;
    return hmgeti(ctx->view_vars, vid) < 0;
}

/* The subject of a match as the place it names, for its hold: `xs.get(i)`
 * of a list hands the element out by value, so the hold would name a
 * temporary; `xs[i]` is the same element with an address. Written again
 * only where evaluating it again does nothing but read (the list is a
 * place, the index a constant or a binding). The subject itself when it
 * has no such step, NULL when one cannot be written (a computed index,
 * what a map lends): that subject is not held. */
static IronHIR_Expr *match_hold_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 32) return NULL;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *inner = match_hold_place(ctx, e->field_access.object, depth + 1);
        if (!inner) return NULL;
        if (inner == e->field_access.object) return e;
        return iron_hir_expr_field_access(ctx->hir, inner, e->field_access.field, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *inner = match_hold_place(ctx, e->index.array, depth + 1);
        if (!inner) return NULL;
        if (inner == e->index.array) return e;
        const IronHIR_Expr *ix = e->index.index;
        if (!ix || (ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT)) return NULL;
        return iron_hir_expr_index(ctx->hir, inner, e->index.index, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e)) {
        IronHIR_Expr *list = e->method_call.object;
        IronHIR_Expr *ix = e->method_call.arg_count == 1 ? e->method_call.args[0] : NULL;
        if (!list || !list->type || list->type->kind != IRON_TYPE_ARRAY ||
            !e->method_call.method || !ix)
            return NULL;
        bool unchecked = strcmp(e->method_call.method, "get_unchecked") == 0;
        if (!unchecked && strcmp(e->method_call.method, "get") != 0) return NULL;
        /* The list may itself be read with `get` (`gs.get(i).rows.get(k)`):
         * the place is written with an index at each step. */
        IronHIR_Expr *inner = match_hold_place(ctx, list, depth + 1);
        if (!inner) return NULL;
        /* `get_unchecked` is lowered to the element where it is, like an
         * index: the subject names its own place. */
        if (unchecked && inner == list) return e;
        if ((ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT) ||
            !match_place_reads_only(inner))
            return NULL;
        if (unchecked) {
            IronHIR_Expr *copy = iron_hir_expr_method_call(ctx->hir, inner, e->method_call.method,
                                                           e->method_call.args, 1, e->type, e->span);
            *copy = *e;
            copy->method_call.object = inner;
            return copy;
        }
        return iron_hir_expr_index(ctx->hir, inner, ix, e->type, e->span);
    }
    return e;
}

/* Is `e` a `get` or a `get_unchecked` of a list (not what a map lends)? */
static bool match_list_get(const IronHIR_Expr *e) {
    return e && e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e) &&
           !iron_hir_map_get_lends(e) && e->method_call.object && e->method_call.object->type &&
           e->method_call.object->type->kind == IRON_TYPE_ARRAY && e->method_call.method &&
           (strcmp(e->method_call.method, "get") == 0 ||
            strcmp(e->method_call.method, "get_unchecked") == 0) &&
           e->method_call.arg_count == 1 && e->method_call.args[0];
}

static bool match_index_is_simple(const IronHIR_Expr *ix) {
    return ix && (ix->kind == IRON_HIR_EXPR_INT_LIT || ix->kind == IRON_HIR_EXPR_IDENT);
}

/* Whether the place of the subject of a match has to be written a second
 * time with an index that is computed: a `get` at a computed index
 * (`xs.get(i + 1)`, whose hold is taken on `xs[i + 1]`), or a computed
 * index below another step into a list (`gs[f()].rows[0]`,
 * `gs[f()].rows.get(0)`), whose list `gs[f()].rows` is evaluated again to
 * be pinned and, under a `get`, to be held. The index would run twice. A
 * computed index at the last step alone (`xs[i + 1]`) is not such a
 * subject: its list is named without it, and its place is the subject
 * itself. */
static bool match_subject_computes_inner_index(const IronHIR_Expr *e) {
    bool above = false;
    for (int depth = 0; e && depth < 32; depth++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            bool list = e->index.array && e->index.array->type &&
                        e->index.array->type->kind == IRON_TYPE_ARRAY;
            if (list && above && !match_index_is_simple(e->index.index)) return true;
            above = above || list;
            e = e->index.array;
        } else if (match_list_get(e)) {
            if (!match_index_is_simple(e->method_call.args[0])) return true;
            above = true;
            e = e->method_call.object;
        } else break;
    }
    return false;
}

/* The value of the index `ix`, evaluated here, as a binding of its own;
 * NULL when the block ended. */
static IronHIR_Expr *match_index_binding(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *ix) {
    IronLIR_ValueId iv = lower_expr(ctx, ix);
    if (iv == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return NULL;
    IronHIR_VarId at = iron_hir_alloc_var(ctx->hir, "__match_at", ix->type, false);
    hmput(ctx->val_binding_map, at, iv);
    return iron_hir_expr_ident(ctx->hir, at, iron_hir_var_name(ctx->hir, at), ix->type, ix->span);
}

/* The subject `e` of a match with every computed index of a list on the
 * way to it evaluated here, once, into a binding of its own, and the
 * subject written with that binding (#2020). `xs.get(i + 1)` hands the
 * element out by value, so the hold of the subject is taken on `xs[i + 1]`
 * (match_hold_place), which must not run the index a second time: with a
 * binding for the index it is the same element, read again without
 * running anything. The list of `gs[f()].rows[0]` is pinned for the arm
 * (match_subject_lists), which reads `gs[f()].rows` again: with a binding
 * it is a place that only reads, and without one it was not pinned. The
 * indexes are evaluated innermost first, as they are in the subject; the lists between them are read after them, where
 * the subject is evaluated. NULL when the block ended while an index was
 * evaluated. The nodes of the subject are not changed: an arm names its
 * payload by the subject as written (match_scrut_expr). */
static IronHIR_Expr *match_subject_index_once(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 32) return e;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *inner = match_subject_index_once(ctx, e->field_access.object, depth + 1);
        if (!inner) return NULL;
        if (inner == e->field_access.object) return e;
        return iron_hir_expr_field_access(ctx->hir, inner, e->field_access.field, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *inner = match_subject_index_once(ctx, e->index.array, depth + 1);
        if (!inner) return NULL;
        IronHIR_Expr *ix = e->index.index;
        bool list = e->index.array && e->index.array->type &&
                    e->index.array->type->kind == IRON_TYPE_ARRAY;
        if (inner == e->index.array && (!list || !ix || match_index_is_simple(ix))) return e;
        if (list && ix && !match_index_is_simple(ix) && !(ix = match_index_binding(ctx, ix)))
            return NULL;
        IronHIR_Expr *copy = iron_hir_expr_index(ctx->hir, inner, ix, e->type, e->span);
        *copy = *e;
        copy->index.array = inner;
        copy->index.index = ix;
        return copy;
    }
    if (!match_list_get(e)) return e;
    IronHIR_Expr *inner = match_subject_index_once(ctx, e->method_call.object, depth + 1);
    if (!inner) return NULL;
    IronHIR_Expr *ix = e->method_call.args[0];
    if (inner == e->method_call.object && match_index_is_simple(ix)) return e;
    if (!match_index_is_simple(ix) && !(ix = match_index_binding(ctx, ix))) return NULL;
    IronHIR_Expr **args = (IronHIR_Expr **)iron_arena_alloc(ctx->lir_arena, sizeof(IronHIR_Expr *),
                                                           _Alignof(IronHIR_Expr *));
    if (!args) iron_oom_abort("hir_to_lir.c:match_subject_index_once");
    args[0] = ix;
    IronHIR_Expr *copy = iron_hir_expr_method_call(ctx->hir, inner, e->method_call.method, args, 1,
                                                   e->type, e->span);
    *copy = *e;
    copy->method_call.object = inner;
    copy->method_call.args = args;
    return copy;
}

/* Whether an arm of a type match on the local binding `vid` needs a view
 * of its own (#2019). The arm's binding is the subject itself, read as the
 * type the arm names. A subject that code the arm cannot see into can
 * replace (a `var` parameter, which may be given the same variable as
 * another one; a variable a closure writes, in the function that declares
 * it and in a closure that captured it; a binding whose address is taken)
 * would be read as the old type after the replacement. Each a fact of the
 * source alone, none of the checker's result. A subject that only a
 * statement of this function that names it can replace needs no view:
 * reading the binding after such a statement is E0377 on every build. */
static bool type_view_needed(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid) {
    if (vid == IRON_HIR_VAR_INVALID || (ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
    return hmgeti(ctx->var_param_ids, vid) >= 0 || ctx->hir->name_table[vid].is_boxed ||
           ctx->hir->name_table[vid].needs_storage || var_is_capture(ctx, vid);
}

/* Whether a loop over the list, of a type `[I, unordered]`, reads its
 * elements by position (#2286). Such a list has no positions under its own
 * name (E0329), and its loop was always written one implementor after
 * another, from the counts of the list value it took. The same list can
 * have an `[I]` name as well: a list given to such a parameter, or an `[I]`
 * list given to an `[I, unordered]` one. Through that name an element is
 * assigned another implementor, or changed where it lies, while the loop
 * runs or before it starts on a value of the list taken earlier, and the
 * counts then name slots whose element is gone.
 *
 * So where any code of the program may do that to an element of a list of
 * the interface, the loop visits the positions of the list, grouped by
 * implementor as they are when it starts (`$group_order`), each once, and
 * reads and holds the element at a position as a loop over an `[I]` list
 * does. Known once every function is lowered: the module is then lowered
 * again (iron_hir_to_lir). */
static bool unordered_loop_by_position(HIR_to_LIR_Ctx *ctx, const Iron_Type *list) {
    if (!list || list->kind != IRON_TYPE_ARRAY || !list->array.is_unordered || !list->array.elem ||
        list->array.elem->kind != IRON_TYPE_INTERFACE || !list->array.elem->interface.decl)
        return false;
    const Iron_InterfaceDecl *decl = list->array.elem->interface.decl;
    if (hmgeti(ctx->lir_module->position_ifaces, (const void *)decl) >= 0) return true;
    if (iron_lir_iface_crosses_library(decl)) {
        hmput(ctx->lir_module->position_ifaces, (const void *)decl, true);
        return true;
    }
    hmput(ctx->unordered_loops, (const void *)decl, true);
    return false;
}

/* The element the `for` variable `vid` is a copy of, as a value that names
 * the element where its list keeps it, for the view of a type match arm
 * on the variable (#2192); INVALID when there is none to name.
 *
 * The variable of `for x in xs` is the bytes of the element, copied
 * without a retain: what it owns is released where the element is. Code
 * the arm runs can replace the element there (a function that assigns it,
 * the list given to a `var` parameter, a method of the object the list is
 * a field of), and the arm then reads what was freed. No statement has to
 * name the variable for that, so the variable is no private subject. The
 * view of such an arm is held at the element and reads the variable; the
 * value is parked for the arm when the element is released.
 *
 * A list that grows is read through the list value the loop took when it
 * started, which is the buffer the loop has pinned. An array of fixed size
 * or a bounded vector is read by the loop out of a copy of its own, so
 * the element is named through the loop's list as written, where reading
 * that again only reads (match_place_reads_only). A view is read through
 * the view value the loop took. A loop over a temporary
 * has no entry: the list is the loop's own. Inside a lambda the variable
 * is a capture, and the list and the counter are values of the function
 * that has the loop: no element there (type_view_needed answers for a
 * capture). */
static IronLIR_ValueId type_view_for_element(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, Iron_Span span) {
    ptrdiff_t fi = vid == IRON_HIR_VAR_INVALID ? -1 : hmgeti(ctx->for_var_elements, vid);
    if (fi < 0 || ctx->for_var_elements[fi].value.func != ctx->current_func)
        return IRON_LIR_VALUE_INVALID;
    struct ForVarElement fe = ctx->for_var_elements[fi].value;
    Iron_Type *lt = fe.source ? fe.source->type : NULL;
    Iron_Type *et = !lt ? NULL : lt->kind == IRON_TYPE_ARRAY ? lt->array.elem
                  : lt->kind == IRON_TYPE_VIEW ? lt->view.elem : NULL;
    if (!et) return IRON_LIR_VALUE_INVALID;
    /* An unordered list has no element positions (E0329): nothing assigns
     * an element where it is, and what takes one out stops at the pin of
     * the loop. */
    /* (One whose elements the program changes by position under an `[I]`
     * name has them: its loop goes by position, #2286.) */
    if (lt->kind == IRON_TYPE_ARRAY && lt->array.is_unordered && !unordered_loop_by_position(ctx, lt))
        return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId list = fe.list;
    if (lt->kind == IRON_TYPE_ARRAY && (lt->array.size >= 0 || lt->array.is_bounded)) {
        if (!iron_hir_expr_is_place(fe.source) || !match_place_reads_only(fe.source))
            return IRON_LIR_VALUE_INVALID;
        /* An array that lies in the variable of an outer loop or in the
         * binding of a match arm lies in a copy of bytes: its elements
         * are released where that copy was read from, which the place
         * does not name. */
        const IronHIR_Expr *root = fe.source;
        while (root && (root->kind == IRON_HIR_EXPR_FIELD_ACCESS || root->kind == IRON_HIR_EXPR_INDEX))
            root = root->kind == IRON_HIR_EXPR_FIELD_ACCESS ? root->field_access.object : root->index.array;
        if (!root || root->kind != IRON_HIR_EXPR_IDENT) return IRON_LIR_VALUE_INVALID;
        if (root->ident.var_id != IRON_HIR_VAR_INVALID &&
            (hmgeti(ctx->loop_vars, root->ident.var_id) >= 0 ||
             hmgeti(ctx->view_vars, root->ident.var_id) >= 0))
            return IRON_LIR_VALUE_INVALID;
        list = lower_expr(ctx, fe.source);
    }
    if (list == IRON_LIR_VALUE_INVALID || !ctx->current_block || block_is_terminated(ctx->current_block))
        return IRON_LIR_VALUE_INVALID;
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    IronLIR_ValueId at = iron_lir_load(ctx->current_func, ctx->current_block, fe.index, int_type, span)->id;
    return iron_lir_get_index(ctx->current_func, ctx->current_block, list, at, et, span)->id;
}

/* The view an arm of a type match has of its subject (IronHIR_Stmt
 * let.type_view). Where one is needed the arm reads its binding through a
 * pointer of its own, which starts at the subject and which the runtime
 * moves to the parked value when the subject is replaced while the arm
 * runs (iron_match_hold_view): the arm goes on reading the value it
 * matched, in place until then, so a change a method makes inside the
 * subject is still seen. The view is a slot that refers to the pointer the
 * way the slot of a `var` parameter refers to the caller's variable, and
 * its hold ends last on every way out of the arm. */
static void lower_type_view(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt) {
    IronHIR_Expr *subj = stmt->let.init;
    Iron_Span span = stmt->span;
    if (!subj || subj->kind != IRON_HIR_EXPR_IDENT || !stmt->let.type) return;
    /* An arm that never reads its binding reads nothing in place. */
    if (!stmt->let.view_uses) return;
    ptrdiff_t ai = hmgeti(ctx->var_alloca_map, subj->ident.var_id);
    if (ai < 0 || !ctx->current_block || block_is_terminated(ctx->current_block)) return;
    /* The view of a `for` variable is held at the element the variable
     * copied, which is the second operand (type_view_for_element). */
    IronLIR_ValueId element = type_view_for_element(ctx, subj->ident.var_id, span);
    if (element == IRON_LIR_VALUE_INVALID && !type_view_needed(ctx, subj->ident.var_id)) return;
    if (!ctx->current_block || block_is_terminated(ctx->current_block)) return;
    IronLIR_Instr *ref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                           "$match_view", NULL, span);
    if (!ref) return;
    IronLIR_ValueId args[2] = { ctx->var_alloca_map[ai].value, element };
    IronLIR_Instr *ptr = iron_lir_call(ctx->current_func, ctx->current_block, NULL, ref->id,
                                       args, element == IRON_LIR_VALUE_INVALID ? 1 : 2, NULL, span);
    if (!ptr) return;
    IronLIR_ValueId slot = emit_alloca_in_entry(ctx, stmt->let.type, "__type_view", span);
    ctx->current_func->value_table[slot]->alloca.reference_param = ptr->id;
    ctx->current_func->has_type_view = true;
    IronHIR_VarId vv = stmt->let.var_id;
    hmput(ctx->var_alloca_map, vv, slot);
    hmput(ctx->var_param_ids, vv, ptr->id);
    hmput(ctx->type_views, vv, 1);
    for (IronHIR_ViewUse *use = stmt->let.view_uses; use; use = use->next) {
        use->expr->ident.var_id = vv;
        use->expr->ident.name = iron_hir_var_name(ctx->hir, vv);
    }
    IronLIR_DropEntry ve = {0};
    ve.alloca_id = ptr->id;
    ve.scope_leave = DROP_ENTRY_VIEW_UNHOLD;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], ve);
}

static bool match_views_payload(const IronHIR_Stmt *stmt) {
    for (int i = 0; i < stmt->match_stmt.arm_count; i++)
        if (match_arm_views_payload(&stmt->match_stmt.arms[i])) return true;
    return false;
}


/* The binding at the root of place `e`, read through fields, elements and
 * conversions; INVALID when the place has another root (a call, a getter). */
static IronHIR_VarId place_root_var(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return e->ident.var_id;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else break;
    }
    return IRON_HIR_VAR_INVALID;
}

/* Whether place `e` is read out of a parameter nobody keeps for the call
 * (unkept_params); a `var` parameter is the caller's variable. A parameter
 * the caller keeps that a lambda inside the function has captured is not
 * kept for the lambda, which may run after the call. */
static bool place_in_unkept_param(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    IronHIR_VarId root = place_root_var(e);
    if (root == IRON_HIR_VAR_INVALID) return false;
    if (hmgeti(ctx->unkept_params, root) >= 0 && hmgeti(ctx->var_param_ids, root) < 0) return true;
    return var_is_capture(ctx, root) && (hmgeti(ctx->lent_params, root) >= 0 ||
                                         hmgeti(ctx->lambda_lent_params, root) >= 0);
}

/* match_place_reads_only, and on the way the value of an optional that a
 * null check narrowed (`ob.l[i]` with `ob` a `Bag?`): the value is at the
 * address of the optional (operand_place_has_address), and reading it
 * again runs nothing. */
static bool cover_place_reads_only(const IronHIR_Expr *e) {
    for (int depth = 0; e && depth < 32; depth++) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            const IronHIR_Expr *ix = e->index.index;
            if (!ix || (ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT))
                return false;
            e = e->index.array;
        } else if (e->kind == IRON_HIR_EXPR_CAST && e->cast.value && e->cast.value->type &&
                   e->cast.value->type->kind == IRON_TYPE_NULLABLE &&
                   iron_type_equals(e->cast.value->type->nullable.inner, e->type)) {
            e = e->cast.value;
        } else {
            return false;
        }
    }
    return false;
}

/* Whether subject `e` of a type match is reached through a handle or a
 * pointer on the way from its binding (`h.b.sh` with `h` a `shared Top`):
 * the value lies in the object behind the handle, where another handle
 * may replace it, and what keeps the binding does not keep it. Such a
 * place has an address of its own and is held there. */
static bool subject_behind_handle(const IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        const IronHIR_Expr *base = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) base = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) base = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) base = e->cast.value;
        else break;
        const Iron_Type *bt = base ? base->type : NULL;
        if (bt && bt->kind == IRON_TYPE_NULLABLE) bt = bt->nullable.inner;
        if (!bt || bt->kind == IRON_TYPE_RC || bt->kind == IRON_TYPE_WEAK_RC ||
            bt->kind == IRON_TYPE_PTR || bt->kind == IRON_TYPE_VIEW)
            return true;
        e = base;
    }
    return false;
}

/* Whether subject `e` of a type match is a part, reached through fields
 * only, of a parameter given by value that every caller keeps by what it
 * owns for the whole call: of a named function (place_is_kept_parameter,
 * #2027, #2431) or of a lambda (lambda_lent_params). The function has the
 * bytes of the caller's place and cannot assign them; what they own is
 * pinned or counted by the caller, and a part whose release runs a block
 * is guarded there, wherever the call may change a place that is not the
 * function's own. */
static bool subject_in_kept_parameter(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    if (place_is_kept_parameter(ctx, e, &root)) return true;
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind != IRON_HIR_EXPR_FIELD_ACCESS) break;
        const IronHIR_Expr *base = e->field_access.object;
        if (!base || !base->type ||
            (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
            return false;
        e = base;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return false;
    IronHIR_VarId vid = e->ident.var_id;
    if (vid == IRON_HIR_VAR_INVALID || (ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
    if (hmgeti(ctx->lambda_lent_params, vid) < 0) return false;
    return !ctx->hir->name_table[vid].is_boxed && !ctx->hir->name_table[vid].needs_storage &&
           !var_is_capture(ctx, vid) && hmgeti(ctx->var_param_ids, vid) < 0;
}

/* Whether the subject of an enum match, which that match does not hold, is
 * kept all the same for as long as an arm runs (#2433):
 *   - the binding the match owns its subject in (`__match_subj`, a subject
 *     that is a temporary, or the temporary the subject is a part of,
 *     #2819), and a part of it reached through fields and elements,
 *     elements of its lists included: no statement can name it or change
 *     one of its lists, and it is dropped when the match is left;
 *   - the variable of a `for` loop of this function, or a part of it
 *     reached through fields and elements of arrays of fixed size, where
 *     the variable's bytes stay good for the round (for_vars_kept).
 * The binding of a pattern of such a match views a value that is kept
 * (view_vars value 1), so a type match on a part of it is lent the value
 * (lower_lent_subject). */
static bool match_subject_kept_binding(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *e) {
    bool through_list = false;
    for (int guard = 0; e && guard < 256; guard++) {
        const IronHIR_Expr *base = NULL;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            base = e->field_access.object;
            if (!base || !base->type ||
                (base->type->kind != IRON_TYPE_OBJECT && base->type->kind != IRON_TYPE_TUPLE))
                return false;
        } else if (e->kind == IRON_HIR_EXPR_INDEX) {
            base = e->index.array;
            const Iron_Type *at = base ? base->type : NULL;
            if (!at || at->kind != IRON_TYPE_ARRAY) return false;
            if (at->array.size < 0 || at->array.is_bounded) through_list = true;
        } else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e) &&
                   !iron_hir_map_get_lends(e)) {
            base = e->method_call.object;
            through_list = true;
        } else {
            break;
        }
        e = base;
    }
    if (!e || e->kind != IRON_HIR_EXPR_IDENT) return false;
    IronHIR_VarId vid = e->ident.var_id;
    if (vid == IRON_HIR_VAR_INVALID || (ptrdiff_t)vid >= arrlen(ctx->hir->name_table)) return false;
    if (var_is_capture(ctx, vid) || ctx->hir->name_table[vid].is_boxed) return false;
    if (hmgeti(ctx->for_vars_kept, vid) >= 0 && !through_list) return true;
    const char *name = iron_hir_var_name(ctx->hir, vid);
    return name && strcmp(name, "__match_subj") == 0 && hmgeti(ctx->owned_vars, vid) >= 0;
}

/* Whether `init`, the value of a binding, is a part of the subject of the
 * enum match whose arm is being lowered: the binding of a pattern. */
static bool reads_match_subject(HIR_to_LIR_Ctx *ctx, const IronHIR_Expr *init) {
    for (int guard = 0; init && guard < 256; guard++) {
        if (init == ctx->match_scrut_expr) return true;
        if (init->kind == IRON_HIR_EXPR_FIELD_ACCESS) init = init->field_access.object;
        else if (init->kind == IRON_HIR_EXPR_INDEX) init = init->index.array;
        else if (init->kind == IRON_HIR_EXPR_CAST) init = init->cast.value;
        else break;
    }
    return false;
}

/* The subject nothing holds that the binding of a pattern being lowered
 * views, or NULL: the subject of the match around it when that is a
 * private place (place_is_private), which the generated code does not hold
 * because reading a view after a statement that replaces it is E0377, or
 * the subject of the match that one is a part of a view of. The rule knows
 * the bindings of the patterns of that match; it does not know a binding
 * of a type match on a part of one (`note_match`, borrow_operands.c), so
 * such a type match holds this subject itself (lower_lent_subject). A
 * subject the match owns (`__match_subj`) cannot be replaced. A subject
 * that is the variable of a `for` loop is the element it is the bytes of
 * (for_element_place). `*place` is
 * the place as that match evaluated it, in this function, or INVALID. */
static IronHIR_Expr *view_of_private_subject(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId *place) {
    IronHIR_Expr *subject = ctx->match_scrut_expr;
    *place = IRON_LIR_VALUE_INVALID;
    if (!subject) return NULL;
    IronHIR_VarId root = IRON_HIR_VAR_INVALID;
    if (place_is_private(ctx, subject, &root)) {
        const char *name = root != IRON_HIR_VAR_INVALID ? iron_hir_var_name(ctx->hir, root) : NULL;
        if (name && strcmp(name, "__match_subj") == 0) return NULL;
        *place = ctx->match_scrut_place;
        return subject;
    }
    /* The variable of a `for` loop, or a part of it, is the bytes of an
     * element: where that element is a private place the match holds
     * nothing either, and the element is the subject to hold (#2433). */
    IronHIR_Expr *element = for_element_place(ctx, subject);
    if (element != subject && place_is_private(ctx, element, &root)) return element;
    root = place_root_var(subject);
    ptrdiff_t si = root != IRON_HIR_VAR_INVALID ? hmgeti(ctx->view_subjects, root) : -1;
    if (si < 0) return NULL;
    ptrdiff_t pi = hmgeti(ctx->view_subject_places, root);
    if (pi >= 0 && ctx->view_subject_places[pi].value.func == ctx->current_func)
        *place = ctx->view_subject_places[pi].value.place;
    return ctx->view_subjects[si].value;
}

/* Hold the place `cover`, an enum or an interface value, until the block
 * being lowered is left: `$match_hold(place, key)` and its end on the
 * block's scope, as an arm of an enum match holds its subject (#1994).
 * `evaluated` is the place as the match on it read it, for a cover that
 * cannot be written a second time (a computed index, a part of a local
 * read as one of its implementors); INVALID to read it here. */
static bool hold_cover_place(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *cover, IronLIR_ValueId evaluated,
                             Iron_Span span) {
    if (!(ctx->defer_depth > 0 && ctx->drop_stacks &&
          ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)))
        return false;
    /* The place itself, not the copy of it the match around this one
     * switched on (lower_expr_inner reads that for the subject's node). */
    IronHIR_Expr *saved_subject = ctx->match_scrut_expr;
    ctx->match_scrut_expr = NULL;
    IronLIR_ValueId place = evaluated != IRON_LIR_VALUE_INVALID ? evaluated : lower_expr(ctx, cover);
    ctx->match_scrut_expr = saved_subject;
    if (place == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return false;
    IronLIR_Instr *href = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                            "$match_hold", NULL, span);
    if (!href) return false;
    IronLIR_ValueId key = emit_alloca_in_entry(ctx, cover->type, "__held_at", span);
    if (cover->type->kind == IRON_TYPE_ENUM)
        iron_lir_store(ctx->current_func, ctx->current_block, key, place, span);
    IronLIR_ValueId hargs[2] = { place, key };
    iron_lir_call(ctx->current_func, ctx->current_block, NULL, href->id, hargs, 2, NULL, span);
    IronLIR_DropEntry he = {0};
    he.alloca_id = key;
    he.scope_leave = DROP_ENTRY_MATCH_UNHOLD;
    arrput(ctx->drop_stacks[ctx->defer_depth - 1], he);
    return true;
}

/* How a part of a local binding is kept that `e` reads through the view
 * an arm of a type match on that binding has of it (`w.inner` under
 * `match o { Wrap(w) -> ...`, where `w` is `o` read as a `Wrap`):
 *   1  `*owner` is the identifier of `o`, a binding of this function that
 *      owns an interface value and that only a statement naming it can
 *      replace: it is held for the match on the part, because the rule
 *      does not see the binding of that match when such a statement runs;
 *   2  nothing more is needed. The arm reads `o` through a view that is
 *      held (lower_type_view: a variable a closure shares, a `var`
 *      parameter, a `for` variable with an element to name), and a value
 *      replaced there is parked for the arm. Or `o` is a parameter given by
 *      value that this function cannot assign and no closure shares: the
 *      arm around reads it in place for the same reason;
 *   0  neither. */
static int type_view_owner(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, IronHIR_Expr **owner) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) {
            IronHIR_Expr *in = e->cast.value;
            const Iron_Type *it = in ? in->type : NULL;
            if (it && it->kind == IRON_TYPE_NULLABLE) it = it->nullable.inner;
            if (in && in->kind == IRON_HIR_EXPR_IDENT && in->ident.var_id != IRON_HIR_VAR_INVALID &&
                it && it->kind == IRON_TYPE_INTERFACE && it->interface.decl) {
                IronHIR_VarId vid = in->ident.var_id;
                if (hmgeti(ctx->type_views, vid) >= 0) return 2;
                if (hmgeti(ctx->var_alloca_map, vid) < 0 || type_view_needed(ctx, vid) ||
                    hmgeti(ctx->loop_vars, vid) >= 0 || hmgeti(ctx->view_vars, vid) >= 0)
                    return 0;
                if (hmgeti(ctx->owned_vars, vid) >= 0) {
                    *owner = in;
                    return 1;
                }
                return hmgeti(ctx->value_params, vid) >= 0 ? 2 : 0;
            }
            e = in;
        } else break;
    }
    return 0;
}

/* `e` with every `get_unchecked` of a list that keeps whole elements, at
 * an index that is a literal or a binding, written as the index it is:
 * the place of a subject that is lent has to have an address
 * (operand_place_has_address), and the element `xs.get_unchecked(i)` reads
 * is `xs[i]`. The index is then checked, which stops a program that was
 * reading outside the list. An element of a list of interface values is
 * held by its entry in the order and is left as it is written. */
static IronHIR_Expr *lent_subject_indexed(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 32) return e;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
        IronHIR_Expr *inner = lent_subject_indexed(ctx, e->field_access.object, depth + 1);
        if (inner == e->field_access.object) return e;
        return iron_hir_expr_field_access(ctx->hir, inner, e->field_access.field, e->type, e->span);
    }
    if (e->kind == IRON_HIR_EXPR_INDEX) {
        IronHIR_Expr *inner = lent_subject_indexed(ctx, e->index.array, depth + 1);
        if (inner == e->index.array) return e;
        IronHIR_Expr *copy = iron_hir_expr_index(ctx->hir, inner, e->index.index, e->type, e->span);
        *copy = *e;
        copy->index.array = inner;
        return copy;
    }
    if (!match_list_get(e) || strcmp(e->method_call.method, "get_unchecked") != 0) return e;
    IronHIR_Expr *list = lent_subject_indexed(ctx, e->method_call.object, depth + 1);
    const Iron_Type *lt = list ? list->type : NULL;
    if (!lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem ||
        lt->array.elem->kind == IRON_TYPE_INTERFACE ||
        !match_index_is_simple(e->method_call.args[0])) {
        if (list == e->method_call.object) return e;
        IronHIR_Expr *copy = iron_hir_expr_method_call(ctx->hir, list, e->method_call.method,
                                                       e->method_call.args, 1, e->type, e->span);
        *copy = *e;
        copy->method_call.object = list;
        return copy;
    }
    return iron_hir_expr_index(ctx->hir, list, e->method_call.args[0], e->type, e->span);
}

/* Whether the subject `e` of a type match is held by its place, asked as
 * note_operand asks it, which takes the hold: a place with one address, an
 * element of a list of interface values, and an interface value in an
 * element of a view, at its address in the buffer the view is of
 * (operand_keep_kind, #3172). */
static bool subject_place_held(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e) {
    return operand_keep_kind(ctx, operand_keep_place(ctx, e)) == HOLD_PLACE;
}

/* Whether the place of subject `e`, which has an index that is computed
 * on the way, has an address once every index is a binding and every `get`
 * is written as an index (match_subject_index_once, match_hold_place,
 * lent_subject_indexed): a binding, fields of it, elements of arrays and
 * lists that keep whole elements, and at the top an element of a list of
 * interface values. Read from the subject as written, before any index is
 * evaluated. */
static bool lent_subject_index_holdable(const IronHIR_Expr *e) {
    bool top = true;
    if (place_in_view(e)) return true;
    for (int guard = 0; e && guard < 256; guard++, top = false) {
        if (e->kind == IRON_HIR_EXPR_IDENT) return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            e = e->field_access.object;
            continue;
        }
        const IronHIR_Expr *list = e->kind == IRON_HIR_EXPR_INDEX ? e->index.array
                                 : match_list_get(e) ? e->method_call.object : NULL;
        const Iron_Type *lt = list ? list->type : NULL;
        if (lt && lt->kind == IRON_TYPE_VIEW) return true;      /* lent_subject_view_once */
        if (!lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem) return false;
        bool split = lt->array.elem->kind == IRON_TYPE_INTERFACE && lt->array.size < 0 &&
                     !lt->array.is_bounded;
        if (split && !top) return false;
        e = list;
    }
    return false;
}

/* Whether the place of subject `e` is, or lies in, an element of a view,
 * reached through fields, conversions, indexes and `get` of a list. */
static bool subject_in_view(const IronHIR_Expr *e) {
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_HIR_EXPR_INDEX && e->index.array && e->index.array->type &&
            e->index.array->type->kind == IRON_TYPE_VIEW)
            return true;
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (match_list_get(e)) e = e->method_call.object;
        else return false;
    }
    return false;
}

/* The subject `e` of a type match written with the view it goes through,
 * and the index into it, each evaluated here into a binding of its own
 * where they are not one already (#3172). `d.es.view()[f()].rows.get(1)`
 * is then a place that only reads: the list `rows` can be read again to be
 * pinned, and the `get` be written as the index it is (match_hold_place).
 * NULL when the block ended on the way. */
static IronHIR_Expr *lent_subject_view_once(HIR_to_LIR_Ctx *ctx, IronHIR_Expr *e, int depth) {
    if (!e || depth > 64) return e;
    IronHIR_Expr **base = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                        : e->kind == IRON_HIR_EXPR_CAST ? &e->cast.value
                        : e->kind == IRON_HIR_EXPR_INDEX ? &e->index.array
                        : match_list_get(e) ? &e->method_call.object : NULL;
    if (!base || !*base) return e;
    IronHIR_Expr *inner = *base, *ix = NULL;
    if (e->kind == IRON_HIR_EXPR_INDEX && inner->type && inner->type->kind == IRON_TYPE_VIEW) {
        ix = e->index.index;
        if (inner->kind != IRON_HIR_EXPR_IDENT && !(inner = match_index_binding(ctx, inner)))
            return NULL;
        if (!match_index_is_simple(ix) && !(ix = match_index_binding(ctx, ix))) return NULL;
        if (inner == *base && ix == e->index.index) return e;
    } else {
        inner = lent_subject_view_once(ctx, inner, depth + 1);
        if (!inner) return NULL;
        if (inner == *base) return e;
    }
    /* A copy: the nodes of the subject as written are not changed. */
    IronHIR_Expr *copy = (IronHIR_Expr *)iron_arena_alloc(ctx->lir_arena, sizeof(IronHIR_Expr),
                                                          _Alignof(IronHIR_Expr));
    if (!copy) iron_oom_abort("hir_to_lir.c:lent_subject_view_once");
    *copy = *e;
    if (copy->kind == IRON_HIR_EXPR_FIELD_ACCESS) copy->field_access.object = inner;
    else if (copy->kind == IRON_HIR_EXPR_CAST) copy->cast.value = inner;
    else if (copy->kind == IRON_HIR_EXPR_METHOD_CALL) copy->method_call.object = inner;
    else copy->index.array = inner;
    if (ix) copy->index.index = ix;
    return copy;
}

/* The subject of a type match that is read from a place and cannot be
 * copied (`let.subject_lent`, #2397): a field, an element, a global. The
 * binding the arms read was a second owner of the bytes in the place: it
 * was dropped when its scope ended and the place dropped the value again.
 * The match is lent the value instead, as a call is lent an operand of
 * interface type (note_operand, HOLD_PLACE): the place is held from here
 * until the block of the match is left, on every way out, the binding is
 * the value the hold yields and is neither copied nor dropped. A value
 * the arm replaces in the place is parked until the match ends, so the
 * arm goes on reading what it matched and each object is dropped once.
 * The hold is taken whether or not the place is private: an arm may name
 * the place and assign it. It is removed again where the arms can release
 * nothing (prune_match_holds).
 *
 * Returns false, with nothing lowered, for a subject nothing keeps: the
 * caller then lowers the binding as the copy it was. A binding that is not
 * dropped and reads a place nothing holds would read freed memory where
 * the arm replaces the subject, also for a value that can be copied and
 * was read out of a clone before. Not lent:
 *   - a place without an address (operand_place_has_address) that nothing
 *     below covers: a part of what a `get` at an index that cannot be
 *     written twice hands out;
 *   - a part of a parameter nobody keeps for the call (unkept_params: a
 *     value that is copied, and every parameter of a function the compiler
 *     makes that is not a lambda), or that a lambda has captured;
 *   - a part of a view nothing is known to keep (view_vars value 4).
 * An element of a view, or a part of one, is held at its address in the
 * buffer the view is of (subject_place_held); the view and its index are
 * evaluated once (lent_subject_view_once).
 * Lent without a hold of its own, with what the value owns kept from its
 * bytes ($lent_pin): a part of what a map lends (`m.get(k).shape`), where
 * the table is pinned for the block of the match
 * (iron_hir_scope_map_loans); a part of the binding of an arm of a type
 * match that was lent its subject here, which that match keeps; a part of
 * the binding of an arm of a type match on a local read through a held
 * view, or on a parameter of interface type (type_view_owner); a part of
 * a parameter of object type given by value that the caller keeps by what
 * it owns (subject_in_kept_parameter, #2433).
 * Lent with another place held in its stead (hold_cover_place): a part of
 * the binding of a pattern of an enum match on a private place, held where
 * that match read it when it cannot be written twice (#2433), and a part
 * of the binding of an arm of a type match on a local that owns its
 * value. */
static bool lower_lent_subject(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt) {
    IronHIR_VarId vid = stmt->let.var_id;
    Iron_Type *type = stmt->let.type;
    Iron_Span span = stmt->span;
    /* The subject is written as the place that is held, once: an index
     * that is computed is evaluated into a binding first, and an element
     * read with `get` is read as `xs[i]` (match_subject_index_once and
     * match_hold_place, as for the subject of an enum match, #2020). */
    IronHIR_Expr *subject = stmt->let.init;
    /* `match l.sh` after `if l.sh != null`: the subject is the optional
     * place read as its value. The optional is what is held, and the
     * binding is the value in what the hold yields. */
    IronHIR_Expr *narrowed = NULL;
    if (subject->kind == IRON_HIR_EXPR_CAST && subject->cast.value && subject->cast.value->type &&
        subject->cast.value->type->kind == IRON_TYPE_NULLABLE &&
        iron_type_equals(subject->cast.value->type->nullable.inner, type) &&
        subject->cast.value->kind != IRON_HIR_EXPR_IDENT) {
        narrowed = subject;
        subject = subject->cast.value;
    }
    bool map_lent = false, unheld = false;
    for (const IronHIR_Expr *e = subject; e && !map_lent;) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_CAST) e = e->cast.value;
        else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_map_get_lends(e)) map_lent = true;
        else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e))
            e = e->method_call.object;
        else break;
    }
    /* Read out of a parameter nobody keeps for the call, or out of a view
     * nothing is known to keep: a hold here would be of the function's own
     * copy of the bytes, and the value is released where it came from. */
    if (place_in_unkept_param(ctx, subject)) return false;
    {
        IronHIR_VarId root = place_root_var(subject);
        ptrdiff_t vi = root != IRON_HIR_VAR_INVALID ? hmgeti(ctx->view_vars, root) : -1;
        if (vi >= 0 && ctx->view_vars[vi].value == 4) return false;
    }
    /* A place that is held in the subject's stead, see below. */
    IronHIR_Expr *cover = NULL;
    IronLIR_ValueId cover_place = IRON_LIR_VALUE_INVALID;
    if (!map_lent) {
        IronHIR_VarId root = place_root_var(subject);
        ptrdiff_t vi = root != IRON_HIR_VAR_INVALID ? hmgeti(ctx->view_vars, root) : -1;
        if (vi >= 0 && ctx->view_vars[vi].value == 2 && !subject_behind_handle(subject)) {
            /* A part of the binding of a pattern whose match holds nothing:
             * the subject of that match, a private place, is held for this
             * match, so a statement of an arm that replaces it parks the
             * value this match reads a part of. */
            ptrdiff_t si = hmgeti(ctx->view_subjects, root);
            cover = si >= 0 ? ctx->view_subjects[si].value : NULL;
            if (!cover || !cover->type || cover->type->kind != IRON_TYPE_ENUM) return false;
            if (!cover_place_reads_only(cover)) {
                /* A place that cannot be written twice (a computed index,
                 * a part of a local read as one of its implementors): it
                 * is held where its match read it. The rule lets no
                 * statement between that match and this one replace it
                 * while the binding is read (E0377), and the lists it lies
                 * in are pinned for the arm. */
                ptrdiff_t pi = hmgeti(ctx->view_subject_places, root);
                if (pi < 0 || ctx->view_subject_places[pi].value.func != ctx->current_func)
                    return false;
                cover_place = ctx->view_subject_places[pi].value.place;
            }
            map_lent = true;
        }
    }
    if (!map_lent) {
        /* A part of a parameter given by value that the caller keeps by
         * what it owns for the whole call (place_is_kept_parameter, #2431):
         * the function has the bytes of the caller's place and cannot
         * assign them, so a hold here would catch nothing and none is
         * needed. */
        if (subject_in_kept_parameter(ctx, subject)) map_lent = true;
    }
    bool in_view = !map_lent && subject_in_view(subject);
    if (!map_lent) {
        IronHIR_VarId root = place_root_var(subject);
        ptrdiff_t vi = root != IRON_HIR_VAR_INVALID ? hmgeti(ctx->view_vars, root) : -1;
        /* A part of the binding of an arm of a type match that is itself
         * lent its subject (`match b.o { Wrap(w) -> match w.inner { ...`):
         * it lies in the value that match holds, or in a table that match
         * keeps pinned, and is read through the arm's view of it, which has
         * no address of its own. It is lent without a second hold. */
        bool under_lent = vi >= 0 && ctx->view_vars[vi].value == 3;
        /* Decided before anything is lowered: the index of a subject that
         * is not lent is not evaluated into a binding. */
        IronHIR_Expr *probe = subject;
        bool computes = in_view || match_subject_computes_inner_index(probe);
        if (!computes) {
            IronHIR_Expr *place = match_hold_place(ctx, probe, 0);
            if (place) probe = place;
            probe = lent_subject_indexed(ctx, probe, 0);
            if (!subject_place_held(ctx, probe)) {
                /* A part of a local read through the view an arm of a type
                 * match on that local has of it: the local is held. */
                if (!under_lent && !type_view_owner(ctx, subject, &cover)) return false;
                map_lent = true;
            }
        } else if (!lent_subject_index_holdable(probe)) {
            if (!under_lent) return false;
            map_lent = true;
        }
    }
    if (cover && !hold_cover_place(ctx, cover, cover_place, span)) return false;
    if (!map_lent) {
        if (in_view) {
            IronHIR_Expr *once = lent_subject_view_once(ctx, subject, 0);
            if (!once) return false;
            subject = once;
        }
        bool computes = match_subject_computes_inner_index(subject);
        if (computes) {
            IronHIR_Expr *once = match_subject_index_once(ctx, subject, 0);
            if (!once) return false;
            subject = once;
        }
        IronHIR_Expr *place = match_hold_place(ctx, subject, 0);
        if (place) subject = place;
        subject = lent_subject_indexed(ctx, subject, 0);
        /* (Not expected: lent_subject_index_holdable answers for the
         * subject as it is written with its indexes in bindings. Its
         * indexes are evaluated by now, so it is copied and dropped here.) */
        unheld = !subject_place_held(ctx, subject);
    }
    IronLIR_ValueId slot = emit_alloca_in_entry(ctx, type, iron_hir_var_name(ctx->hir, vid), span);
    hmput(ctx->var_alloca_map, vid, slot);
    if (unheld) {
        hmput(ctx->owned_vars, vid, 1);
        IronLIR_ValueId copied = lower_expr_as(ctx, narrowed ? narrowed : subject, type);
        if (copied == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            return true;
        iron_lir_store(ctx->current_func, ctx->current_block, slot, copied, span);
        emit_copy_fixup_at(ctx, subject, type, slot, span);
        if (type_needs_drop(type, ctx->program) && ctx->defer_depth > 0 && ctx->drop_stacks &&
            ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
            IronLIR_DropEntry de = { slot, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
            arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
        }
        return true;
    }
    /* (3: a binding this function lent, see above.) */
    hmput(ctx->view_vars, vid, 3);
    Iron_Type *held_type = narrowed ? subject->type : type;
    IronLIR_ValueId value = narrowed ? lower_expr(ctx, subject) : lower_expr_as(ctx, subject, type);
    if (value == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
        block_is_terminated(ctx->current_block))
        return true;
    TempOwned *temps = NULL;
    IronLIR_ValueId lent = value;
    if (!map_lent) {
        bool saved_for_subject = ctx->hold_for_subject;
        ctx->hold_for_subject = true;
        ctx->no_lent_guard = true;      /* the arms are no operation (#2390) */
        lent = note_operand(ctx, &temps, subject, value, HOLD_YES, NULL, span);
        ctx->no_lent_guard = false;
        ctx->hold_for_subject = saved_for_subject;
    } else {
        /* Lent without a hold of its own: the value is kept where it lies
         * by something else. What it owns is kept from its bytes for the
         * match, as the hold of a place does for the value it yields
         * ($lent_pin, #2027), so a buffer that is freed or moved where the
         * value lies (a method of the object around it that the arm
         * calls) stops the program instead of leaving the arm with it. */
        IronLIR_ValueId key = emit_alloca_in_entry(ctx, held_type, "__lent", span);
        iron_lir_store(ctx->current_func, ctx->current_block, key, value, span);
        IronLIR_Instr *kept = emit_lifecycle_glue_call(ctx, "$lent_pin", key, span);
        if (kept) {
            TempOwned to = { key, held_type, false, false, false, false, NULL, true, false, false };
            arrput(temps, to);
            arrput(kept->call.args, value);
            kept->call.arg_count = 2;
            kept->type = held_type;
            lent = kept->id;
        }
    }
    if (narrowed && ctx->current_block && !block_is_terminated(ctx->current_block)) {
        /* The optional the hold yields, in a binding of its own, read as
         * its value the way the subject was written. */
        IronHIR_VarId hv = iron_hir_alloc_var(ctx->hir, "__type_held", held_type, false);
        IronLIR_ValueId hslot = emit_alloca_in_entry(ctx, held_type, "__type_held", span);
        hmput(ctx->var_alloca_map, hv, hslot);
        hmput(ctx->view_vars, hv, 3);
        iron_lir_store(ctx->current_func, ctx->current_block, hslot, lent, span);
        IronHIR_Expr *held = iron_hir_expr_ident(ctx->hir, hv, "__type_held", held_type, span);
        lent = lower_expr_as(ctx, iron_hir_expr_cast(ctx->hir, held, type, span), type);
    }
    if (lent != IRON_LIR_VALUE_INVALID && ctx->current_block &&
        !block_is_terminated(ctx->current_block))
        iron_lir_store(ctx->current_func, ctx->current_block, slot, lent, span);
    /* What note_operand would end after an operation ends with the block:
     * the entries run last first, so the pins of the lists, taken before
     * the hold, are let go after it, as release_owned_temps does not need
     * and the arm of an enum match does (lower_stmt, MATCH). */
    bool scoped = ctx->defer_depth > 0 && ctx->drop_stacks &&
                  ctx->defer_depth <= (int)arrlen(ctx->drop_stacks);
    for (int ti = 0; scoped && ti < (int)arrlen(temps); ti++) {
        IronLIR_DropEntry e = {0};
        e.alloca_id = temps[ti].value;
        if (temps[ti].place) e.scope_leave = DROP_ENTRY_MATCH_UNHOLD;
        else if (temps[ti].pin && temps[ti].type)
            e.scope_leave = temps[ti].grows ? DROP_ENTRY_HOLD_UNPIN_GROWS : DROP_ENTRY_HOLD_UNPIN;
        else if (temps[ti].lent) e.scope_leave = DROP_ENTRY_LENT_UNPIN;
        else continue;
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], e);
    }
    arrfree(temps);
    return true;
}

/* Whether a value of type `t` keeps an array in its own bytes, an array of
 * fixed size or a bounded vector: a view of it, or of a part of it, points
 * into the value (#3223). */
static bool type_keeps_array_inline(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, type_keeps_array_inline(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        return type_keeps_array_inline(t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (type_keeps_array_inline(t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ARRAY:
        return t->array.size >= 0 || t->array.is_bounded;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || !t->enu.variant_payload_types[j]) continue;
            for (int k = 0; k < ev->payload_count; k++)
                if (type_keeps_array_inline(t->enu.variant_payload_types[j][k], seen)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; od && i < od->field_count; i++)
            if (od->fields[i] &&
                type_keeps_array_inline(field_stored_type((Iron_Field *)od->fields[i]), seen))
                return true;
        return false;
    }
    default:
        return false;
    }
}

/* Whether the value `v` is a read of a place, which whatever takes the
 * address of `v` addresses instead of the value that was read
 * (emit_receiver_addr). */
static bool value_names_place(HIR_to_LIR_Ctx *ctx, IronLIR_ValueId v) {
    for (int depth = 0; depth < 64; depth++) {
        if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(ctx->current_func->value_table))
            return false;
        const IronLIR_Instr *in = ctx->current_func->value_table[v];
        if (!in) return false;
        if (in->kind != IRON_LIR_CAST)
            return in->kind == IRON_LIR_LOAD || in->kind == IRON_LIR_PTR_LOAD ||
                   in->kind == IRON_LIR_GET_FIELD || in->kind == IRON_LIR_GET_INDEX;
        v = in->cast.value;
    }
    return true;
}

static void lower_stmt(HIR_to_LIR_Ctx *ctx, IronHIR_Stmt *stmt) {
    if (!stmt) return;
    if (!ctx->current_block) return; /* dead code after return */

    Iron_Span span = stmt->span;
    StatementTemp *outer = ctx->statement_temps;
    StatementTemp *carried = ctx->carried_temps;
    ctx->carried_temps = NULL;
    ctx->statement_temps = stmt->temps_to_next ? NULL : carried;

    /* The `try` expressions of the statement are evaluated before it. */
    ptrdiff_t try_mark = arrlen(ctx->try_hoists);
    StatementTemp *outer_try_carried = ctx->try_carried;
    bool try_ahead_done = ctx->try_ahead_done;
    ctx->try_ahead_done = false;
    if (ctx->hir->try_count && !try_ahead_done) {
        ctx->try_carried = stmt->temps_to_next ? carried : NULL;
        IronHIR_Expr *try_root = try_stmt_root(ctx, stmt);
        if (try_root && expr_has_try(try_root)) {
            IronHIR_Expr *outer_root = ctx->try_root;
            ctx->try_root = try_root;
            try_walk(ctx, try_root, false);
            ctx->try_root = outer_root;
        }
    }

    if (ctx->current_block && !block_is_terminated(ctx->current_block))
    switch (stmt->kind) {
    case IRON_HIR_STMT_LET: {
        /* A binding that views the variable of a round, or a part of it,
         * belongs to that round (view_keep_note, #2505). */
        if ((stmt->let.type_view || stmt->let.borrows ||
             (stmt->let.init && stmt->let.init->type &&
              stmt->let.init->type->kind == IRON_TYPE_VIEW)) && stmt->let.init) {
            struct ViewRound *vk = view_keep_round_of(ctx, stmt->let.init);
            int round = vk ? (int)(vk - ctx->view_rounds) + 1 : 0;
            if (round) hmput(ctx->view_keep_rounds, stmt->let.var_id, round);
            else if (stmt->let.borrows) view_round_open_binding(ctx, stmt);
        }
        if (stmt->let.type_view) {
            lower_type_view(ctx, stmt);
            view_round_open_binding(ctx, stmt);
            break;
        }
        if (stmt->let.subject_lent && stmt->let.init && stmt->let.type) {
            /* (A place that cannot be held: the binding is a copy that
             * is dropped, as it was before #2397.) */
            if (lower_lent_subject(ctx, stmt)) {
                view_round_open_binding(ctx, stmt);
                break;
            }
        }
        IronHIR_VarId vid  = stmt->let.var_id;
        Iron_Type    *type = stmt->let.type;
        bool is_mut        = stmt->let.is_mutable;
        ptrdiff_t let_first_value = arrlen(ctx->current_func->value_table);
        /* Whether the local owns its value (round_mark_owned): a binding
         * with a value of its own, and the binding of a pattern whose
         * payload is copied for it (a String, a handle). */
        bool let_owned = !stmt->let.borrows;
        /* A binding with a value of its own; a match pattern's payload
         * binding views its subject (place_is_private). */
        if (!stmt->let.borrows) hmput(ctx->owned_vars, vid, 1);
        else {
            /* 2: a view of a private subject nothing holds; 1: a view of
             * a value that is kept for the arm (match_arm_kept); 4: a view
             * nothing is known to keep, among them a binding that is no
             * pattern's. lower_lent_subject reads these. */
            bool pattern = reads_match_subject(ctx, stmt->let.init);
            IronLIR_ValueId unheld_place = IRON_LIR_VALUE_INVALID;
            IronHIR_Expr *unheld = pattern ? view_of_private_subject(ctx, &unheld_place) : NULL;
            /* (A subject that can neither be read again nor was evaluated
             * as a place cannot be held: what else keeps it decides.) */
            if (unheld && unheld_place == IRON_LIR_VALUE_INVALID && !cover_place_reads_only(unheld) &&
                ctx->match_arm_kept)
                unheld = NULL;
            hmput(ctx->view_vars, vid, unheld ? 2 : pattern && ctx->match_arm_kept ? 1 : 4);
            if (unheld) {
                hmput(ctx->view_subjects, vid, unheld);
                if (unheld_place != IRON_LIR_VALUE_INVALID) {
                    struct ViewSubjectPlace vp = { ctx->current_func, unheld_place };
                    hmput(ctx->view_subject_places, vid, vp);
                } else if (ctx->view_subject_places) {
                    (void)hmdel(ctx->view_subject_places, vid);
                }
            }
        }
        /* Aligned and addressed bindings need their own storage. */
        if (stmt->let.align || ctx->hir->name_table[vid].needs_storage) is_mut = true;

        if (!type && stmt->let.init) type = stmt->let.init->type;
        /* `Result.Ok(h) -> ...` with a FileHandle payload: `h` is the
         * payload path off the match subject (see the IDENT arm). */
        if (!is_mut && type && type->kind == IRON_TYPE_OBJECT && type->object.decl &&
            type->object.decl->name && strcmp(type->object.decl->name, "FileHandle") == 0 &&
            stmt->let.init && stmt->let.init->kind == IRON_HIR_EXPR_FIELD_ACCESS &&
            ctx->match_scrut_expr && ctx->match_scrut_alloca != IRON_LIR_VALUE_INVALID) {
            IronHIR_Expr *root = stmt->let.init;
            while (root && root->kind == IRON_HIR_EXPR_FIELD_ACCESS) root = root->field_access.object;
            if (root == ctx->match_scrut_expr) {
                PayloadAliasEntry pa = { vid, stmt->let.init, ctx->match_scrut_expr,
                                         ctx->match_scrut_alloca, ctx->match_scrut_type };
                hmputs(ctx->payload_aliases, pa);
            }
        }
        int let_depth = ctx->defer_depth;
        int drops_before = (let_depth > 0 && ctx->drop_stacks &&
                            let_depth <= (int)arrlen(ctx->drop_stacks))
                           ? (int)arrlen(ctx->drop_stacks[let_depth - 1]) : -1;

        if (is_mut) {
            /* Mutable: ALLOCA in entry block + STORE initial value.
             * When the initializer is a heap or rc allocation, the stored
             * value is a pointer (T*).  Wrap the alloca type as IRON_TYPE_RC
             * so emit_c emits "T *_vN;" rather than "T _vN;", avoiding a
             * C type mismatch on the subsequent STORE. */
            Iron_Type *alloca_type = type;
            if (stmt->let.init) {
                IronHIR_ExprKind ik = stmt->let.init->kind;
                /* Phase 28 ARENA-03 (Plan 28-04): arena allocs produce an
                 * Iron_FatPtr (like heap), so wrap the alloca as a pointer slot
                 * the same way heap/rc are wrapped. */
                if ((ik == IRON_HIR_EXPR_HEAP || ik == IRON_HIR_EXPR_RC ||
                     ik == IRON_HIR_EXPR_ARENA_ALLOC) && type) {
                    /* Use RC wrapper to signal "this alloca holds a pointer".
                     * Phase 37 rc-balance: an rc initializer's binding type is
                     * ALREADY IRON_TYPE_RC(T) — re-wrapping produced
                     * RC(RC(T)) and the alloca emitted as `T **` (visible as
                     * incompatible-pointer warnings in generated C now that
                     * M4 materializes loads of mutable rc slots). Keep the
                     * type as-is when it is already pointer-shaped. */
                    if (type->kind == IRON_TYPE_RC) {
                        alloca_type = type;
                    } else if (type->kind == IRON_TYPE_NULLABLE && type->nullable.inner &&
                               type_is_rc_like(type->nullable.inner)) {
                        /* `var x: rc T? = rc T(...)`: the slot is the
                         * optional itself; wrapping it in rc again hid the
                         * optional, so `x = rc T(...)` was stored unwrapped
                         * and the branches of an if disagreed on its type. */
                        alloca_type = type;
                    } else if (ik == IRON_HIR_EXPR_RC) {
                        alloca_type = iron_type_make_rc(ctx->lir_arena, type);
                    } else {
                        /* heap / arena allocations are Iron_FatPtr values.
                         * An RC-typed slot was declared `T *`, which only
                         * worked while the SSA pass promoted the slot away;
                         * unpromoted (--no-optimize) it could not hold the
                         * fat pointer. A checked-pointer slot is emitted as
                         * Iron_FatPtr and reads go through `.addr`. */
                        alloca_type = iron_type_make_ptr(ctx->lir_arena, type,
                                                         false);
                    }
                }
            }
            const char *name = iron_hir_var_name(ctx->hir, vid);
            IronLIR_ValueId alloca_id = emit_alloca_in_entry(ctx, alloca_type, name, span);
            hmput(ctx->var_alloca_map, vid, alloca_id);
            if (var_is_capture(ctx, vid) &&
                alloca_id < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                ctx->current_func->value_table[alloca_id])
                ctx->current_func->value_table[alloca_id]->alloca.capture =
                    iron_hir_var_capture(ctx->hir, vid);
            if (stmt->let.align &&
                alloca_id < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                ctx->current_func->value_table[alloca_id])
                ctx->current_func->value_table[alloca_id]->alloca.align = stmt->let.align;
            /* A var a closure captures lives in a counted cell (#210): the
             * frame releases its share at scope exit and the cell's own
             * drop destroys the value with the last share. */
            bool boxed = iron_hir_var_is_boxed(ctx->hir, vid) && !var_is_capture(ctx, vid);
            if (boxed && alloca_id < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                ctx->current_func->value_table[alloca_id]) {
                ctx->current_func->value_table[alloca_id]->alloca.is_boxed = true;
                /* The cell is allocated here, where the binding comes into
                 * existence, not once at function entry: a declaration in a
                 * loop body makes a new binding (and cell) each iteration,
                 * and each iteration's scope exit releases its own (a cell
                 * allocated once was released, then reused, then released
                 * again: a double free). */
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    IronLIR_Instr *cref = iron_lir_func_ref(ctx->current_func,
                        ctx->current_block, "$cell_new", NULL, span);
                    if (cref) {
                        IronLIR_ValueId cargs[1] = { alloca_id };
                        iron_lir_call(ctx->current_func, ctx->current_block,
                                      NULL, cref->id, cargs, 1, NULL, span);
                    }
                }
                if (ctx->defer_depth > 0 && ctx->drop_stacks &&
                    ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                    /* (The type tells the pump whether the cell holds a
                     * closure, #246.) */
                    IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, true, 0, 0, NULL, 0, 0, 0 };
                    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
                }
            }

            if (!stmt->let.init && !boxed && !var_is_capture(ctx, vid) && type &&
                (type_needs_drop(type, ctx->program) || type_is_rc_like(type) ||
                 type->kind == IRON_TYPE_FUNC ||
                 resource_destroy_helper(ctx, type, &(const Iron_Type *){NULL})) &&
                ctx->current_block && !block_is_terminated(ctx->current_block)) {
                /* `var m: Map[K, V]` assigned later: the first assignment
                 * drops the slot's old value, which was uninitialized
                 * stack memory (a crash for a map, set, rc handle or
                 * closure). Start from the zero value, which drops as a
                 * no-op. */
                IronLIR_Instr *z = iron_lir_const_null(ctx->current_func,
                                                       ctx->current_block, type, span);
                if (z) iron_lir_store(ctx->current_func, ctx->current_block,
                                      alloca_id, z->id, span);
                /* An rc-like var is released at scope exit like one with an
                 * initializer (the handle assigned later leaked). */
                if (type_is_rc_like(type) && ctx->defer_depth > 0 && ctx->drop_stacks &&
                    ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                    IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
                }
            }
            if (stmt->let.init) {
                IronLIR_ValueId init_val = lower_expr_as(ctx, stmt->let.init, type);
                tag_arena_ctor_binding(ctx, init_val, vid);
                /* Phase 37 rc-balance (M4): a mutable rc/weak-rc/nullable-rc
                 * var that ALIASES an existing reference needs its own +1
                 * (owned-producing initializers — fresh alloc, call result,
                 * downgrade/upgrade — already transfer +1). */
                if (type_is_rc_like(type) &&
                    !rc_expr_transfers_ownership(stmt->let.init)) {
                    emit_rc_retain_for_type(ctx, type, init_val, span);
                }
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    iron_lir_store(ctx->current_func, ctx->current_block,
                                   alloca_id, init_val, span);
                }
                emit_copy_fixup_at(ctx, stmt->let.init, type, alloca_id, span);
                /* Phase 37 rc-balance (M4): register the slot for scope-exit
                 * release. type_has_drop_block only covers IRON_TYPE_OBJECT,
                 * so `var r = rc T(...)` / `var w: weak rc T = ...` were
                 * never released — every mutable rc var leaked. The drop
                 * pump LOADs the slot (is_direct_value == false) so the
                 * release sees the latest reassigned value. */
                if (!boxed && type_is_rc_like(type) && ctx->defer_depth > 0 &&
                    ctx->drop_stacks &&
                    ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                    IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
                }
            }
            /* Phase 24 DROP-01 (Plan 24-02): push drop entry for mutable binding */
            /* (A pattern's payload of a recursive enum views the subject's
             * cells; any other copy gets cells of its own, #483.) */
            bool var_enum_borrows = type && type->kind == IRON_TYPE_ENUM &&
                                    enum_has_boxed_payload(type) && stmt->let.borrows;
            if (!boxed && !var_is_capture(ctx, vid) && !var_enum_borrows &&
                type_needs_drop(type, ctx->program) && ctx->defer_depth > 0 &&
                ctx->drop_stacks && ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
            }
        } else if (type && type->kind == IRON_TYPE_INTERFACE) {
            /* Interface-typed immutable val: use ALLOCA+STORE to preserve
             * the interface type for dispatch. Direct binding would lose the
             * interface type info (the init value has the concrete type). */
            const char *name = iron_hir_var_name(ctx->hir, vid);
            IronLIR_ValueId alloca_id = emit_alloca_in_entry(ctx, type, name, span);
            hmput(ctx->var_alloca_map, vid, alloca_id);

            if (stmt->let.init) {
                IronLIR_ValueId init_val = lower_expr_as(ctx, stmt->let.init, type);
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    iron_lir_store(ctx->current_func, ctx->current_block,
                                   alloca_id, init_val, span);
                }
                /* `val s: Shape = obj` copies obj into the binding: the
                 * copy is fixed up (rc fields retained, copy block run) as
                 * a `var` binding's is. It was a bytewise copy, so dropping
                 * the binding released the rc fields obj still held.
                 * `E.A(s) -> ...` views the payload its subject owns, as a
                 * list payload is viewed: an interface value is never
                 * copied implicitly (#1376), so it is neither fixed up nor
                 * dropped. */
                if (!stmt->let.borrows)
                    emit_copy_fixup_at(ctx, stmt->let.init, type, alloca_id, span);
            }
            /* Phase 24 DROP-01 (Plan 24-02): push drop entry for interface-alloca binding */
            if (!var_is_capture(ctx, vid) && !stmt->let.borrows &&
                type_needs_drop(type, ctx->program) && ctx->defer_depth > 0 &&
                ctx->drop_stacks && ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
            }
        } else {
            /* Immutable val: bind directly to the init value (no alloca needed).
             * This avoids inserting an alloca into the entry block after it may
             * have been terminated by a branch instruction.
             * EXCEPTION: if the type has a drop block, we need a stable alloca
             * address to pass as T* to the drop function at scope exit.
             * In that case, promote to alloca+store even though it is nominally
             * immutable (from the IR perspective there will be no further stores). */
            /* Heap/rc allocations are tracked by value type Iron_FatPtr / T*;
             * their drop fires on the explicit `free` instruction, NOT at scope
             * exit.  Promoting them to alloca here would store Iron_FatPtr into
             * a T-sized slot → C type mismatch.  Exclude them. */
            /* Phase 28 ARENA-03 (Plan 28-04): arena allocations are owned by
             * the arena and freed in bulk at reset / arena-drop — they MUST
             * NOT push a scope-exit drop entry (this is the codegen counterpart
             * of the W0605 non-trivial-destructor warning). Treat them exactly
             * like heap/rc bindings, which already skip the drop alloca. */
            bool init_is_heap_or_rc = stmt->let.init &&
                (stmt->let.init->kind == IRON_HIR_EXPR_HEAP ||
                 stmt->let.init->kind == IRON_HIR_EXPR_RC ||
                 stmt->let.init->kind == IRON_HIR_EXPR_ARENA_ALLOC);
            /* A pattern's payload of a recursive enum views the cells the
             * subject owns: it is neither copied nor dropped. Any other
             * binding (an alias of another binding included) gets cells of
             * its own through the copy glue and frees them (#483: the alias
             * shared them and both freed them). */
            bool enum_borrows = type && type->kind == IRON_TYPE_ENUM &&
                                enum_has_boxed_payload(type) && stmt->let.borrows;
            /* `Bag.Items(xs) -> ...`: xs views the subject's list, which
             * the subject frees. It was copied bytewise and freed at the
             * arm's end, so the next match on the subject, or its own drop,
             * freed the buffer again. */
            bool pattern_borrows = stmt->let.borrows && iron_type_pattern_views_payload(type);
            if (!pattern_borrows && !enum_borrows) let_owned = true;
            /* The temporary of `val (a, b) = f()` or `= (xs, 1)`: its
             * elements move into the bindings, which drop them; the
             * temporary is not dropped. */
            const char *let_name = iron_hir_var_name(ctx->hir, vid);
            bool tuple_moved = type && type->kind == IRON_TYPE_TUPLE &&
                               iron_hir_tuple_temp_name_moves(let_name);
            bool needs_drop_alloca = stmt->let.init && !tuple_moved &&
                                     !init_is_heap_or_rc && !enum_borrows && !pattern_borrows &&
                                     type_needs_drop(type, ctx->program) &&
                                     ctx->defer_depth > 0 &&
                                     ctx->drop_stacks &&
                                     ctx->defer_depth <= (int)arrlen(ctx->drop_stacks);
            if (needs_drop_alloca) {
                /* Promote to alloca+store so we have a stable T* for drop. */
                const char *vname = iron_hir_var_name(ctx->hir, vid);
                IronLIR_ValueId alloca_id = emit_alloca_in_entry(ctx, type, vname, span);
                hmput(ctx->var_alloca_map, vid, alloca_id);
                IronLIR_ValueId init_val = lower_expr_as(ctx, stmt->let.init, type);
                tag_arena_ctor_binding(ctx, init_val, vid);
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    iron_lir_store(ctx->current_func, ctx->current_block,
                                   alloca_id, init_val, span);
                }
                emit_copy_fixup_at(ctx, stmt->let.init, type, alloca_id, span);
                /* Push drop entry using alloca_id (is_direct_value=false → &alloca) */
                IronLIR_DropEntry de = { alloca_id, type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
            } else {
                if (stmt->let.init) {
                    IronLIR_ValueId init_val = lower_expr_as(ctx, stmt->let.init, type);
                    /* (A borrowing enum binding is not dropped: a copy of
                     * its cells would leak.) */
                    if (!init_is_heap_or_rc && !pattern_borrows && !enum_borrows)
                        init_val = copy_for_new_owner(ctx, stmt->let.init,
                                                      init_val, type, span);
                    /* A copy of a place that keeps an array in its bytes
                     * is stored where nothing else writes: bound to the
                     * read alone, a view of the binding was a view of the
                     * place it was copied from, and read what was written
                     * there later (#3223). (The temporary of a
                     * destructuring is only taken apart.) */
                    if (!stmt->let.borrows && !init_is_heap_or_rc && !tuple_moved &&
                        value_names_place(ctx, init_val) && type_keeps_array_inline(type, NULL) &&
                        ctx->current_block && !block_is_terminated(ctx->current_block)) {
                        IronLIR_ValueId own = emit_alloca_in_entry(
                            ctx, type, iron_hir_var_name(ctx->hir, vid), span);
                        hmput(ctx->var_alloca_map, vid, own);
                        iron_lir_store(ctx->current_func, ctx->current_block, own, init_val, span);
                    } else {
                        hmput(ctx->val_binding_map, vid, init_val);
                        hmput(ctx->var_scope_map, vid, cur_scope_id(ctx));
                        /* The value belongs to the scope that first bound it: a
                         * second name for it (`val b = a` in another block, a
                         * name for a parameter) shares its storage, and tagging
                         * it with the later block made `&a` carry the generation
                         * of a block that may never be entered. */
                        if (hmgeti(ctx->current_func->val_scopes, init_val) < 0 &&
                            !(init_val >= 1 &&
                              init_val <= (IronLIR_ValueId)ctx->current_func->param_count))
                            hmput(ctx->current_func->val_scopes, init_val, cur_scope_id(ctx));
                        if (hmgeti(ctx->current_func->value_names, init_val) < 0) {
                            hmput(ctx->current_func->value_names, init_val,
                                  iron_hir_var_name(ctx->hir, vid));
                        } else if (iron_lir_emit_debug_build() && init_val != IRON_LIR_VALUE_INVALID &&
                                   ctx->current_block && !block_is_terminated(ctx->current_block) &&
                                   iron_hir_var_name(ctx->hir, vid)) {
                            /* --debug: `val b = a` shares a's value, which
                             * already carries a's name, so no debugger listed
                             * b. A slot of its own, written once here, names
                             * it (the program keeps using the value). */
                            IronLIR_ValueId shadow = emit_alloca_in_entry(
                                ctx, type, iron_hir_var_name(ctx->hir, vid), span);
                            iron_lir_store(ctx->current_func, ctx->current_block, shadow,
                                           init_val, span);
                        }
                        tag_arena_ctor_binding(ctx, init_val, vid);
                        /* Phase 26 POL-06 / Phase 27 POL-08 / Phase 37 rc-balance:
                         * rc-like val bindings (rc T, weak rc T, rc T?).
                         * Lifecycle:
                         *   - owned-producing initializers (fresh rc alloc, call
                         *     results — STMT_RETURN retains before cleanup so a
                         *     returned rc arrives at +1 — weak rc null,
                         *     .downgrade(), .upgrade()) transfer their +1 to the
                         *     binding: NO retain here. Retaining call results
                         *     double-counted them (leak of exactly 1 per call).
                         *   - aliasing an existing binding copies a pointer: emit
                         *     the matching retain so the alias owns its own count
                         *     (conditional on .has_value for rc T?).
                         *   - scope exit emits the matching release per the
                         *     drop_stacks entry pushed here, regardless of source.
                         *     (M1: NULLABLE(rc T) previously had NO entry, so
                         *     upgrade()'s +1 strong ref leaked and the final drop
                         *     never fired.)
                         * Note: the .alloca_id field of IronLIR_DropEntry holds
                         * the direct-value ID here (is_direct_value == true). */
                        if (type_is_rc_like(type) &&
                            ctx->defer_depth > 0 &&
                            ctx->drop_stacks &&
                            ctx->defer_depth <= (int)arrlen(ctx->drop_stacks)) {
                            if (!rc_expr_transfers_ownership(stmt->let.init)) {
                                emit_rc_retain_for_type(ctx, type, init_val, span);
                            }
                            IronLIR_DropEntry de = { init_val, type, true, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
                            arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
                        }
                    }
                }
            }
        }
        /* A binding some take() moves (#1473): its scope-exit drop tests a
         * flag, false from here, that take() sets. (A binding with no
         * drop needs none: moving it is reading it.) */
        if ((ctx->hir->name_table[vid].is_taken ||
             (ctx->hir->name_table[vid].starts_unset && type_may_run_user_drop(ctx, type, 0))) &&
            drops_before >= 0 &&
            let_depth <= (int)arrlen(ctx->drop_stacks) &&
            hmgeti(ctx->var_alloca_map, vid) >= 0 &&
            ctx->current_block && !block_is_terminated(ctx->current_block)) {
            IronLIR_ValueId slot = hmget(ctx->var_alloca_map, vid);
            IronLIR_DropEntry *list = ctx->drop_stacks[let_depth - 1];
            for (int di = drops_before; di < (int)arrlen(list); di++) {
                if (list[di].alloca_id != slot || list[di].is_direct_value || list[di].is_cell ||
                    list[di].is_arena_pop || list[di].scope_leave || list[di].env_drop_name)
                    continue;
                Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
                IronLIR_ValueId flag = emit_alloca_in_entry(ctx, bt, "__moved", span);
                /* (The binding of a value match of a type with a destructor
                 * holds nothing until an arm stores its value, #2245.) */
                IronLIR_Instr *no = iron_lir_const_bool(ctx->current_func, ctx->current_block,
                                                        ctx->hir->name_table[vid].starts_unset,
                                                        bt, span);
                iron_lir_store(ctx->current_func, ctx->current_block, flag, no->id, span);
                list[di].moved_flag = flag;
                hmput(ctx->take_flags, vid, flag);
                break;
            }
        }
        /* The binding is destroyed at scope exit and its destruction can
         * run a drop block: the locals declared from here on end before it
         * (see open_scope_after_droppable). */
        if (drops_before >= 0 && ctx->defer_depth == let_depth &&
            let_depth <= (int)arrlen(ctx->drop_stacks) &&
            (int)arrlen(ctx->drop_stacks[let_depth - 1]) > drops_before &&
            type_may_run_user_drop(ctx, type, 0))
            open_scope_after_droppable(ctx);
        /* A local with a value of its own owns it (round_mark_owned). */
        if (let_owned) round_mark_owned(ctx, vid, type, let_first_value);
        break;
    }

    case IRON_HIR_STMT_ASSIGN: {
        /* A view variable that is given a view of a part of the variable
         * of a round belongs to that round from here on, as a binding
         * does (`w = x.names.view()`, then `w[0].bytes()`). */
        if (ctx->view_rounds_open > 0 && stmt->assign.target && stmt->assign.value &&
            stmt->assign.target->kind == IRON_HIR_EXPR_IDENT &&
            stmt->assign.target->ident.var_id != IRON_HIR_VAR_INVALID &&
            stmt->assign.value->type && stmt->assign.value->type->kind == IRON_TYPE_VIEW) {
            struct ViewRound *vk = view_keep_round_of(ctx, stmt->assign.value);
            if (vk)
                hmput(ctx->view_keep_rounds, stmt->assign.target->ident.var_id,
                      (int)(vk - ctx->view_rounds) + 1);
        }
        /* Asked when the store is done and what it replaced is released
         * (a part with a `drop` block stops there, as before). The target
         * is named a second time for the question, so only one that runs
         * no code is asked for. */
        IronHIR_Expr *asked = stmt->assign.target;
        struct AskedIndexes outer_indexes = ctx->asked_indexes;
        struct AskedIndexes indexes = { { NULL }, { 0 }, 0, false };
        if (asked && !type_holds_declared_nocopy(asked->type, 0)) asked = NULL;
        IronHIR_Expr **asked_handle = asked ? place_temp_handle(asked) : NULL;
        if (asked && !asked_handle) asked_handle = place_temp_pointer(asked);
        /* An index that runs code (`hs[next()].c = Conn()`) is run once:
         * its value is kept for the second reading. What else the target
         * runs (a call it is read out of) is not named twice. */
        for (const IronHIR_Expr *e = asked; e && asked;) {
            OperandScan scan = { IRON_HIR_VAR_INVALID, false, false, ctx, false, false };
            if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
                e = e->field_access.object;
            } else if (e->kind == IRON_HIR_EXPR_INDEX) {
                operand_scan(e->index.index, &scan, 0);
                if (scan.runs) {
                    if (indexes.count < 4) {
                        indexes.expr[indexes.count] = e->index.index;
                        indexes.value[indexes.count++] = IRON_LIR_VALUE_INVALID;
                    } else {
                        asked = NULL;
                    }
                }
                e = e->index.array;
            } else {
                operand_scan(e, &scan, 0);
                /* (a call that made the handle or the pointer the target
                 * is read through is evaluated once into a slot, below) */
                if (scan.runs && !(asked_handle && *asked_handle == e)) asked = NULL;
                /* An init writes a value that no call has been given yet:
                 * where it is built over a place that held one, the
                 * assignment that put it there asks. */
                if (ctx->cur_is_init && e->kind == IRON_HIR_EXPR_IDENT && e->ident.name &&
                    strcmp(e->ident.name, "self") == 0)
                    asked = NULL;
                break;
            }
        }
        if (!asked) indexes.count = 0;
        ctx->asked_indexes = indexes;
        ReplacedValue replaced = { IRON_LIR_VALUE_INVALID, NULL, false, IRON_LIR_VALUE_INVALID };
        switch (0) { default: {
        /* Evaluate RHS value */
        IronLIR_ValueId val = lower_expr(ctx, stmt->assign.value);
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;
        /* A handle a call made for the target (`f().inner.v = 1`,
         * `m.lock().get().name = s`) is evaluated once, after the value,
         * and kept in a slot of its own for the store: the target then
         * starts at that slot like one that starts at a binding, and the
         * handle is released after the store. Lowered as a read, the call
         * ran once for the old value of the field and once for the store,
         * a store below the first field went to a copy and was lost, and
         * the handle was never released (#1861). */
        IronHIR_Expr **tmp_handle = place_temp_handle(stmt->assign.target);
        /* (the pointer a call returned, where the assignment asks) */
        if (!tmp_handle && asked) tmp_handle = place_temp_pointer(stmt->assign.target);
        IronHIR_Expr *tmp_handle_expr = NULL;
        IronLIR_ValueId tmp_handle_slot = IRON_LIR_VALUE_INVALID;
        if (tmp_handle) {
            tmp_handle_expr = *tmp_handle;
            IronLIR_ValueId hv = lower_expr(ctx, tmp_handle_expr);
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;
            tmp_handle_slot = emit_alloca_in_entry(ctx, tmp_handle_expr->type,
                                                   "__assign_handle", span);
            iron_lir_store(ctx->current_func, ctx->current_block, tmp_handle_slot, hv, span);
            IronHIR_VarId hvid = iron_hir_alloc_var(ctx->hir, "__assign_handle",
                                                    tmp_handle_expr->type, false);
            hmput(ctx->var_alloca_map, hvid, tmp_handle_slot);
            *tmp_handle = iron_hir_expr_ident(ctx->hir, hvid, iron_hir_var_name(ctx->hir, hvid),
                                              tmp_handle_expr->type, tmp_handle_expr->span);
        }
        /* The slot's own type decides T -> T? wrapping: a narrowed
         * identifier's HIR type is the unwrapped T. An rc value is wrapped
         * here; any other value after copy_for_new_owner has fixed up the
         * copy as its own type (`opt_field = holder` where the object holds
         * a shared field or has a copy block, #1121). */
        Iron_Type *slot_t = stmt->assign.target ? stmt->assign.target->type : NULL;
        bool wrap_after_copy = false;
        {
            if (stmt->assign.target && stmt->assign.target->kind == IRON_HIR_EXPR_IDENT) {
                ptrdiff_t sai = hmgeti(ctx->var_alloca_map,
                                       stmt->assign.target->ident.var_id);
                if (sai >= 0) {
                    IronLIR_ValueId sid = ctx->var_alloca_map[sai].value;
                    IronLIR_Instr *sin = ((ptrdiff_t)sid < arrlen(ctx->current_func->value_table))
                        ? ctx->current_func->value_table[sid] : NULL;
                    if (sin && sin->kind == IRON_LIR_ALLOCA && sin->alloca.alloc_type)
                        slot_t = sin->alloca.alloc_type;
                }
            }
            wrap_after_copy = slot_t && !type_is_rc_like(slot_t);
            if (!wrap_after_copy) val = coerce_to_optional(ctx, val, slot_t, span);
        }

        /* Phase 26 POL-06 (Plan 26-02) + Phase 37 rc-balance (M4): rc copy
         * site. For non-IDENT targets (field/index slots) an rc RHS keeps the
         * unconditional retain — the slot takes a counted alias. For IDENT
         * targets the retain is ownership-aware (below): owned-producing RHS
         * (fresh alloc, call result, downgrade/upgrade) transfers its +1, an
         * aliasing RHS is retained; and the value PREVIOUSLY in the target is
         * released after the store — reassignment used to leak the old
         * reference on every store. */
        Iron_Type *rhs_type = stmt->assign.value ? stmt->assign.value->type : NULL;

        /* Determine target: IDENT -> store to alloca, FIELD_ACCESS -> SET_FIELD, INDEX -> SET_INDEX */
        IronHIR_Expr *target = stmt->assign.target;
        if (target->kind == IRON_HIR_EXPR_IDENT) {
            IronHIR_VarId vid = target->ident.var_id;
            ptrdiff_t ai = hmgeti(ctx->var_alloca_map, vid);
            /* Module global (2026-07 remediation): marker-ident target —
             * STORE through the per-function slot (a write to the static).
             * Falls into the same rc-discipline as a var-local slot below.
             * The FIRST assignment (from __iron_module_init) release-olds a
             * zero-initialized static: iron_rc_release(NULL) is a no-op and
             * the nullable-rc conditional release is guarded on .has_value,
             * so the zero old value is safe on every path. */
            IronLIR_ValueId gslot = IRON_LIR_VALUE_INVALID;
            if (ai < 0) gslot = global_ident_slot(ctx, target);
            if (ai >= 0 || gslot != IRON_LIR_VALUE_INVALID) {
                IronLIR_ValueId slot = (ai >= 0) ? ctx->var_alloca_map[ai].value
                                                 : gslot;
                Iron_Type *tgt_type = target->type ? target->type : rhs_type;
                IronLIR_Instr *slot_def =
                    (slot != IRON_LIR_VALUE_INVALID &&
                     slot < (IronLIR_ValueId)arrlen(ctx->current_func->value_table))
                    ? ctx->current_func->value_table[slot] : NULL;
                IronLIR_Instr *val_def =
                    (val != IRON_LIR_VALUE_INVALID &&
                     val < (IronLIR_ValueId)arrlen(ctx->current_func->value_table))
                    ? ctx->current_func->value_table[val] : NULL;
                /* A heap/arena binding has value type T in HIR but its slot
                 * stores the checked Iron_FatPtr handle. Reassignment with a
                 * fresh allocation must replace that handle directly; copying
                 * the pointee here produced `Iron_FatPtr = Iron_T` invalid C
                 * and would discard the generation metadata. */
                bool replacing_fat_handle =
                    slot_def && slot_def->kind == IRON_LIR_ALLOCA &&
                    slot_def->alloca.alloc_type &&
                    slot_def->alloca.alloc_type->kind == IRON_TYPE_PTR &&
                    !slot_def->alloca.alloc_type->ptr.is_unchecked &&
                    val_def && (val_def->kind == IRON_LIR_HEAP_ALLOC ||
                                val_def->kind == IRON_LIR_ARENA_ALLOC);
                bool tgt_rc = type_is_rc_like(tgt_type);
                /* (A narrowed target's type is already the unwrapped T.) */
                Iron_Type *copy_t = wrap_after_copy
                    ? copy_type_before_wrap(stmt->assign.value, slot_t) : tgt_type;
                if (copy_t == slot_t && slot_t != tgt_type) copy_t = tgt_type;
                IronLIR_ValueId old_val = IRON_LIR_VALUE_INVALID;
                /* A droppable object slot: fix up a copied value for its new
                 * owner, then drop the outgoing value before the store (the
                 * fixup runs first, so `x = x` stays balanced). A module
                 * global's first write (from __iron_module_init) replaces a
                 * zeroed static, which is never dropped. */
                if (replacing_fat_handle) {
                    /* Escape analysis requires the previous allocation to be
                     * explicitly freed or leaked before reaching this store. */
                } else if (!tgt_rc && (type_needs_drop(tgt_type, ctx->program) ||
                           resource_destroy_helper(ctx, tgt_type, &(const Iron_Type *){NULL}))) {
                    val = copy_for_new_owner(ctx, stmt->assign.value, val,
                                             copy_t, span);
                    bool module_init = ctx->current_func && ctx->current_func->name &&
                        strcmp(ctx->current_func->name, "__iron_module_init") == 0;
                    /* (A binding take() may have moved is dropped only if
                     * it still holds its value, #1473.) */
                    if (!module_init) {
                        ptrdiff_t tfi = ai >= 0 ? hmgeti(ctx->take_flags, vid) : -1;
                        Iron_Type *held_t = slot_def && slot_def->kind == IRON_LIR_ALLOCA
                                            ? slot_def->alloca.alloc_type : NULL;
                        if (held_t && held_t->kind != IRON_TYPE_PTR &&
                            replaced_value_runs_code(ctx, held_t)) {
                            /* (The flag is read here: the store sets it.) */
                            if (tfi >= 0) {
                                IronLIR_ValueId was = emit_alloca_in_entry(
                                    ctx, iron_type_make_primitive(IRON_TYPE_BOOL),
                                    "__replaced_moved", span);
                                IronLIR_Instr *flag = iron_lir_load(
                                    ctx->current_func, ctx->current_block,
                                    ctx->take_flags[tfi].value,
                                    iron_type_make_primitive(IRON_TYPE_BOOL), span);
                                iron_lir_store(ctx->current_func, ctx->current_block, was,
                                               flag->id, span);
                                replaced.moved = was;
                            }
                            move_replaced(ctx, &replaced, slot, held_t, span);
                        } else {
                            IronLIR_Block *join_b = tfi >= 0
                                ? begin_unless_moved(ctx, ctx->take_flags[tfi].value, span) : NULL;
                            emit_owned_drop(ctx, slot, tgt_type, span);
                            end_unless_moved(ctx, join_b, span);
                        }
                    }
                } else if (!tgt_rc) {
                    val = copy_for_new_owner(ctx, stmt->assign.value, val,
                                             copy_t, span);
                }
                if (wrap_after_copy) val = coerce_to_optional(ctx, val, slot_t, span);
                if (tgt_rc) {
                    if (!rc_expr_transfers_ownership(stmt->assign.value)) {
                        emit_rc_retain_for_type(ctx, tgt_type, val, span);
                    }
                    /* Load the outgoing value BEFORE the store; release it
                     * AFTER so a drop body triggered by the release can never
                     * observe the slot mid-update (retain-new/store/release-old
                     * order also makes self-assignment safe). */
                    old_val = iron_lir_load(ctx->current_func,
                                            ctx->current_block,
                                            slot, tgt_type, span)->id;
                }
                iron_lir_store(ctx->current_func, ctx->current_block,
                               slot, val, span);
                if (tgt_rc && old_val != IRON_LIR_VALUE_INVALID) {
                    emit_rc_release_for_type(ctx, tgt_type, old_val, span);
                }
                /* The binding holds a value again. */
                if (ai >= 0 && hmgeti(ctx->take_flags, vid) >= 0 && ctx->current_block &&
                    !block_is_terminated(ctx->current_block)) {
                    Iron_Type *bt = iron_type_make_primitive(IRON_TYPE_BOOL);
                    IronLIR_Instr *no = iron_lir_const_bool(ctx->current_func, ctx->current_block,
                                                            false, bt, span);
                    iron_lir_store(ctx->current_func, ctx->current_block,
                                   hmget(ctx->take_flags, vid), no->id, span);
                }
            }
        } else if (target->kind == IRON_HIR_EXPR_FIELD_ACCESS) {
            /* The object owns its fields: a new rc value takes its own
             * reference unless the RHS hands one over; a copied object is
             * fixed up. The outgoing value is released / dropped, except in
             * init, where fields start unset. */
            Iron_Type *fld_t = target->type ? target->type : rhs_type;
            bool fld_rc = type_is_rc_like(fld_t);
            bool fld_drop = !fld_rc && type_needs_drop(fld_t, ctx->program);
            if (fld_rc) {
                if (!rc_expr_transfers_ownership(stmt->assign.value))
                    emit_rc_retain_for_type(ctx, fld_t, val, span);
            } else {
                val = copy_for_new_owner(ctx, stmt->assign.value, val,
                                         wrap_after_copy ? copy_type_before_wrap(stmt->assign.value, fld_t)
                                                         : fld_t, span);
            }
            if (wrap_after_copy) val = coerce_to_optional(ctx, val, slot_t, span);
            IronLIR_ValueId fld_old = IRON_LIR_VALUE_INVALID;
            /* The receiver is evaluated once: lowered a second time for
             * the store, an index or a call inside it ran twice
             * (`xs[next()].name = s`). */
            IronLIR_ValueId fobj = IRON_LIR_VALUE_INVALID;
            if (!ctx->cur_is_init && (fld_rc || fld_drop)) {
                fobj = lower_expr(ctx, target->field_access.object);
                IronLIR_Instr *gf = iron_lir_get_field(ctx->current_func,
                    ctx->current_block, fobj, target->field_access.field, fld_t, span);
                if (fld_rc) {
                    fld_old = gf->id;
                } else if (replaced_value_runs_code(ctx, fld_t)) {
                    move_replaced(ctx, &replaced, gf->id, fld_t, span);
                } else {
                    emit_drop_glue_call(ctx, gf->id, span);
                }
            }
            /* PARM-02: when the object is a `var` param, mutate the alloca
             * slot IN PLACE (SET_FIELD on the alloca id). Lowering the
             * object via lower_expr yields a LOAD, and var-param loads are
             * exempt from store→load forwarding — the
             * SET_FIELD would mutate a dead struct copy and the write
             * would vanish (composite game_loop_headless regression). */
            IronLIR_ValueId obj = IRON_LIR_VALUE_INVALID;
            if (target->field_access.object &&
                target->field_access.object->kind == IRON_HIR_EXPR_IDENT &&
                hmgeti(ctx->var_param_ids,
                       target->field_access.object->ident.var_id) >= 0) {
                ptrdiff_t fai = hmgeti(ctx->var_alloca_map,
                                       target->field_access.object->ident.var_id);
                if (fai >= 0) obj = ctx->var_alloca_map[fai].value;
            }
            /* Module global (2026-07 remediation): same in-place rule —
             * SET_FIELD on the slot of a global holding its value in place
             * writes the static's field directly (lowering the object yields
             * a LOAD whose emitted value is a struct COPY; the write would
             * vanish). emit_c's SET_FIELD arm renders a slot object as
             * `_vSlot->field = ...`. A global `shared` / `weak` handle or
             * pointer writes through the loaded handle instead (#1531). */
            if (obj == IRON_LIR_VALUE_INVALID) {
                obj = global_value_place(ctx, target->field_access.object);
            }
            if (obj == IRON_LIR_VALUE_INVALID) {
                obj = fobj != IRON_LIR_VALUE_INVALID
                    ? fobj : lower_expr(ctx, target->field_access.object);
            }
            iron_lir_set_field(ctx->current_func, ctx->current_block,
                               obj, target->field_access.field, val, span);
            if (fld_old != IRON_LIR_VALUE_INVALID)
                emit_rc_release_for_type(ctx, fld_t, fld_old, span);
        } else if (target->kind == IRON_HIR_EXPR_INDEX) {
            /* The list owns its elements: take ownership of the new value
             * (see push), then release / drop the element it replaces. */
            Iron_Type *el_t = target->type ? target->type : rhs_type;
            bool el_rc = type_is_rc_like(el_t);
            bool el_drop = !el_rc && type_needs_drop(el_t, ctx->program);
            /* An interface list's set helper drops the element it replaces
             * in place: a read of it is a view into the list's storage,
             * which the store moves or overwrites (#180). */
            Iron_Type *set_arr_t = target->index.array ? target->index.array->type : NULL;
            if (set_arr_t && set_arr_t->kind == IRON_TYPE_ARRAY && !set_arr_t->array.is_bounded &&
                set_arr_t->array.elem && set_arr_t->array.elem->kind == IRON_TYPE_INTERFACE)
                el_drop = false;
            if (el_rc) {
                if (!rc_expr_transfers_ownership(stmt->assign.value))
                    emit_rc_retain_for_type(ctx, el_t, val, span);
            } else {
                val = copy_for_new_owner(ctx, stmt->assign.value, val,
                                         wrap_after_copy ? copy_type_before_wrap(stmt->assign.value, el_t)
                                                         : el_t, span);
            }
            if (wrap_after_copy) val = coerce_to_optional(ctx, val, slot_t, span);
            IronLIR_ValueId el_old = IRON_LIR_VALUE_INVALID;
            /* PARM-02: same in-place rule for element writes through a
             * `var` array param. */
            IronLIR_ValueId arr = IRON_LIR_VALUE_INVALID;
            if (target->index.array &&
                target->index.array->kind == IRON_HIR_EXPR_IDENT &&
                hmgeti(ctx->var_param_ids,
                       target->index.array->ident.var_id) >= 0) {
                ptrdiff_t iai = hmgeti(ctx->var_alloca_map,
                                       target->index.array->ident.var_id);
                if (iai >= 0) arr = ctx->var_alloca_map[iai].value;
            }
            /* The array is found after an index that runs code (#2892):
             * the value has run already, and the store, and the read of
             * the element it replaces, go where the index left the
             * array. */
            bool after_failed = false;
            IronHIR_Expr *arr_after = arr == IRON_LIR_VALUE_INVALID
                ? store_target_after(ctx, target->index.array, target->index.index, NULL,
                                     &after_failed)
                : NULL;
            if (after_failed) break;
            if (arr == IRON_LIR_VALUE_INVALID && !arr_after) {
                arr = lower_expr(ctx, target->index.array);
            }
            IronLIR_ValueId idx = lower_expr(ctx, target->index.index);
            if (arr_after) arr = lower_expr(ctx, arr_after);
            if (el_rc || el_drop) {
                /* A `var` array param's `arr` is its slot; read through a
                 * load of it (an identifier, so no repeated side effects). */
                bool arr_is_slot = target->index.array &&
                    target->index.array->kind == IRON_HIR_EXPR_IDENT &&
                    hmgeti(ctx->var_param_ids, target->index.array->ident.var_id) >= 0;
                IronLIR_ValueId get_arr = arr_is_slot
                    ? lower_expr(ctx, target->index.array) : arr;
                IronLIR_Instr *gi = iron_lir_get_index(ctx->current_func,
                    ctx->current_block, get_arr, idx, el_t, span);
                if (target->index.unchecked) gi->index.bounds_unchecked = true;
                if (el_rc) {
                    el_old = gi->id;
                } else {
                    IronLIR_ValueId os = emit_alloca_in_entry(ctx, el_t, "__old_elem", span);
                    iron_lir_store(ctx->current_func, ctx->current_block, os, gi->id, span);
                    el_old = os;
                    /* The element is released out of this copy, after the
                     * store: an arm of a match that holds the element, or
                     * a place in it, follows it there (#1994). */
                    /* Only an element that keeps an enum inside itself can
                     * be, or hold, such a place: a string, a list, a map
                     * and a function value keep what they own elsewhere,
                     * and that is released where it is. */
                    bool el_inline = el_t && (el_t->kind == IRON_TYPE_ENUM ||
                        el_t->kind == IRON_TYPE_OBJECT || el_t->kind == IRON_TYPE_TUPLE ||
                        el_t->kind == IRON_TYPE_NULLABLE || el_t->kind == IRON_TYPE_INTERFACE ||
                        (el_t->kind == IRON_TYPE_ARRAY &&
                         (el_t->array.size >= 0 || el_t->array.is_bounded)));
                    IronLIR_Instr *mref = el_inline
                        ? iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                            "$match_moved", NULL, span)
                        : NULL;
                    if (mref) {
                        IronLIR_ValueId margs[2] = { gi->id, os };
                        iron_lir_call(ctx->current_func, ctx->current_block, NULL, mref->id,
                                      margs, 2, NULL, span);
                    }
                }
            }
            IronLIR_Instr *si = iron_lir_set_index(ctx->current_func, ctx->current_block,
                                                   arr, idx, val, span);
            /* (`xs.set_unchecked(i, v)` on inline elements, above) */
            if (target->index.unchecked) si->index.bounds_unchecked = true;
            if (el_old != IRON_LIR_VALUE_INVALID) {
                if (el_rc) {
                    emit_rc_release_for_type(ctx, el_t, el_old, span);
                } else if (replaced_value_runs_code(ctx, el_t)) {
                    replaced.slot = el_old;
                    replaced.type = el_t;
                } else {
                    emit_drop_glue_call(ctx, el_old, span);
                }
            }
        } else if (ctx->diags) {
            /* The type checker rejects every other target (E0389); never
             * lower an assignment to a store that is not there (#1814). */
            iron_diag_emit(ctx->diags, ctx->lir_arena, IRON_DIAG_ERROR,
                           IRON_ERR_LOWER_INVALID_ASSIGN, span,
                           "internal: assignment target is not a place",
                           NULL);
        }
        if (tmp_handle) {
            /* The question is asked while the target starts at the slot
             * of the handle. */
            for (int i = 0; i < ctx->asked_indexes.count; i++) {
                IronLIR_ValueId iv = ctx->asked_indexes.value[i];
                if (iv == IRON_LIR_VALUE_INVALID || iv == ASKED_INDEX_TWICE) asked = NULL;
            }
            if (asked && ctx->current_block && !block_is_terminated(ctx->current_block)) {
                ctx->asked_indexes.replay = true;
                note_nocopy_replace(ctx, asked, span);
            }
            asked = NULL;
            /* (before the handle, which may be the last one of the object
             * the place is in, is given back) */
            release_replaced(ctx, &replaced, span);
            *tmp_handle = tmp_handle_expr;
            if (tmp_handle_expr->type && tmp_handle_expr->type->kind != IRON_TYPE_PTR &&
                ctx->current_block && !block_is_terminated(ctx->current_block)) {
                IronLIR_ValueId hv = iron_lir_load(ctx->current_func, ctx->current_block,
                                                   tmp_handle_slot, tmp_handle_expr->type,
                                                   span)->id;
                emit_rc_release_for_type(ctx, tmp_handle_expr->type, hv, span);
            }
        }
        } }
        /* (an index the store did not lower as one value, or lowered
         * where this point is not reached from, is not read again) */
        for (int i = 0; i < ctx->asked_indexes.count; i++) {
            IronLIR_ValueId iv = ctx->asked_indexes.value[i];
            if (iv == IRON_LIR_VALUE_INVALID || iv == ASKED_INDEX_TWICE) asked = NULL;
        }
        if (asked && ctx->current_block && !block_is_terminated(ctx->current_block)) {
            ctx->asked_indexes.replay = true;
            note_nocopy_replace(ctx, asked, span);
        }
        /* The question names the place again, so it comes before the code
         * the release runs, which may change what the place is read
         * through (#2805). */
        release_replaced(ctx, &replaced, span);
        ctx->asked_indexes = outer_indexes;
        break;
    }

    case IRON_HIR_STMT_IF: {
        /* Evaluate condition */
        IronLIR_ValueId cond = lower_expr(ctx, stmt->if_else.condition);
        finish_statement_temps(ctx, span);
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;

        IronLIR_Block *then_block  = new_block(ctx, make_label(ctx, "if_then"));
        IronLIR_Block *merge_block = new_block(ctx, make_label(ctx, "if_merge"));
        IronLIR_Block *else_block  = stmt->if_else.else_body
            ? new_block(ctx, make_label(ctx, "if_else"))
            : merge_block;

        /* The keep of a round may end once the condition is read, and on
         * the way past the body (round_offer_end). */
        round_offer_end(ctx, span);

        /* Emit BRANCH terminator */
        IronLIR_Instr *if_branch = iron_lir_branch(ctx->current_func, ctx->current_block, cond,
                                                   then_block->id, else_block->id, span);
        if (!stmt->if_else.else_body) round_note_edge(ctx, if_branch, merge_block->id, span);

        /* Lower then body (push defer scope to track block-level defers) */
        switch_block(ctx, then_block);
        push_defer_scope(ctx);
        int then_base_depth = ctx->defer_depth;
        lower_block_stmts(ctx, stmt->if_else.then_body);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            /* Emit scope-level defers before leaving then block */
            emit_scope_defers(ctx, then_base_depth - 1, span);
            if (!block_is_terminated(ctx->current_block))
                iron_lir_jump(ctx->current_func, ctx->current_block, merge_block->id, span);
        }
        pop_defer_scope(ctx);

        /* Lower else body (if present) */
        if (stmt->if_else.else_body) {
            switch_block(ctx, else_block);
            push_defer_scope(ctx);
            int else_base_depth = ctx->defer_depth;
            lower_block_stmts(ctx, stmt->if_else.else_body);
            if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                emit_scope_defers(ctx, else_base_depth - 1, span);
                if (!block_is_terminated(ctx->current_block))
                    iron_lir_jump(ctx->current_func, ctx->current_block, merge_block->id, span);
            }
            pop_defer_scope(ctx);
        }

        switch_block(ctx, merge_block);
        break;
    }

    case IRON_HIR_STMT_WHILE: {
        /* Create blocks: header, body, exit */
        IronLIR_Block *header_block = new_block(ctx, make_label(ctx, "while_header"));
        IronLIR_Block *body_block   = new_block(ctx, make_label(ctx, "while_body"));
        IronLIR_Block *exit_block   = new_block(ctx, make_label(ctx, "while_exit"));

        /* Jump from current block to header */
        if (!block_is_terminated(ctx->current_block)) {
            iron_lir_jump(ctx->current_func, ctx->current_block, header_block->id, span);
        }

        /* Header: evaluate condition, branch to body or exit */
        switch_block(ctx, header_block);
        IronLIR_ValueId cond = lower_expr_region(ctx, stmt->while_loop.condition);
        finish_statement_temps(ctx, span);
        if (!block_is_terminated(ctx->current_block)) {
            iron_lir_branch(ctx->current_func, ctx->current_block, cond,
                            body_block->id, exit_block->id, span);
        }

        /* A range for's increment runs after the body and on `continue`. */
        IronLIR_Block *step_block = stmt->while_loop.step
            ? new_block(ctx, make_label(ctx, "while_step")) : NULL;
        IronLIR_BlockId next_id = step_block ? step_block->id : header_block->id;

        /* Body (push defer scope for loop body) */
        switch_block(ctx, body_block);
        push_defer_scope(ctx);
        int while_base_depth = ctx->defer_depth;
        struct HIR_LoopTarget lt = { exit_block->id, next_id, while_base_depth };
        arrput(ctx->loops, lt);
        lower_block_stmts(ctx, stmt->while_loop.body);
        arrpop(ctx->loops);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            emit_scope_defers(ctx, while_base_depth - 1, span);
            if (!block_is_terminated(ctx->current_block))
                iron_lir_jump(ctx->current_func, ctx->current_block, next_id, span); /* back-edge */
        }
        pop_defer_scope(ctx);

        if (step_block) {
            switch_block(ctx, step_block);
            lower_block_stmts(ctx, stmt->while_loop.step);
            if (ctx->current_block && !block_is_terminated(ctx->current_block))
                iron_lir_jump(ctx->current_func, ctx->current_block, header_block->id, span);
        }

        switch_block(ctx, exit_block);
        break;
    }

    case IRON_HIR_STMT_BREAK:
    case IRON_HIR_STMT_CONTINUE: {
        /* Run the defers and drops of every scope inside the loop body,
         * then leave it or go to its next iteration. (The checker rejects
         * a jump outside a loop; a lambda, defer or spawn body is its own
         * function or runs outside the loop's scopes.) */
        if (arrlen(ctx->loops) == 0 || !ctx->current_block ||
            block_is_terminated(ctx->current_block))
            break;
        struct HIR_LoopTarget lt = ctx->loops[arrlen(ctx->loops) - 1];
        emit_scope_defers(ctx, lt.base_depth - 1, span);
        if (!block_is_terminated(ctx->current_block))
            iron_lir_jump(ctx->current_func, ctx->current_block,
                          stmt->kind == IRON_HIR_STMT_BREAK ? lt.exit_id : lt.next_id, span);
        break;
    }

    case IRON_HIR_STMT_FOR: {
        /* for var in iterable { body }
         * Create: pre_header (init iter), header (check done), body, increment, exit */
        IronLIR_Block *pre_header = new_block(ctx, make_label(ctx, "for_pre"));
        IronLIR_Block *header     = new_block(ctx, make_label(ctx, "for_header"));
        IronLIR_Block *body_blk   = new_block(ctx, make_label(ctx, "for_body"));
        IronLIR_Block *inc_blk    = new_block(ctx, make_label(ctx, "for_inc"));
        IronLIR_Block *exit_blk   = new_block(ctx, make_label(ctx, "for_exit"));

        if (!block_is_terminated(ctx->current_block)) {
            iron_lir_jump(ctx->current_func, ctx->current_block, pre_header->id, span);
        }

        /* Pre-header: evaluate iterable, create iter alloca, init index to 0 */
        switch_block(ctx, pre_header);
        IronHIR_Expr *iterable = stmt->for_loop.iterable;
        bool blocks = iterable && iterable->kind == IRON_HIR_EXPR_METHOD_CALL &&
                      iterable->method_call.intrinsic == IRON_INTR_VIEW_BLOCKS;
        IronHIR_Expr *source = blocks ? iterable->method_call.object : iterable;
        /* A loop over a view of a list is the loop over the list (#2357). */
        IronHIR_Expr *slice_from = NULL, *slice_to = NULL;
        if (!blocks) source = for_view_list(ctx, source, stmt->for_loop.header_slice,
                                            &slice_from, &slice_to);
        /* A list a map lends is read in place by the whole loop: the
         * table stays pinned until the loop is left, on every way out. */
        int loan_scope_depth = 0;
        if (iron_hir_scope_map_loans(source)) {
            push_defer_scope(ctx);
            loan_scope_depth = ctx->defer_depth;
        }
        /* A loop over an array of fixed size or a bounded vector guards
         * the elements it has not finished reading against the release
         * of an object with a `drop` block (#2398). The lists the array
         * is read out of are pinned for it, so a computed index on the
         * way is evaluated once, here, as for the subject of a match
         * (match_subject_index_once): the array as it is lowered names
         * the same place when its lists are read again. */
        bool of_stage = ctx->stage_operand && ctx->stage_operand->kind == IRON_HIR_EXPR_IDENT &&
                        ctx->stage_operand->ident.var_id == stmt->for_loop.var_id;
        IronHIR_Expr *guard_lists[LOOP_GUARD_LISTS];
        int guard_list_count = 0;
        IronHIR_Expr *guarded = NULL;
        IronHIR_Expr *once = source;
        if (!blocks && !of_stage && loop_guard_wanted(ctx, source, false)) {
            guarded = source;
            if (match_subject_computes_inner_index(guarded))
                guarded = match_subject_index_once(ctx, guarded, 0);
            if (!ctx->current_block || block_is_terminated(ctx->current_block)) guarded = NULL;
            /* An element a `get` hands out is read where the list keeps
             * it, as an index reads it (match_hold_place): the array is
             * guarded there. */
            /* (What is lowered is the array with its index evaluated,
             * also when no guard is taken: the index is not run twice.) */
            if (guarded) once = guarded;
            if (guarded) guarded = match_hold_place(ctx, guarded, 0);
            if (guarded && !loop_guard_lists(guarded, guard_lists, LOOP_GUARD_LISTS, &guard_list_count)) guarded = NULL;
        }
        /* Where the elements are, for the calls that are lent the variable
         * (loop_track_start, #3042). */
        IronHIR_Expr *tracked = NULL;
        IronLIR_ValueId track_outer = IRON_LIR_VALUE_INVALID;
        if (!blocks && !of_stage && loop_guard_wanted(ctx, source, true)) {
            if (once == source && match_subject_computes_inner_index(source))
                once = match_subject_index_once(ctx, source, 0);
            tracked = loop_track_place(ctx, once, guarded, &track_outer);
        }
        IronLIR_ValueId iterable_val = lower_expr(ctx, guarded ? guarded : once);
        IronLIR_ValueId fill = blocks ? lower_expr(ctx, iterable->method_call.args[0])
                                      : IRON_LIR_VALUE_INVALID;
        /* The bounds of a slice of the list (for_view_list), after the
         * list as the slice evaluates them after its view. */
        IronLIR_ValueId from_val = slice_from ? lower_expr(ctx, slice_from) : IRON_LIR_VALUE_INVALID;
        IronLIR_ValueId to_val = slice_to ? lower_expr(ctx, slice_to) : IRON_LIR_VALUE_INVALID;
        /* The range is checked against the count of the list as `slice`
         * checks it against the length of the view. Before the pin, so
         * that the pin of a loop that changes no list still goes
         * (prune_iter_pins asks every call between the pin and its end). */
        bool slice_checked = false;
        if (from_val != IRON_LIR_VALUE_INVALID && to_val != IRON_LIR_VALUE_INVALID &&
            iterable_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
            !block_is_terminated(ctx->current_block)) {
            Iron_Type *it = iron_type_make_primitive(IRON_TYPE_INT);
            IronLIR_ValueId rargs[3] = { from_val, to_val,
                iron_lir_get_field(ctx->current_func, ctx->current_block, iterable_val, "count",
                                   it, span)->id };
            intr_call(ctx, "iron_view_check_range", NULL, rargs, 3, NULL, false, span);
            slice_checked = true;
        }
        finish_statement_temps(ctx, span);
        pre_header = ctx->current_block;
        /* A temporary iterable (`for x in build()`) is owned by the loop
         * and dropped once it is done (or left behind by a break). */
        TempOwned *iter_temps = NULL;
        note_owned_temp(ctx, &iter_temps, source, iterable_val, span);
        /* A temporary held in a slot is registered for scope-exit drop in a
         * scope of its own around the loop, so a `return` from the body
         * frees it too (it used to leak); break and the normal exit drop it
         * at the exit block below. */
        int iter_scope_depth = 0;
        if (arrlen(iter_temps) == 1 && iter_temps[0].is_slot) {
            push_defer_scope(ctx);
            iter_scope_depth = ctx->defer_depth;
            IronLIR_DropEntry de = { iter_temps[0].value, iter_temps[0].type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
            arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
            arrfree(iter_temps);
            iter_temps = NULL;
        }
        /* The positions of an unordered list whose elements the program
         * changes by position, in the order the loop visits them (#2286): a
         * list of the loop's own, taken before the list is pinned and
         * dropped after the pin ends. */
        int order_scope_depth = 0;
        IronLIR_ValueId loop_order = IRON_LIR_VALUE_INVALID;
        Iron_Type *order_type = NULL;
        if (!blocks && source && iterable_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
            !block_is_terminated(ctx->current_block) && unordered_loop_by_position(ctx, source->type)) {
            order_type = iron_type_make_array(ctx->lir_arena, iron_type_make_primitive(IRON_TYPE_INT), -1, false);
            loop_order = emit_alloca_in_entry(ctx, order_type, "__for_order", span);
            IronLIR_ValueId oargs[2] = { loop_order, iterable_val };
            intr_call(ctx, "$group_order", NULL, oargs, 2, NULL, true, span);
            push_defer_scope(ctx);
            order_scope_depth = ctx->defer_depth;
            IronLIR_DropEntry oe = { loop_order, order_type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
            arrput(ctx->drop_stacks[ctx->defer_depth - 1], oe);
        }
        /* The loop reads the elements in place, through the list value it
         * took here. A list another name can reach is pinned for the loop
         * (#734): growing it past its capacity, removing from it, clearing
         * or freeing it in the body, or in anything the body calls, aborts
         * instead of leaving the loop reading a freed buffer. The pin of a
         * loop whose body provably changes no list is removed again
         * (iron_lir_prune_stack_scopes); a temporary list is the loop's
         * own. The unpin sits on a scope around the loop so that it runs
         * on every way out (the exit block below, a return). A list of
         * interface values, split by implementor, is pinned by the
         * registry of its buffers (emit_c.c, emit_split.c, #1562). */
        int pin_scope_depth = 0;
        {
            Iron_Type *it = source ? source->type : NULL;
            if (iter_scope_depth == 0 && arrlen(iter_temps) == 0 && it &&
                it->kind == IRON_TYPE_ARRAY && it->array.size < 0 && !it->array.is_bounded &&
                iterable_val != IRON_LIR_VALUE_INVALID &&
                ctx->current_block && !block_is_terminated(ctx->current_block)) {
                IronLIR_Instr *pref = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                        "$iter_pin", NULL, span);
                if (pref) {
                    IronLIR_ValueId pargs[1] = { iterable_val };
                    iron_lir_call(ctx->current_func, ctx->current_block, NULL, pref->id,
                                  pargs, 1, NULL, span);
                    push_defer_scope(ctx);
                    pin_scope_depth = ctx->defer_depth;
                    IronLIR_DropEntry pe = {0};
                    pe.alloca_id = iterable_val;
                    pe.scope_leave = DROP_ENTRY_ITER_UNPIN;
                    arrput(ctx->drop_stacks[ctx->defer_depth - 1], pe);
                }
            }
        }
        /* The copy a loop over an array of fixed size or a bounded vector
         * reads owns what it copied (loop_copy_kind, #2136). Not the copy
         * of a temporary, which the loop owns already, of a part of a
         * `val` of the function, which nothing can change (see
         * keep_for_round), or of the loop a list stage is lowered to,
         * which keeps what the array owns itself (#2266). */
        int copy_scope_depth = 0;
        int loop_keep = 0;
        IronLIR_ValueId loop_copy = IRON_LIR_VALUE_INVALID;
        IronLIR_ValueId loop_done = IRON_LIR_VALUE_INVALID;   /* LOOP_COPY_PINS */
        bool loop_holds = false;                              /* LOOP_COPY_HOLDS */
        bool loop_fixed_val = false;    /* a part of a `val` of the function */
        {
            Iron_Type *it = source ? source->type : NULL;
            bool stage = ctx->stage_operand && ctx->stage_operand->kind == IRON_HIR_EXPR_IDENT &&
                         ctx->stage_operand->ident.var_id == stmt->for_loop.var_id;
            IronHIR_VarId private_var = IRON_HIR_VAR_INVALID;
            bool fixed_val = false;
            if (source && place_is_private(ctx, source, &private_var) &&
                !ctx->hir->name_table[private_var].is_mutable) {
                ptrdiff_t ai = hmgeti(ctx->var_alloca_map, private_var);
                ptrdiff_t vi = hmgeti(ctx->val_binding_map, private_var);
                IronLIR_ValueId def = ai >= 0 ? ctx->var_alloca_map[ai].value
                                    : vi >= 0 ? ctx->val_binding_map[vi].value : IRON_LIR_VALUE_INVALID;
                fixed_val = def != IRON_LIR_VALUE_INVALID &&
                            def > (IronLIR_ValueId)(2 * ctx->current_func->param_count);
            }
            loop_fixed_val = fixed_val && !blocks && it && it->kind == IRON_TYPE_ARRAY;
            if (!blocks && !stage && !fixed_val && iter_scope_depth == 0 && arrlen(iter_temps) == 0 &&
                it && it->kind == IRON_TYPE_ARRAY && (it->array.size >= 0 || it->array.is_bounded) &&
                iterable_val != IRON_LIR_VALUE_INVALID && ctx->current_block &&
                !block_is_terminated(ctx->current_block) &&
                /* Not out of the variable of an enclosing loop that nothing
                 * keeps: its bytes may name what a round of that loop
                 * released, and a copy made of them would count, and
                 * later release, what is freed. */
                hmgeti(ctx->for_vars_unkept, place_root_var(source)) < 0 &&
                loop_copy_kind(ctx, it) != LOOP_COPY_NONE) {
                IronLIR_Func *fn = ctx->current_func;
                IronLIR_Block *blk = ctx->current_block;
                IronLIR_ValueId first = fn->next_value_id;
                IronLIR_ValueId slot = emit_alloca_in_entry(ctx, it, "__for_copy", span);
                int from = blk->instr_count;
                int copy_kind = loop_copy_kind(ctx, it);
                bool counts = copy_kind == LOOP_COPY_COUNTS;
                bool pins = copy_kind == LOOP_COPY_PINS || copy_kind == LOOP_COPY_HOLDS;
                /* The places of the parts the loop holds are named by the
                 * read of the array; the lists the array lies in are
                 * pinned first, by the pin that follows a list that grows
                 * (loop_hold_lists). */
                IronHIR_Expr *hold_lists[4];
                int hold_list_count = copy_kind == LOOP_COPY_HOLDS
                                      ? loop_hold_lists(source, hold_lists, 4) : -1;
                bool holds = hold_list_count >= 0 && value_reads_storage(fn, iterable_val, 0);
                IronLIR_ValueId pinned_lists[4];
                int pinned_count = 0;
                for (int li = 0; holds && li < hold_list_count; li++) {
                    IronLIR_ValueId lv = lower_expr(ctx, hold_lists[li]);
                    IronLIR_Instr *pin = lv != IRON_LIR_VALUE_INVALID && ctx->current_block == blk
                                         ? emit_hold_pin(ctx, "$hold_pin", lv, span) : NULL;
                    if (!pin) break;
                    pin->call.pin_grows = true;
                    pinned_lists[pinned_count++] = lv;
                }
                bool started = ctx->current_block == blk && (!holds || pinned_count == hold_list_count);
                if (started) {
                    iron_lir_store(fn, blk, slot, iterable_val, span);
                    if (holds) {
                        IronLIR_Instr *href = iron_lir_func_ref(fn, blk, "$loop_pin", NULL, span);
                        IronLIR_ValueId hargs[2] = { slot, iterable_val };
                        IronLIR_Instr *call = href ? iron_lir_call(fn, blk, NULL, href->id, hargs, 2,
                                                                   NULL, span) : NULL;
                        if (call) call->call.self_by_addr = true;
                        started = call != NULL;
                    } else {
                        started = emit_lifecycle_glue_call(ctx, pins ? "$loop_pin"
                                                                : counts ? "$lent_pin_round" : "$copy",
                                                           slot, span) != NULL;
                    }
                }
                if (started && ctx->current_block == blk) {
                    loop_keep = ++ctx->round_keeps;
                    loop_holds = holds;
                    loop_copy = slot;
                    if (pins) {
                        /* How many elements have been let go: none yet. */
                        Iron_Type *done_t = iron_type_make_primitive(IRON_TYPE_INT);
                        loop_done = emit_alloca_in_entry(ctx, done_t, "__for_done", span);
                        iron_lir_store(fn, blk, loop_done,
                                       iron_lir_const_int(fn, blk, 0, done_t, span)->id, span);
                    }
                    for (int i = from; i < blk->instr_count; i++) blk->instrs[i]->round_keep = loop_keep;
                    IronLIR_Block *entry = ctx->entry_block;
                    for (int i = 0; entry && entry != blk && i < entry->instr_count; i++)
                        if (entry->instrs[i]->kind == IRON_LIR_ALLOCA && entry->instrs[i]->id >= first)
                            entry->instrs[i]->round_keep = loop_keep;
                    push_defer_scope(ctx);
                    copy_scope_depth = ctx->defer_depth;
                    /* The pins of the lists the array lies in end last. */
                    for (int li = 0; li < pinned_count; li++) {
                        IronLIR_DropEntry le = {0};
                        le.alloca_id = pinned_lists[li];
                        le.scope_leave = DROP_ENTRY_ROUND_END;
                        le.round_glue = ROUND_GLUE_UNPIN_GROWS;
                        le.round_id = loop_keep;
                        arrput(ctx->drop_stacks[ctx->defer_depth - 1], le);
                    }
                    IronLIR_DropEntry de = {0};
                    de.alloca_id = slot;
                    de.scope_leave = DROP_ENTRY_ROUND_END;
                    de.round_glue = holds ? LOOP_GLUE_REST_HOLDS : pins ? "$loop_unpin_rest"
                                  : counts ? "$lent_unpin_round" : "$drop";
                    de.round_id = loop_keep;
                    de.round_done = loop_done;
                    arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
                }
            }
        }
        /* The guard of the loop (loop_guard_start, #2398). Not for the
         * loop a list stage is lowered to: the array of a stage is lent to
         * it and guarded where it lies for the whole call (#2390). */
        int guard_scope_depth = 0;
        IronLIR_ValueId loop_gkey = IRON_LIR_VALUE_INVALID;
        if (!of_stage && guarded && iter_scope_depth == 0 && arrlen(iter_temps) == 0 &&
            pin_scope_depth == 0) {
            loop_gkey = loop_guard_start(ctx, iterable_val, guard_lists, guard_list_count,
                                         loop_holds ? loop_copy : IRON_LIR_VALUE_INVALID, span);
            if (loop_gkey != IRON_LIR_VALUE_INVALID) guard_scope_depth = ctx->defer_depth;
        }
        int track_scope_depth = 0;
        /* (The stage a loop was written for noted its array itself.) */
        IronLIR_ValueId loop_track = of_stage ? ctx->stage_track : IRON_LIR_VALUE_INVALID;
        if (tracked && iter_scope_depth == 0 && arrlen(iter_temps) == 0 && pin_scope_depth == 0) {
            loop_track_begin(ctx, tracked, tracked == once || tracked == guarded, iterable_val,
                             track_outer, &loop_track, span);
            if (loop_track != IRON_LIR_VALUE_INVALID) track_scope_depth = ctx->defer_depth;
        }
        /* The loop variable borrows each element from the list: returning
         * it hands the caller a copy instead of moving the slot. */
        hmput(ctx->loop_vars, stmt->for_loop.var_id, 1);
        Iron_Type *int_type  = iron_type_make_primitive(IRON_TYPE_INT);

        /* Alloca for loop index */
        IronLIR_ValueId idx_alloca = emit_alloca_in_entry(ctx, int_type, "__for_idx", span);
        IronLIR_ValueId zero_val   = iron_lir_const_int(ctx->current_func, pre_header, 0, int_type, span)->id;
        /* A loop over a slice of the list starts at its first bound. */
        iron_lir_store(ctx->current_func, pre_header, idx_alloca,
                       slice_checked ? from_val : zero_val, span);

        /* Where the element of the round lies in the list: the index of the
         * round, or the position it stands for (loop_order). */
        IronLIR_ValueId at_alloca = loop_order == IRON_LIR_VALUE_INVALID ? idx_alloca
                                  : emit_alloca_in_entry(ctx, int_type, "__for_pos", span);

        /* Alloca for loop variable */
        Iron_Type *elem_type = NULL;
        if (source && source->type && source->type->kind == IRON_TYPE_ARRAY)
            elem_type = source->type->array.elem;
        bool iter_is_view = source && source->type && source->type->kind == IRON_TYPE_VIEW;
        if (iter_is_view) elem_type = blocks ? iterable->type : source->type->view.elem;
        if (!elem_type) elem_type = int_type;

        /* The element slot carries the loop variable's name, so a debugger
         * shows `n` for `for n in names`; the index and the hoisted count
         * are the compiler's (a leading `_` hides them). */
        const char *for_name = iron_hir_var_name(ctx->hir, stmt->for_loop.var_id);
        IronLIR_ValueId var_alloca = emit_alloca_in_entry(ctx, elem_type,
                                                          for_name ? for_name : "__for_var", span);
        hmput(ctx->var_alloca_map, stmt->for_loop.var_id, var_alloca);
        if (!blocks && !loop_keep)
            for_element_note(ctx, stmt->for_loop.var_id, source, iterable_val, at_alloca,
                             iter_scope_depth != 0 || arrlen(iter_temps) != 0,
                             pin_scope_depth != 0, span);
        /* The element the variable copies, for an arm of a type match on
         * the variable (type_view_for_element). Not for a temporary list,
         * which is the loop's own. */
        if (!blocks && !loop_keep && iter_scope_depth == 0 && arrlen(iter_temps) == 0 &&
            iterable_val != IRON_LIR_VALUE_INVALID) {
            struct ForVarElement fe = { iterable_val, at_alloca, source, ctx->current_func };
            hmput(ctx->for_var_elements, stmt->for_loop.var_id, fe);
        }

        /* Hoist loop bound: evaluate .count once in pre-header */
        IronLIR_ValueId count_alloca = emit_alloca_in_entry(ctx, int_type, "__for_count", span);
        IronLIR_ValueId count_init = iron_lir_get_field(ctx->current_func, pre_header,
                                                          iterable_val, iter_is_view ? "len" : "count",
                                                          int_type, span)->id;
        IronLIR_ValueId lanes = IRON_LIR_VALUE_INVALID;
        if (blocks) {
            lanes = iron_lir_const_int(ctx->current_func, pre_header, elem_type->simd.lanes,
                                       int_type, span)->id;
            IronLIR_ValueId args[] = { count_init, lanes };
            count_init = intr_call(ctx, "iron_view_block_count", NULL, args, 2, int_type, false, span);
        }
        /* A loop over a slice of the list ends at its second bound (both
         * checked above, before the pin). */
        if (slice_checked) count_init = to_val;
        iron_lir_store(ctx->current_func, pre_header, count_alloca, count_init, span);

        if (!block_is_terminated(pre_header)) {
            iron_lir_jump(ctx->current_func, pre_header, header->id, span);
        }

        /* Header: check if index < iterable.count (load hoisted bound) */
        switch_block(ctx, header);
        IronLIR_ValueId idx_val = iron_lir_load(ctx->current_func, header, idx_alloca, int_type, span)->id;
        IronLIR_ValueId count_val = iron_lir_load(ctx->current_func, header, count_alloca, int_type, span)->id;
        IronLIR_ValueId done_cond = iron_lir_binop(ctx->current_func, header,
                                                     IRON_LIR_LT, idx_val, count_val, int_type, span)->id;
        if (!block_is_terminated(header)) {
            iron_lir_branch(ctx->current_func, header, done_cond,
                            body_blk->id, exit_blk->id, span);
        }

        /* Body: load element, store to var, execute body */
        switch_block(ctx, body_blk);
        IronLIR_ValueId idx_body = iron_lir_load(ctx->current_func, body_blk, idx_alloca, int_type, span)->id;
        if (loop_order != IRON_LIR_VALUE_INVALID) {
            IronLIR_ValueId order = iron_lir_load(ctx->current_func, body_blk, loop_order,
                                                  order_type, span)->id;
            idx_body = iron_lir_get_index(ctx->current_func, body_blk, order, idx_body, int_type, span)->id;
            iron_lir_store(ctx->current_func, body_blk, at_alloca, idx_body, span);
        }
        IronLIR_ValueId elem_val;
        /* The variable of a loop over a list of interface values that other
         * code can reach is kept for the round (#2218, and the decision on
         * #2136 for these lists). The variable is the bytes of the element,
         * copied without a retain, and an implementor too large to lie in
         * the interface value was not even copied: the variable pointed at
         * it in the column of its implementor. Code the round runs may
         * assign an element of the list, which the pin of the loop allows.
         * Assigning another element can move the last element of a column
         * into the slot of one that leaves for another implementor and
         * give the freed slot to the value that arrives, so the variable
         * went on to read a different object; assigning the element itself
         * releases what the variable names.
         *
         * So the round reads a copy of a large implementor, in a slot of
         * the loop (index.for_element_copy, emit_c.c), and holds the
         * element by its entry in the order of the list
         * (`$round_hold(element, key, variable)`): an assignment of the element
         * parks the value it replaces until the round ends
         * (`$round_unhold(key)`, Iron_SplitList_<I>_set), as it does
         * for the arm of a type match on the variable (#2192). A method
         * that changes the element where it is leaves the copy as it left
         * the element (IRON_ROUND_REFRESH, emit_c.c), and a round that
         * starts under such a method reads the element where it is.
         *
         * Both are taken out again where nothing the round runs may change
         * a place that is not a local of the function
         * (iron_lir_prune_round_holds), and neither is written out for an
         * interface whose list elements no code of the program assigns
         * (emit_c.c). Not kept: a loop over a
         * temporary, which the loop owns, and over an unordered list that
         * is read one implementor after another (unordered_loop_by_position):
         * no code of the program assigns or changes an element of one. */
        bool keep_round = false;
        if (blocks) {
            IronLIR_ValueId offset = iron_lir_binop(ctx->current_func, body_blk, IRON_LIR_MUL,
                                                    idx_body, lanes, int_type, span)->id;
            IronLIR_ValueId args[] = { iterable_val, offset, fill };
            elem_val = intr_call(ctx, "iron_t_simd_load_or", NULL, args, 3, elem_type, false, span);
        } else {
            IronLIR_Instr *get = iron_lir_get_index(ctx->current_func, body_blk, iterable_val,
                                                    idx_body, elem_type, span);
            elem_val = get->id;
            keep_round = pin_scope_depth != 0 && elem_type->kind == IRON_TYPE_INTERFACE &&
                         elem_type->interface.decl &&
                         (!source->type->array.is_unordered || loop_order != IRON_LIR_VALUE_INVALID);
            get->index.for_element_copy = keep_round;
        }
        iron_lir_store(ctx->current_func, body_blk, var_alloca, elem_val, span);
        if (loop_keep) {
            /* The round reads its element out of the copy the loop owns.
             * These go with the copy where it is taken out, and the store
             * above is then what the variable reads. */
            int from = body_blk->instr_count;
            IronLIR_ValueId own = iron_lir_load(ctx->current_func, body_blk, loop_copy,
                                                source->type, span)->id;
            IronLIR_ValueId oe = iron_lir_get_index(ctx->current_func, body_blk, own, idx_body,
                                                    elem_type, span)->id;
            iron_lir_store(ctx->current_func, body_blk, var_alloca, oe, span);
            for (int i = from; i < body_blk->instr_count; i++) {
                body_blk->instrs[i]->round_keep = loop_keep;
                body_blk->instrs[i]->round_aux = true;
            }
        }
        push_defer_scope(ctx);
        /* The views the round makes of parts of its variable keep what
         * they point into until the round ends (view_keep_note, #2505).
         * The end is on every way out of the round, first on the round's
         * scope, so last. Nothing is written until the round makes such
         * a view. */
        int view_round = 0;
        bool ifaces = elem_type && elem_type->kind == IRON_TYPE_INTERFACE;
        /* A loop over other values keeps what an element owns from the
         * start of its round (keep_for_round), but for a builder behind a
         * list of it: the views of one are kept here (#3091). A loop over
         * a part of the variable of a round over interface values belongs
         * to that round, below. */
        bool own_round = ifaces;
        if (!ifaces && !blocks && iron_type_reaches_builder(elem_type)) {
            struct ViewRound *outer = ctx->view_rounds_open > 0 && iterable
                                      ? view_keep_round_of(ctx, iterable) : NULL;
            own_round = !outer || outer->only_builders;
        }
        if (!blocks && own_round &&
            var_alloca != IRON_LIR_VALUE_INVALID && ctx->current_block &&
            !block_is_terminated(ctx->current_block)) {
            view_round = view_round_open(ctx, !ifaces, loop_keep != 0);
            hmput(ctx->view_keep_rounds, stmt->for_loop.var_id, view_round);
        }
        /* The variable of a loop over a part of the variable of such a
         * round, or over a view made of one, is a part of that variable:
         * a view made of it is kept by that round (`for k in x.kids`,
         * `for s in x.pair`, `for q in v`). */
        bool view_round_part = false;
        if (view_round == 0 && iterable && ctx->view_rounds_open > 0) {
            struct ViewRound *outer = view_keep_round_of(ctx, iterable);
            if (outer) {
                hmput(ctx->view_keep_rounds, stmt->for_loop.var_id, (int)(outer - ctx->view_rounds) + 1);
                view_round_part = true;
            }
        }
        /* The pins the loop's copy has on what the element of this round
         * owns are let go when the round ends (LOOP_COPY_PINS), on every way
         * out of it: first on the round's scope, so last. */
        if (loop_keep && loop_done != IRON_LIR_VALUE_INVALID) {
            IronLIR_DropEntry de = {0};
            de.alloca_id = loop_copy;
            de.scope_leave = DROP_ENTRY_ROUND_END;
            de.round_glue = loop_holds ? LOOP_GLUE_AT_HOLDS : "$loop_unpin_at";
            de.round_id = loop_keep;
            de.round_index = idx_alloca;
            de.round_done = loop_done;
            arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
        }
        /* The element is held for the round, first on the round's scope so
         * that the hold ends last on every way out of it. */
        if (keep_round) {
            IronLIR_Instr *href = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                    "$round_hold", NULL, span);
            if (href) {
                /* The round is named by a slot of its own, so that the
                 * variable stays the plain value it is in any other loop. */
                IronLIR_ValueId key = emit_alloca_in_entry(ctx, elem_type, "__round", span);
                /* The hold is told where the variable is (#2327): an
                 * implementor that lies in the interface value is the
                 * variable's own bytes, and a method that changes the
                 * element where it is leaves them as it left the element
                 * (IRON_ROUND_REFRESH), as it does the copy of one kept in
                 * a column. Being an argument, the slot of the variable is
                 * read again after every call (compute_escape_set). */
                /* And (#2473): a round
                 * that starts while a method is running on its element
                 * reads the element where it is, whatever the layout of
                 * its implementor, so every read of the variable must be a
                 * read of its slot (emit_c.c, the load of a round variable).
                 * As an argument the slot is not made a value of the
                 * function and no load of it is forwarded past a call. */
                IronLIR_ValueId hargs[3] = { elem_val, key, var_alloca };
                iron_lir_call(ctx->current_func, ctx->current_block, NULL, href->id,
                              hargs, 3, NULL, span);
                IronLIR_DropEntry re = {0};
                re.alloca_id = key;
                re.scope_leave = DROP_ENTRY_ROUND_UNHOLD;
                arrput(ctx->drop_stacks[ctx->defer_depth - 1], re);
            }
        }
        /* The loop variable is a local of the iteration: a pointer to it
         * kept past the iteration dangles (it named a slot of the enclosing
         * scope that held a view of an element the list may have dropped). */
        if (var_alloca != IRON_LIR_VALUE_INVALID &&
            (ptrdiff_t)var_alloca < arrlen(ctx->current_func->value_table) &&
            ctx->current_func->value_table[var_alloca] &&
            ctx->current_func->value_table[var_alloca]->kind == IRON_LIR_ALLOCA)
            ctx->current_func->value_table[var_alloca]->alloca.scope_id = cur_scope_id(ctx);
        hmput(ctx->var_scope_map, stmt->for_loop.var_id, cur_scope_id(ctx));
        int for_base_depth = ctx->defer_depth;
        /* The element is kept for the round where the round may run code
         * that replaces it (keep_for_round); an interface value in a list
         * of interface values is held above (#2218). */
        /* Not the loop a list stage is lowered to (#2266): its variable is
         * read once, as the operand of the call of the stage's function,
         * and is kept there for that call. An element that call has no
         * keep for is kept here, for the round (#2623). */
        bool stage_loop = ctx->stage_operand && ctx->stage_operand->kind == IRON_HIR_EXPR_IDENT &&
                          ctx->stage_operand->ident.var_id == stmt->for_loop.var_id;
        if (stage_loop && stage_element_kept_for_round(ctx, elem_type)) stage_loop = false;
        if (loop_gkey != IRON_LIR_VALUE_INVALID)
            loop_guard_round(ctx, loop_gkey, idx_body, span);
        if (loop_track != IRON_LIR_VALUE_INVALID)
            loop_track_round(ctx, stmt->for_loop.var_id, loop_track, false, idx_body, span);
        else if (!blocks && !of_stage && elem_type && type_holds_declared_nocopy(elem_type, 0) &&
                 hmgeti(ctx->for_elements, stmt->for_loop.var_id) >= 0 && source && source->type &&
                 source->type->kind == IRON_TYPE_ARRAY && source->type->array.size < 0 &&
                 !source->type->array.is_bounded)
            loop_track_round(ctx, stmt->for_loop.var_id, iterable_val, true, idx_body, span);
        if (!blocks && !keep_round && !stage_loop && iter_scope_depth == 0 && arrlen(iter_temps) == 0 &&
            source && source->type &&
            (iter_is_view || (source->type->kind == IRON_TYPE_ARRAY && source->type->array.size < 0 &&
                              !source->type->array.is_bounded)))
            keep_for_round(ctx, stmt->for_loop.var_id, var_alloca, elem_val, elem_type,
                           iterable_val, source->type, idx_body,
                           !iter_is_view && pin_scope_depth != 0, span);
        int round = ctx->round_made;
        ctx->round_made = 0;
        /* The variable of a loop over interface values that the round
         * holds (keep_round) is not among them: the hold parks what an
         * assignment of the element replaces, and a method that changed
         * the element where it lies gives the variable the element again
         * (#2218, #2327, #2473), so its bytes name what is alive whenever
         * they are read. A loop over an array in it takes the copy any
         * other loop over an array takes (#2857): without one it read the
         * bytes the array had when the loop started, which name what a
         * later change in place released. */
        if (round <= 0 && !loop_keep && !keep_round) hmput(ctx->for_vars_unkept, stmt->for_loop.var_id, 1);
        /* (An array or a list that is a temporary is the loop's own:
         * nothing else names it, and it is dropped when the loop is left.) */
        if (round > 0 || loop_keep || loop_fixed_val ||
            (!blocks && (iter_scope_depth != 0 || arrlen(iter_temps) != 0) && source && source->type &&
             source->type->kind == IRON_TYPE_ARRAY && iron_hir_expr_is_owned_temporary(source)))
            hmput(ctx->for_vars_kept, stmt->for_loop.var_id, 1);
        /* A part of the variable that is lent by its address is a part of
         * the variable (#2388, alloca.for_variable) where something keeps
         * what the variable's bytes own: the round, the hold of an
         * interface value, the copy of the loop over an array, a `val` or
         * a temporary that nothing can change. A variable that nothing
         * keeps is lent as the element where it lies, with the keep the
         * call takes on it: the variable of the loop a list stage is
         * lowered to, which is read once, as the operand of the stage's
         * function, is the element as it is by then (stage_keep/matrix.py:
         * lent as the variable, a function that replaced a part of the
         * element in place went on to read the part it had released).
         *
         * An element that owns nothing (a `nocopy` object of numbers) has
         * no keep and needs none: the variable's bytes are all there is
         * to it, so it is lent as the variable too. */
        if ((keep_round || hmgeti(ctx->for_vars_kept, stmt->for_loop.var_id) >= 0 ||
             (!stage_loop && elem_type && !type_needs_drop(elem_type, ctx->program))) &&
            var_alloca != IRON_LIR_VALUE_INVALID &&
            (ptrdiff_t)var_alloca < arrlen(ctx->current_func->value_table) &&
            ctx->current_func->value_table[var_alloca] &&
            ctx->current_func->value_table[var_alloca]->kind == IRON_LIR_ALLOCA)
            ctx->current_func->value_table[var_alloca]->alloca.for_variable = true;
        struct HIR_LoopTarget flt = { exit_blk->id, inc_blk->id, for_base_depth };
        arrput(ctx->loops, flt);
        IronHIR_Block *round_body = stmt->for_loop.body;
        if (round > 0 && round_body) {
            /* The keep may end before the round does (round_offer_end).
             * The variable and the index are named for the pass that
             * decides where: an element read where it sits is read through
             * the index. */
            IronLIR_ValueId named[2] = { var_alloca, at_alloca };
            for (int k = 0; k < 2; k++)
                if (named[k] != IRON_LIR_VALUE_INVALID &&
                    (ptrdiff_t)named[k] < arrlen(ctx->current_func->value_table) &&
                    ctx->current_func->value_table[named[k]] &&
                    ctx->current_func->value_table[named[k]]->kind == IRON_LIR_ALLOCA)
                    ctx->current_func->value_table[named[k]]->round_at = round;
            struct RoundOpen open = { round, for_base_depth - 1, (int)arrlen(ctx->loops) };
            arrput(ctx->rounds_open, open);
            /* Before the first statement as well: a round that never reads
             * its variable keeps nothing, and the code it runs may replace
             * the element (#2382: the guard of an element with a `drop`
             * block would stop a round that reads nothing of it). */
            if (round_body->stmt_count > 0) round_offer_end(ctx, round_body->stmts[0]->span);
            for (int i = 0; i < round_body->stmt_count; i++) {
                if (!ctx->current_block) break; /* dead code after return */
                lower_stmt_offering(ctx, round_body->stmts[i]);
                /* After the last statement the round ends anyway. */
                if (i + 1 < round_body->stmt_count) round_offer_end(ctx, round_body->stmts[i]->span);
            }
            (void)arrpop(ctx->rounds_open);
        } else {
            lower_block_stmts(ctx, round_body);
        }
        arrpop(ctx->loops);
        if (view_round > 0) {
            view_round_close(ctx, view_round);
            (void)hmdel(ctx->view_keep_rounds, stmt->for_loop.var_id);
        }
        if (view_round_part) (void)hmdel(ctx->view_keep_rounds, stmt->for_loop.var_id);
        /* The `defer` blocks of the round run here and read the variable as
         * the statements of the round do: what is known of the variable
         * (the element it is the bytes of, whether the round keeps it) is
         * forgotten after them, not before. A type match in a `defer` block
         * was lowered as one on a variable nothing keeps, and its binding
         * was a copy that is dropped (#2433). */
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            emit_scope_defers(ctx, for_base_depth - 1, span);
            if (!block_is_terminated(ctx->current_block))
                iron_lir_jump(ctx->current_func, ctx->current_block, inc_blk->id, span);
        }
        if (ctx->for_elements) (void)hmdel(ctx->for_elements, stmt->for_loop.var_id);
        if (ctx->for_tracks) (void)hmdel(ctx->for_tracks, stmt->for_loop.var_id);
        if (ctx->for_var_elements) (void)hmdel(ctx->for_var_elements, stmt->for_loop.var_id);
        if (ctx->for_vars_unkept) (void)hmdel(ctx->for_vars_unkept, stmt->for_loop.var_id);
        if (ctx->for_vars_kept) (void)hmdel(ctx->for_vars_kept, stmt->for_loop.var_id);
        pop_defer_scope(ctx);

        /* Increment: idx++ */
        switch_block(ctx, inc_blk);
        IronLIR_ValueId idx_inc = iron_lir_load(ctx->current_func, inc_blk, idx_alloca, int_type, span)->id;
        IronLIR_Instr  *one_c   = iron_lir_const_int(ctx->current_func, inc_blk, 1, int_type, span);
        IronLIR_ValueId new_idx = iron_lir_binop(ctx->current_func, inc_blk,
                                                   IRON_LIR_ADD, idx_inc, one_c->id, int_type, span)->id;
        iron_lir_store(ctx->current_func, inc_blk, idx_alloca, new_idx, span);
        if (!block_is_terminated(inc_blk)) {
            iron_lir_jump(ctx->current_func, inc_blk, header->id, span); /* back-edge */
        }

        switch_block(ctx, exit_blk);
        release_owned_temps(ctx, &iter_temps, span);
        if (track_scope_depth > 0) {
            emit_scope_defers(ctx, track_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (guard_scope_depth > 0) {
            emit_scope_defers(ctx, guard_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (pin_scope_depth > 0) {
            emit_scope_defers(ctx, pin_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (order_scope_depth > 0) {
            emit_scope_defers(ctx, order_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (iter_scope_depth > 0) {
            emit_scope_defers(ctx, iter_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (copy_scope_depth > 0) {
            emit_scope_defers(ctx, copy_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        if (loan_scope_depth > 0) {
            emit_scope_defers(ctx, loan_scope_depth - 1, span);
            pop_defer_scope(ctx);
        }
        break;
    }

    case IRON_HIR_STMT_MATCH: {
        /* Evaluate scrutinee. An arm views the payload of a subject a map
         * lends: the table stays pinned until the match is left. A subject
         * with no payload to view (a number, an enum of plain variants) is
         * a copy once it is evaluated, `match m.get(k).kind`: the loan ends
         * with the statement and an arm is free to change the table. */
        int match_loan_depth = 0;
        Iron_Type *loan_t = stmt->match_stmt.scrutinee ? stmt->match_stmt.scrutinee->type : NULL;
        bool subject_is_copy = loan_t &&
            (loan_t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(loan_t) ||
             (loan_t->kind == IRON_TYPE_ENUM && loan_t->enu.decl &&
              !loan_t->enu.decl->has_payloads));
        if (!subject_is_copy && iron_hir_scope_map_loans(stmt->match_stmt.scrutinee)) {
            push_defer_scope(ctx);
            match_loan_depth = ctx->defer_depth;
        }
        /* The subject as it is evaluated, pinned and held: the subject as
         * written, or the same with its computed indexes in bindings
         * (match_subject_index_once), so that its lists and its place can
         * be named a second time. */
        IronHIR_Expr *subject_expr = stmt->match_stmt.scrutinee;
        if (!subject_is_copy && match_subject_computes_inner_index(subject_expr) &&
            match_views_payload(stmt)) {
            subject_expr = match_subject_index_once(ctx, subject_expr, 0);
            if (!subject_expr) {
                if (match_loan_depth > 0) pop_defer_scope(ctx);
                break;
            }
        }
        IronLIR_ValueId subj = lower_expr(ctx, subject_expr);
        finish_statement_temps(ctx, span);
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) {
            if (match_loan_depth > 0) pop_defer_scope(ctx);
            break;
        }
        /* A subject that is an element of a list, or a part of one: an arm
         * that views its payload reads the list's buffer until it is done.
         * The list is pinned for that arm as it is for a `for` loop over
         * it (#734): removing from it, clearing, freeing or replacing it,
         * or growing it past its capacity, in the arm or in anything it
         * calls, aborts instead of leaving the arm with a payload that was
         * freed (#1571). The pin is taken where the arm starts and its
         * unpin sits first on the arm's own scope, so it runs last on every
         * way out of the arm; an arm that binds nothing it views (`Empty ->
         * xs.clear()`) is not pinned. The lists are evaluated here, before
         * the switch, where the subject was: an arm cannot name a different
         * list by assigning an index first. A pin with nothing between it
         * and its unpins that could change a list is removed again
         * (iron_lir_prune_stack_scopes). */
        IronLIR_ValueId match_pin_lists[4];
        int match_pin_count = 0;
        /* A subject that is a `for` variable or a part of one is the
         * element the variable copied (for_element_place, #2136): that is
         * the place held and those are the lists pinned. */
        IronHIR_Expr *subject_place = subject_is_copy ? subject_expr
                                    : for_element_place(ctx, subject_expr);
        if (!subject_is_copy && match_views_payload(stmt)) {
            IronHIR_Expr *lists[4];
            int list_count = hold_subject_lists(ctx, subject_place, lists, 4);
            for (int li = 0; li < list_count; li++) {
                IronLIR_ValueId list_val = lower_expr(ctx, lists[li]);
                if (list_val == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                    block_is_terminated(ctx->current_block))
                    continue;
                match_pin_lists[match_pin_count++] = list_val;
            }
        }

        /* The place the subject was read from is held for each arm that
         * views its payload (match_subject_needs_hold, #1994). */
        bool hold_subject = !subject_is_copy && match_views_payload(stmt) &&
                            match_subject_needs_hold(ctx, subject_place);
        IronLIR_ValueId hold_place = subj;
        if (hold_subject) {
            IronHIR_Expr *place = match_hold_place(ctx, subject_place, 0);
            if (!place) {
                hold_subject = false;
            } else if (place != subject_expr) {
                /* Read here, where the subject was, as the pinned
                 * lists are: an arm cannot name another element by
                 * assigning the index first. */
                hold_place = lower_expr(ctx, place);
                if (hold_place == IRON_LIR_VALUE_INVALID || !ctx->current_block ||
                    block_is_terminated(ctx->current_block))
                    hold_subject = false;
            }
        }
        IronLIR_Block *join_block = new_block(ctx, make_label(ctx, "match_join"));

        int arm_count = stmt->match_stmt.arm_count;
        IronLIR_Block *default_block = join_block; /* default falls through to join */

        /* Build case_values and case_blocks arrays for SWITCH */
        int64_t *case_values = NULL;
        IronLIR_BlockId *case_blocks = NULL;

        /* Create arm blocks */
        IronLIR_Block **arm_blocks = NULL;

        /* ── Detect ADT enum match ────────────────────────────────────────── */
        bool is_adt_match = false;
        Iron_EnumDecl *match_ed = NULL;
        Iron_Type *subj_type = stmt->match_stmt.scrutinee->type;
        if (subj_type && subj_type->kind == IRON_TYPE_ENUM && subj_type->enu.decl) {
            match_ed = subj_type->enu.decl;
            if (match_ed->has_payloads) {
                is_adt_match = true;
            }
        }

        if (is_adt_match) {
            /* ── ADT enum match: tag-based SWITCH ────────────────────────── */
            Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);

            /* 2a. Store scrutinee to an alloca so arm blocks can re-load it */
            IronLIR_ValueId scrut_alloca = emit_alloca_in_entry(ctx, subj_type, "__match_scrut", span);
            iron_lir_store(ctx->current_func, ctx->current_block, scrut_alloca, subj, span);

            /* 2b. Extract tag via GET_FIELD */
            IronLIR_ValueId scrut_load = iron_lir_load(ctx->current_func, ctx->current_block,
                                                         scrut_alloca, subj_type, span)->id;
            IronLIR_ValueId tag_val = iron_lir_get_field(ctx->current_func, ctx->current_block,
                                                          scrut_load, "tag", int_type, span)->id;

            /* 2c-2d. Create arm blocks and build case table */
            int *arm_varindices = NULL;
            for (int i = 0; i < arm_count; i++) {
                IronLIR_Block *arm_blk = new_block(ctx, make_label(ctx, "match_arm"));
                arrput(arm_blocks, arm_blk);
                IronHIR_MatchArm *arm = &stmt->match_stmt.arms[i];
                if (arm->pattern && arm->pattern->kind == IRON_HIR_EXPR_PATTERN) {
                    /* Find variant index from enum decl by name */
                    int vidx = arm->pattern->pattern.variant_index;
                    if (vidx < 0) {
                        /* Resolve variant index by name comparison */
                        const char *vname = arm->pattern->pattern.variant_name;
                        for (int j = 0; j < match_ed->variant_count; j++) {
                            Iron_EnumVariant *ev = (Iron_EnumVariant *)match_ed->variants[j];
                            if (strcmp(ev->name, vname) == 0) {
                                vidx = j;
                                break;
                            }
                        }
                    }
                    arrput(arm_varindices, vidx);
                    arrput(case_values, vidx);
                    arrput(case_blocks, arm_blk->id);
                } else if (arm->pattern && arm->pattern->kind == IRON_HIR_EXPR_ENUM_CONSTRUCT) {
                    /* Unit variant used as pattern (no payload) */
                    int vidx = arm->pattern->enum_construct.variant_index;
                    if (vidx < 0) {
                        const char *vname = arm->pattern->enum_construct.variant_name;
                        for (int j = 0; j < match_ed->variant_count; j++) {
                            Iron_EnumVariant *ev = (Iron_EnumVariant *)match_ed->variants[j];
                            if (strcmp(ev->name, vname) == 0) {
                                vidx = j;
                                break;
                            }
                        }
                    }
                    arrput(arm_varindices, vidx);
                    arrput(case_values, vidx);
                    arrput(case_blocks, arm_blk->id);
                } else {
                    /* null_lit = else arm */
                    arrput(arm_varindices, -1);
                    default_block = arm_blk;
                }
            }

            /* An enum match without else is exhaustive (the typechecker
             * rejects it otherwise), so the default edge is dead: send it
             * to the last arm rather than the join.  That keeps the join
             * unreachable when every arm returns, so the match terminates
             * the function like an if/else whose branches both return. */
            if (default_block == join_block && arm_count > 0)
                default_block = arm_blocks[arm_count - 1];

            /* 2e. Emit SWITCH on tag */
            int cc = (int)arrlen(case_blocks);
            iron_lir_switch(ctx->current_func, ctx->current_block,
                            tag_val, default_block->id,
                            case_values, case_blocks, cc, span);

            /* 2f. Lower each arm body (binding LETs are injected by hir_lower.c).
             * Each arm gets its own defer/drop scope so a `defer` or droppable
             * binding inside one arm runs at that arm's exit only — never in
             * the enclosing scope, where it would fire regardless of which
             * arm executed (including destructing never-initialized memory).
             *
             * While arm bodies lower, the scrutinee HIR node maps to a re-LOAD
             * of __match_scrut (see lower_expr head): the injected binding
             * lets reference the value matched by the tag switch instead of
             * re-evaluating the scrutinee expression per binding. Save and
             * restore the previous mapping so nested ADT matches compose. */
            IronHIR_Expr    *saved_scrut_expr   = ctx->match_scrut_expr;
            IronLIR_ValueId  saved_scrut_alloca = ctx->match_scrut_alloca;
            Iron_Type       *saved_scrut_type   = ctx->match_scrut_type;
            IronLIR_ValueId  saved_scrut_place  = ctx->match_scrut_place;
            ctx->match_scrut_expr   = stmt->match_stmt.scrutinee;
            ctx->match_scrut_alloca = scrut_alloca;
            ctx->match_scrut_type   = subj_type;
            ctx->match_scrut_place  = !subject_is_copy && subject_expr &&
                                      iron_hir_expr_is_place(subject_expr) ? subj
                                                                           : IRON_LIR_VALUE_INVALID;
            bool saved_arm_kept = ctx->match_arm_kept;
            {
                bool kept = hold_subject || !iron_hir_expr_is_place(subject_place);
                if (!kept) {
                    /* A part of a view, reached through fields and elements:
                     * kept when the view is. */
                    IronHIR_VarId vr = place_root_var(subject_place);
                    ptrdiff_t vri = vr != IRON_HIR_VAR_INVALID ? hmgeti(ctx->view_vars, vr) : -1;
                    kept = vri >= 0 && (ctx->view_vars[vri].value == 1 || ctx->view_vars[vri].value == 3);
                }
                if (!kept) kept = match_subject_kept_binding(ctx, stmt->match_stmt.scrutinee);
                ctx->match_arm_kept = kept && !place_in_unkept_param(ctx, subject_place);
            }

            for (int i = 0; i < arm_count; i++) {
                IronHIR_MatchArm *arm = &stmt->match_stmt.arms[i];
                switch_block(ctx, arm_blocks[i]);
                push_defer_scope(ctx);
                int arm_base_depth = ctx->defer_depth;
                /* The hold of the subject's place (match_subject_needs_hold)
                 * is taken where the arm starts, before anything of the arm
                 * runs, and ends last on every way out of the arm: what it
                 * parked is released after the arm's own values. */
                if (hold_subject && match_arm_views_payload(arm)) {
                    IronLIR_Instr *href = iron_lir_func_ref(ctx->current_func, ctx->current_block,
                                                            "$match_hold", NULL, span);
                    if (href) {
                        IronLIR_ValueId hargs[2] = { hold_place, scrut_alloca };
                        iron_lir_call(ctx->current_func, ctx->current_block, NULL, href->id,
                                      hargs, 2, NULL, span);
                        IronLIR_DropEntry he = {0};
                        he.alloca_id = scrut_alloca;
                        he.scope_leave = DROP_ENTRY_MATCH_UNHOLD;
                        arrput(ctx->drop_stacks[ctx->defer_depth - 1], he);
                    }
                }
                if (match_pin_count > 0 && match_arm_views_payload(arm)) {
                    for (int li = 0; li < match_pin_count; li++) {
                        IronLIR_Instr *pref = iron_lir_func_ref(ctx->current_func,
                                                                ctx->current_block,
                                                                "$iter_pin", NULL, span);
                        if (!pref) continue;
                        IronLIR_ValueId pargs[1] = { match_pin_lists[li] };
                        iron_lir_call(ctx->current_func, ctx->current_block, NULL, pref->id,
                                      pargs, 1, NULL, span);
                        IronLIR_DropEntry pe = {0};
                        pe.alloca_id = match_pin_lists[li];
                        pe.scope_leave = DROP_ENTRY_ITER_UNPIN;
                        arrput(ctx->drop_stacks[ctx->defer_depth - 1], pe);
                    }
                }
                lower_block_stmts(ctx, arm->body);
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    emit_scope_defers(ctx, arm_base_depth - 1, span);
                    iron_lir_jump(ctx->current_func, ctx->current_block, join_block->id, span);
                }
                pop_defer_scope(ctx);
            }

            ctx->match_scrut_expr   = saved_scrut_expr;
            ctx->match_scrut_place  = saved_scrut_place;
            ctx->match_arm_kept     = saved_arm_kept;
            ctx->match_scrut_alloca = saved_scrut_alloca;
            ctx->match_scrut_type   = saved_scrut_type;

            arrfree(arm_varindices);
        } else {
            /* ── Non-ADT match: integer / value SWITCH (original path) ────── */
            for (int i = 0; i < arm_count; i++) {
                IronLIR_Block *arm_blk = new_block(ctx, make_label(ctx, "match_arm"));
                arrput(arm_blocks, arm_blk);
                /* Only add integer pattern arms to switch case table */
                IronHIR_MatchArm *arm = &stmt->match_stmt.arms[i];
                if (arm->pattern && arm->pattern->kind == IRON_HIR_EXPR_INT_LIT) {
                    /* The checker rejects an arm whose constant is not a
                     * value of the subject's type (E0292); should one reach
                     * here (an enum subject), it never matches: it gets no
                     * table entry. Its block and body are still lowered,
                     * with no edge into it. On a UInt64 or UInt subject `v`
                     * is the 64-bit pattern. */
                    int64_t v = arm->pattern->int_lit.value;
                    if (match_const_in_subject_range(subj_type, v)) {
                        arrput(case_values, v);
                        arrput(case_blocks, arm_blk->id);
                    }
                } else if (arm->pattern &&
                           arm->pattern->kind == IRON_HIR_EXPR_PATTERN &&
                           match_ed) {
                    /* Plain enum variant pattern (unit or payload): look up variant index */
                    int vidx = arm->pattern->pattern.variant_index;
                    if (vidx < 0) {
                        const char *vname = arm->pattern->pattern.variant_name;
                        for (int j = 0; j < match_ed->variant_count; j++) {
                            Iron_EnumVariant *ev = (Iron_EnumVariant *)match_ed->variants[j];
                            if (strcmp(ev->name, vname) == 0) {
                                vidx = j;
                                break;
                            }
                        }
                    }
                    arrput(case_values, enum_variant_runtime_value(subj_type, vidx));
                    arrput(case_blocks, arm_blk->id);
                } else {
                    /* Non-integer pattern: use as default arm */
                    default_block = arm_blk;
                }
            }

            /* Exhaustive enum match: dead default edge (see ADT path). */
            if (match_ed && default_block == join_block && arm_count > 0)
                default_block = arm_blocks[arm_count - 1];

            int cc = (int)arrlen(case_blocks);
            iron_lir_switch(ctx->current_func, ctx->current_block,
                            subj, default_block->id,
                            case_values, case_blocks, cc, span);

            /* Lower each arm body — per-arm defer/drop scope (see 2f above) */
            for (int i = 0; i < arm_count; i++) {
                IronHIR_MatchArm *arm = &stmt->match_stmt.arms[i];
                switch_block(ctx, arm_blocks[i]);
                push_defer_scope(ctx);
                int arm_base_depth = ctx->defer_depth;
                lower_block_stmts(ctx, arm->body);
                if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
                    emit_scope_defers(ctx, arm_base_depth - 1, span);
                    iron_lir_jump(ctx->current_func, ctx->current_block, join_block->id, span);
                }
                pop_defer_scope(ctx);
            }
        }

        arrfree(arm_blocks);
        arrfree(case_values);
        arrfree(case_blocks);

        switch_block(ctx, join_block);
        if (match_loan_depth > 0) {
            emit_scope_defers(ctx, match_loan_depth - 1, span);
            pop_defer_scope(ctx);
        }
        break;
    }

    case IRON_HIR_STMT_RETURN: {
        /* Evaluate the return value FIRST, in the current block, BEFORE any
         * scope cleanup (defer bodies, drop calls, rc releases) runs.
         * Emitting cleanup first read the value AFTER defers mutated it
         * (`defer { x = 99 }; return x` returned 99) and AFTER the scope's
         * rc_release/drop freed it (`return r` on an rc/droppable binding
         * returned a dangling value). */
        IronLIR_ValueId ret_val   = IRON_LIR_VALUE_INVALID;
        bool            has_value = (stmt->return_stmt.value != NULL);
        Iron_Type      *ret_type  = has_value ? stmt->return_stmt.value->type : NULL;
        if (has_value) {
            /* (Wrapped into a T? return type after the copy below: the
             * copy is of the expression's own type.) */
            /* A local list that a lambda captures lives in a cell the
             * frame and its closures share, and the cell frees what it
             * holds when the last of them lets go. Returning the list
             * moves it, as for a local in a slot (6.8), and a list has no
             * copy glue: the caller was given the buffer the cell then
             * freed (#2735). The list is taken out of the cell, which is
             * left holding an empty list: there is nothing for the cell
             * to free, and a closure that outlives the frame reads an
             * empty list. A cell captured from an enclosing function is
             * not this frame's, and a parameter is lent: both are E0328. */
            IronHIR_Expr *rv0 = stmt->return_stmt.value;
            bool cell_list_moves =
                rv0->kind == IRON_HIR_EXPR_IDENT && type_is_owned_list(rv0->type) &&
                rv0->ident.var_id != IRON_HIR_VAR_INVALID &&
                iron_hir_var_is_boxed(ctx->hir, rv0->ident.var_id) &&
                !var_is_capture(ctx, rv0->ident.var_id) &&
                hmgeti(ctx->param_map, rv0->ident.var_id) < 0 &&
                hmgeti(ctx->var_param_ids, rv0->ident.var_id) < 0 &&
                hmgeti(ctx->loop_vars, rv0->ident.var_id) < 0;
            if (cell_list_moves) {
                ptrdiff_t cs = hmgeti(ctx->var_alloca_map, rv0->ident.var_id);
                IronLIR_ValueId cv = cs >= 0 ? ctx->var_alloca_map[cs].value
                                             : IRON_LIR_VALUE_INVALID;
                cell_list_moves =
                    cs >= 0 && cv < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                    ctx->current_func->value_table[cv] &&
                    ctx->current_func->value_table[cv]->kind == IRON_LIR_ALLOCA &&
                    ctx->current_func->value_table[cv]->alloca.is_boxed &&
                    !ctx->current_func->value_table[cv]->alloca.global_name;
            }
            /* `return x` of a local in a slot of this frame that a
             * deferred block still to run names (#2743). The block runs
             * after the value was read, and a moved local is not dropped:
             * a block that grew or replaced the local freed what the
             * caller was given and left its own value to nobody. So the
             * local does not simply move. A `var` list is taken out of
             * its slot, which keeps an empty list: the deferred block
             * works on that, and it is dropped with the frame. Any other
             * value is copied for the caller while the local stays alive
             * and is dropped after the block (6.4). A value that is
             * neither (a nocopy part, list_ownership.c: E0286) and a
             * `val`, which no block can change, move as before. */
            /* An optional local that a null test narrowed is returned as
             * CAST(IDENT), the value the test found (#2752). It is the
             * same binding: `rvb` is the binding the return names, and
             * what holds for `return x` holds for it. Only a binding is
             * looked through, not a narrowed field, which stays owned by
             * what holds it. */
            IronHIR_Expr *rvb = rv0;
            {
                const IronHIR_Expr *whole = narrowed_optional_binding(rv0);
                if (whole && whole->kind == IRON_HIR_EXPR_IDENT) rvb = rv0->cast.value;
            }
            bool deferred_local =
                stmt->return_stmt.deferred_names_value &&
                rvb->kind == IRON_HIR_EXPR_IDENT &&
                rvb->ident.var_id != IRON_HIR_VAR_INVALID &&
                hmgeti(ctx->param_map, rvb->ident.var_id) < 0 &&
                hmgeti(ctx->var_param_ids, rvb->ident.var_id) < 0 &&
                hmgeti(ctx->loop_vars, rvb->ident.var_id) < 0 &&
                !var_is_capture(ctx, rvb->ident.var_id) &&
                !iron_hir_var_is_boxed(ctx->hir, rvb->ident.var_id) &&
                (ptrdiff_t)rvb->ident.var_id < arrlen(ctx->hir->name_table) &&
                ctx->hir->name_table[rvb->ident.var_id].is_mutable &&
                type_needs_drop(rv0->type, ctx->program);
            if (deferred_local) {
                ptrdiff_t ds = hmgeti(ctx->var_alloca_map, rvb->ident.var_id);
                IronLIR_ValueId dv = ds >= 0 ? ctx->var_alloca_map[ds].value
                                             : IRON_LIR_VALUE_INVALID;
                deferred_local =
                    ds >= 0 && dv < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                    ctx->current_func->value_table[dv] &&
                    ctx->current_func->value_table[dv]->kind == IRON_LIR_ALLOCA &&
                    !ctx->current_func->value_table[dv]->alloca.global_name;
            }
            bool deferred_list = deferred_local && type_is_owned_list(rv0->type);
            if (deferred_local && !deferred_list &&
                (iron_type_nocopy_part(rv0->type) || iron_type_kept_nocopy_part(rv0->type)))
                deferred_local = false;
            if (cell_list_moves || deferred_list) {
                IronHIR_Expr *taken = iron_hir_expr_method_call(
                    ctx->hir, rv0, "take", NULL, 0, rv0->type, rv0->span);
                ret_val = lower_expr(ctx, taken);
            } else {
                ret_val = lower_expr(ctx, stmt->return_stmt.value);
            }
            /* Phase 26 POL-06 (Plan 26-02) + Phase 37 rc-balance: returning an
             * rc-like value (rc T / weak rc T / rc T?) bumps the count so the
             * caller's received reference is independently lifetime-tracked.
             * The retain must precede cleanup: the scope's own release then
             * drops the count back without ever reaching zero, and the
             * caller still receives its +1 reference.
             * Ownership-aware (M2/M4): owned-producing return expressions
             * (`return rc T(...)`, `return f()`, `return w.upgrade()`)
             * already carry a +1 that no local cleanup will strip —
             * retaining them double-counted the reference (leak of 1). */
            if (type_is_rc_like(ret_type) &&
                !rc_expr_transfers_ownership(stmt->return_stmt.value)) {
                emit_rc_retain_for_type(ctx, ret_type, ret_val, span);
            }
            /* `return x` of a droppable local moves it to the caller (its
             * scope-exit drop is skipped below); any other place is copied
             * for the caller, who will drop the returned value. */
            IronHIR_Expr *rv = rvb;
            /* Only a binding this frame owns can move: a parameter is lent
             * by the caller and a global outlives the call, so returning
             * either copies (the copy hook runs, rc fields are retained).
             * A narrowed optional local moves as the binding it is: the
             * caller is given the value in it and the optional is not
             * dropped. Copied, a list (which has no copy) was freed with
             * the local and read by the caller, and an interface value or
             * a nocopy object had two owners (#2752, #2162). */
            bool rv_owned = rv->kind == IRON_HIR_EXPR_IDENT &&
                            hmgeti(ctx->param_map, rv->ident.var_id) < 0 &&
                            hmgeti(ctx->loop_vars, rv->ident.var_id) < 0 &&
                            !var_is_capture(ctx, rv->ident.var_id) &&
                            !iron_hir_var_is_boxed(ctx->hir, rv->ident.var_id);
            ptrdiff_t rv_slot = rv_owned ? hmgeti(ctx->var_alloca_map, rv->ident.var_id) : -1;
            if (rv_slot >= 0) {
                IronLIR_ValueId sv = ctx->var_alloca_map[rv_slot].value;
                if (sv < (IronLIR_ValueId)arrlen(ctx->current_func->value_table) &&
                    ctx->current_func->value_table[sv] &&
                    ctx->current_func->value_table[sv]->kind == IRON_LIR_ALLOCA &&
                    ctx->current_func->value_table[sv]->alloca.global_name) {
                    rv_owned = false;
                    rv_slot = -1;
                }
            }
            if (deferred_list) {
                /* taken out of its slot above: the caller owns what was
                 * read, and the slot's empty list is dropped as usual */
            } else if (deferred_local) {
                /* the local stays: the caller gets a copy of its own */
                ret_val = copy_for_new_owner(ctx, rv0, ret_val, ret_type, span);
            } else if (rv_owned && rv_slot >= 0 &&
                type_needs_drop(ret_type, ctx->program)) {
                /* (A captured var belongs to the env, not this frame: it
                 * is copied for the caller below, never moved. A var in
                 * a capture cell is owned by the cell, which other closures
                 * may still share: the caller gets a copy, #246.) */
                ctx->moved_slot = hmget(ctx->var_alloca_map, rv->ident.var_id);
            } else if (rv_owned && ret_type && ret_type->kind == IRON_TYPE_OBJECT &&
                       !type_needs_drop(ret_type, ctx->program) &&
                       (rv_slot >= 0 || hmgeti(ctx->val_binding_map, rv->ident.var_id) >= 0)) {
                /* A local of a type with no drop (a copy hook only) moves
                 * too: copying it ran the copy hook for a value nobody else
                 * holds, which a droppable local does not. */
            } else if (ctx->cur_is_init && rv->kind == IRON_HIR_EXPR_IDENT &&
                       rv->ident.name && strcmp(rv->ident.name, "self") == 0) {
                /* init hands the object it built to the caller as is: the
                 * self parameter is the object's own storage, not a copy. */
            } else if (cell_list_moves) {
                /* taken out of its cell above */
            } else if (!type_is_rc_like(ret_type)) {
                ret_val = copy_for_new_owner(ctx, rv0, ret_val, ret_type, span);
            }
            ret_val = coerce_to_optional(ctx, ret_val, ctx->current_func->return_type, span);
        }

        if (!ctx->current_block || block_is_terminated(ctx->current_block)) {
            ctx->current_block = NULL; /* value expression diverged */
            break;
        }

        finish_statement_temps(ctx, span);

        /* Any defer bodies or drop entries pending on this exit edge? */
        bool has_cleanup = false;
        for (int d = 0; d < ctx->defer_depth; d++) {
            if (ctx->defer_stacks && d < (int)arrlen(ctx->defer_stacks) &&
                arrlen(ctx->defer_stacks[d]) > 0) { has_cleanup = true; break; }
            if (ctx->drop_stacks && d < (int)arrlen(ctx->drop_stacks) &&
                arrlen(ctx->drop_stacks[d]) > 0) { has_cleanup = true; break; }
        }

        if (!has_cleanup) {
            /* No cleanup pending: RETURN directly in the current block, the
             * same block that defines the value. Keeping def and use in one
             * block matters: later passes (e.g. the inliner) split blocks and
             * append the tail after existing blocks, and a RETURN in an
             * earlier block referencing a value defined in an appended tail
             * would trip emit_c's hoisting path, which not every instruction
             * emitter supports (OBJECT_LIT/tuple compound literals). */
            ctx->moved_slot = IRON_LIR_VALUE_INVALID;
            if (has_value) {
                iron_lir_return(ctx->current_func, ctx->current_block,
                                ret_val, false, ret_type, span);
            } else {
                iron_lir_return(ctx->current_func, ctx->current_block,
                                IRON_LIR_VALUE_INVALID, true, NULL, span);
            }
            ctx->current_block = NULL; /* mark dead code */
            break;
        }

        /* Cleanup pending: spill the pre-cleanup value to an entry-block
         * slot, run the cleanup chain, then reload in the exit block so the
         * RETURN operand is defined in the RETURN's own block (same
         * def-after-use hoisting concern as above; ALLOCA hoisting is the
         * one form emit_c handles for every instruction kind). */
        IronLIR_ValueId ret_slot = IRON_LIR_VALUE_INVALID;
        /* An init returning `self` returns its self parameter, which is in
         * scope in every block: no spill slot, and none could hold it (the
         * slot has the object's type, self is a pointer, and the emitter
         * dereferences self only in the RETURN itself). Spilled, --debug
         * builds of any init with a droppable local failed to compile. */
        bool init_returns_self = ctx->cur_is_init && has_value &&
            stmt->return_stmt.value->kind == IRON_HIR_EXPR_IDENT &&
            stmt->return_stmt.value->ident.name &&
            strcmp(stmt->return_stmt.value->ident.name, "self") == 0;
        if (has_value && ret_type && !init_returns_self) {
            /* The slot holds the value as returned: after the T -> T?
             * coercion above (`return s` of a String binding from a
             * `-> String?` function), not the expression's own type. */
            Iron_Type *slot_type = ret_type;
            if ((ptrdiff_t)ret_val < arrlen(ctx->current_func->value_table) &&
                ctx->current_func->value_table[ret_val] &&
                ctx->current_func->value_table[ret_val]->type &&
                ctx->current_func->value_table[ret_val]->type->kind == IRON_TYPE_NULLABLE)
                slot_type = ctx->current_func->value_table[ret_val]->type;
            ret_type = slot_type;
            ret_slot = emit_alloca_in_entry(ctx, ret_type, "__ret_val", span);
            iron_lir_store(ctx->current_func, ctx->current_block,
                           ret_slot, ret_val, span);
        }

        /* Create an exit block to hold the actual RETURN */
        IronLIR_Block *exit_block = new_block(ctx, make_label(ctx, "return_exit"));

        /* Emit deferred cleanups between value computation and the RETURN */
        emit_defer_cleanup(ctx, exit_block, span);
        ctx->moved_slot = IRON_LIR_VALUE_INVALID;
        /* After emitting cleanup, switch_block to exit_block happens inside */
        switch_block(ctx, exit_block);

        /* PARM-02: write var params back through their by-ref slots after
         * cleanup (defer bodies may have mutated them) and before RETURN. */

        /* Emit the actual RETURN with the pre-cleanup value */
        if (!block_is_terminated(ctx->current_block)) {
            if (has_value) {
                IronLIR_ValueId rv = ret_val;
                if (ret_slot != IRON_LIR_VALUE_INVALID) {
                    rv = iron_lir_load(ctx->current_func, ctx->current_block,
                                       ret_slot, ret_type, span)->id;
                }
                iron_lir_return(ctx->current_func, ctx->current_block,
                                rv, false, ret_type, span);
            } else {
                iron_lir_return(ctx->current_func, ctx->current_block,
                                IRON_LIR_VALUE_INVALID, true, NULL, span);
            }
        }

        ctx->current_block = NULL; /* mark dead code */
        break;
    }

    case IRON_HIR_STMT_DEFER: {
        /* Push defer body onto defer stack at current scope depth.
         * push_defer_scope() must have been called before entering this function. */
        if (ctx->defer_depth == 0) {
            /* Fallback: initialize function-level defer scope */
            push_defer_scope(ctx);
        }
        /* Ensure stack has entry for current depth */
        while ((int)arrlen(ctx->defer_stacks) < ctx->defer_depth) {
            arrput(ctx->defer_stacks, (IronHIR_Block **)NULL);
        }
        arrput(ctx->defer_stacks[ctx->defer_depth - 1], stmt->defer.body);
        break;
    }

    case IRON_HIR_STMT_BLOCK: {
        push_defer_scope(ctx);
        int block_base_depth = ctx->defer_depth;
        lower_block_stmts(ctx, stmt->block.block);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            emit_scope_defers(ctx, block_base_depth - 1, span);
        }
        pop_defer_scope(ctx);
        break;
    }

    /* Phase 28 ARENA-04 (Plan 28-04): `in <arena> { ... }` default-arena block.
     * Lowers to IRON_LIR_ARENA_PUSH(arena) ... body ... IRON_LIR_ARENA_POP.
     * The POP is registered as an arena-pop drop entry at this scope depth so
     * the existing scope-exit pump emits it on EVERY exit edge — normal
     * fall-through (emit_scope_defers below) AND early return (emit_defer_cleanup
     * walks every depth down to the function base). This guarantees the TLS
     * active-arena stack is balanced even when the body returns/panics. */
    case IRON_HIR_STMT_IN_ARENA: {
        IronLIR_ValueId arena_val = IRON_LIR_VALUE_INVALID;
        if (stmt->in_arena.arena) {
            arena_val = lower_expr(ctx, stmt->in_arena.arena);
        }
        if (!ctx->current_block || block_is_terminated(ctx->current_block)) break;
        iron_lir_arena_push(ctx->current_func, ctx->current_block, arena_val, span);

        push_defer_scope(ctx);
        int arena_base_depth = ctx->defer_depth;
        /* Register the arena-pop marker so every exit edge runs the pop. */
        if (ctx->drop_stacks && arena_base_depth <= (int)arrlen(ctx->drop_stacks)) {
            IronLIR_DropEntry pop_entry = { IRON_LIR_VALUE_INVALID, NULL, false, true, NULL, false, 0, 0, NULL, 0, 0, 0 };
            arrput(ctx->drop_stacks[arena_base_depth - 1], pop_entry);
        }
        lower_block_stmts(ctx, stmt->in_arena.body);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            emit_scope_defers(ctx, arena_base_depth - 1, span);
        }
        pop_defer_scope(ctx);
        break;
    }

    case IRON_HIR_STMT_EXPR: {
        /* A part of a temporary (`pair()[1]`) is read where it lies. */
        PlaceHandle unused = tested_place_begin(ctx, stmt->expr_stmt.expr, span);
        IronLIR_ValueId ev = lower_expr(ctx, stmt->expr_stmt.expr);
        /* Phase 37 rc-balance: a DISCARDED owned rc-like result (call
         * returning rc T per the STMT_RETURN +1 convention, bare
         * `rc T(...)` statement, discarded downgrade/upgrade) is not bound
         * anywhere, so nothing would ever release its +1. Release it
         * immediately — the temporary dies at end of statement (its drop,
         * if last reference, fires here). Borrowed expression statements
         * (plain ident/field reads) are untouched. */
        IronHIR_Expr *ex = stmt->expr_stmt.expr;
        if (ex && type_is_rc_like(ex->type) &&
            rc_expr_transfers_ownership(ex)) {
            emit_rc_release_for_type(ctx, ex->type, ev, span);
        } else if (ex && ev != IRON_LIR_VALUE_INVALID) {
            /* A discarded fresh object or list (`make()` as a statement)
             * is dropped at the end of the statement. */
            TempOwned *disc = NULL;
            note_owned_temp(ctx, &disc, ex, ev, span);
            release_owned_temps(ctx, &disc, span);
        }
        tested_place_end(ctx, unused, span);
        break;
    }

    case IRON_HIR_STMT_FREE: {
        IronLIR_ValueId val = lower_expr(ctx, stmt->free_stmt.value);
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            /* `free` drops the value before it gives back the cell. The
             * emitter runs an object's drop; any other value that owns
             * something (a list, a String, an enum, a tuple, an optional,
             * an interface value) is read out of the cell, which checks
             * that it is still live, and dropped here: the copy `heap v`
             * makes was lost with the cell (#2934, #2394). */
            Iron_Type *ft = stmt->free_stmt.value ? stmt->free_stmt.value->type : NULL;
            IronLIR_GenSource gen_source = IRON_LIR_GEN_HEAP;
            if (ft && ft->kind != IRON_TYPE_OBJECT && ft->kind != IRON_TYPE_ERROR &&
                type_needs_drop(ft, ctx->program) &&
                fat_handle_value_source(ctx, val, &gen_source)) {
                IronLIR_Instr *read = iron_lir_ptr_load(ctx->current_func, ctx->current_block,
                                                        val, gen_source, ft, span);
                read->ptr_load.for_free = true;
                IronLIR_ValueId v = read->id;
                IronLIR_ValueId tmp = emit_alloca_in_entry(ctx, ft, "__freed", span);
                iron_lir_store(ctx->current_func, ctx->current_block, tmp, v, span);
                emit_drop_glue_call(ctx, tmp, span);
            }
            iron_lir_free(ctx->current_func, ctx->current_block, val, span);
        }
        break;
    }

    case IRON_HIR_STMT_SPAWN: {
        /* The spawn body is lifted to a top-level HIR function by hir_lower.c.
         * flatten_func() in Pass 1 converts it to LIR.
         * Here we emit a SPAWN instruction referencing the stored lifted name,
         * along with capture values evaluated from the current (outer) scope. */
        const char *lifted_name = stmt->spawn.lifted_name;
        if (!lifted_name) lifted_name = "__spawn_unknown";

        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            /* Use NULL type (void*) for handled spawns to distinguish from VOID.
             * emit_c.c checks (type && kind != VOID) to select the handle path.
             * IRON_TYPE_NULL is a primitive type that emits as void* and signals
             * "this spawn returns a handle pointer". */
            Iron_Type *spawn_type = (stmt->spawn.handle_var != IRON_HIR_VAR_INVALID)
                ? iron_type_make_primitive(IRON_TYPE_NULL)
                : iron_type_make_primitive(IRON_TYPE_VOID);

            /* Evaluate capture values from the outer scope */
            int cap_count = stmt->spawn.capture_count;
            Iron_CaptureEntry *cap_meta = stmt->spawn.captures;
            IronLIR_ValueId *cap_vals = lower_capture_values(ctx, stmt->spawn.capture_var_ids,
                                                            stmt->spawn.capture_reads,
                                                            cap_meta, cap_count, span);

            IronLIR_ValueId pool = stmt->spawn.pool ? lower_expr(ctx, stmt->spawn.pool)
                                                    : IRON_LIR_VALUE_INVALID;
            TempOwned *pool_temp = NULL;
            note_owned_temp(ctx, &pool_temp, stmt->spawn.pool, pool, span);
            IronLIR_Instr *spawn_instr =
                iron_lir_spawn(ctx->current_func, ctx->current_block,
                               lifted_name, pool,
                               stmt->spawn.handle_name,
                               spawn_type, span,
                               cap_vals, cap_count, cap_meta);
            if (spawn_instr) spawn_instr->spawn.surely_awaited = stmt->spawn.surely_awaited;

            release_owned_temps(ctx, &pool_temp, span);
            if (cap_vals) arrfree(cap_vals);

            /* If this spawn is bound to a handle variable, record the LIR
             * value ID so that IRON_HIR_STMT_LET (with null init) can bind it */
            if (stmt->spawn.handle_var != IRON_HIR_VAR_INVALID && spawn_instr) {
                hmput(ctx->val_binding_map, stmt->spawn.handle_var, spawn_instr->id);
            }
        }
        break;
    }

    case IRON_HIR_STMT_LEAK: {
        /* Intentional memory leak — just evaluate the expression */
        (void)lower_expr(ctx, stmt->leak.value);
        break;
    }

    default:
        break;
    }
    try_region_end(ctx, try_mark, span);
    ctx->try_carried = outer_try_carried;
    if (stmt->temps_to_next) {
        if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
            for (ptrdiff_t i = 0; i < arrlen(ctx->statement_temps); i++)
                arrput(carried, ctx->statement_temps[i]);
            ctx->carried_temps = carried;
        } else {
            arrfree(carried);
        }
        arrfree(ctx->statement_temps);
        ctx->statement_temps = outer;
        return;
    }
    finish_statement_temps(ctx, span);
    arrfree(ctx->statement_temps);
    ctx->statement_temps = outer;
}

/* ── Where the keep of a `for` variable may end (keep_for_round) ─────────
 * The keep is needed while the variable, or a local that got a view of
 * what it owns, may still be read. An end of the keep is offered wherever
 * a statement of the round ends or a block of it begins, after the
 * condition of an `if`, and on the way past the body of an `if` without
 * `else`; iron_lir_settle_round_ends (lir_optimize.c) leaves, on every way
 * through the round, the first one after which no such read is reached,
 * and takes the others out. Nothing is offered inside a loop of the body:
 * what one turn is done with the next may read. */
static bool round_offers_here(HIR_to_LIR_Ctx *ctx) {
    if (arrlen(ctx->rounds_open) == 0) return false;
    struct RoundOpen *ro = &ctx->rounds_open[arrlen(ctx->rounds_open) - 1];
    return (int)arrlen(ctx->loops) == ro->loops && ro->depth >= 0 &&
           ro->depth < (int)arrlen(ctx->drop_stacks) && ctx->current_block &&
           !block_is_terminated(ctx->current_block);
}

static void round_offer_end(HIR_to_LIR_Ctx *ctx, Iron_Span span) {
    if (!round_offers_here(ctx)) return;
    struct RoundOpen *ro = &ctx->rounds_open[arrlen(ctx->rounds_open) - 1];
    ctx->round_offer = ++ctx->round_groups;
    for (ptrdiff_t e = arrlen(ctx->drop_stacks[ro->depth]) - 1; e >= 0; e--) {
        IronLIR_DropEntry *de = &ctx->drop_stacks[ro->depth][e];
        if (de->scope_leave == DROP_ENTRY_ROUND_END && de->round_id == ro->id)
            emit_drop_entry(ctx, de, span);
    }
    ctx->round_offer = 0;
}

/* The way past the body of an `if` without `else`, for the round being
 * lowered: noted here, and given a block of its own when the function is
 * done (round_edge_blocks), so that no block of the function is numbered
 * differently for it. */
static void round_note_edge(HIR_to_LIR_Ctx *ctx, IronLIR_Instr *branch, IronLIR_BlockId merge,
                            Iron_Span span) {
    if (!branch || arrlen(ctx->rounds_open) == 0) return;
    struct RoundOpen *ro = &ctx->rounds_open[arrlen(ctx->rounds_open) - 1];
    if ((int)arrlen(ctx->loops) != ro->loops || ro->depth < 0 ||
        ro->depth >= (int)arrlen(ctx->drop_stacks))
        return;
    struct RoundEdge edge = { branch, merge, ro->id, 0, { { 0, NULL } }, span };
    for (ptrdiff_t e = arrlen(ctx->drop_stacks[ro->depth]) - 1; e >= 0; e--) {
        IronLIR_DropEntry *de = &ctx->drop_stacks[ro->depth][e];
        if (de->scope_leave != DROP_ENTRY_ROUND_END || de->round_id != ro->id) continue;
        if (edge.end_count == 4) return;
        edge.ends[edge.end_count].on = de->alloca_id;
        edge.ends[edge.end_count++].glue = de->round_glue;
    }
    if (edge.end_count > 0) arrput(ctx->round_edges, edge);
}

static void round_edge_blocks(HIR_to_LIR_Ctx *ctx) {
    IronLIR_Block *saved = ctx->current_block;
    for (ptrdiff_t i = 0; i < arrlen(ctx->round_edges); i++) {
        struct RoundEdge *edge = &ctx->round_edges[i];
        if (edge->branch->kind != IRON_LIR_BRANCH || edge->branch->branch.else_block != edge->merge)
            continue;
        IronLIR_Block *blk = new_block(ctx, "round_else");
        if (!blk) continue;
        switch_block(ctx, blk);
        ctx->round_offer = ++ctx->round_groups;
        for (int e = 0; e < edge->end_count; e++) {
            IronLIR_DropEntry de = {0};
            de.alloca_id = edge->ends[e].on;
            de.scope_leave = DROP_ENTRY_ROUND_END;
            de.round_glue = edge->ends[e].glue;
            de.round_id = edge->id;
            emit_drop_entry(ctx, &de, edge->span);
        }
        ctx->round_offer = 0;
        iron_lir_jump(ctx->current_func, blk, edge->merge, edge->span);
        edge->branch->branch.else_block = blk->id;
    }
    arrsetlen(ctx->round_edges, 0);
    ctx->current_block = saved;
}

/* A declared local that owns its value, for iron_lir_settle_round_ends:
 * the slot of the local, or the value bound when the local has no slot
 * and the value was made by its own declaration (a value that was there
 * before may be a view some earlier statement reads). */
static void round_mark_owned(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid, const Iron_Type *type,
                             ptrdiff_t first) {
    if (iron_type_may_borrow(type)) return;
    IronLIR_Func *fn = ctx->current_func;
    ptrdiff_t ai = hmgeti(ctx->var_alloca_map, vid);
    IronLIR_ValueId v = IRON_LIR_VALUE_INVALID;
    if (ai >= 0) {
        v = ctx->var_alloca_map[ai].value;
        if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table) || !fn->value_table[v] ||
            fn->value_table[v]->kind != IRON_LIR_ALLOCA)
            return;
    } else {
        ptrdiff_t bi = hmgeti(ctx->val_binding_map, vid);
        if (bi < 0) return;
        v = ctx->val_binding_map[bi].value;
        if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v < first || (ptrdiff_t)v >= arrlen(fn->value_table) ||
            !fn->value_table[v] || fn->value_table[v]->kind == IRON_LIR_ALLOCA)
            return;
    }
    if (fn->value_table[v]->round_keep == 0 && fn->value_table[v]->round_at == 0)
        fn->value_table[v]->round_at = -1;
}

static void lower_block_stmts(HIR_to_LIR_Ctx *ctx, IronHIR_Block *block) {
    if (!block) return;
    /* A block of a round whose keep may end early (round_offer_end). */
    bool offers = round_offers_here(ctx);
    Iron_Span none = {0};
    if (offers) round_offer_end(ctx, block->stmt_count > 0 ? block->stmts[0]->span : none);
    /* So may the keeps of the views of a round: a branch that reads no
     * view any more starts with none kept (view_keep_offer). */
    if (ctx->view_rounds_open > 0 && block->stmt_count > 0 && ctx->current_block)
        view_keep_offer(ctx, block->stmts[0]->span, false);
    for (int i = 0; i < block->stmt_count; i++) {
        if (!ctx->current_block) break; /* dead code after return */
        lower_stmt_offering(ctx, block->stmts[i]);
        if (offers) round_offer_end(ctx, block->stmts[i]->span);
    }
}

/* ── Pass 1: Flatten an HIR function to pre-SSA CFG ────────────────────── */
static void flatten_func(HIR_to_LIR_Ctx *ctx, IronHIR_Func *hir_func) {
    if (hir_func->is_extern) return; /* extern functions have no body */
    /* Block labels are numbered within each function (a C label is unique
     * by its block id), so that the functions lowered before this one, and
     * dropped later as unreachable, do not change its C (#1287). */
    ctx->label_counter = 0;

    /* Empty-body stub functions (e.g., stdlib wrappers like Time.now() -> Float {},
     * Time.sleep(ms: Int) {}) are treated as extern stubs — the C implementation
     * provides the body. Create the LIR function declaration but skip body generation.
     * This handles both non-void stubs (return type mismatch) and void stubs
     * (duplicate symbol if body is generated for a C-implemented function).
     *
     * Exception: lifted functions (__ prefix, e.g. __pfor_0, __lambda_0) are
     * user-defined and must always get a real C body even if their body is empty.
     * An empty pfor body is valid (e.g. parallel { } for sync-only use). */
    bool is_lifted = hir_func->name && strncmp(hir_func->name, "__", 2) == 0;
    Iron_Type *ret_type = hir_func->return_type;

    /* Build LIR param array */
    int param_count = hir_func->param_count;
    IronLIR_Param *lir_params = NULL;
    if (param_count > 0) {
        lir_params = (IronLIR_Param *)iron_arena_alloc(
            ctx->lir_arena,
            (size_t)param_count * sizeof(IronLIR_Param),
            _Alignof(IronLIR_Param));
        if (!lir_params) iron_oom_abort("hir_to_lir.c:flatten_func lir_params");
        for (int p = 0; p < param_count; p++) {
            lir_params[p].name = hir_func->params[p].name;
            lir_params[p].type = hir_func->params[p].type;
        }
    }

    /* PARM-02: honor the `var` param modifier only on non-lifted functions.
     * Lifted lambda/spawn/pfor bodies are invoked through Iron_Closure
     * values — their call sites cannot know the callee's param modifiers,
     * so the by-ref ABI would desync caller and callee. Build the LIR-side
     * flag array only when at least one param is honored. */
    bool *lir_param_is_var = NULL;
    if (hir_func->param_is_var && param_count > 0 &&
        (hir_func->name == NULL || strncmp(hir_func->name, "__", 2) != 0)) {
        lir_param_is_var = (bool *)iron_arena_alloc(
            ctx->lir_arena, (size_t)param_count * sizeof(bool),
            _Alignof(bool));
        if (!lir_param_is_var) iron_oom_abort("hir_to_lir.c:flatten_func param_is_var");
        for (int p = 0; p < param_count; p++) {
            lir_param_is_var[p] = hir_func->param_is_var[p];
        }
    }

    /* Find or create LIR function */
    IronLIR_Func *lir_func = find_lir_func(ctx->lir_module, hir_func->name);
    if (!lir_func) {
        lir_func = iron_lir_func_create(ctx->lir_module, hir_func->name,
                                         lir_params, param_count, ret_type);
    }

    for (int p = 0; p < param_count; p++) {
        /* (One that is given the caller's place for a view is a copy made
         * on entry, below: its reads are of a variable of the function.) */
        if (!lent_parameter(hir_func, p) || source_lent_parameter(hir_func, p)) continue;
        if (!lir_func->param_is_lent)
            lir_func->param_is_lent = iron_arena_alloc(ctx->lir_arena,
                (size_t)param_count * sizeof(bool), _Alignof(bool));
        if (!lir_func->param_is_lent) iron_oom_abort("hir_to_lir: lent parameters");
        lir_func->param_is_lent[p] = true;
    }
    for (int p = 0; p < param_count; p++) {
        if (!source_lent_parameter(hir_func, p)) continue;
        if (!lir_func->param_lends_source)
            lir_func->param_lends_source = iron_arena_alloc(ctx->lir_arena,
                (size_t)param_count * sizeof(bool), _Alignof(bool));
        if (!lir_func->param_lends_source) iron_oom_abort("hir_to_lir: source parameters");
        lir_func->param_lends_source[p] = true;
    }
    lir_func->param_is_var = lir_param_is_var;
    lir_func->is_init = !is_lifted && hir_func->is_init;
    if (!is_lifted && hir_func->is_runtime_stub &&
        hir_func->body && hir_func->body->stmt_count == 0) {
        lir_func->is_extern = true;
        lir_func->is_runtime_stub = true;
        return;
    }
    if (!is_lifted && hir_func->is_library_decl) {
        /* Defined in the library's archive. What decides its C signature
         * is set here, as for a function with a body (#1616). */
        lir_func->is_extern = true;
        lir_func->is_library_decl = true;
        lir_func->is_mut_receiver_method = hir_func->is_mut_receiver_method;
        lir_func->is_readonly = hir_func->is_readonly;
        lir_func->public_api = hir_func->public_api;
        lir_func->source_decl = hir_func->source_decl;
        return;
    }

    lir_func->end_file = hir_func->end_span.filename;
    lir_func->end_line = hir_func->end_span.filename ? hir_func->end_span.line : 0;
    lir_func->task_name = hir_func->task_name;
    lir_func->spawn_span = hir_func->spawn_span;
    lir_func->spawn_parent = hir_func->spawn_parent;

    /* Propagate capture metadata from HIR func to LIR func (for lifted lambdas) */
    lir_func->capture_metadata = hir_func->captures;
    lir_func->capture_count    = hir_func->capture_count;
    ctx->cur_captures      = hir_func->captures;
    ctx->cur_capture_count = hir_func->capture_count;

    lir_func->is_user_func = hir_func->is_user_func;
    lir_func->is_user_method = hir_func->is_user_method;
    lir_func->is_fusible_hint   = hir_func->is_fusible_hint;
    lir_func->fusible_hint_span = hir_func->fusible_hint_span;
    lir_func->fusible_hint_name = hir_func->fusible_hint_name;
    lir_func->source_decl = hir_func->source_decl;

    /* Phase 80 MUT-07: propagate mut-receiver flag HIR→LIR so emit_c.c can
     * emit pointer-receiver signature + `->` field access for the body. */
    lir_func->is_mut_receiver_method = hir_func->is_mut_receiver_method;
    lir_func->dispatch_of = hir_func->dispatch_of;
    ctx->cur_is_init = hir_func->is_init;

    /* Phase 20 PTR-10 (Plan 20-02b): propagate takes_local_addr flag
     * HIR -> LIR so emit_c.c can inject `iron_stack_gen += 1;` prologue
     * + per-return-path bumps for functions whose body takes the address
     * of a stack-local (set by Plan 20-02a's mark_takes_local_addr_pass). */
    lir_func->takes_local_addr = hir_func->takes_local_addr;
    lir_func->hints = hir_func->hints;
    lir_func->public_api = hir_func->public_api;
    lir_func->from_stdlib = hir_func->from_stdlib;
    lir_func->target_features = hir_func->target_features;
    lir_func->multiversion = hir_func->multiversion;
    /* Phase 22 READ-08: pure pass-through propagation HIR -> LIR.
     * Consumed by emit_c.c emit_func_use_sret helper for symmetric
     * sret ABI at function-decl and call-site emission. */
    lir_func->is_readonly = hir_func->is_readonly;

    /* Set up context for this function */
    ctx->current_func = lir_func;

    /* Create entry block */
    IronLIR_Block *entry = iron_lir_block_create(lir_func, "entry");
    ctx->current_block = entry;
    ctx->entry_block   = entry;

    /* Reset per-function maps */
    hmfree(ctx->var_alloca_map);
    arrfree(ctx->try_hoists);
    ctx->try_hoists = NULL;
    ctx->try_carried = NULL;
    hmfree(ctx->take_flags);
    hmfree(ctx->val_binding_map);
    hmfree(ctx->payload_aliases);
    ctx->payload_aliases = NULL;
    hmfree(ctx->param_map);
    shfree(ctx->global_slot_map);
    ctx->var_alloca_map  = NULL;
    ctx->val_binding_map = NULL;
    ctx->param_map       = NULL;
    ctx->global_slot_map = NULL;

    /* PARM-02: reset per-function var-param tracking */
    hmfree(ctx->var_param_ids);
    ctx->var_param_ids = NULL;
    /* (A lambda that captures such a parameter reads its own copy.) */
    hmfree(ctx->source_slots);
    ctx->source_slots = NULL;
    ctx->source_ctx = 0;
    ctx->view_exprs = 0;
    ctx->source_root = NULL;

    arrfree(ctx->loops);
    ctx->loops = NULL;
    /* Reset defer stacks */
    if (ctx->defer_stacks) {
        for (int d = 0; d < ctx->defer_depth; d++) {
            arrfree(ctx->defer_stacks[d]);
        }
        arrfree(ctx->defer_stacks);
        ctx->defer_stacks = NULL;
    }
    /* Phase 24 DROP-01 (Plan 24-02): reset drop stacks */
    if (ctx->drop_stacks) {
        for (int d = 0; d < (int)arrlen(ctx->drop_stacks); d++) {
            arrfree(ctx->drop_stacks[d]);
        }
        arrfree(ctx->drop_stacks);
        ctx->drop_stacks = NULL;
    }
    ctx->defer_depth = 0;
    ctx->function_scope_depth = 0;
    arrfree(ctx->scope_ids);
    ctx->scope_ids = NULL;
    ctx->next_scope_id = 0;
    hmfree(ctx->var_scope_map);
    ctx->var_scope_map = NULL;

    /* Register parameters in two phases:
     * Phase A: allocate ALL synthetic param ValueIds first (IDs 1..param_count).
     *          The verifier allows param ValueIds 1..param_count to be NULL.
     * Phase B: create alloca+store for each param (IDs come after param_count). */

    /* Phase A: allocate synthetic param ValueIds contiguously */
    IronLIR_ValueId *param_val_ids = NULL;
    if (param_count > 0) {
        param_val_ids = (IronLIR_ValueId *)iron_arena_alloc(
            ctx->lir_arena, (size_t)param_count * sizeof(IronLIR_ValueId),
            _Alignof(IronLIR_ValueId));
        if (!param_val_ids) iron_oom_abort("hir_to_lir.c:flatten_func param_val_ids");
    }
    for (int p = 0; p < param_count; p++) {
        IronLIR_ValueId param_val_id = lir_func->next_value_id++;
        while (arrlen(lir_func->value_table) <= (ptrdiff_t)param_val_id) {
            arrput(lir_func->value_table, NULL);
        }
        lir_func->value_table[param_val_id] = NULL; /* synthetic: no backing instr */
        param_val_ids[p] = param_val_id;
        hmput(ctx->param_map, hir_func->params[p].var_id, param_val_id);
    }

    /* Phase B: create alloca+store for each param (after all synthetic IDs are assigned) */
    for (int p = 0; p < param_count; p++) {
        Iron_Type *pt   = hir_func->params[p].type;
        const char *pname = hir_func->params[p].name;
        Iron_Span zero_sp = {0};

        IronLIR_Instr *slot = iron_lir_alloca(lir_func, entry, pt, pname, zero_sp);


        /* Track alloca so IDENT lookups load from it */
        hmput(ctx->var_alloca_map, hir_func->params[p].var_id, slot->id);

        if (lir_param_is_var && lir_param_is_var[p]) {
            slot->alloca.reference_param = param_val_ids[p];
            hmput(ctx->var_param_ids, hir_func->params[p].var_id, param_val_ids[p]);
        } else {
            iron_lir_store(lir_func, entry, slot->id, param_val_ids[p], zero_sp);
            /* A parameter taken by value is the callee's own for the call
             * (place_is_private); `self` and a parameter lent by address
             * are the caller's place. */
            bool is_self = pname && strcmp(pname, "self") == 0;
            bool by_value = !lent_parameter(hir_func, p) &&
                            !(p == 0 && (hir_func->is_mut_receiver_method || hir_func->is_init));
            /* What the function was lent is the caller's until the function
             * holds it (#2007): a handle and a value a `val` binding may
             * copy are held for the body when the body may change the
             * place they were read from (iron_lir_hold_lent_params). A
             * list, a map and a value that may not be copied stay the
             * caller's: the caller pins the first two, and what is read
             * out of any of them is kept like an operand read from any
             * other place somebody else can reach. */
            if (by_value && !(hir_func->param_is_var && hir_func->param_is_var[p]) && !hir_func->is_extern)
                hmput(ctx->own_byte_params, hir_func->params[p].var_id, 1);
            HoldKind hk = by_value ? hold_kind(ctx, pt) : HOLD_NONE;
            /* An enum whose place is held is held by the caller for the
             * call, wherever the callee may change it (#2050). */
            bool held = hk == HOLD_RC || hk == HOLD_COPY ||
                        (hk == HOLD_PLACE && pt && pt->kind == IRON_TYPE_ENUM);
            /* A value whose copy is not a retain (it owns a table, a
             * recursive enum, a `copy` block) would be cloned on every
             * call: it is not held, and stays as it was before #2007. */
            bool cheap = hk == HOLD_RC ||
                         (hk == HOLD_COPY && iron_lir_copy_is_retain(ctx->lir_module, pt));
            if (cheap && !hir_func->is_extern) {
                if (!lir_func->param_hold) {
                    lir_func->param_hold = iron_arena_alloc(ctx->lir_arena, (size_t)param_count, 1);
                    if (!lir_func->param_hold) iron_oom_abort("hir_to_lir: held parameters");
                    memset(lir_func->param_hold, 0, (size_t)param_count);
                }
                lir_func->param_hold[p] = hk == HOLD_RC ? IRON_LIR_PARAM_HOLD_RC
                                                        : IRON_LIR_PARAM_HOLD_COPY;
            }
            if (by_value && !is_self && (held || !type_needs_drop(pt, ctx->program)))
                hmput(ctx->owned_vars, hir_func->params[p].var_id, 1);
            /* What a parameter of this kind owns is kept by the caller for
             * the call (place_is_kept_parameter). */
            if (by_value && !is_self && !is_lifted && hk == HOLD_LENT)
                hmput(ctx->lent_params, hir_func->params[p].var_id, 1);
            /* So is what a parameter that borrows a value owning a `Box`
             * refers to (#2319): the bytes the caller keeps, or a place of
             * the caller that nothing changes during the call. */
            if (!by_value && !is_self && !is_lifted && lent_parameter(hir_func, p) &&
                iron_lir_lent_by_copy(ctx->lir_module, pt))
                hmput(ctx->lent_params, hir_func->params[p].var_id, 1);
            bool is_lambda = is_lifted && strncmp(hir_func->name, "__lambda_", 9) == 0;
            if (by_value && !is_self && (!is_lifted || is_lambda) && !hir_func->is_extern)
                hmput(ctx->value_params, hir_func->params[p].var_id, 1);
            const Iron_Type *pv = pt && pt->kind == IRON_TYPE_NULLABLE ? pt->nullable.inner : pt;
            /* (A list or a map is pinned by the caller, and what is read
             * out of it lies in its buffer.) */
            /* (The same parameter of a lambda. What runs a lambda is a call
             * of the program through a function value, which keeps its
             * operands as any call does, or a stage of a list, which keeps
             * the element for the round wherever something else can reach
             * the list: lower_list_stage_loop, #2623.)
             *
             * The other kinds a caller keeps (#2433): an interface value,
             * whose place is held, a list or a map, which is pinned, and a
             * value given by address, which is the caller's place. Those
             * keeps are taken by the kind of the operand wherever the
             * callee is a function value and the operand is read from a
             * place that is not private (operand_needs_hold_for,
             * `unknown_code`); a private place is one the lambda cannot
             * name. So a parameter of a lambda is unkept only where the
             * same parameter of a named function is. */
            if (by_value && !is_self && is_lambda && hk == HOLD_LENT && pv &&
                pv->kind != IRON_TYPE_INTERFACE)
                hmput(ctx->lambda_lent_params, hir_func->params[p].var_id, 1);
            bool caller_keeps = ((!is_lifted || is_lambda) &&
                                 ((pv && pv->kind == IRON_TYPE_INTERFACE) ||
                                  hk == HOLD_PIN || hk == HOLD_MAP ||
                                  hmgeti(ctx->lent_params, hir_func->params[p].var_id) >= 0)) ||
                                hmgeti(ctx->lambda_lent_params, hir_func->params[p].var_id) >= 0;
            if (!is_self && (by_value || (is_lifted && !is_lambda)) && !caller_keeps &&
                hmgeti(ctx->owned_vars, hir_func->params[p].var_id) < 0)
                hmput(ctx->unkept_params, hir_func->params[p].var_id, 1);
        }
    }

    /* The caller's place of each parameter that is given one, after the
     * slots of the parameters (iron_lir_hold_lent_params finds those by
     * their number). */
    for (int p = 0; p < param_count; p++) {
        if (!lir_func->param_lends_source || !lir_func->param_lends_source[p]) continue;
        Iron_Span zero_sp = {0};
        IronLIR_Instr *src = iron_lir_alloca(lir_func, entry, hir_func->params[p].type,
                                             hir_func->params[p].name, zero_sp);
        src->alloca.reference_param = param_val_ids[p];
        src->alloca.source_param = true;
        hmput(ctx->source_slots, hir_func->params[p].var_id, src->id);
    }
    ctx->source_ctx = 0;
    ctx->view_exprs = 0;

    /* Lower function body (push function-level defer scope) */
    push_defer_scope(ctx);
    ctx->function_scope_depth = ctx->defer_depth - 1; /* depth before function scope */
    view_round_open_func(ctx, hir_func);
    arrsetlen(ctx->rounds_open, 0);
    arrsetlen(ctx->round_edges, 0);
    if (hir_func->body) {
        lower_block_stmts(ctx, hir_func->body);
    }

    /* Emit implicit void return if function doesn't end with a terminator.
     * Route through defer cleanup chain if defers are pending. */
    if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
        Iron_Span zero_span = {0};
        /* --debug: the return itself is on the closing `}` (#595). Without a
         * line it took the last statement's, which clang also gives to
         * stray instructions (padding copies) in earlier statements, so a
         * breakpoint on the last line could stop in the middle of an
         * earlier one. */
        Iron_Span end_span = {0};
        if (iron_lir_emit_debug_build() && hir_func->end_span.filename &&
            hir_func->end_span.line > 0) {
            end_span.filename = hir_func->end_span.filename;
            end_span.line = end_span.end_line = hir_func->end_span.line;
        }
        if (ctx->defer_stacks && ctx->defer_depth > 0) {
            /* Create exit block for the actual RETURN */
            IronLIR_Block *exit_block = new_block(ctx, make_label(ctx, "return_exit"));
            emit_defer_cleanup(ctx, exit_block, zero_span);
            switch_block(ctx, exit_block);
            if (!block_is_terminated(ctx->current_block)) {
                iron_lir_return(lir_func, ctx->current_block,
                                IRON_LIR_VALUE_INVALID, true, NULL, end_span);
            }
        } else {
            iron_lir_return(lir_func, ctx->current_block,
                            IRON_LIR_VALUE_INVALID, true, NULL, end_span);
        }
    }
    pop_defer_scope(ctx);
    round_edge_blocks(ctx);
}

/* ── Pass 2: SSA construction via dominance frontiers ───────────────────── */

/* Named type for variable rename stack entries */
typedef struct { IronLIR_ValueId key; IronLIR_ValueId *value; } VarStackEntry; /* alloca_id -> stb_ds stack */

/* Map from phi_id -> alloca_id (so rename knows which alloca a phi belongs to) */
typedef struct { IronLIR_ValueId key; IronLIR_ValueId value; } PhiAllocaEntry;

/* Dominator tree children map: block_id -> stb_ds array of child block_ids */
typedef struct { IronLIR_BlockId key; IronLIR_BlockId *value; } DomChildrenEntry;

/* Helper: get current top of var_stack for alloca_id, or INVALID if empty */
static IronLIR_ValueId ssa_stack_top(VarStackEntry *var_stacks, IronLIR_ValueId alloca_id) {
    if (!var_stacks) return IRON_LIR_VALUE_INVALID;  /* hmgeti would allocate */
    ptrdiff_t si = hmgeti(var_stacks, alloca_id);
    if (si < 0 || arrlen(var_stacks[si].value) == 0) return IRON_LIR_VALUE_INVALID;
    return var_stacks[si].value[arrlen(var_stacks[si].value) - 1];
}

/* Helper: push value onto var_stack for alloca_id */
static void ssa_stack_push(VarStackEntry **var_stacks_ptr, IronLIR_ValueId alloca_id,
                            IronLIR_ValueId val) {
    VarStackEntry *var_stacks = *var_stacks_ptr;
    ptrdiff_t si = hmgeti(var_stacks, alloca_id);
    if (si < 0) {
        hmput(var_stacks, alloca_id, NULL);
        si = hmgeti(var_stacks, alloca_id);
        *var_stacks_ptr = var_stacks;
    } else {
        var_stacks = *var_stacks_ptr;
    }
    arrput(var_stacks[si].value, val);
}

/* Address-taken allocas for the SSA pass. A slot whose address leaves the
 * function's own load/store discipline — passed by pointer to a callee
 * (self_by_addr receiver chain, args_by_addr var param, or as a raw call
 * argument), captured by a closure env, stored or returned — is mutated
 * behind SSA's back. Aliasing its LOADs to the reaching STORE value in the
 * value_table would make every later query about the load (its type, its
 * producer kind, "is this a union already") answer for the stored value
 * instead: the emitter then re-wrapped an interface slot's load as the
 * concrete initializer. Such slots keep real loads; the LIR optimizer's
 * escape-aware store-to-load forwarding handles what is actually safe. */
typedef struct { IronLIR_ValueId key; bool value; } SsaAddrTakenEntry;
static SsaAddrTakenEntry *g_ssa_addr_taken = NULL;

static IronLIR_ValueId ssa_root_alloca_ex(IronLIR_Func *fn, IronLIR_ValueId vid,
                                          bool *through_element) {
    if (through_element) *through_element = false;
    for (int guard = 0; guard < 64; guard++) {
        if (vid == IRON_LIR_VALUE_INVALID ||
            (ptrdiff_t)vid >= arrlen(fn->value_table)) return IRON_LIR_VALUE_INVALID;
        IronLIR_Instr *in = fn->value_table[vid];
        if (!in) return IRON_LIR_VALUE_INVALID;
        switch ((int)in->kind) {
        case IRON_LIR_ALLOCA:
            /* Pointer-shaped slot (rc / heap / arena / checked ptr): the
             * receiver is the pointee, never the slot — keep it promotable.
             * Interface-element arrays are emitted as split collections whose
             * live storage is the literal value (emit_c keys them by the
             * ARRAY_LIT id), so the slot must stay promotable there too. */
            if (in->alloca.alloc_type &&
                (in->alloca.alloc_type->kind == IRON_TYPE_RC ||
                 in->alloca.alloc_type->kind == IRON_TYPE_WEAK_RC ||
                 in->alloca.alloc_type->kind == IRON_TYPE_PTR ||
                 (in->alloca.alloc_type->kind == IRON_TYPE_ARRAY &&
                  in->alloca.alloc_type->array.elem &&
                  in->alloca.alloc_type->array.elem->kind == IRON_TYPE_INTERFACE)))
                return IRON_LIR_VALUE_INVALID;
            return vid;
        case IRON_LIR_LOAD:      vid = in->load.ptr;     break;
        case IRON_LIR_GET_FIELD: vid = in->field.object; break;
        case IRON_LIR_CAST: {
            /* The payload of a narrowed `T?` or interface binding lives in
             * the binding: `&o` wrote into an unwrapped copy when the slot
             * was promoted. */
            IronLIR_ValueId cv = in->cast.value;
            IronLIR_Instr *cin = (cv != IRON_LIR_VALUE_INVALID &&
                                  (ptrdiff_t)cv < arrlen(fn->value_table))
                                 ? fn->value_table[cv] : NULL;
            if (!cin || !cin->type || (cin->type->kind != IRON_TYPE_NULLABLE &&
                                       cin->type->kind != IRON_TYPE_INTERFACE))
                return IRON_LIR_VALUE_INVALID;
            vid = cv;
            break;
        }
        case IRON_LIR_GET_INDEX: {
            /* An element of a bounded vector lives inside the vector. */
            IronLIR_ValueId av = in->index.array;
            IronLIR_Instr *ain = (av != IRON_LIR_VALUE_INVALID &&
                                  (ptrdiff_t)av < arrlen(fn->value_table))
                                 ? fn->value_table[av] : NULL;
            if (!ain || !ain->type || ain->type->kind != IRON_TYPE_ARRAY ||
                !ain->type->array.is_bounded)
                return IRON_LIR_VALUE_INVALID;
            if (through_element) *through_element = true;
            vid = av;
            break;
        }
        default:                 return IRON_LIR_VALUE_INVALID;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

static IronLIR_ValueId ssa_root_alloca(IronLIR_Func *fn, IronLIR_ValueId vid) {
    return ssa_root_alloca_ex(fn, vid, NULL);
}

static void ssa_mark_addr_taken(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID ||
        (ptrdiff_t)vid >= arrlen(fn->value_table)) return;
    IronLIR_Instr *in = fn->value_table[vid];
    if (in && in->kind == IRON_LIR_ALLOCA) hmput(g_ssa_addr_taken, vid, true);
}

/* Capture `ci` of a lambda, a task or a parallel loop, when the env is
 * given the address of the binding (a borrowed capture) and the binding
 * is the variable of a `for` loop: the slot of the variable stays in
 * memory (#2388). */
static void ssa_mark_borrowed_for_variable(IronLIR_Func *fn, IronLIR_ValueId capture,
                                           const Iron_CaptureEntry *meta, int ci) {
    if (!meta || !meta[ci].is_borrowed) return;
    IronLIR_ValueId root = ssa_root_alloca(fn, capture);
    if (root != IRON_LIR_VALUE_INVALID && fn->value_table[root]->alloca.for_variable)
        hmput(g_ssa_addr_taken, root, true);
}

/* `vid` given by address, when it is the result of a keep that yields
 * (`$lent_pin(slot, value)`) and `value` is read out of the variable of
 * a `for` loop: the slot of the variable stays in memory, so the place
 * the keep stands for where it yields nothing is the variable, the bytes
 * the element had when the round started, and not the element where it
 * lies (#2388, for a value lent as a guarded copy, #2420). */
static void ssa_mark_kept_for_variable(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table)) return;
    IronLIR_Instr *keep = fn->value_table[vid];
    if (!keep || keep->kind != IRON_LIR_CALL || keep->call.arg_count != 2 ||
        !iron_lir_hold_yields(fn, keep))
        return;
    IronLIR_ValueId root = ssa_root_alloca(fn, keep->call.args[1]);
    if (root != IRON_LIR_VALUE_INVALID && fn->value_table[root]->alloca.for_variable)
        hmput(g_ssa_addr_taken, root, true);
}

static void ssa_collect_addr_taken(IronLIR_Func *fn) {
    hmfree(g_ssa_addr_taken);
    g_ssa_addr_taken = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!in) continue;
            switch ((int)in->kind) {
            case IRON_LIR_ALLOCA:
                /* A global slot aliases the module static, which any call
                 * may write: it is never promoted. (Promoted, the join of a
                 * branch that stores to it took the other branches' value
                 * as 0, and value range narrowing then truncated its loads
                 * to the range of the stored constants.) */
                if (in->alloca.global_name || in->alloca.reference_param || in->alloca.source_lent)
                    hmput(g_ssa_addr_taken, in->id, true);
                /* An over-aligned slot is storage, never a register. */
                if (in->alloca.align) hmput(g_ssa_addr_taken, in->id, true);
                break;
            case IRON_LIR_CALL:
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    ssa_mark_addr_taken(fn, in->call.args[ai]);
                    /* A place handed by address is addressed inside the
                     * slot at its root, as a receiver chain is.
                     *
                     * Through an element of an array of fixed size or of a
                     * bounded vector (`f(slot.rows[i])`): promoted, the
                     * emitter addressed the element in a copy of the array
                     * (the array read off the stored value is a
                     * temporary), a callee with a `var` parameter wrote
                     * into that copy and the slot kept the value stored
                     * before the call (#2322).
                     *
                     * A `var` argument through fields only (`f(slot.a.b)`):
                     * promoted, the callee wrote into the stored value
                     * itself, which every other reader of it shares, so a
                     * copy taken before the call (`val h = slot`) changed
                     * with it.
                     *
                     * A place made of fields only that is lent (read, not
                     * written) is addressed through the stored value and
                     * stays promotable.
                     *
                     * Not so the variable of a `for` loop (#2388). The
                     * value stored in it is the read of the element, whose
                     * address is the element where it lies: promoted, the
                     * callee was lent the part of whatever the list holds
                     * there by now, and with any statement in the round
                     * that keeps the variable in memory (a method called
                     * on a part of it) the part of the variable. The
                     * variable is the bytes the element had when the round
                     * started (manual 6.9.7), which the round keeps, so
                     * the callee is lent its part in both. */
                    if (in->call.args_by_addr && in->call.args_by_addr[ai]) {
                        bool through_element = false;
                        bool is_var = in->call.var_scopes && in->call.var_scopes[ai] >= 0;
                        IronLIR_ValueId root =
                            ssa_root_alloca_ex(fn, in->call.args[ai], &through_element);
                        if (root != IRON_LIR_VALUE_INVALID &&
                            (through_element || is_var ||
                             fn->value_table[root]->alloca.for_variable))
                            hmput(g_ssa_addr_taken, root, true);
                        /* The argument is the keep of a value that is lent
                         * as a copy of its bytes (`$lent_pin(slot, value)`,
                         * #2319, #2420). Where the keep yields nothing the
                         * callee is given the place of `value`, and a part
                         * of the variable of a `for` loop is a part of the
                         * variable there too (#2388). */
                        ssa_mark_kept_for_variable(fn, in->call.args[ai]);
                    }
                }
                if (in->call.self_by_addr && in->call.arg_count > 0) {
                    IronLIR_ValueId root = ssa_root_alloca(fn, in->call.args[0]);
                    if (root != IRON_LIR_VALUE_INVALID) hmput(g_ssa_addr_taken, root, true);
                    ssa_mark_kept_for_variable(fn, in->call.args[0]);
                }
                break;
            /* A capture that is borrowed (a value with a part that is
             * never copied, an interface value: the env points at the
             * binding) is the address of the binding too. For the
             * variable of a `for` loop that is the variable, as for a
             * part of it lent to a call (#2388): promoted, the lambda or
             * the task read the element where it lies. */
            case IRON_LIR_MAKE_CLOSURE:
                for (int ci = 0; ci < in->make_closure.capture_count; ci++) {
                    ssa_mark_addr_taken(fn, in->make_closure.captures[ci]);
                    ssa_mark_borrowed_for_variable(fn, in->make_closure.captures[ci],
                                                   in->make_closure.capture_metadata, ci);
                }
                break;
            /* A `var` captured by a spawn or parallel for body is passed
             * as the address of its slot: promoted, the env took the
             * address of the stored constant (C compile error). */
            case IRON_LIR_SPAWN:
                for (int ci = 0; ci < in->spawn.capture_count; ci++) {
                    ssa_mark_addr_taken(fn, in->spawn.captures[ci]);
                    ssa_mark_borrowed_for_variable(fn, in->spawn.captures[ci],
                                                   in->spawn.capture_metadata, ci);
                }
                break;
            case IRON_LIR_PARALLEL_FOR:
                for (int ci = 0; ci < in->parallel_for.capture_count; ci++) {
                    ssa_mark_addr_taken(fn, in->parallel_for.captures[ci]);
                    ssa_mark_borrowed_for_variable(fn, in->parallel_for.captures[ci],
                                                   in->parallel_for.capture_metadata, ci);
                }
                break;
            case IRON_LIR_STORE:
                ssa_mark_addr_taken(fn, in->store.value);
                break;
            case IRON_LIR_RETURN:
                ssa_mark_addr_taken(fn, in->ret.value);
                break;
            case IRON_LIR_ADDR_OF: {
                /* `&x` / `&x.f`: the pointer aliases x's slot, so writes
                 * through it must be seen by later reads of x. */
                IronLIR_ValueId root = ssa_root_alloca(fn, in->addr_of.target);
                if (root != IRON_LIR_VALUE_INVALID) hmput(g_ssa_addr_taken, root, true);
                break;
            }
            case IRON_LIR_SET_INDEX: {
                /* `v[i] = x` on a bounded vector writes inside the vector's
                 * own storage (a value struct), so the slot it was loaded
                 * from is mutated in place like a set_field target. A
                 * dynamic list's elements live in its shared heap buffer,
                 * so its slot stays promotable. */
                Iron_Type *at = (in->index.array != IRON_LIR_VALUE_INVALID &&
                                 (ptrdiff_t)in->index.array < arrlen(fn->value_table) &&
                                 fn->value_table[in->index.array])
                                ? fn->value_table[in->index.array]->type : NULL;
                if (at && at->kind == IRON_TYPE_ARRAY && at->array.is_bounded) {
                    IronLIR_ValueId root = ssa_root_alloca(fn, in->index.array);
                    if (root != IRON_LIR_VALUE_INVALID) hmput(g_ssa_addr_taken, root, true);
                }
                break;
            }
            case IRON_LIR_SET_FIELD: {
                /* `p.f = v` and `p.a.b = v` lower to set_field on a load
                 * (or get_field chain) of p's slot and mean an in-place
                 * write. Promoting the slot would alias that load to the
                 * reaching store's value, and the write would land on a
                 * copy the program never reads again. */
                IronLIR_ValueId root = ssa_root_alloca(fn, in->field.object);
                if (root != IRON_LIR_VALUE_INVALID) hmput(g_ssa_addr_taken, root, true);
                break;
            }
            default:
                break;
            }
        }
    }
}

/* Rename one block: process phis, instructions, fill successor phis, recurse dom children.
 * pushed_per_block tracks what we push so we can pop after children are processed.
 * Returns the count of values pushed (for pop after recursion). */
static void ssa_rename_recursive(
    IronLIR_Func *fn,
    IronLIR_Block *block,
    VarStackEntry **var_stacks_ptr,
    PhiAllocaEntry *phi_alloca_map,
    DomChildrenEntry *dom_children
) {
    VarStackEntry *var_stacks = *var_stacks_ptr;

    /* Track what we push so we can pop after processing children */
    IronLIR_ValueId *pushed_alloca_ids = NULL; /* stb_ds: [alloca_id, alloca_id, ...] */

    /* Process phi nodes first — they define new SSA values for this block's alloca */
    for (int ii = 0; ii < block->instr_count; ii++) {
        IronLIR_Instr *instr = block->instrs[ii];
        if (!instr || instr->kind != IRON_LIR_PHI) break; /* phis are always first */

        ptrdiff_t ai = phi_alloca_map ? hmgeti(phi_alloca_map, instr->id) : -1;
        if (ai >= 0) {
            IronLIR_ValueId alloca_id = phi_alloca_map[ai].value;
            ssa_stack_push(var_stacks_ptr, alloca_id, instr->id);
            var_stacks = *var_stacks_ptr;
            arrput(pushed_alloca_ids, alloca_id);
        }
    }

    /* Process non-phi instructions: rename LOADs, track STOREs */
    for (int ii = 0; ii < block->instr_count; ii++) {
        IronLIR_Instr *instr = block->instrs[ii];
        if (!instr || instr->kind == IRON_LIR_PHI) continue;

        if (instr->kind == IRON_LIR_LOAD) {
            IronLIR_ValueId ptr = instr->load.ptr;
            if (ptr != IRON_LIR_VALUE_INVALID &&
                (ptrdiff_t)ptr < (ptrdiff_t)arrlen(fn->value_table) &&
                fn->value_table[ptr] &&
                fn->value_table[ptr]->kind == IRON_LIR_ALLOCA &&
                hmgeti(g_ssa_addr_taken, ptr) < 0) {
                IronLIR_ValueId def = ssa_stack_top(var_stacks, ptr);
                if (def != IRON_LIR_VALUE_INVALID && fn->value_table[instr->id]) {
                    /* Only replace if the defining value has a backing instruction.
                     * Synthetic param ValueIds (1..param_count) have NULL in
                     * value_table — setting the LOAD entry to NULL would make
                     * every subsequent use look "undefined" to the verifier.
                     * In that case, keep the LOAD instruction so the alloca-based
                     * code path in the emitter still works correctly. */
                    /* Only alias when the stored value has the load's own
                     * type. An interface slot stores a concrete object and
                     * loads the union; aliasing made every later query about
                     * the load answer for the concrete value, and the
                     * emitter wrapped the union a second time
                     * (`Iron_Shape_from_Sq(<Iron_Shape>)`). */
                    if (fn->value_table[def] != NULL &&
                        (!instr->type || !fn->value_table[def]->type ||
                         iron_type_same_value(instr->type, fn->value_table[def]->type))) {
                        fn->value_table[instr->id] = fn->value_table[def];
                    }
                }
            }
        } else if (instr->kind == IRON_LIR_STORE) {
            IronLIR_ValueId ptr = instr->store.ptr;
            if (ptr != IRON_LIR_VALUE_INVALID &&
                (ptrdiff_t)ptr < (ptrdiff_t)arrlen(fn->value_table) &&
                fn->value_table[ptr] &&
                fn->value_table[ptr]->kind == IRON_LIR_ALLOCA) {
                ssa_stack_push(var_stacks_ptr, ptr, instr->store.value);
                var_stacks = *var_stacks_ptr;
                arrput(pushed_alloca_ids, ptr);
            }
        }
    }

    /* Fill phi incoming values in each successor: for each phi in successor,
     * the incoming value from current block is the top of that alloca's stack. */
    for (int si = 0; si < (int)arrlen(block->succs); si++) {
        IronLIR_BlockId succ_id = block->succs[si];
        IronLIR_Block *succ_blk = hirlir_find_block(fn, succ_id);
        if (!succ_blk) continue;

        for (int ii = 0; ii < succ_blk->instr_count; ii++) {
            IronLIR_Instr *phi = succ_blk->instrs[ii];
            if (!phi || phi->kind != IRON_LIR_PHI) break;

            /* Find which alloca this phi belongs to */
            ptrdiff_t ai = phi_alloca_map ? hmgeti(phi_alloca_map, phi->id) : -1;
            if (ai < 0) continue;
            IronLIR_ValueId alloca_id = phi_alloca_map[ai].value;

            /* Check if this predecessor is already recorded (avoid duplicates) */
            bool already_added = false;
            for (int pi = 0; pi < phi->phi.count; pi++) {
                if (phi->phi.pred_blocks[pi] == block->id) { already_added = true; break; }
            }
            if (already_added) continue;

            /* Get current definition for this alloca at block exit */
            IronLIR_ValueId incoming = ssa_stack_top(*var_stacks_ptr, alloca_id);
            if (incoming == IRON_LIR_VALUE_INVALID) {
                /* No definition visible — use alloca's initial store value if available,
                 * otherwise use a conservative zero. Insert before entry terminator. */
                IronLIR_Block *entry_blk = fn->blocks[0];
                Iron_Type *phi_type = phi->type;
                IronLIR_Instr *zero_c = NULL;
                Iron_Span zero_span = {0};
                if (phi_type && (phi_type->kind == IRON_TYPE_INT   ||
                                 phi_type->kind == IRON_TYPE_INT8  ||
                                 phi_type->kind == IRON_TYPE_INT16 ||
                                 phi_type->kind == IRON_TYPE_INT32 ||
                                 phi_type->kind == IRON_TYPE_INT64 ||
                                 phi_type->kind == IRON_TYPE_UINT  ||
                                 phi_type->kind == IRON_TYPE_UINT8 ||
                                 phi_type->kind == IRON_TYPE_UINT16||
                                 phi_type->kind == IRON_TYPE_UINT32||
                                 phi_type->kind == IRON_TYPE_UINT64)) {
                    zero_c = iron_lir_const_int(fn, entry_blk, 0, phi_type, zero_span);
                } else if (phi_type && phi_type->kind == IRON_TYPE_BOOL) {
                    zero_c = iron_lir_const_bool(fn, entry_blk, false, phi_type, zero_span);
                } else {
                    zero_c = iron_lir_const_null(fn, entry_blk, phi_type, zero_span);
                }
                if (zero_c) {
                    /* iron_lir_const_* appended to entry_blk — if the second-to-last
                     * instruction is the terminator, swap them so terminator stays last. */
                    int n = entry_blk->instr_count;
                    if (n >= 2) {
                        IronLIR_Instr *second_last = entry_blk->instrs[n - 2];
                        if (iron_lir_is_terminator(second_last->kind)) {
                            entry_blk->instrs[n - 2] = zero_c;
                            entry_blk->instrs[n - 1] = second_last;
                        }
                    }
                    incoming = zero_c->id;
                }
            }
            if (incoming != IRON_LIR_VALUE_INVALID) {
                iron_lir_phi_add_incoming(phi, incoming, block->id);
            }
        }
    }

    /* Recurse for dominator tree children */
    /* hmgeti on a NULL map allocates one, which this by-value copy would
     * leak. */
    ptrdiff_t ci = dom_children ? hmgeti(dom_children, block->id) : -1;
    IronLIR_BlockId *children = (ci >= 0) ? dom_children[ci].value : NULL;
    for (int k = 0; k < (int)arrlen(children); k++) {
        IronLIR_Block *child_blk = hirlir_find_block(fn, children[k]);
        if (child_blk) {
            ssa_rename_recursive(fn, child_blk, var_stacks_ptr, phi_alloca_map, dom_children);
        }
    }

    /* Pop everything we pushed during this block */
    var_stacks = *var_stacks_ptr;
    for (int pi = (int)arrlen(pushed_alloca_ids) - 1; pi >= 0; pi--) {
        IronLIR_ValueId alloca_id = pushed_alloca_ids[pi];
        ptrdiff_t sti = hmgeti(var_stacks, alloca_id);
        if (sti >= 0 && arrlen(var_stacks[sti].value) > 0) {
            (void)arrpop(var_stacks[sti].value);
        }
    }
    arrfree(pushed_alloca_ids);
}

/* The full SSA construction algorithm for one function (Cytron et al.):
 * 1. rebuild_cfg_edges
 * 2. build_domtree
 * 3. compute dominance frontiers
 * 4. insert phi nodes at DF+ sites for each alloca variable (track phi->alloca map)
 * 5. rename (recursive domtree walk) — correct propagation with stack push/pop */
static void ssa_construct_func(IronLIR_Func *fn) {
    if (!fn || fn->is_extern || fn->block_count == 0) return;

    /* Step 0: slots whose address leaves SSA's control keep real loads.
     * Record the decision on the ALLOCA itself so emit_c knows the slot
     * (not the value that initialised it) is the live storage. */
    ssa_collect_addr_taken(fn);
    for (ptrdiff_t ti = 0; ti < hmlen(g_ssa_addr_taken); ti++) {
        IronLIR_ValueId aid = g_ssa_addr_taken[ti].key;
        if ((ptrdiff_t)aid < arrlen(fn->value_table) && fn->value_table[aid] &&
            fn->value_table[aid]->kind == IRON_LIR_ALLOCA)
            fn->value_table[aid]->alloca.addr_taken = true;
    }

    /* Step 1: Build CFG edges */
    rebuild_cfg_edges(fn);

    /* Step 2: Build dominator tree */
    HirLir_DomEntry *idom = build_domtree(fn);
    if (!idom) return;

    /* Step 3: Compute dominance frontiers */
    IronLIR_BlockId **df = compute_dominance_frontiers(fn, idom);
    if (!df) {
        hmfree(idom);
        return;
    }

    /* Step 4: For each alloca variable, find def blocks, compute DF+ closure,
     * insert phi nodes. Build phi_alloca_map: phi_id -> alloca_id. */

    PhiAllocaEntry *phi_alloca_map = NULL; /* phi_id -> alloca_id */

    /* Collect all alloca ValueIds */
    IronLIR_ValueId *allocas = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            if (instr && instr->kind == IRON_LIR_ALLOCA) {
                arrput(allocas, instr->id);
            }
        }
    }

    /* For each alloca: find def blocks (blocks with STORE to alloca) */
    for (int ai = 0; ai < (int)arrlen(allocas); ai++) {
        IronLIR_ValueId alloca_id = allocas[ai];
        /* Address-taken slot: never promoted, so no phis either. */
        if (hmgeti(g_ssa_addr_taken, alloca_id) >= 0) continue;

        /* Find defining blocks (blocks that STORE to this alloca) */
        struct { IronLIR_BlockId key; bool value; } *def_blocks = NULL;
        struct { IronLIR_BlockId key; bool value; } *phi_placed  = NULL;

        /* A heap or arena binding's slot holds the allocation handle, typed
         * `*T`, while the allocation is typed T: a phi over the slot would
         * join values of two types. Such a slot keeps real loads, as it
         * does once anything reaches the object through it. */
        bool heap_slot = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *instr = blk->instrs[ii];
                if (instr && instr->kind == IRON_LIR_STORE &&
                    instr->store.ptr == alloca_id) {
                    IronLIR_ValueId sv = instr->store.value;
                    IronLIR_Instr *si = (sv != IRON_LIR_VALUE_INVALID &&
                                         sv < (IronLIR_ValueId)arrlen(fn->value_table))
                                        ? fn->value_table[sv] : NULL;
                    if (si && (si->kind == IRON_LIR_HEAP_ALLOC || si->kind == IRON_LIR_ARENA_ALLOC))
                        heap_slot = true;
                    hmput(def_blocks, blk->id, true);
                }
            }
        }
        if (heap_slot) {
            fn->value_table[alloca_id]->alloca.addr_taken = true;
            hmput(g_ssa_addr_taken, alloca_id, true);
            hmfree(def_blocks);
            continue;
        }

        /* DF+ closure: iteratively propagate through DF */
        IronLIR_BlockId *worklist = NULL;
        for (int di = 0; di < (int)hmlen(def_blocks); di++) {
            arrput(worklist, def_blocks[di].key);
        }

        while (arrlen(worklist) > 0) {
            IronLIR_BlockId bid = worklist[arrlen(worklist) - 1];
            (void)arrpop(worklist);

            int block_idx = -1;
            for (int ri = 0; ri < fn->block_count; ri++) {
                if (fn->blocks[ri]->id == bid) { block_idx = ri; break; }
            }
            if (block_idx < 0) continue;

            for (int di = 0; di < (int)arrlen(df[block_idx]); di++) {
                IronLIR_BlockId y_id = df[block_idx][di];
                if (hmgeti(phi_placed, y_id) >= 0) continue;
                hmput(phi_placed, y_id, true);

                IronLIR_Block *y_blk = hirlir_find_block(fn, y_id);
                if (!y_blk) continue;

                Iron_Type *alloca_type = NULL;
                if (alloca_id < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[alloca_id]) {
                    alloca_type = fn->value_table[alloca_id]->alloca.alloc_type;
                }
                if (!alloca_type) continue;

                /* Create phi instruction — insert at front of y_blk */
                IronLIR_Instr *phi_instr = ARENA_ALLOC(fn->arena, IronLIR_Instr);
                if (!phi_instr) iron_oom_abort("hir_to_lir.c:ssa_construct_func phi_instr");
                memset(phi_instr, 0, sizeof(*phi_instr));
                phi_instr->kind = IRON_LIR_PHI;
                phi_instr->type = alloca_type;
                phi_instr->id   = fn->next_value_id++;
                while (arrlen(fn->value_table) <= (ptrdiff_t)phi_instr->id) {
                    arrput(fn->value_table, NULL);
                }
                fn->value_table[phi_instr->id] = phi_instr;

                /* Record phi -> alloca mapping */
                hmput(phi_alloca_map, phi_instr->id, alloca_id);

                /* Insert at front of y_blk->instrs */
                arrput(y_blk->instrs, NULL);
                y_blk->instr_count++;
                for (int k = y_blk->instr_count - 1; k > 0; k--) {
                    y_blk->instrs[k] = y_blk->instrs[k - 1];
                }
                y_blk->instrs[0] = phi_instr;

                if (hmgeti(def_blocks, y_id) < 0) {
                    hmput(def_blocks, y_id, true);
                    arrput(worklist, y_id);
                }
            }
        }

        arrfree(worklist);
        hmfree(def_blocks);
        hmfree(phi_placed);
    }

    /* Step 5: Rename variables using correct Cytron et al. recursive algorithm.
     * Build domtree children map, then call ssa_rename_recursive from entry. */

    DomChildrenEntry *dom_children = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_BlockId bid = fn->blocks[bi]->id;
        ptrdiff_t idx = hmgeti(idom, bid);
        if (idx < 0) continue;
        IronLIR_BlockId parent = idom[idx].value;
        if (parent == bid) continue; /* entry: idom[entry] = entry */

        ptrdiff_t ci = hmgeti(dom_children, parent);
        if (ci < 0) {
            IronLIR_BlockId *empty_arr = NULL;
            hmput(dom_children, parent, empty_arr);
            ci = hmgeti(dom_children, parent);
        }
        arrput(dom_children[ci].value, bid);
    }

    VarStackEntry *var_stacks = NULL;

    if (fn->block_count > 0) {
        IronLIR_Block *entry_blk = fn->blocks[0];
        ssa_rename_recursive(fn, entry_blk, &var_stacks, phi_alloca_map, dom_children);
    }
    hmfree(g_ssa_addr_taken);
    g_ssa_addr_taken = NULL;

    /* Cleanup */
    for (int bi = 0; bi < fn->block_count; bi++) {
        arrfree(df[bi]);
    }
    free(df);

    for (int di = 0; di < (int)hmlen(dom_children); di++) {
        arrfree(dom_children[di].value);
    }
    hmfree(dom_children);

    for (int vi = 0; vi < (int)hmlen(var_stacks); vi++) {
        arrfree(var_stacks[vi].value);
    }
    hmfree(var_stacks);

    hmfree(phi_alloca_map);
    arrfree(allocas);
    hmfree(idom);
}

/* ── Main entry point ────────────────────────────────────────────────────── */

/* ── Module-global deinit synthesis (2026-07 remediation) ─────────────────
 * True when a global's type owns a resource that must be torn down when the
 * module's lifetime ends: rc-like bindings (release), objects with a drop
 * block (destructor — includes the stdlib resource types whose surface drop
 * stubs route to synthesized helpers in emit_drop_entries_at_depth), and
 * Box[T] (per-T free helper). */
static bool global_needs_cleanup(HIR_to_LIR_Ctx *ctx, Iron_Type *t) {
    if (!t) return false;
    if (type_is_rc_like(t)) return true;
    if (type_needs_drop(t, ctx->program)) return true;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl &&
        t->object.decl->name &&
        strcmp(t->object.decl->name, "Box") == 0 && t->object.elem)
        return true;
    return false;
}

/* True when `vid` names a captured variable of the lifted function being
 * lowered. Its declaration in the lifted body is a placeholder aliased to
 * the closure environment: the enclosing function owns the value, so the
 * lifted body must not drop it at scope exit (a spawn body destroyed a
 * captured Mutex / Channel while the spawner still used it). */
static bool var_is_capture(HIR_to_LIR_Ctx *ctx, IronHIR_VarId vid) {
    return ctx->cur_captures && iron_hir_var_capture(ctx->hir, vid) > 0;
}

/* Synthesize `__iron_module_deinit`: releases/drops every module global that
 * owns a resource, in REVERSE declaration order (module-scope mirror of the
 * DROP-02 scope-exit rule — last initialized, first dropped). emit_c.c calls
 * it from the main() wrapper AFTER Iron_main() returns and BEFORE
 * iron_runtime_shutdown(), so it runs before any atexit handler — in
 * particular before the --debug-build rc leak detector's dump (armed on
 * first rc alloc), which therefore observes the post-release state and stays
 * silent for balanced programs. Reuses the standard scope-exit drop pump:
 * entries are pushed in DECLARATION order and emit_drop_entries_at_depth
 * walks them LIFO. */
/* One scalar of a constant global initializer (see IronHIR_Global.const_init). */
static IronLIR_GConst gconst_from_hir(const IronHIR_Expr *e) {
    IronLIR_GConst c;
    memset(&c, 0, sizeof c);
    bool neg = false;
    if (e->kind == IRON_HIR_EXPR_UNOP && e->unop.op == IRON_HIR_UNOP_NEG) {
        neg = true;
        e = e->unop.operand;
    }
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_INT_LIT:
        c.kind = IRON_LIR_GCONST_INT;
        c.i = neg ? (int64_t)(0u - (uint64_t)e->int_lit.value) : e->int_lit.value;
        c.f = (double)c.i;
        break;
    case IRON_HIR_EXPR_FLOAT_LIT:
        c.kind = IRON_LIR_GCONST_FLOAT;
        c.f = neg ? -e->float_lit.value : e->float_lit.value;
        break;
    case IRON_HIR_EXPR_BOOL_LIT:
        c.kind = IRON_LIR_GCONST_BOOL;
        c.i = e->bool_lit.value ? 1 : 0;
        break;
    default:
        c.kind = IRON_LIR_GCONST_STRING;
        c.s = e->string_lit.value ? e->string_lit.value : "";
        /* (len 0: strlen(value), as for a literal in a function.) */
        c.slen = e->string_lit.len ? e->string_lit.len : strlen(c.s);
        break;
    }
    return c;
}

static void global_const_to_lir(HIR_to_LIR_Ctx *ctx, const IronHIR_Global *hg,
                                IronLIR_Global *lg) {
    lg->is_const = false;
    lg->const_vals = NULL;
    lg->const_count = 0;
    const IronHIR_Expr *e = hg->const_init;
    if (!e) return;
    bool agg = e->kind == IRON_HIR_EXPR_ARRAY_LIT;
    int n = agg ? e->array_lit.element_count : 1;
    IronLIR_GConst *v = NULL;
    if (n > 0) {
        v = (IronLIR_GConst *)iron_arena_alloc(ctx->lir_arena,
                (size_t)n * sizeof(IronLIR_GConst), _Alignof(IronLIR_GConst));
        if (!v) iron_oom_abort("hir_to_lir.c:global_const_to_lir");
        for (int i = 0; i < n; i++)
            v[i] = gconst_from_hir(agg ? e->array_lit.elements[i] : e);
    }
    lg->is_const = true;
    lg->const_vals = v;
    lg->const_count = n;
}

static void synthesize_module_deinit(HIR_to_LIR_Ctx *ctx) {
    IronHIR_Module *hir = ctx->hir;
    if (!hir->globals || hir->global_count == 0) return;
    bool need = false;
    for (int i = 0; i < hir->global_count; i++) {
        if (!hir->globals[i].const_init && !hir->globals[i].is_library_decl &&
            global_needs_cleanup(ctx, hir->globals[i].type)) { need = true; break; }
    }
    if (!need) return;

    IronLIR_Func *fn = iron_lir_func_create(ctx->lir_module,
                                            "__iron_module_deinit",
                                            NULL, 0, NULL);
    ctx->current_func = fn;
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    ctx->current_block = entry;
    ctx->entry_block   = entry;

    /* Fresh per-function state (mirrors flatten_func). */
    shfree(ctx->global_slot_map);  ctx->global_slot_map = NULL;
    hmfree(ctx->var_alloca_map);   ctx->var_alloca_map  = NULL;
    hmfree(ctx->take_flags);       ctx->take_flags      = NULL;
    hmfree(ctx->val_binding_map);  ctx->val_binding_map = NULL;
    hmfree(ctx->payload_aliases);  ctx->payload_aliases = NULL;
    hmfree(ctx->param_map);        ctx->param_map       = NULL;

    push_defer_scope(ctx);
    Iron_Span span0 = {0};
    for (int i = 0; i < hir->global_count; i++) {
        IronHIR_Global *g = &hir->globals[i];
        /* Constant data is static: nothing was allocated, nothing to drop.
         * A global of a library is dropped by the library. */
        if (g->const_init || g->is_library_decl || !global_needs_cleanup(ctx, g->type)) continue;
        IronLIR_ValueId slot = get_global_slot(ctx, g);
        IronLIR_DropEntry de = { slot, g->type, false, false, NULL, false, 0, 0, NULL, 0, 0, 0 };
        arrput(ctx->drop_stacks[ctx->defer_depth - 1], de);
        span0 = g->span;
    }
    /* A `drop` block that runs here may name any global. One that has
     * ended is left as zero bytes, and an assignment of a value that is
     * ending, or has ended, stops the program (#2805). */
    IronLIR_DropEntry *owned = ctx->drop_stacks[ctx->defer_depth - 1];
    bool runs_code = false;
    for (int i = 0; i < (int)arrlen(owned) && !runs_code; i++)
        runs_code = replaced_value_runs_code(ctx, owned[i].object_type);
    if (!runs_code) {
        emit_drop_entries_at_depth(ctx, ctx->defer_depth - 1, span0);
    } else {
        for (int i = (int)arrlen(owned) - 1; i >= 0; i--) {
            IronLIR_DropEntry de = owned[i];
            if (i == (int)arrlen(owned) - 1)
                emit_lifecycle_glue_call(ctx, "$ending", de.alloca_id, span0);
            emit_drop_entry(ctx, &de, span0);
            emit_lifecycle_glue_call(ctx, "$ended", de.alloca_id, span0);
        }
    }
    pop_defer_scope(ctx);

    if (ctx->current_block && !block_is_terminated(ctx->current_block)) {
        iron_lir_return(ctx->current_func, ctx->current_block,
                        IRON_LIR_VALUE_INVALID, true, NULL, span0);
    }
    ctx->current_func  = NULL;
    ctx->current_block = NULL;
    ctx->entry_block   = NULL;
}

/* ── Owning forms (#2034) ────────────────────────────────────────────────── */

static bool  g_move_kept_copies = false;
static FILE *g_keep_move_report = NULL;
static bool  g_keep_move_explain = false;

void iron_hir_to_lir_set_keep_move(bool on, FILE *report, bool explain) {
    g_move_kept_copies = on;
    g_keep_move_report = on ? report : NULL;
    g_keep_move_explain = on && report && explain;
}

/* Lowers the function `orig` came from again, as `name`: the same
 * instructions, which keep_move.c then changes. */
static IronLIR_Func *lower_again_for_keep_move(void *vctx, const IronLIR_Func *orig,
                                               const char *name) {
    HIR_to_LIR_Ctx *ctx = (HIR_to_LIR_Ctx *)vctx;
    if (!orig || !orig->name || !name || find_lir_func(ctx->lir_module, name)) return NULL;
    IronHIR_Func *hf = NULL;
    for (int fi = 0; fi < ctx->hir->func_count; fi++) {
        IronHIR_Func *f = ctx->hir->funcs[fi];
        if (!f || !f->name || strcmp(f->name, orig->name) != 0) continue;
        if (hf) return NULL;   /* two functions of one name: not known which */
        hf = f;
    }
    if (!hf || hf->is_extern || hf->is_runtime_stub || hf->is_library_decl) return NULL;
    IronHIR_Func *again = iron_arena_alloc(ctx->lir_arena, sizeof(IronHIR_Func),
                                           _Alignof(IronHIR_Func));
    if (!again) return NULL;
    *again = *hf;
    again->name = name;
    flatten_func(ctx, again);
    IronLIR_Func *made = find_lir_func(ctx->lir_module, name);
    /* Nothing outside the module names an owning form. */
    if (made) made->public_api = false;
    return made;
}

/* Lowers the module, or, given no `by_position` yet, may find that loops
 * over an unordered list have to be written by position and lower it a
 * second time with the interfaces those are of (#2286). */
static IronLIR_Module *lower_module(IronHIR_Module *hir, Iron_Program *program,
                                    Iron_Scope *global_scope, Iron_Arena *lir_arena,
                                    Iron_DiagList *diags, IronLIR_IfaceSet *by_position) {
    if (!hir || !lir_arena) return NULL;

    /* Create LIR module */
    IronLIR_Module *lir_module = iron_lir_module_create(lir_arena, hir->name);

    /* Set up context */
    HIR_to_LIR_Ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.hir          = hir;
    ctx.program      = program;
    ctx.global_scope = global_scope;
    ctx.lir_arena    = lir_arena;
    ctx.diags        = diags;
    ctx.lir_module   = lir_module;
    ctx.label_counter = 0;
    lir_module->position_ifaces = by_position;

    /* ── Pass 0: Register type declarations from AST ── */
    lower_type_decls_from_ast(&ctx);

    /* The objects that have a `drop` or a `copy` block, for what a
     * function was lent (#2007, shared_change.h). */
    for (int i = 0; program && i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *m = (Iron_MethodDecl *)d;
        if (!m->type_name || !(m->is_drop || m->is_copy)) continue;
        ptrdiff_t gi = shgeti(lir_module->user_glue, m->type_name);
        uint8_t bits = (uint8_t)((gi >= 0 ? lir_module->user_glue[gi].value : 0) |
                                 (m->is_drop ? 1 : 0) | (m->is_copy ? 2 : 0));
        shput(lir_module->user_glue, (char *)m->type_name, bits);
    }
    lir_module->user_glue_known = program != NULL;

    /* ── Pass 1: Flatten HIR functions to pre-SSA CFG ── */
    for (int fi = 0; fi < hir->func_count; fi++) {
        IronHIR_Func *hir_func = hir->funcs[fi];
        flatten_func(&ctx, hir_func);
    }

    /* ── Pass 1.1: loops over unordered lists whose elements the program
     * changes by position (#2286, unordered_loop_by_position). What was
     * lowered is dropped and the module is lowered again. ── */
    IronLIR_IfaceSet *lower_again = NULL;
    if (hmlen(ctx.unordered_loops) > 0) {
        IronLIR_IfaceSet *changed = iron_lir_ifaces_changed_by_position(lir_module);
        IronLIR_IfaceSet *again = NULL;
        for (ptrdiff_t i = 0; i < hmlen(ctx.unordered_loops); i++)
            if (hmgeti(changed, ctx.unordered_loops[i].key) >= 0)
                hmput(again, ctx.unordered_loops[i].key, true);
        hmfree(changed);
        if (hmlen(again) > 0) {
            /* (Those already known go on being written by position.) */
            for (ptrdiff_t i = 0; i < hmlen(lir_module->position_ifaces); i++)
                hmput(again, lir_module->position_ifaces[i].key, true);
            lower_again = again;
            goto cleanup;
        }
    }

    /* ── Pass 1.2: a copy made to keep an argument the caller was about to
     * drop is a move (#2034, keep_move.c). Before anything else reads the
     * functions: the owning forms it adds are functions like any other. */
    if (g_move_kept_copies && program) {
        IronLIR_KeepMoveStats km;
        iron_lir_move_kept_copies(lir_module, program, lower_again_for_keep_move, &ctx,
                                  g_keep_move_report, g_keep_move_explain, &km);
        if (g_keep_move_report)
            fprintf(g_keep_move_report,
                    "keep-move: %d parameters, %d owning forms, %d arguments handed over\n",
                    km.params, km.variants, km.calls);
        ctx.current_func  = NULL;
        ctx.current_block = NULL;
        ctx.entry_block   = NULL;
    }

    /* ── Pass 1.5 (2026-07 remediation): module globals ──
     * Publish the declaration-order globals list on the LIR module (emit_c
     * emits one file-scope static per entry) and synthesize
     * __iron_module_deinit for globals owning droppable/rc resources. */
    if (hir->globals && hir->global_count > 0) {
        IronLIR_Global *lg = (IronLIR_Global *)iron_arena_alloc(
            lir_arena, (size_t)hir->global_count * sizeof(IronLIR_Global),
            _Alignof(IronLIR_Global));
        if (!lg) iron_oom_abort("hir_to_lir.c:iron_hir_to_lir globals");
        for (int gi = 0; gi < hir->global_count; gi++) {
            lg[gi].name       = hir->globals[gi].name;
            lg[gi].type       = hir->globals[gi].type;
            lg[gi].is_mutable = hir->globals[gi].is_mutable;
            lg[gi].is_library_decl = hir->globals[gi].is_library_decl;
            lg[gi].is_pub     = hir->globals[gi].is_pub;
            global_const_to_lir(&ctx, &hir->globals[gi], &lg[gi]);
        }
        lir_module->globals      = lg;
        lir_module->global_count = hir->global_count;
        synthesize_module_deinit(&ctx);
    }

    if (hir->library_init_count > 0) {
        size_t n = (size_t)hir->library_init_count;
        lir_module->library_inits = (const char **)iron_arena_alloc(
            lir_arena, n * sizeof(const char *), _Alignof(const char *));
        if (!lir_module->library_inits) iron_oom_abort("hir_to_lir.c:iron_hir_to_lir library_inits");
        memcpy(lir_module->library_inits, hir->library_inits, n * sizeof(const char *));
        lir_module->library_init_count = (int)n;
    }

    /* ── Pass 1.6: what each function was lent (#2007) ── */
    /* Where the keep of each `for` variable ends (keep_for_round). */
    /* The keeps of handles that no operation on a view needs (#2982). */
    iron_lir_prune_view_handles(lir_module);
    iron_lir_settle_round_ends(lir_module);
    iron_lir_hold_lent_params(lir_module);
    /* The holds of `for` rounds that no round needs (#2218). */
    iron_lir_prune_round_holds(lir_module);
    /* The view keeps of rounds that need none (#2505). */
    iron_lir_prune_view_keeps(lir_module);
    /* The keeps of `for` variables that no round needs (keep_for_round). */
    iron_lir_prune_round_keeps(lir_module);
    /* The views that a function value may leave without what they read (#2963). */
    iron_lir_pin_views_over_calls(lir_module);

    /* ── Pass 2: SSA construction for each function ── */
    for (int fi = 0; fi < lir_module->func_count; fi++) {
        IronLIR_Func *fn = lir_module->funcs[fi];
        /* Skip functions already SSA'd inline (e.g. lifted lambdas/closures) */
        if (fn->ssa_done) continue;
        ssa_construct_func(fn);
    }

cleanup:
    hmfree(ctx.unordered_loops);
    /* ── Cleanup context ── */
    hmfree(ctx.loop_vars);
    hmfree(ctx.for_elements);
    hmfree(ctx.for_tracks);
    hmfree(ctx.for_lists);
    hmfree(ctx.for_var_elements);
    hmfree(ctx.for_vars_unkept);
    hmfree(ctx.owned_vars);
    hmfree(ctx.view_subjects);
    hmfree(ctx.view_subject_places);
    hmfree(ctx.lambda_lent_params);
    hmfree(ctx.for_vars_kept);
    hmfree(ctx.view_keep_rounds);
    for (ptrdiff_t i = 0; i < arrlen(ctx.view_rounds); i++) arrfree(ctx.view_rounds[i].pending);
    arrfree(ctx.view_rounds);
    hmfree(ctx.type_views);
    hmfree(ctx.unkept_params);
    hmfree(ctx.value_params);
    hmfree(ctx.own_byte_params);
    hmfree(ctx.lent_params);
    hmfree(ctx.source_slots);
    hmfree(ctx.view_handle_reads);
    shfree(ctx.string_stub_cache);
    hmfree(ctx.var_alloca_map);
    hmfree(ctx.take_flags);
    hmfree(ctx.val_binding_map);
    hmfree(ctx.payload_aliases);
    hmfree(ctx.param_map);
    shfree(ctx.global_slot_map);
    if (ctx.defer_stacks) {
        for (int d = 0; d < ctx.defer_depth; d++) {
            arrfree(ctx.defer_stacks[d]);
        }
        arrfree(ctx.defer_stacks);
    }
    if (ctx.drop_stacks) {
        for (int d = 0; d < (int)arrlen(ctx.drop_stacks); d++) {
            arrfree(ctx.drop_stacks[d]);
        }
        arrfree(ctx.drop_stacks);
    }
    /* The last function's var-param state (earlier ones are reset when the
     * next function starts). */
    hmfree(ctx.var_param_ids);
    arrfree(ctx.loops);
    arrfree(ctx.rounds_open);
    arrfree(ctx.round_edges);
    arrfree(ctx.scope_ids);
    hmfree(ctx.var_scope_map);

    if (lower_again) {
        iron_lir_module_destroy(lir_module);
        return lower_module(hir, program, global_scope, lir_arena, diags, lower_again);
    }

    /* Stack scopes (#537): only blocks one of whose locals has its address
     * taken keep their markers. */
    iron_lir_prune_stack_scopes(lir_module);

    /* ── Verify output ── */
    /* Use lir_arena for verification so diagnostic message strings remain
     * valid after this function returns (caller frees lir_arena later). */
    if (diags) {
        iron_lir_verify(lir_module, diags, lir_arena);
    }

    return lir_module;
}

IronLIR_Module *iron_hir_to_lir(IronHIR_Module *hir, Iron_Program *program,
                                Iron_Scope *global_scope,
                                Iron_Arena *lir_arena, Iron_DiagList *diags) {
    return lower_module(hir, program, global_scope, lir_arena, diags, NULL);
}
