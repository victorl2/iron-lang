#ifndef IRON_HIR_H
#define IRON_HIR_H

#include "diagnostics/diagnostics.h"
#include "analyzer/types.h"
#include "parser/ast.h"
#include "util/arena.h"
#include "util/name_index.h"
#include "vendor/stb_ds.h"
#include <stdbool.h>
#include <stdint.h>

/* ── Variable ID ─────────────────────────────────────────────────────────── */

typedef uint32_t IronHIR_VarId;

#define IRON_HIR_VAR_INVALID 0

/* ── Forward declarations ─────────────────────────────────────────────────── */

typedef struct IronHIR_Stmt   IronHIR_Stmt;
typedef struct IronHIR_Expr   IronHIR_Expr;
typedef struct IronHIR_Block  IronHIR_Block;
typedef struct IronHIR_Func   IronHIR_Func;
typedef struct IronHIR_Module IronHIR_Module;

/* ── Statement kind enum ─────────────────────────────────────────────────── */

typedef enum {
    IRON_HIR_STMT_LET,        /* val/var binding                   */
    IRON_HIR_STMT_ASSIGN,     /* lvalue = expr                     */
    IRON_HIR_STMT_IF,         /* if/else tree node                 */
    IRON_HIR_STMT_WHILE,      /* while loop                        */
    IRON_HIR_STMT_FOR,        /* for-in loop                       */
    IRON_HIR_STMT_MATCH,      /* match statement                   */
    IRON_HIR_STMT_RETURN,     /* return statement                  */
    IRON_HIR_STMT_DEFER,      /* defer statement                   */
    IRON_HIR_STMT_BLOCK,      /* nested block                      */
    IRON_HIR_STMT_EXPR,       /* expression statement              */
    IRON_HIR_STMT_FREE,       /* explicit memory free              */
    IRON_HIR_STMT_SPAWN,      /* spawn concurrent task             */
    IRON_HIR_STMT_LEAK,       /* intentional memory leak           */
    /* Phase 28 ARENA-04 (Plan 28-04): `in <arena> { ... }` default-arena
     * block. Lowers to IRON_LIR_ARENA_PUSH(arena) ... body ... ARENA_POP,
     * with the POP emitted on EVERY exit edge via the scope-exit drop-stack
     * pump (survives early return / break / panic). */
    IRON_HIR_STMT_IN_ARENA,
    IRON_HIR_STMT_BREAK,      /* leave the innermost loop              */
    IRON_HIR_STMT_CONTINUE    /* start the innermost loop's next pass  */
} IronHIR_StmtKind;

/* ── Expression kind enum ────────────────────────────────────────────────── */

typedef enum {
    /* Literals */
    IRON_HIR_EXPR_INT_LIT,       /* integer literal                */
    IRON_HIR_EXPR_FLOAT_LIT,     /* float literal                  */
    IRON_HIR_EXPR_STRING_LIT,    /* string literal                 */
    IRON_HIR_EXPR_INTERP_STRING, /* string interpolation           */
    IRON_HIR_EXPR_BOOL_LIT,      /* bool literal                   */
    IRON_HIR_EXPR_NULL_LIT,      /* null literal                   */

    /* Variables and operators */
    IRON_HIR_EXPR_IDENT,         /* variable reference             */
    IRON_HIR_EXPR_BINOP,         /* binary operation               */
    IRON_HIR_EXPR_UNOP,          /* unary operation                */

    /* Calls and member access */
    IRON_HIR_EXPR_CALL,          /* function call                  */
    IRON_HIR_EXPR_METHOD_CALL,   /* method call: obj.method(args)  */
    IRON_HIR_EXPR_FIELD_ACCESS,  /* field access: obj.field        */
    IRON_HIR_EXPR_INDEX,         /* array index: arr[idx]          */
    IRON_HIR_EXPR_SLICE,         /* slice: arr[start..end]         */

    /* Higher-order / concurrency */
    IRON_HIR_EXPR_CLOSURE,       /* closure / lambda               */
    IRON_HIR_EXPR_PARALLEL_FOR,  /* parallel-for expression        */
    IRON_HIR_EXPR_COMPTIME,      /* comptime expression            */

    /* Memory management */
    IRON_HIR_EXPR_HEAP,          /* heap allocation                */
    IRON_HIR_EXPR_RC,            /* reference-counted allocation   */
    /* Phase 28 ARENA-03/05 (Plan 28-04): arena allocation.
     * `heap(in: arena) T(...)` (arena resolved) OR a bare `heap T(...)`
     * lexically inside an `in arena {}` block (arena NULL → TLS-current at
     * runtime). Lowers to IRON_LIR_ARENA_ALLOC. Distinct from
     * IRON_HIR_EXPR_HEAP so hir_to_lir tags the result gen_source =
     * IRON_LIR_GEN_ARENA and so arena allocs are excluded from the
     * scope-exit drop stack (the arena owns + bulk-frees the memory). */
    IRON_HIR_EXPR_ARENA_ALLOC,
    /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc expression kinds.
     * Distinct from IRON_HIR_EXPR_METHOD_CALL so hir_to_lir can pattern-match
     * cleanly and emit the dedicated IRON_LIR_WEAK_RC_* opcodes without
     * re-running method-name discrimination. */
    IRON_HIR_EXPR_WEAK_RC_NULL,      /* `weak rc null` constructor — lowers to NULL pointer */
    IRON_HIR_EXPR_WEAK_RC_DOWNGRADE, /* `rc_val.downgrade()` — IRON_LIR_WEAK_RC_DOWNGRADE */
    IRON_HIR_EXPR_WEAK_RC_UPGRADE,   /* `weak_val.upgrade()` — IRON_LIR_WEAK_RC_UPGRADE; result is T? */

    /* Construction and type operations */
    IRON_HIR_EXPR_CONSTRUCT,     /* struct/object construction     */
    IRON_HIR_EXPR_ARRAY_LIT,     /* array literal                  */
    IRON_HIR_EXPR_AWAIT,         /* await expression               */
    IRON_HIR_EXPR_CAST,          /* type cast                      */
    IRON_HIR_EXPR_IS_NULL,       /* null check                     */
    IRON_HIR_EXPR_IS_NOT_NULL,   /* non-null check                 */
    IRON_HIR_EXPR_FUNC_REF,      /* function reference             */
    IRON_HIR_EXPR_ENUM_CONSTRUCT, /* ADT enum variant construction  */
    IRON_HIR_EXPR_PATTERN,        /* match arm pattern (ADT)        */
    IRON_HIR_EXPR_IS,             /* type test / pattern match check */

    /* Contextual address of a place or dereference of a pointer receiver. */
    IRON_HIR_EXPR_ADDR_OF,
    IRON_HIR_EXPR_DEREF,
    /* `try operand` (#2037): the operand is a Result[T, E]; the value is
     * the T moved out of its Ok. On an Err the function returns that Err,
     * as a `return` at that point would. */
    IRON_HIR_EXPR_TRY
} IronHIR_ExprKind;

/* ── Binary operator ────────────────────────────────────────────────────── */

typedef enum {
    IRON_HIR_BINOP_ADD,   /* +  */
    IRON_HIR_BINOP_SUB,   /* -  */
    IRON_HIR_BINOP_MUL,   /* *  */
    IRON_HIR_BINOP_DIV,   /* /  */
    IRON_HIR_BINOP_MOD,   /* %  */
    IRON_HIR_BINOP_EQ,    /* == */
    IRON_HIR_BINOP_NEQ,   /* != */
    IRON_HIR_BINOP_LT,    /* <  */
    IRON_HIR_BINOP_LTE,   /* <= */
    IRON_HIR_BINOP_GT,    /* >  */
    IRON_HIR_BINOP_GTE,   /* >= */
    IRON_HIR_BINOP_AND,   /* && */
    IRON_HIR_BINOP_OR,    /* || */
    IRON_HIR_BINOP_SHL,   /* << */
    IRON_HIR_BINOP_SHR,   /* >> */
    IRON_HIR_BINOP_BAND,  /* &  */
    IRON_HIR_BINOP_BOR,   /* |  */
    IRON_HIR_BINOP_BXOR   /* ^  */
} IronHIR_BinOp;

/* ── Unary operator ─────────────────────────────────────────────────────── */

typedef enum {
    IRON_HIR_UNOP_NEG,   /* -x */
    IRON_HIR_UNOP_NOT,   /* !x */
    IRON_HIR_UNOP_BNOT   /* ~x */
} IronHIR_UnOp;

/* ── Phase 20 PTR-04/06/08/09 (Plan 20-02b OQ-B Option C lock) ─────────────
 * HIR-side mirror of IronLIR_GenSource so hir.h need not include lir.h.
 * HIR-to-LIR lowering passes the value through unchanged (the two enums
 * have identical numeric values). Selects between iron_check_pointer_gen
 * (HEAP) and iron_check_stack_pointer_gen (STACK) at codegen time. */
typedef enum {
    IRON_HIR_GEN_HEAP,
    IRON_HIR_GEN_STACK
} IronHIR_GenSource;

/* ── Helper structs ──────────────────────────────────────────────────────── */

/* Parameter declaration.
 * NOTE: deliberately NOT extended for PARM-02 var params — unit tests
 * stack-allocate partial initializations of this struct, so the per-param
 * `var` bit lives in IronHIR_Func.param_is_var (memset-zeroed at create). */
typedef struct {
    IronHIR_VarId  var_id;
    const char    *name;
    Iron_Type     *type;
} IronHIR_Param;

/* Variable info stored in name_table */
typedef struct {
    IronHIR_VarId  id;
    const char    *name;
    Iron_Type     *type;
    bool           is_mutable;
    bool           is_boxed;     /* a var a closure writes: lives in a counted cell (#210) */
    bool           needs_storage; /* Ptr.of addresses this binding or a place inside it */
    bool           is_addressed; /* a pointer is made of this binding or of a place inside it (#4308) */
    bool           is_captured;  /* a lambda, a task or the body of a parallel `for` captures it (#3107) */
    bool           is_loop_copy; /* the variable of a `for` over elements, or a capture of one (#3107) */
    bool           is_taken;     /* some `x.take()` moves this local binding out (#1473) */
    /* The binding of a value match (#2245). It holds nothing until an arm
     * stores its value, so its flag starts as moved. Without a take() it
     * has a flag only where its destruction can run a drop block (the
     * zero value of every other type drops as nothing). */
    bool           starts_unset;
    bool           no_initializer; /* `var x: T`: zeroes until it is assigned */
    /* The variable a lifted body (lambda, spawned task, turn of a parallel
     * `for`) declares for entry `capture - 1` of its environment; 0 for
     * every other variable. A name does not tell: a local, or a parameter
     * of a function that is inlined, may have the same one (#3149). */
    int            capture;
} IronHIR_VarInfo;

/* ── Module-level global binding (2026-07 remediation: true globals) ───────
 * One entry per REFERENCED top-level `val`/`var` declaration, in declaration
 * order. hir_lower.c populates the list lazily (only globals actually
 * referenced from some function/lambda/spawn body — or transitively from
 * another referenced global's initializer — are materialized, preserving the
 * historical laziness for e.g. the raylib constant table).
 *
 * Representation convention for references: a module-global read/write is an
 * IRON_HIR_EXPR_IDENT with var_id == IRON_HIR_VAR_INVALID and a non-NULL
 * `name` matching a globals[] entry. hir_verify.c already admits
 * invalid-var_id idents ("anonymous ident — allow"), so cross-function global
 * references verify without per-function LET materialization (the old scheme
 * that made mutable / impure-init globals E0951 everywhere past the first
 * referencing function). hir_to_lir.c resolves the name against this list and
 * routes the access through a per-function global-slot ALLOCA that emit_c.c
 * aliases to a file-scope C static.
 *
 * Initialization: hir_lower.c synthesizes a `__iron_module_init` function
 * whose body assigns each referenced global its initializer IN DECLARATION
 * ORDER. emit_c.c calls it from the C main() wrapper after
 * iron_runtime_init() and before Iron_main() — so every initializer side
 * effect runs exactly once, before main's first statement. A global whose
 * initializer reads a LATER-declared global observes that global's
 * zero-initialized value (C static storage), mirroring C semantics.
 * Deinitialization (drop/rc release) is synthesized by hir_to_lir.c as
 * `__iron_module_deinit`, called after Iron_main() returns, releasing in
 * REVERSE declaration order (module-scope mirror of the DROP-02 scope-exit
 * rule). */
typedef struct {
    const char *name;        /* surface binding name (unique at module level) */
    Iron_Type  *type;        /* resolved declared/inferred type */
    bool        is_mutable;  /* var vs val */
    bool        has_init;    /* false for a bare `var g: T` declaration */
    Iron_Span   span;        /* declaration site */
    /* A `val` whose initializer is constant data (a scalar literal, or a
     * list / fixed array / bounded vector literal of them): the literal,
     * emitted as the static's `const` initializer instead of an assignment
     * in __iron_module_init. NULL otherwise. */
    struct IronHIR_Expr *const_init;
    /* Declared in a library's `.iron-stub` and defined in its archive
     * (#1612): the program declares it, and neither initializes nor drops
     * it. */
    bool        is_library_decl;
    /* Linked by name by programs that use the stub: a pub binding or a
     * private binding a generic body of the stub needs. */
    bool        is_pub;
} IronHIR_Global;

/* Match arm: pattern + guard + body block */
typedef struct {
    IronHIR_Expr  *pattern;  /* pattern expression (ident, literal, etc.) */
    IronHIR_Expr  *guard;    /* optional guard expr; NULL if none */
    IronHIR_Block *body;
} IronHIR_MatchArm;

/* A sequential block of statements */
struct IronHIR_Block {
    IronHIR_Stmt **stmts;       /* stb_ds array */
    int            stmt_count;
};

/* ── Statement (tagged union) ────────────────────────────────────────────── */

/* A read of the binding of a type match arm (IronHIR_Stmt.let.view_uses). */
typedef struct IronHIR_ViewUse {
    IronHIR_Expr           *expr;
    struct IronHIR_ViewUse *next;
} IronHIR_ViewUse;

/* For each capture of a lambda, a task or a parallel loop, the expression
 * its value is read by when it is not a variable with storage of its own:
 * the binding of a type match arm is a view of the subject. NULL for a
 * capture that is such a variable, and as a whole when all of them are. */
typedef struct IronHIR_Expr **IronHIR_CaptureReads;

struct IronHIR_Stmt {
    IronHIR_StmtKind kind;
    Iron_Span        span;
    /* Lowered ahead of the statement that follows it as part of that
     * statement's full expression (the once-evaluated operands of a
     * compound assignment, `store.lock().get().n += 1`): its temporaries,
     * a lock guard among them, are dropped after the following one. */
    bool             temps_to_next;

    union {
        /* IRON_HIR_STMT_LET */
        struct {
            IronHIR_VarId  var_id;
            Iron_Type     *type;       /* declared type; NULL if inferred */
            IronHIR_Expr  *init;       /* initializer; NULL if uninitialized */
            bool           is_mutable; /* var vs val */
            /* A match pattern's payload binding: a view of the subject's
             * payload, which the subject keeps owning. */
            bool           borrows;
            /* The view an arm of a type match has of its subject (#2019):
             * `init` names the subject, a local binding, and `view_uses`
             * are the reads of the arm's binding, each an identifier of
             * the subject. When code the arm cannot see into can replace
             * the subject, hir_to_lir gives the view a place of its own
             * and points the reads at it (type_view_needed); otherwise
             * the statement lowers to nothing. */
            bool           type_view;
            /* The subject of a type match read from a place that is not
             * a local binding, of a type that cannot be copied: the match
             * is lent the value. Lowering holds the place until the match
             * is left and neither copies nor drops the binding; a place
             * it cannot hold is copied and dropped like any binding
             * (lower_lent_subject, #2397). */
            bool           subject_lent;
            /* The binding of a block of its own that holds the subject of a
             * `match`: a temporary that a pointer in the subject may point
             * into (`match make().find() { Ok(p) -> ... }`) is dropped when
             * the match is left, not after this statement (#2125). */
            bool           match_subject;
            struct IronHIR_ViewUse *view_uses;
            const IronHIR_Block *view_arm;  /* the arm of a `type_view` */
            /* `//iron:align=N` on the binding (IRON_ALIGN_CACHELINE for
             * cacheline); 0 = natural. The binding gets a stack slot. */
            uint16_t       align;
            /* A `*unchecked` pointer the place of a compound assignment is
             * reached through: what it leads to is held until the assignment
             * has its value (assign.held_pointers, #4363). */
            bool           holds_target;
        } let;

        /* IRON_HIR_STMT_ASSIGN */
        struct {
            IronHIR_Expr *target;
            IronHIR_Expr *value;
            int           held_pointers;  /* the let.holds_target ahead of it */
        } assign;

        /* IRON_HIR_STMT_IF */
        struct {
            IronHIR_Expr  *condition;
            IronHIR_Block *then_body;
            IronHIR_Block *else_body;  /* NULL if no else */
        } if_else;

        /* IRON_HIR_STMT_WHILE */
        struct {
            IronHIR_Expr  *condition;
            IronHIR_Block *body;
            /* Run after the body and on `continue`, before the condition
             * (a range for's increment); NULL for a plain while. */
            IronHIR_Block *step;
        } while_loop;

        /* IRON_HIR_STMT_FOR */
        struct {
            IronHIR_VarId  var_id;
            IronHIR_Expr  *iterable;
            IronHIR_Block *body;
            /* The iterable is a slice made in the loop header whose bounds
             * do nothing but read (iron_for_header_slice, #2357). */
            bool           header_slice;
        } for_loop;

        /* IRON_HIR_STMT_MATCH */
        struct {
            IronHIR_Expr     *scrutinee;
            IronHIR_MatchArm *arms;       /* stb_ds array */
            int               arm_count;
        } match_stmt;

        /* IRON_HIR_STMT_RETURN */
        struct {
            IronHIR_Expr *value;  /* NULL for void return */
            /* `return x` of a local that a deferred block still to run
             * names (#2743): the block runs after the value was read, so
             * the local cannot simply move to the caller. */
            bool          deferred_names_value;
        } return_stmt;

        /* IRON_HIR_STMT_DEFER */
        struct {
            IronHIR_Block *body;
        } defer;

        /* IRON_HIR_STMT_BLOCK */
        struct {
            IronHIR_Block *block;
        } block;

        /* IRON_HIR_STMT_EXPR */
        struct {
            IronHIR_Expr *expr;
        } expr_stmt;

        /* IRON_HIR_STMT_FREE */
        struct {
            IronHIR_Expr *value;
        } free_stmt;

        /* IRON_HIR_STMT_SPAWN */
        struct {
            IronHIR_Expr      *pool;
            const char        *handle_name;
            IronHIR_Block     *body;
            const char        *lifted_name;   /* assigned top-level name e.g. "__spawn_0" */
            IronHIR_VarId      handle_var;    /* var ID for the handle (0 = no binding) */
            IronHIR_VarId     *capture_var_ids; /* stb_ds array: outer-scope VarIds for each capture */
            IronHIR_CaptureReads capture_reads;
            Iron_CaptureEntry *captures;        /* capture metadata (name, type, is_mutable) */
            int                capture_count;
            bool               surely_awaited;  /* Iron_SpawnStmt.surely_awaited */
        } spawn;

        /* IRON_HIR_STMT_LEAK */
        struct {
            IronHIR_Expr *value;
        } leak;

        /* IRON_HIR_STMT_IN_ARENA (Phase 28 ARENA-04, Plan 28-04) */
        struct {
            IronHIR_Expr  *arena;  /* the arena expression after `in` */
            IronHIR_Block *body;
        } in_arena;
    };
};

/* ── Expression (tagged union) ───────────────────────────────────────────── */

struct IronHIR_Expr {
    IronHIR_ExprKind kind;
    Iron_Span        span;
    Iron_Type       *type;  /* resolved type; NULL before type-checking */
    /* Whether a `try` is evaluated as part of this expression (not inside
     * a closure it makes): 0 not computed, 1 no, 2 yes. hir_to_lir.c. */
    unsigned char    try_state;

    union {
        /* IRON_HIR_EXPR_INT_LIT */
        struct { int64_t value; } int_lit;

        /* IRON_HIR_EXPR_FLOAT_LIT */
        struct { double value; } float_lit;

        /* IRON_HIR_EXPR_STRING_LIT */
        struct { const char *value; size_t len; } string_lit;   /* len 0: strlen(value) */

        /* IRON_HIR_EXPR_INTERP_STRING */
        struct {
            IronHIR_Expr **parts;      /* stb_ds array */
            int            part_count;
        } interp_string;

        /* IRON_HIR_EXPR_BOOL_LIT */
        struct { bool value; } bool_lit;

        /* IRON_HIR_EXPR_NULL_LIT: no payload */
        struct { int _pad; } null_lit;

        /* IRON_HIR_EXPR_IDENT */
        struct {
            IronHIR_VarId var_id;
            const char   *name;
            /* The reader wants the handle of a binding made with `heap` or
             * in an arena, not the value behind it (a place to change, a
             * value to free): set by hir_to_lir.c (#2393). */
            bool          as_handle;
        } ident;

        /* IRON_HIR_EXPR_BINOP */
        struct {
            IronHIR_BinOp  op;
            IronHIR_Expr  *left;
            IronHIR_Expr  *right;
            /* The step of a counter the compiler added: --check-overflow
             * does not apply to it (#3613). */
            bool           counter;
        } binop;

        /* IRON_HIR_EXPR_UNOP */
        struct {
            IronHIR_UnOp  op;
            IronHIR_Expr *operand;
        } unop;

        /* IRON_HIR_EXPR_CALL */
        struct {
            IronHIR_Expr  *callee;
            IronHIR_Expr **args;       /* stb_ds array */
            int            arg_count;
        } call;

        /* IRON_HIR_EXPR_METHOD_CALL */
        struct {
            IronHIR_Expr  *object;
            const char    *method;
            IronHIR_Expr **args;       /* stb_ds array */
            int            arg_count;
            int            intrinsic;  /* Iron_Intrinsic (analyzer/intrinsics.h), 0 = none */
            bool scoped_loan; /* getter lent to a loop binding or match arm */
            bool by_walk;     /* `get` of the entry a loop is at: args[0] is its walk (#4081) */
        } method_call;

        /* IRON_HIR_EXPR_FIELD_ACCESS */
        struct {
            IronHIR_Expr *object;
            const char   *field;
        } field_access;

        /* IRON_HIR_EXPR_INDEX */
        struct {
            IronHIR_Expr *array;
            IronHIR_Expr *index;
            bool unchecked;   /* stands for a get_unchecked */
            IronHIR_Expr *gone;     /* what the element is where the vector no longer has it
                                     * (for_element_place, #2361), or NULL */
            int           gone_keep;    /* the keep of the round that keeps `gone` */
        } index;

        /* IRON_HIR_EXPR_SLICE */
        struct {
            IronHIR_Expr *array;
            IronHIR_Expr *start;
            IronHIR_Expr *end;
        } slice;

        /* IRON_HIR_EXPR_CLOSURE */
        struct {
            IronHIR_Param    *params;          /* stb_ds array */
            int               param_count;
            Iron_Type        *return_type;
            IronHIR_Block    *body;
            const char       *lifted_name;     /* assigned top-level name e.g. "__lambda_0" */
            Iron_CaptureEntry *captures;       /* from AST capture analysis */
            int               capture_count;
            IronHIR_VarId    *capture_var_ids; /* VarIds of captured vars in enclosing scope */
            IronHIR_CaptureReads capture_reads;
        } closure;

        /* IRON_HIR_EXPR_HEAP */
        struct {
            IronHIR_Expr *inner;
            bool          auto_free;
            bool          escapes;
        } heap;

        /* IRON_HIR_EXPR_RC */
        struct {
            IronHIR_Expr *inner;
        } rc;

        /* IRON_HIR_EXPR_ARENA_ALLOC (Phase 28 ARENA-03/05, Plan 28-04).
         * `arena` is NULL when relying on the TLS-current arena (bare heap
         * inside an `in arena {}` block); emit_c emits iron_arena_rt_current(). */
        struct {
            IronHIR_Expr *inner;
            IronHIR_Expr *arena;          /* NULL = TLS-current default */
            bool          allow_drop_skip; /* ARENA-09 W0605 suppression */
        } arena_alloc;

        /* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc HIR payloads.
         * IRON_HIR_EXPR_WEAK_RC_NULL carries no operands — emit_c lowers it
         * to a literal NULL pointer expression. DOWNGRADE/UPGRADE each
         * carry the receiver value (strong rc / weak rc respectively). */
        struct {
            IronHIR_Expr *strong_rc_val;  /* receiver — IRON_TYPE_RC value */
        } weak_rc_downgrade;
        struct {
            IronHIR_Expr *weak_rc_val;    /* receiver — IRON_TYPE_WEAK_RC value */
        } weak_rc_upgrade;

        /* IRON_HIR_EXPR_CONSTRUCT */
        struct {
            Iron_Type     *type;
            const char   **field_names;  /* stb_ds array */
            IronHIR_Expr **field_values; /* stb_ds array, parallel */
            int            field_count;
        } construct;

        /* IRON_HIR_EXPR_ARRAY_LIT */
        struct {
            Iron_Type     *elem_type;
            IronHIR_Expr **elements;    /* stb_ds array */
            int            element_count;
        } array_lit;

        /* IRON_HIR_EXPR_AWAIT */
        struct {
            IronHIR_Expr *handle;
        } await_expr;

        /* IRON_HIR_EXPR_CAST */
        struct {
            IronHIR_Expr *value;
            Iron_Type    *target_type;
        } cast;

        /* IRON_HIR_EXPR_IS_NULL, IRON_HIR_EXPR_IS_NOT_NULL */
        struct {
            IronHIR_Expr *value;
        } null_check;

        /* IRON_HIR_EXPR_FUNC_REF */
        struct {
            const char *func_name;
        } func_ref;

        /* IRON_HIR_EXPR_PARALLEL_FOR */
        struct {
            IronHIR_VarId      var_id;
            IronHIR_Expr      *pool;
            IronHIR_Expr      *range;
            IronHIR_Block     *body;
            const char        *lifted_name;       /* assigned top-level name e.g. "__pfor_0" */
            IronHIR_VarId     *capture_var_ids;   /* stb_ds array: outer-scope VarIds */
            IronHIR_CaptureReads capture_reads;
            Iron_CaptureEntry *captures;           /* capture metadata */
            int                capture_count;
        } parallel_for;

        /* IRON_HIR_EXPR_COMPTIME */
        struct {
            IronHIR_Expr *inner;
        } comptime;

        /* IRON_HIR_EXPR_IS */
        struct {
            IronHIR_Expr *value;
            Iron_Type    *check_type;
        } is_check;

        /* IRON_HIR_EXPR_ENUM_CONSTRUCT */
        struct {
            Iron_Type     *type;          /* the enum type (IRON_TYPE_ENUM) */
            const char    *enum_name;     /* "Shape" */
            const char    *variant_name;  /* "Circle" */
            int            variant_index; /* index into EnumDecl.variants */
            IronHIR_Expr **args;          /* stb_ds array of payload values */
            int            arg_count;
        } enum_construct;

        /* IRON_HIR_EXPR_PATTERN */
        struct {
            const char    *enum_name;
            const char    *variant_name;
            int            variant_index;
            const char   **binding_names;   /* NULL entry = wildcard */
            IronHIR_Expr **nested_patterns; /* NULL entry = simple binding */
            int            binding_count;
        } pattern;

        /* Contextual address of a place or dereference of a pointer receiver. */
        struct {
            IronHIR_Expr     *target;       /* lvalue chain expression */
            IronHIR_GenSource gen_source;   /* derived during lowering */
        } addr_of;

        /* IRON_HIR_EXPR_DEREF — Phase 20 PTR-06 read half.
         * Synthesized at FIELD_ACCESS / METHOD_CALL receivers when
         * is_auto_deref=true. The OQ-A write half lowers assignment-LHS
         * field-access on *unchecked T through the same DEREF kind followed by a
         * HIR field-store; the LIR side picks PTR_LOAD vs PTR_STORE based
         * on whether the deref appears on the read or write side of the
         * enclosing expression. */
        struct {
            IronHIR_Expr     *target;       /* the *T value being deref'd */
            IronHIR_GenSource gen_source;   /* propagated to LIR */
        } deref;

        /* IRON_HIR_EXPR_TRY */
        struct {
            IronHIR_Expr *operand;          /* a Result[T, E] */
        } try_expr;
    };
};

/* ── Function ────────────────────────────────────────────────────────────── */

struct IronHIR_Func {
    const char        *name;
    /* A spawned task's body: the `spawn("name")` name, given to its thread. */
    const char        *task_name;
    /* ...and where it was spawned: the spawn statement and the function
     * around it (the debugger shows them under the task's stack). */
    Iron_Span          spawn_span;
    const char        *spawn_parent;
    Iron_Type         *return_type;
    IronHIR_Param     *params;         /* stb_ds array */
    int                param_count;
    IronHIR_Block     *body;
    bool               is_extern;
    const char        *extern_c_name;
    /* An empty-bodied function or method declared in a stdlib wrapper file:
     * the runtime provides its C body, so lowering emits no body for it.
     * Empty-bodied user functions are ordinary functions. */
    /* A free function of the program (not the standard library, not
     * extern): its C name avoids the runtime's symbols (#524). */
    bool               is_user_func;
    /* The same of a method of the program (#1693). */
    bool               is_user_method;
    /* The declaration carries `//iron:fusible`; see IronLIR_Func. */
    bool               is_fusible_hint;
    Iron_Span          fusible_hint_span;
    const char        *fusible_hint_name;
    /* The declaration this function was lowered from (an Iron_FuncDecl or
     * Iron_MethodDecl), for the borrow checker's result: which checks of
     * it a release build may drop (#1133). NULL for lifted lambdas, spawn
     * bodies, generated glue and module initializers. */
    const struct Iron_Node *source_decl;
    bool               is_runtime_stub;
    /* Declared in a library's `.iron-stub` and defined in its archive: an
     * Iron function like any other, compiled by the library's build. It
     * has the signature an Iron function with a body has (receiver by
     * pointer, lent parameters, `var` parameters), and no body here. */
    bool               is_library_decl;
    Iron_CaptureEntry *captures;       /* from capture analysis; NULL for non-capturing */
    int                capture_count;
    /* Phase 80 MUT-07: true when this func was lowered from a receiver-form
     * method decl whose receiver was declared `mut`. Consumed by hir_to_lir.c
     * to set call->call.self_by_addr=true, which makes the C ABI pass the
     * receiver by pointer so field mutations persist to the caller's binding.
     * Default false (iron_hir_func_create memsets the struct). */
    bool               is_mut_receiver_method;
    /* The method does not change its receiver and takes it through a
     * pointer only because the receiver's type is one a parameter borrows
     * (iron_type_lent_part): a caller may give it the address of bytes it
     * keeps for the call instead of the place (#2319). */
    bool               is_lent_receiver_method;
    /* The method this function calls for an interface's dispatcher (its HIR
     * name), or NULL. The interface declares the method as one that changes
     * its receiver, so the dispatcher is given the address of the value;
     * the implementor's method is readonly, and what the receiver owns has
     * to be kept while it runs. This function takes the receiver by address
     * and calls the method on it, which is a call like any other (#2986). */
    const char        *dispatch_of;
    /* True for an object's `init`: its fields start uninitialized, so field
     * writes there never release / drop a previous value. */
    bool               is_init;
    /* True for an object's `drop` block. */
    bool               is_drop;
    /* The closing brace of the body: the location of the implicit return
     * and of the scope-exit cleanup before it (--debug line mapping). */
    Iron_Span          end_span;
    /* Phase 20 PTR-10 (Plan 20-02b): mirrors Iron_FuncDecl.takes_local_addr.
     * Propagated by hir_lower from the AST decl; further propagated by
     * hir_to_lir to IronLIR_Func.takes_local_addr so emit_c.c can inject
     * `iron_stack_gen += 1;` prologue/epilogue. Default false via
     * iron_hir_func_create memset. OQ-E lock: per-call bump semantics. */
    bool               takes_local_addr;
    /* IRON_HINT_* (parser/ast.h) from `//iron:inline` / `noinline` / `cold`. */
    bool               public_api;
    /* Declared in a prepended standard library file (or a library stub):
     * a library archive drops it when nothing in the package calls it
     * (lir/lir_reach.h). */
    bool               from_stdlib;
    uint8_t            target_features;
    uint8_t            multiversion;
    uint8_t            hints;
    /* Phase 22 READ-08: true when lowered from a readonly FuncDecl/MethodDecl.
     * Consumed by hir_to_lir.c to propagate to IronLIR_Func for sret codegen.
     * Consumes Plan 22-02 LiftPending.is_readonly_context for lifted lambdas.
     * Default false via iron_hir_func_create memset. */
    bool               is_readonly;
    /* PARM-02 mutable-reference params: parallel array (param_count entries,
     * arena-owned) — param_is_var[i] true when the surface declared param i
     * `var name: T` on a free-function decl. NULL (memset default) = no var
     * params. Populated by hir_lower.c at the FuncDecl signature site only;
     * methods and lifted lambdas never populate it. hir_to_lir.c consumes it
     * to (a) route var-param reads through the alloca slot, (b) write the
     * final value back through the by-ref pointer at every return, and
     * (c) mark matching call args pass-by-address. Lives on the Func (not on
     * IronHIR_Param) so unit tests' partial struct initializations of the
     * param array stay valid. */
    bool              *param_is_var;
};

/* ── Module ──────────────────────────────────────────────────────────────── */

struct IronHIR_Module {
    const char      *name;
    IronHIR_Func   **funcs;       /* stb_ds array */
    int              func_count;
    Iron_NameIndex  *func_index;  /* iron_hir_module_find_func */

    /* Named variable table: index == var_id (entry 0 is sentinel) */
    IronHIR_VarInfo *name_table;  /* stb_ds array */
    IronHIR_VarId    next_var_id; /* starts at 1 */

    /* Module-level globals (see IronHIR_Global above). Arena-owned plain
     * array in declaration order; NULL/0 when the module has no referenced
     * top-level bindings (iron_hir_module_create memsets the struct). */
    IronHIR_Global  *globals;
    int              global_count;

    /* How many `try` expressions the module has (iron_hir_expr_try). */
    int              try_count;

    /* The package words of the library stubs the program was given, in
     * their order (arena-owned array of AST-owned strings): each
     * library's `iron_library_init_<word>` runs before the module's own
     * globals are initialized (#1612). */
    const char     **library_inits;
    int              library_init_count;

    Iron_Arena      *arena;       /* owning arena */
};

/* ── Constructor declarations ────────────────────────────────────────────── */

/* Module */
IronHIR_Module *iron_hir_module_create(const char *name);
/* Package of the archive being lowered, NULL for a program. Every
 * `pub` global of the package is then defined, read or not, since the
 * programs that use the stub link it by name (#1612). */
void            iron_hir_lower_set_archive(const char *package, const char **private_globals);
void            iron_hir_module_destroy(IronHIR_Module *mod);

/* Variable allocation */
IronHIR_VarId   iron_hir_alloc_var(IronHIR_Module *mod, const char *name,
                                    Iron_Type *type, bool is_mutable);
/* The variable of a lifted body for entry `index` of its captures. */
IronHIR_VarId   iron_hir_alloc_capture(IronHIR_Module *mod, const Iron_CaptureEntry *cap,
                                       int index);
/* 1 + the entry of the captures `id` stands for, or 0. */
int             iron_hir_var_capture(IronHIR_Module *mod, IronHIR_VarId id);
const char     *iron_hir_var_name(IronHIR_Module *mod, IronHIR_VarId id);
void            iron_hir_var_set_boxed(IronHIR_Module *mod, IronHIR_VarId id);
bool            iron_hir_var_is_boxed(IronHIR_Module *mod, IronHIR_VarId id);

/* Ownership of expression results */
/* An expression whose value another holder owns: a binding, a borrowed list
 * element, or a field / element path rooted at one. Copying out of a place
 * duplicates what it owns, so the new owner needs a copy fixup. A path
 * rooted at a temporary (`make_probe().name`) is not a place: lowering
 * copies the field out and drops the temporary, so the read is owned. */
bool iron_hir_expr_is_place(const IronHIR_Expr *e);
/* A list or map getter whose element the container keeps owning. */
bool iron_hir_expr_is_borrowed_elem(const IronHIR_Expr *e);
/* `m.get(k)` on a map whose value holds an interface or nocopy part: it lends the value
 * (the table's `_lend`, no copy fixup) instead of copying it (#1313). */
bool iron_hir_map_get_lends(const IronHIR_Expr *e);
/* A value nothing else owns: the result of a call, an await, a `try` or an
 * enum construction, or a part read off one. */
bool iron_hir_expr_is_owned_temporary(const IronHIR_Expr *e);
/* Keeps every table that lends on the way to `e` pinned until the scope
 * its lowering runs in ends; whether there is one. */
bool iron_hir_scope_map_loans(IronHIR_Expr *e);
bool iron_hir_view_of_temporary(const IronHIR_Expr *e);
/* The temporary of a destructuring `val (a, b) = expr` (hir_lower.c names
 * it `__tuple_mv_`). It owns the tuple, moved in when the tuple belongs to
 * nothing else and copied in otherwise: its elements move into the
 * bindings and the temporary itself is not dropped. */
bool iron_hir_tuple_temp_name_moves(const char *name);
bool iron_hir_tuple_temp_moves(const IronHIR_Expr *base);

/* Function */
IronHIR_Func   *iron_hir_func_create(IronHIR_Module *mod, const char *name,
                                      IronHIR_Param *params, int param_count,
                                      Iron_Type *return_type);
void            iron_hir_module_add_func(IronHIR_Module *mod, IronHIR_Func *func);

/* The first function of the name in the order of `funcs`, or NULL. */
IronHIR_Func *iron_hir_module_find_func(const IronHIR_Module *mod, const char *name);
/* All of them, for a caller that wants another than the first:
 *     for (int i = iron_hir_module_first_func(mod, name); i >= 0;
 *          i = iron_hir_module_next_func(mod, i)) ... mod->funcs[i] ... */
int iron_hir_module_first_func(const IronHIR_Module *mod, const char *name);
int iron_hir_module_next_func(const IronHIR_Module *mod, int i);

/* Block */
IronHIR_Block  *iron_hir_block_create(IronHIR_Module *mod);
void            iron_hir_block_add_stmt(IronHIR_Block *block, IronHIR_Stmt *stmt);

/* Statement constructors (13) */
IronHIR_Stmt *iron_hir_stmt_let(IronHIR_Module *mod, IronHIR_VarId var_id,
                                 Iron_Type *type, IronHIR_Expr *init,
                                 bool is_mutable, Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_assign(IronHIR_Module *mod, IronHIR_Expr *target,
                                    IronHIR_Expr *value, Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_if(IronHIR_Module *mod, IronHIR_Expr *condition,
                                IronHIR_Block *then_body, IronHIR_Block *else_body,
                                Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_while(IronHIR_Module *mod, IronHIR_Expr *condition,
                                   IronHIR_Block *body, Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_for(IronHIR_Module *mod, IronHIR_VarId var_id,
                                 IronHIR_Expr *iterable, IronHIR_Block *body,
                                 Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_match(IronHIR_Module *mod, IronHIR_Expr *scrutinee,
                                   IronHIR_MatchArm *arms, int arm_count,
                                   Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_return(IronHIR_Module *mod, IronHIR_Expr *value,
                                    Iron_Span span);
/* kind is IRON_HIR_STMT_BREAK or IRON_HIR_STMT_CONTINUE. */
IronHIR_Stmt *iron_hir_stmt_loop_jump(IronHIR_Module *mod, IronHIR_StmtKind kind,
                                       Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_defer(IronHIR_Module *mod, IronHIR_Block *body,
                                   Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_block(IronHIR_Module *mod, IronHIR_Block *block,
                                   Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_expr(IronHIR_Module *mod, IronHIR_Expr *expr,
                                  Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_free(IronHIR_Module *mod, IronHIR_Expr *value,
                                  Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_spawn(IronHIR_Module *mod, const char *handle_name,
                                   IronHIR_Block *body, const char *lifted_name,
                                   Iron_Span span);
IronHIR_Stmt *iron_hir_stmt_leak(IronHIR_Module *mod, IronHIR_Expr *value,
                                  Iron_Span span);
/* Phase 28 ARENA-04 (Plan 28-04): `in <arena> { ... }` default-arena block. */
IronHIR_Stmt *iron_hir_stmt_in_arena(IronHIR_Module *mod, IronHIR_Expr *arena,
                                      IronHIR_Block *body, Iron_Span span);

/* Expression constructors (28) */
IronHIR_Expr *iron_hir_expr_int_lit(IronHIR_Module *mod, int64_t value,
                                     Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_float_lit(IronHIR_Module *mod, double value,
                                       Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_string_lit(IronHIR_Module *mod, const char *value,
                                        Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_interp_string(IronHIR_Module *mod,
                                           IronHIR_Expr **parts, int part_count,
                                           Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_bool_lit(IronHIR_Module *mod, bool value,
                                      Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_null_lit(IronHIR_Module *mod, Iron_Type *type,
                                      Iron_Span span);
IronHIR_Expr *iron_hir_expr_ident(IronHIR_Module *mod, IronHIR_VarId var_id,
                                   const char *name, Iron_Type *type,
                                   Iron_Span span);
IronHIR_Expr *iron_hir_expr_binop(IronHIR_Module *mod, IronHIR_BinOp op,
                                   IronHIR_Expr *left, IronHIR_Expr *right,
                                   Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_unop(IronHIR_Module *mod, IronHIR_UnOp op,
                                  IronHIR_Expr *operand,
                                  Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_call(IronHIR_Module *mod, IronHIR_Expr *callee,
                                  IronHIR_Expr **args, int arg_count,
                                  Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_method_call(IronHIR_Module *mod, IronHIR_Expr *object,
                                         const char *method,
                                         IronHIR_Expr **args, int arg_count,
                                         Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_field_access(IronHIR_Module *mod, IronHIR_Expr *object,
                                          const char *field,
                                          Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_index(IronHIR_Module *mod, IronHIR_Expr *array,
                                   IronHIR_Expr *index,
                                   Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_slice(IronHIR_Module *mod, IronHIR_Expr *array,
                                   IronHIR_Expr *start, IronHIR_Expr *end,
                                   Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_closure(IronHIR_Module *mod,
                                     IronHIR_Param *params, int param_count,
                                     Iron_Type *return_type, IronHIR_Block *body,
                                     Iron_Type *type, const char *lifted_name,
                                     Iron_CaptureEntry *captures, int capture_count,
                                     Iron_Span span);
IronHIR_Expr *iron_hir_expr_heap(IronHIR_Module *mod, IronHIR_Expr *inner,
                                  bool auto_free, bool escapes,
                                  Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_rc(IronHIR_Module *mod, IronHIR_Expr *inner,
                                Iron_Type *type, Iron_Span span);
/* Phase 28 ARENA-03/05 (Plan 28-04): arena allocation. `arena` NULL = use
 * the TLS-current arena (bare heap inside an `in arena {}` block). */
IronHIR_Expr *iron_hir_expr_arena_alloc(IronHIR_Module *mod, IronHIR_Expr *inner,
                                         IronHIR_Expr *arena, bool allow_drop_skip,
                                         Iron_Type *type, Iron_Span span);

/* Phase 27 POL-08 / POL-09 (Plan 27-02): weak rc HIR constructors. */
IronHIR_Expr *iron_hir_expr_weak_rc_null(IronHIR_Module *mod,
                                          Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_weak_rc_downgrade(IronHIR_Module *mod,
                                               IronHIR_Expr *strong_rc_val,
                                               Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_weak_rc_upgrade(IronHIR_Module *mod,
                                             IronHIR_Expr *weak_rc_val,
                                             Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_construct(IronHIR_Module *mod, Iron_Type *type,
                                       const char **field_names,
                                       IronHIR_Expr **field_values, int field_count,
                                       Iron_Span span);
IronHIR_Expr *iron_hir_expr_array_lit(IronHIR_Module *mod, Iron_Type *elem_type,
                                       IronHIR_Expr **elements, int element_count,
                                       Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_try(IronHIR_Module *mod, IronHIR_Expr *operand,
                                Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_await(IronHIR_Module *mod, IronHIR_Expr *handle,
                                   Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_cast(IronHIR_Module *mod, IronHIR_Expr *value,
                                  Iron_Type *target_type, Iron_Span span);
/* Whether no value of the type is null: not an optional, a handle or an
 * unchecked pointer. A function value is never null (#2662), and neither is a
 * checked pointer that is not `?*T`. A null test of such a value is a constant. */
bool iron_hir_type_is_never_null(const Iron_Type *t);
IronHIR_Expr *iron_hir_expr_is_null(IronHIR_Module *mod, IronHIR_Expr *value,
                                     Iron_Span span);
IronHIR_Expr *iron_hir_expr_is_not_null(IronHIR_Module *mod, IronHIR_Expr *value,
                                         Iron_Span span);
IronHIR_Expr *iron_hir_expr_func_ref(IronHIR_Module *mod, const char *func_name,
                                      Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_parallel_for(IronHIR_Module *mod,
                                          IronHIR_VarId var_id,
                                          IronHIR_Expr *range,
                                          IronHIR_Block *body,
                                          Iron_Type *type, const char *lifted_name,
                                          Iron_Span span);
IronHIR_Expr *iron_hir_expr_comptime(IronHIR_Module *mod, IronHIR_Expr *inner,
                                      Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_is(IronHIR_Module *mod, IronHIR_Expr *value,
                                Iron_Type *check_type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_enum_construct(IronHIR_Module *mod, Iron_Type *type,
                                            const char *enum_name,
                                            const char *variant_name,
                                            int variant_index,
                                            IronHIR_Expr **args, int arg_count,
                                            Iron_Span span);
IronHIR_Expr *iron_hir_expr_pattern(IronHIR_Module *mod,
                                     const char *enum_name,
                                     const char *variant_name,
                                     int variant_index,
                                     const char **binding_names,
                                     IronHIR_Expr **nested_patterns,
                                     int binding_count,
                                     Iron_Span span);

/* Phase 20 PTR-04/06/08/09 — addr_of / deref constructors. */
IronHIR_Expr *iron_hir_expr_addr_of(IronHIR_Module *mod, IronHIR_Expr *target,
                                     IronHIR_GenSource gen_source,
                                     Iron_Type *type, Iron_Span span);
IronHIR_Expr *iron_hir_expr_deref(IronHIR_Module *mod, IronHIR_Expr *target,
                                   IronHIR_GenSource gen_source,
                                   Iron_Type *type, Iron_Span span);

/* ---- Printer ---- */
char *iron_hir_print(const IronHIR_Module *module);

/* ---- Verifier ---- */
bool iron_hir_verify(const IronHIR_Module *module, Iron_DiagList *diags,
                     Iron_Arena *arena);

#endif /* IRON_HIR_H */
