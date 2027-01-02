#ifndef IRON_AST_H
#define IRON_AST_H

#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Forward declarations for semantic annotation fields.
 * Do NOT include analyzer headers from ast.h — the analyzer includes ast.h. */
struct Iron_Symbol;
struct Iron_Type;

/* Capture analysis annotation — set by capture.c pass */
typedef struct {
    const char      *name;        /* original Iron variable name */
    struct Iron_Type *type;       /* resolved type from symbol table */
    bool             is_mutable;  /* true = var capture (by pointer), false = val (by value) */
    /* Set by hir_to_lir: the captured binding holds a `heap` value, so the
     * env stores its Iron_FatPtr handle (or a pointer to it for a var
     * capture) and reads go through the handle. */
    bool             is_heap_handle;
    /* Set by hir_lower: the captured var lives in a counted cell (#210),
     * which the env retains and releases. */
    bool             is_boxed;
    /* Set by capture.c: the capture borrows a nocopy value (or one holding
     * a nocopy field) from its binding, which stays its only owner. The env
     * holds a pointer to the binding and never copies or drops it (#512). */
    bool             is_borrowed;
    /* Set by cell_watch.c, 0 for none: the env also holds a pointer to the
     * note the function around the lambda keeps of this place, which that
     * function knows by this value id (#4368). */
    unsigned         note;
    /* Where the closure first names the binding, and the binding's symbol
     * (diagnostics only; NULL symbol when unknown). */
    Iron_Span        span;
    struct Iron_Symbol *sym;
} Iron_CaptureEntry;

/* ── Node kinds ──────────────────────────────────────────────────────────── */

typedef enum {
    /* Program root */
    IRON_NODE_PROGRAM,

    /* Top-level declarations */
    IRON_NODE_IMPORT_DECL,
    IRON_NODE_OBJECT_DECL,
    IRON_NODE_INTERFACE_DECL,
    IRON_NODE_ENUM_DECL,
    IRON_NODE_FUNC_DECL,
    IRON_NODE_METHOD_DECL,

    /* Statements */
    IRON_NODE_VAL_DECL,
    IRON_NODE_VAR_DECL,
    IRON_NODE_ASSIGN,
    IRON_NODE_RETURN,
    IRON_NODE_IF,
    IRON_NODE_WHILE,
    IRON_NODE_FOR,
    IRON_NODE_MATCH,
    IRON_NODE_DEFER,
    IRON_NODE_FREE,
    IRON_NODE_LEAK,
    IRON_NODE_SPAWN,
    IRON_NODE_BLOCK,
    IRON_NODE_BREAK,     /* `break`: leave the innermost loop */
    IRON_NODE_CONTINUE,  /* `continue`: start its next iteration */
    IRON_NODE_IN_ARENA,  /* Phase 28 ARENA-02 (Plan 28-03): `in <arena> { ... }` default-arena block; reuses IRON_TOK_IN */

    /* Expressions */
    IRON_NODE_INT_LIT,
    IRON_NODE_FLOAT_LIT,
    IRON_NODE_STRING_LIT,
    IRON_NODE_INTERP_STRING,
    IRON_NODE_BOOL_LIT,
    IRON_NODE_NULL_LIT,
    IRON_NODE_IDENT,
    IRON_NODE_BINARY,
    IRON_NODE_UNARY,
    IRON_NODE_CALL,
    IRON_NODE_METHOD_CALL,
    IRON_NODE_FIELD_ACCESS,
    IRON_NODE_INDEX,
    IRON_NODE_SLICE,
    IRON_NODE_LAMBDA,
    IRON_NODE_HEAP,
    IRON_NODE_RC,
    IRON_NODE_WEAK_RC_NULL,  /* Phase 27 POL-08 (Plan 27-02): `weak rc null` constructor expression */
    IRON_NODE_COMPTIME,
    IRON_NODE_IS,
    IRON_NODE_CONSTRUCT,
    IRON_NODE_ARRAY_LIT,
    IRON_NODE_AWAIT,
    IRON_NODE_MATCH_EXPR,    /* `match` where a value is expected (manual 4.7.1); gone after iron_match_value_lower */

    /* Error recovery */
    IRON_NODE_ERROR,

    /* Structural helpers */
    IRON_NODE_PARAM,
    IRON_NODE_FIELD,
    IRON_NODE_MATCH_CASE,
    IRON_NODE_ENUM_VARIANT,
    IRON_NODE_TYPE_ANNOTATION,
    IRON_NODE_PATTERN,
    IRON_NODE_ENUM_CONSTRUCT,

    IRON_NODE_COUNT
} Iron_NodeKind;

/* ── Base node ───────────────────────────────────────────────────────────── */

/* All AST nodes embed Iron_Span span + Iron_NodeKind kind as their first two
 * fields so a pointer to any node can be safely cast to Iron_Node *. */
typedef struct Iron_Node {
    Iron_Span     span;
    Iron_NodeKind kind;
} Iron_Node;

/* ── Expression node prefix (PROT-01) ────────────────────────────────────────
 * Every expression AST type (Iron_IntLit, Iron_Ident, Iron_BinaryExpr, ...)
 * begins with the same three-field prefix. This typedef lets a caller access
 * `resolved_type` on any expression node via a single generic path instead of
 * branching on kind first. The _Static_assert block at the bottom of this
 * header enforces the layout on every expression type at compile time — adding
 * a new expression type with a wrong field order fails the build immediately.
 *
 * Moved to ast.h in Phase 66 (PROT-01). Previous home: src/hir/hir_lower.c.
 */
typedef struct Iron_ExprNode {
    Iron_Span         span;
    Iron_NodeKind     kind;
    struct Iron_Type *resolved_type;
} Iron_ExprNode;

/* ── AST node kind assertion (PROT-03) ───────────────────────────────────────
 * Debug-build runtime check that an AST node has the expected kind before a
 * concrete cast. Call immediately before casting Iron_Node* to any concrete
 * expression/statement/decl type:
 *
 *   IRON_NODE_ASSERT_KIND(sym->decl_node, IRON_NODE_OBJECT_DECL);
 *   Iron_ObjectDecl *od = (Iron_ObjectDecl *)sym->decl_node;
 *
 * In Release builds (NDEBUG defined) the macro expands to ((void)0) so there
 * is zero runtime cost. In Debug builds a wrong-kind cast aborts via iron_ice
 * with file:line:func diagnostic — the wrong cast shows up as an internal
 * compiler error in CI rather than silent memory corruption.
 *
 * The impl function lives in src/diagnostics/diagnostics.c; it's declared here
 * because ast.h is the single include point for compiler-side AST consumers.
 */
void iron_node_assert_kind_impl(const Iron_Node *node,
                                Iron_NodeKind expected,
                                const char *file,
                                int line,
                                const char *func);

#ifndef NDEBUG
#  define IRON_NODE_ASSERT_KIND(node, expected_kind)                    \
       iron_node_assert_kind_impl((const Iron_Node *)(node),            \
                                  (expected_kind),                      \
                                  __FILE__, __LINE__, __func__)
#else
#  define IRON_NODE_ASSERT_KIND(node, expected_kind) ((void)0)
#endif

/* ── Forward-declare token kind for operators stored in nodes ────────────── */
/* We need Iron_TokenKind from lexer.h but avoid a circular include.
 * The token kind values fit in an int; use int here and cast at use sites. */
/* Internal coercion inserted by the type checker. It has no source token. */
enum { IRON_OP_IMPLICIT_ADDRESS = -1 };
typedef int Iron_OpKind;  /* stores Iron_TokenKind values for operators */

/* ── Documentation and directive comments ────────────────────────────────
 *
 * Every node that can be documented (import, object, interface, enum,
 * func, method, top-level val/var, object field, enum variant, interface
 * method signature) carries:
 *
 *   doc_comment      the documentation text, or NULL: the run of `//`
 *                    comment lines directly above the node (no blank line
 *                    between them or before the node), one leading space
 *                    removed from each line, joined with '\n'. `--` and
 *                    `///` lines count while code migrates to `//`.
 *                    Directive lines are not part of it.
 *   directives       the node's directive comments, in source order, and
 *   directive_count  how many there are (0 and NULL when none).
 *
 * A directive is a comment written `//key:value`: no space after `//`, a
 * key matching [a-z][a-z0-9_]* and then ':' (Go's `//go:embed` style). It
 * belongs to a node when it sits in the comment run directly above it
 * (own line), or to a field when it ends the field's line (trailing):
 *
 *     object Item {
 *         //db:primary_key
 *         pub val item_id: Int  //json:id
 *     }
 *
 * gives the field `item_id` two directives, {db, primary_key, line 2,
 * own line} and {json, id, line 3, trailing}. The value is the text after
 * the ':' up to the end of the line (trailing whitespace removed), kept as
 * written; the compiler gives directives no meaning of its own, they are
 * there for compile-time reflection (issue #455) and tools. All strings
 * are arena-owned. */
typedef struct {
    const char *key;       /* "json" */
    const char *value;     /* "id" */
    uint32_t    line;      /* 1-based line of the comment */
    bool        trailing;  /* at the end of the node's first line */
} Iron_Directive;

/* Compiler hints recorded from `//iron:<hint>` directives (manual 1.2):
 * code-generation facts that never change what a program does.
 *   IRON_HINT_INLINE / NOINLINE / COLD   on a func or method (hints field)
 *   IRON_HINT_BORROW / NOBORROW          on a func, method or object
 *   align                                on an object, field, val or var:
 *                                        the alignment in bytes, or
 *                                        IRON_ALIGN_CACHELINE; 0 = none */
enum {
    IRON_HINT_INLINE   = 1u << 0,
    IRON_HINT_NOINLINE = 1u << 1,
    IRON_HINT_COLD     = 1u << 2,
    /* Borrow-check enforcement, on a func, a method or an object
     * (analyzer/borrow_config.h). Unlike the hints above these can make the
     * compiler reject a program; an accepted one behaves the same without. */
    IRON_HINT_BORROW   = 1u << 3,
    IRON_HINT_NOBORROW = 1u << 4,
    /* `//iron:must_end`, in the standard library alone: every value of the
     * method's object is ended by this method (analyzer/must_end.h). */
    IRON_HINT_MUST_END = 1u << 5,
    /* `//iron:lends`, in the standard library alone: the view the method
     * returns is a view of its receiver, which ends with the next change
     * of the receiver (analyzer/view_check.c). */
    IRON_HINT_LENDS    = 1u << 6,
};

enum {
    IRON_CPU_X86_V2 = 1,
    IRON_CPU_X86_V3 = 2,
    IRON_CPU_X86_V4 = 4,
    IRON_CPU_ARM_AES = 8,
    IRON_CPU_X86_V3_PCLMUL = 16,
};
#define IRON_ALIGN_CACHELINE 0xFFFFu

/* ── Top-level declarations ──────────────────────────────────────────────── */

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_PROGRAM */
    Iron_Node   **decls;
    int           decl_count;
    /* NAV-15: set to true by iron_analyze_buffer on the single
     * successful-return path. Consumers outside src/analyzer/ and
     * src/parser/ must never mutate a sealed Iron_Program -- the
     * IRON_AST_ASSERT_UNSEALED macro below traps rogue writes in
     * debug builds. See docs/dev/AST_CONTRACT.md. */
    bool          sealed;
    /* Stdlib carve-out: copied from Iron_Parser.user_source_start_line at
     * iron_parse exit. The resolver consults this when classifying decls
     * as stdlib for cross-module visibility purposes. 0 means no
     * carve-out is active (single-file user code with no prepended
     * stdlib). */
    int           user_source_start_line;
    bool          simd_off;
    const char   *target_cpu; /* optional program-wide backend tuning */
    const char   *target_arch, *target_os; /* selected code generation platform */
    /* LSP mode with a stdlib prelude (iron_analyze_buffer): decls[0 ..
     * decl_count) are the analyzed buffer's own declarations, and the
     * prelude's follow at decls[decl_count .. decl_count +
     * prelude_decl_count). Editor features walk the buffer's declarations by
     * position; a stdlib method or type they resolve to is still reachable
     * here. 0 everywhere else. */
    int           prelude_decl_count;
    /* decls[0 .. match_lowered_count) have been through
     * iron_match_value_lower; generic instances added since have not. */
    int           match_lowered_count;
    Iron_Node **generic_templates; /* excluded from lowering, retained for task summaries and stubs */
    int generic_template_count;
    struct Iron_ThreadSafetyCheck *thread_checks; /* pending capture analysis */
    /* The values of thread_checks in source order (file, line, column),
     * made by iron_thread_check_stores: the thread rule asks which of them
     * a function holds (iron_thread_sites_in). */
    const struct Iron_Node **thread_sites;
    int           thread_site_count;
    /* Set by the type checker when some `x.take()` moves a local binding
     * (Iron_MethodCallExpr.moves_binding): the flow check of take_check.c has work to do. */
    bool          has_binding_take;
    /* Names kept for error recovery after removing an object that
     * redeclares one from a library (#1903). */
    struct Iron_RejectedObject *rejected_objects;
    /* The text of each top-level declaration, those of generic instances
     * after the others (parser/decl_text.h). NULL unless the parser was
     * asked (Iron_Parser.want_text). */
    struct Iron_DeclText *texts, *last_text;
    /* What runs before main, including the libraries this one uses. */
    uint8_t       initializer_caps;
    bool          initializer_caps_known;
} Iron_Program;

/* ── Phase 3 NAV-15: sealed-AST contract debug enforcement ───────────────────
 * Expands to a call into iron_ice (which is noreturn) when a NAV/LSP handler
 * attempts to write to an Iron_Program after iron_analyze_buffer has sealed
 * it. Release builds compile it to a no-op so production is zero-cost.
 *
 * Usage: inside any `src/lsp/facade` write path that touches Iron_Program
 * fields, call IRON_AST_ASSERT_UNSEALED(program) before the write. The
 * full contract lives in docs/dev/AST_CONTRACT.md. */
#ifndef NDEBUG
/* Use a helper inline to avoid -Werror=address when caller passes &local. */
static inline void iron_ast_assert_unsealed_impl(const Iron_Program *prog,
                                                  const char *file, int line) {
    if (prog && prog->sealed)
        iron_ice("AST_CONTRACT breach: write after analyze at %s:%d", file, line);
}
#  define IRON_AST_ASSERT_UNSEALED(program)                                  \
       iron_ast_assert_unsealed_impl((const Iron_Program *)(program),        \
                                     __FILE__, __LINE__)
#else
#  define IRON_AST_ASSERT_UNSEALED(program) ((void)0)
#endif

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_IMPORT_DECL */
    const char   *path;
    const char   *alias;  /* NULL if no alias */
    Iron_Span     path_span;  /* first to last module component */
    /* Phase 3 NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
} Iron_ImportDecl;

typedef struct Iron_ObjectDecl {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_OBJECT_DECL */
    const char   *name;
    Iron_Node   **fields;
    int           field_count;
    const char   *extends_name;      /* NULL if none */
    const char  **implements_names;  /* array of name strings */
    int           implements_count;
    Iron_Node   **generic_params;
    int           generic_param_count;
    /* Phase 86 PATCH-01 additions (trailing fields; preserves ABI layout for
     * every existing reader that stops at generic_param_count).
     *
     * is_patch          false for classic `object T {}`; true for
     *                   `patch object T {}`. Plan 86-02 resolver walks all
     *                   program decls keying on this bit.
     * target_type_name  NULL when is_patch=false; identifier after
     *                   `patch object` when true. For patches
     *                   target_type_name == name (both point to the same
     *                   arena-strdup) so the resolver can key the patch
     *                   registry without an is_patch branch at every
     *                   lookup site. */
    bool          is_patch;           /* PATCH-01 */
    const char   *target_type_name;   /* PATCH-02 */
    /* NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
    /* True when the object was declared `pub object T {...}` or
     * `pub patch object T {...}`. Default false. Does NOT propagate
     * visibility to members. Resolver reads this onto Iron_Symbol.is_pub
     * for cross-module visibility. */
    bool          is_pub;
    /* Phase 24 DROP-08 (Plan 24-01): nocopy modifier on object declaration.
     * True when source is `nocopy object T { ... }`. Default false via
     * arena-zalloc. Plan 24-02 typecheck arm emits IRON_ERR_COPY_OF_NOCOPY_TYPE
     * (286) at every copy site (assignment, param-pass-by-value, return) when
     * the source type has is_nocopy=true. */
    bool          is_threadsafe;
    bool          is_nocopy;
    /* `//iron:align=N` above the object: every instance's alignment. */
    uint16_t      align;
    /* On a patch: how many interfaces its `impl` list named, kept after the
     * list is merged into the target (which sets implements_count to 0);
     * implements_names still holds them. The visibility check of an
     * interface named in an `impl` list reads where it was written (#842). */
    int           patch_implements_count;
    Iron_Span     missing_init_at; /* strict E0264 whose example needs resolved field types */
    /* IRON_HINT_BORROW / IRON_HINT_NOBORROW above the object: the default
     * for the methods and blocks declared in its body. */
    uint8_t       hints;
    /* Checked capabilities of the blocks the compiler runs for a value of
     * the type (`drop`, `copy`, `hash`, `equals`, of it and of what its
     * fields hold), as the effects pass inferred them: for the stub. */
    uint8_t       block_caps;
    bool          block_caps_known;
    /* Where each name of the `impl` list was written, and how many there
     * are. The merge of patch conformance appends names to the target's
     * implements_names past own_implements_count; those have no span here
     * (the patch holds it). */
    Iron_Span    *implements_spans;
    int           own_implements_count;
    bool is_generic_instance; /* Materialized from a template, not a source declaration. */
} Iron_ObjectDecl;

typedef struct Iron_InterfaceDecl {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_INTERFACE_DECL */
    const char   *name;
    Iron_Node   **method_sigs;
    int           method_count;
    bool          is_threadsafe;
    /* `pub interface`: visible from the package's other files (#842). */
    bool          is_pub;
    /* Phase 3 NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
} Iron_InterfaceDecl;

typedef struct Iron_EnumDecl {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_ENUM_DECL */
    const char   *name;
    Iron_Node   **variants;
    int           variant_count;
    bool          has_payloads;       /* true if any variant has payload_count > 0 */
    Iron_Node   **generic_params;     /* NULL for non-generic enums */
    int           generic_param_count; /* 0 for non-generic enums */
    /* NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
    /* True when the enum was declared `pub enum E {...}`. Default false.
     * Resolver propagates onto Iron_Symbol.is_pub for both the enum and
     * its variants. */
    bool          is_pub;
} Iron_EnumDecl;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;  /* IRON_NODE_FUNC_DECL */
    const char        *name;
    Iron_Node        **params;
    int                param_count;
    Iron_Node         *return_type;  /* NULL if void */
    Iron_Node         *body;         /* Iron_Block; NULL for extern funcs */
    bool               is_private;
    /* Phase 93 VIS-01/02: true when the function was declared with the
     * top-level `pub` modifier. Default false (top-level decls are private
     * by default in v3.2). Resolver propagates onto Iron_Symbol.is_pub for
     * the cross-module visibility check (E0320). Plan 93-01 introduces
     * this field; Plan 93-03 reads it at the resolver. */
    bool               is_pub;
    bool               is_extern;      /* true for extern func declarations */
    const char        *extern_c_name;  /* C function name, e.g. "InitWindow"; NULL for non-extern */
    Iron_Node        **generic_params;
    int                generic_param_count;
    struct Iron_Type  *resolved_return_type;  /* set by type checker */
    struct Iron_Type **resolved_param_types;  /* set by type checker (extern func FFI) */
    bool               is_fusible;            /* Phase 49: @fusible annotation */
    /* Phase 87 IFACE-01: tier modifiers on interface method signatures. These
     * fields are populated ONLY for Iron_FuncDecl nodes stored inside an
     * Iron_InterfaceDecl.method_sigs array (i.e. interface sigs). Top-level
     * function declarations keep both bits false (Phase 84 already rejects
     * readonly/pure on top-level funcs via E0245). The has_default_body
     * invariant is encoded by body != NULL on an interface sig — no separate
     * flag. Defaults false at every allocation site. */
    bool               is_readonly;
    bool               is_pure;
    /* Phase 3 NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char        *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
    /* Mark functions that take the address of local storage after type checking. */
    bool               takes_local_addr;
    /* `test "name" { ... }`: a parameterless function the test build runs
     * (`ironc build --test`); other builds drop it after checking. */
    bool               is_test;
    const char        *test_name;
    uint8_t            target_features;
    uint8_t            multiversion;
    uint8_t            hints;     /* IRON_HINT_* from `//iron:` directives */
    /* `static func` in an interface body: a function of the implementing
     * type, called as `T.f(args)` (no receiver). */
    bool               is_static;
    /* A hash of the declaration's tokens, set by the parser: kinds and
     * texts, comments and layout left out. 0 when the parser could not tell
     * which tokens are the declaration's. The borrow checker's result cache
     * keys on it (analyzer/borrow_cache.h). */
    uint64_t           token_hash;
    /* What its text says, and which of the declarations of that text it is
     * (parser/decl_text.h). NULL unless the parser was asked. */
    struct Iron_DeclText *text;
    int                text_part;
    uint8_t            reuse;     /* for analyzer/check_reuse.c */
    /* A standard library function the program cannot reach: its body was
     * set aside for this analysis and `body` is an empty block
     * (analyzer/stdlib_reach.h). Its facts must never be read. */
    bool               body_elided;
    /* Checked capabilities (analyzer/caps.h): what the function may do,
     * as the effects pass inferred it (caps_known), for the stub writer. */
    uint8_t            caps;
    bool               caps_known;
    /* The body as it was written, kept by iron_match_value_lower before it
     * rewrites a value match in `body`. The printer prints this one: a
     * generic instance and a library stub are parsed again from the printed
     * text, where the rewritten statements would no longer say what they
     * are. NULL when the body held no value match. Not a child: no walk or
     * clone descends into it. */
    Iron_Node         *source_body;
    bool is_generic_instance; /* Materialized from a template, not a source declaration. */
} Iron_FuncDecl;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;  /* IRON_NODE_METHOD_DECL */
    const char        *type_name;
    const char        *method_name;
    Iron_Node        **params;
    int                param_count;
    Iron_Node         *return_type;  /* NULL if void */
    Iron_Node         *body;
    bool               is_private;
    /* Phase 93 VIS-01/04: true when this method was declared with the
     * `pub` modifier. For in-block members, only valid when the enclosing
     * object is `pub` (Plan 93-02 enforces this). Default false. */
    bool               is_pub;
    Iron_Node        **generic_params;
    int                generic_param_count;
    struct Iron_Type  *resolved_return_type;  /* set by type checker */
    struct Iron_Symbol *owner_sym;             /* set by resolver: the owning type */
    bool               is_array_extension;    /* true for func [T].method(...) */
    const char        *elem_type_name;        /* generic element type param name, e.g. "T" */
    bool               is_fusible;            /* Phase 49: @fusible annotation */
    /* v2.1: true when the method was declared with the new receiver syntax
     * `func (r: Type) method(...)`. In that case, `params[0]` is the
     * receiver (parser desugaring), `self` is NOT auto-prepended by
     * hir_lower, and the receiver is visible in the body under the
     * declared name. False for the classic `func Type.method(...)`
     * form where hir_lower prepends an implicit self. */
    bool               is_receiver_form;
    /* Phase 83 ACCESS-03/04: true when this MethodDecl was synthesized by
     * the parser as an accessor (getter or setter) for a `pub val`/`pub var`
     * field. Plan 83-02 flips it on while synthesizing accessor methods;
     * Phase 84 MUTTIER reads it to retrofit the getter as `readonly`.
     * Default false on every construction site; Plan 83-01 only threads
     * the default, no writer yet. */
    bool               is_synth_accessor;
    /* Phase 84 MUTTIER-01/02: true when this method was declared with the
     * `readonly` modifier in an object block (or retrofitted onto a synth
     * accessor getter). Defaults false. Plan 84-02 reads this bit to
     * reject self-field writes (E0238) and mutating-method calls (E0239)
     * from readonly contexts. Mutual exclusion with is_pure is enforced
     * at parse time via IRON_ERR_TIER_MODIFIER_PLACEMENT. */
    bool               is_readonly;
    /* Phase 84 MUTTIER-03: true when declared with `pure`. Defaults false.
     * Plan 84-02 reads it to reject I/O (E0240), mutable globals (E0241),
     * non-pure calls (E0242), param writes (E0243), and self-writes (E0244).
     * Synth getters are retrofitted is_readonly=true AND is_pure=true in
     * iron_parse_object_decl. Synth setters keep both false. */
    bool               is_pure;
    /* Phase 85 INIT-03/07: true when this MethodDecl is an init declaration
     * (anonymous or named). Plan 85-02 reads it to gate definite-assignment
     * analysis, reject `self.init(...)` delegation (INIT-14), reject return
     * values (INIT-11), and enforce the "no methods before full assignment"
     * rule (INIT-09). Defaults false at every construction site. */
    bool               is_init;
    bool               is_implicit_init; /* fieldless object without a written init */
    /* Phase 85 INIT-08: named-init identifier for call-site dispatch. NULL
     * for non-init methods AND for anonymous init. Anonymous init dispatch
     * lives on Type(args); named dispatch on Type.<init_name>(args). When
     * is_init is true and init_name is NULL, method_name == "init"; when
     * is_init is true and init_name != NULL, method_name == init_name so
     * the symbol-table lookup for `Type.<init_name>` hits naturally. */
    const char        *init_name;
    /* NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char        *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
    /* True when this method was produced by flattening an in-patch
     * method (`pub patch object T { pub func ... }`). Set in
     * iron_parse_patch_decl; defaults false everywhere else (in-block on
     * a regular object, receiver-form, array-extension). The .iron-stub
     * generator reads this bit to suppress patch-sourced methods even
     * when a non-patch `pub object T` exists in the same source file
     * (regular object's methods survive, patch's don't). */
    bool               is_patch_member;
    /* An interface default body copied into an implementor
     * (iface_defaults.c): it acts as the implementor's own method. */
    bool               is_iface_default;
    /* Phase 24 DROP-01/06 (Plan 24-01): flag drop/copy blocks.
     * is_drop  true when the source token was `drop { ... }`.
     * is_copy  true when the source token was `copy { ... }`.
     * Both default false via arena-zalloc; mutually exclusive. */
    bool               is_drop;
    bool               is_copy;
    /* Mark functions that take the address of local storage after type checking. */
    bool               takes_local_addr;
    uint8_t            hints;     /* IRON_HINT_* from `//iron:` directives */
    /* `static func` in an object, patch or interface default body: no
     * receiver. is_receiver_form is true (it was declared in a body) but
     * params[] holds only the declared parameters, there is no `self`. */
    bool               is_static;
    uint64_t           token_hash;   /* as Iron_FuncDecl.token_hash */
    struct Iron_DeclText *text;      /* as Iron_FuncDecl.text */
    int                text_part;
    uint8_t            reuse;
    bool               body_elided;  /* as Iron_FuncDecl.body_elided */
    uint8_t            caps;         /* as Iron_FuncDecl.caps */
    bool               caps_known;
    /* The body as it was written, kept by iron_match_value_lower before it
     * rewrites a value match in `body`. The printer prints this one: a
     * generic instance and a library stub are parsed again from the printed
     * text, where the rewritten statements would no longer say what they
     * are. NULL when the body held no value match. Not a child: no walk or
     * clone descends into it. */
    Iron_Node         *source_body;
    bool is_generic_instance; /* Materialized from a template, not a source declaration. */
} Iron_MethodDecl;

/* What follows the type's name in the name of the function a `copy` block is
 * lowered to. An object may also have a method named `copy`, whose function
 * is `<type>_copy` (#2276): the space keeps the two apart, since no name of
 * a program has one. (A method named `drop` is refused, E0237.) */
#define IRON_COPY_BLOCK_SUFFIX "_copy block"

/* Number of leading entries of md->params that are the receiver: 1 for a
 * method declared in a body (`self`) or in receiver form, 0 for the
 * standalone `func Type.m()` form and for a `static func`. */
static inline int iron_method_recv_count(const Iron_MethodDecl *md) {
    return (md && md->is_receiver_form && !md->is_static) ? 1 : 0;
}

/* ── Helper node types ───────────────────────────────────────────────────── */

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_PARAM */
    const char   *name;
    Iron_Node    *type_ann;  /* NULL if inferred */
    /* Set by the type checker when it resolves type_ann for a function or
     * method signature. Lowering uses it instead of re-resolving the
     * annotation with its own, less complete resolver. */
    struct Iron_Type *resolved_type;
    bool          is_var;
    /* Phase 79 MUT-01: true when this param is a receiver-binding declared
     * with the `mut` prefix (`func (mut t: Timer) update(...)`). Always
     * false for non-receiver params — the parser rejects `mut` on regular
     * parameters per REQUIREMENTS.md Out-of-Scope table. Phase 79 stops at
     * the AST level (this field's presence + correct population); Phase 80
     * adds resolver/typechecker enforcement.
     *
     * Field name locked by CONTEXT.md Decisions section; mirrors the
     * existing `bool is_mutable` pattern on capture entries at line 19. */
    bool          is_mut_receiver;
    /* Mutating a binding or passing it to a var parameter requires mutable storage. */
    bool          requires_mutable;
    /* Set by the type checker on a lambda's parameters. A lambda cannot
     * have a `var` parameter (E0395), so the advice to add `var` to a
     * read-only parameter does not apply to these. */
    bool          of_lambda;
} Iron_Param;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_FIELD */
    const char   *name;
    Iron_Node    *type_ann;
    bool          is_var;
    /* Phase 83 ACCESS-02: true when the field was declared with the `pub`
     * modifier inside an `object X { ... }` body. Plan 83-02 reads this bit
     * to decide whether to synthesize accessor methods. Default false;
     * Phase 88 BREAK may flip the default to public-by-default. */
    bool          is_pub;
    /* Phase 3 NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
    /* Set by the type checker: the field's resolved type. Struct emission
     * uses it for annotations the name alone cannot spell (Box[T],
     * weak rc T). NULL until type checking. */
    struct Iron_Type *resolved_type;
    /* Phase 24 DROP-06 (Plan 24-02): resolved Iron_Type* for this field,
     * cached by compute_has_user_copy_transitive / check_method_decl during
     * the analyzer pass so codegen can read field types without TypeCtx.
     * Default NULL (arena-zalloc); populated on first resolver access. */
    struct Iron_Type *field_type_cached;
    uint16_t          align;   /* `//iron:align=N` on the field; 0 = none */
    bool is_threadsafe;
} Iron_Field;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_ENUM_VARIANT */
    const char   *name;
    bool          has_explicit_value;  /* true when variant has = N */
    int           explicit_value;      /* only valid when has_explicit_value */
    Iron_Node   **payload_type_anns;   /* array of IRON_NODE_TYPE_ANNOTATION nodes; NULL if plain */
    int           payload_count;       /* 0 for plain variants */
    bool         *payload_is_boxed;    /* [payload_count]; true if field is recursive (auto-boxed) */
    /* Phase 3 NAV-14: documentation text (see Iron_Directive); NULL if none. */
    const char   *doc_comment;
    Iron_Directive *directives;       /* see Iron_Directive */
    int             directive_count;
} Iron_EnumVariant;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_TYPE_ANNOTATION */
    const char   *name;
    bool          is_nullable;
    Iron_Node   **generic_args;
    int           generic_arg_count;
    bool          is_array;
    Iron_Node    *array_size;  /* NULL if dynamic/no size */
    /* Phase 33: function type annotations — func(T, U) -> R */
    bool          is_threadsafe;
    bool          is_func;
    Iron_Node   **func_params;      /* array of Iron_TypeAnnotation* for param types */
    int           func_param_count;
    Iron_Node    *func_return;      /* required on a parsed function type */
    /* Phase 48: layout annotations for array types [T, layout: soa/aos] [T, unordered] */
    uint16_t      storage_align;    /* requested alignment for list elements */
    int           layout_hint;      /* 0 = none, 1 = soa, 2 = aos */
    bool          is_unordered;     /* true if [T, unordered] */
    /* Phase 23 VEC-01: true when source is `[T; <=N]` bounded-vector form.
     * Propagated to Iron_Type.array.is_bounded by resolve_type_annotation. */
    bool          bounded;
    /* Phase 59 01d: tuple type annotation — (T0, T1, ...) */
    bool          is_tuple;
    Iron_Node   **tuple_elems;      /* array of Iron_TypeAnnotation* for element types */
    int           tuple_elem_count;
    /* Phase 87-02 SELF-01/02: true when the type annotation is literally the
     * identifier "Self" in return-type position of a method or interface sig.
     * Set by iron_parse_type_annotation when ann->name == "Self". The
     * typechecker resolves is_self_type to the enclosing ObjectDecl type via
     * TypeCtx.enclosing_type_name, or emits E0259 if used outside a
     * method/interface context. Defaults false at every allocation site. */
    bool          is_self_type;
    bool          is_pointer;
    Iron_Node    *pointer_pointee;
    bool          is_unchecked;
    /* Phase 27 POL-08 (Plan 27-02): `weak rc T` type annotation marker.
     * is_weak_rc=true wraps weak_rc_inner; resolve_type_annotation lowers
     * this to IRON_TYPE_WEAK_RC(inner). Default-zero via arena-zalloc. */
    bool          is_weak_rc;
    Iron_Node    *weak_rc_inner;
    /* `rc T`: is_rc=true wraps rc_inner; lowers to IRON_TYPE_RC(inner). */
    bool          is_rc;
    Iron_Node    *rc_inner;
    /* `[E]` whose element is not a plain type name (`[rc T]`, `[[Int]]`,
     * `[*T]`): the element's own annotation. `name` is then NULL. */
    Iron_Node    *array_elem_ann;
    /* `f.type` in a type position inside a reflected-field loop. */
    const char   *reflected_field;
    struct Iron_Type *simd_type;  /* resolved vector shape for HIR lowering */
    /* Written after `->` as the result of a function, method, lambda,
     * interface method or function type: where a bare `Void` is allowed. */
    bool          is_result;
    /* Cloned from the body of a reflection loop (see Iron_Ident). An
     * annotation substituted for `f.type` is the field's own and is not
     * marked. */
    bool               in_reflection_body;
} Iron_TypeAnnotation;

#define IRON_LAYOUT_HINT_NONE 0
#define IRON_LAYOUT_HINT_SOA  1
#define IRON_LAYOUT_HINT_AOS  2

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;            /* IRON_NODE_PATTERN */
    const char   *enum_name;       /* "Shape" in Shape.Circle(r) */
    const char   *variant_name;    /* "Circle" */
    const char  **binding_names;   /* stb_ds array; NULL entries = wildcard _ */
    Iron_Node   **nested_patterns; /* stb_ds array; NULL entries = simple binding */
    int           binding_count;
    /* The resolver diagnosed an interface used as an enum qualifier.
     * Check the rest of the arm as written without the qualifier. */
    bool          interface_qualifier;
} Iron_Pattern;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;           /* IRON_NODE_ENUM_CONSTRUCT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    const char        *enum_name;      /* "Shape" */
    const char        *variant_name;   /* "Circle" */
    Iron_Node        **args;           /* argument expressions; NULL for plain variants */
    int                arg_count;
    /* Unused by enum constructs; keeps the node large enough for the
     * resolver's in-place rewrite into an Iron_MethodCallExpr (which grew
     * the fields below and the two flags) when `Type.method(args)` was
     * parsed as an enum construct. */
    bool               reserved_flags[2];
    /* Written by the compiler as the starting value of a field that
     * Fields[T]() builds, as Iron_Ident's: not a use of the enum's name by
     * the file of the interface. */
    bool               stands_for_self;
    /* Cloned from the body of a reflection loop, as Iron_Ident's: the
     * resolver passes it on to the identifier it builds when the name is
     * not an enum (#1707). Sits in padding: the size stays that of
     * Iron_MethodCallExpr. */
    bool               in_reflection_body;
    Iron_Node        **reserved_generic_args;
    int                reserved_generic_arg_count;
} Iron_EnumConstruct;

/* ── Statements ──────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;  /* IRON_NODE_VAL_DECL */
    const char        *name;       /* single-name path; ignored when binding_count > 0 */
    Iron_Node         *type_ann;   /* NULL if inferred */
    Iron_Node         *init;
    struct Iron_Type  *declared_type;  /* set by type checker */
    /* Phase 59 01d: tuple destructure bindings — val (a, b, ...) = init.
     * binding_count == 0 means the single-name `name` field is authoritative.
     * NULL entries in binding_names[] mean wildcard (`_`). */
    const char       **binding_names;
    int                binding_count;
    /* Documentation and directives are populated for top-level bindings;
     * local bindings leave these empty. See Iron_Directive. */
    const char        *doc_comment;
    Iron_Directive    *directives;
    int                directive_count;
    uint16_t           align;   /* `//iron:align=N` on the binding; 0 = none */
    /* A top-level binding (a global), and whether it was declared `pub`:
     * globals are private to their file unless pub (#547). */
    bool               is_global;
    bool               is_pub;
} Iron_ValDecl;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;  /* IRON_NODE_VAR_DECL */
    const char        *name;
    Iron_Node         *type_ann;  /* NULL if inferred */
    Iron_Node         *init;
    struct Iron_Type  *declared_type;  /* set by type checker */
    /* Mutating a binding or passing it to a var parameter requires mutable storage. */
    bool               requires_mutable;
    /* Set by compile-time reflection when this local is a Fields[T]
     * construction target. Such a binding must stay mutable even if a
     * particular expansion writes no field. */
    bool               is_reflection_builder;
    /* Set by capture analysis: a closure captures this var, so it lives in
     * a counted cell the closure env shares (#210). */
    bool               is_boxed;
    /* Documentation and directives are populated for top-level bindings;
     * local bindings leave these empty. See Iron_Directive. */
    const char        *doc_comment;
    Iron_Directive    *directives;
    int                directive_count;
    uint16_t           align;   /* `//iron:align=N` on the binding; 0 = none */
    /* A top-level binding (a global), and whether it was declared `pub`. */
    bool               is_global;
    bool               is_pub;
    /* Made by iron_match_value_lower (manual 4.7.1): the binding that
     * receives the value of a `match`. It has no initializer; each arm
     * assigns it once (Iron_AssignStmt.match_arm_value) and, without a
     * type annotation, the first arm that gives a value gives its type. */
    bool               match_result;
    /* With match_result: the binding was written `val name = match ...`
     * and is immutable once the match has run. */
    bool               match_val;
    /* With match_result: an arm was rejected (E0397) and stores nothing,
     * so the binding is not reported as possibly unset as well. */
    bool               match_arm_error;
    /* With match_result: an arm leaves with `break` or `continue`. A type
     * with a destructor is given only by a match whose arms give the value
     * or leave the function (E0327, #2245). */
    bool               match_arm_leaves_loop;
} Iron_VarDecl;

/* What the type checker proved about the operand that can make an operation
 * stop the program: a divisor that is not zero, a shift count that is not
 * negative, an index inside an array of fixed size. A node checked more
 * than once is SAFE only when every check proved it. Read by
 * `--report-panics` (analyzer/may.h); the code generated does not depend
 * on it. */
typedef enum {
    IRON_OPERAND_UNCHECKED = 0,  /* no such operand, or never looked at */
    IRON_OPERAND_SAFE,
    IRON_OPERAND_MAY_STOP,
} Iron_OperandProof;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_ASSIGN */
    Iron_Node    *target;
    Iron_Node    *value;
    Iron_OpKind   op;  /* ASSIGN, PLUS_ASSIGN, etc. */
    /* The value of an arm of a value `match`, stored in the binding that
     * receives it (Iron_VarDecl.match_result): an initialization, not a
     * reassignment. */
    bool          match_arm_value;
    unsigned char operand_proof;  /* `x /= n`, `x <<= n`: see Iron_OperandProof */
} Iron_AssignStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_RETURN */
    Iron_Node    *value;  /* NULL if bare return */
    /* The value of an arm of `return match ...` (match_value.c), not a
     * `return` the program wrote. */
    bool          match_arm_value;
} Iron_ReturnStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;        /* IRON_NODE_IF */
    Iron_Node    *condition;
    Iron_Node    *body;
    Iron_Node   **elif_conds;  /* stb_ds array */
    Iron_Node   **elif_bodies; /* stb_ds array */
    int           elif_count;
    Iron_Node    *else_body;   /* NULL if no else */
    bool          is_comptime; /* selected by the reflection expander */
} Iron_IfStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;      /* IRON_NODE_WHILE */
    Iron_Node    *condition;
    Iron_Node    *body;
} Iron_WhileStmt;

/* Phase 28 ARENA-02 (Plan 28-03): `in <arena_expr> { ... }` default-arena
 * block. Reuses IRON_TOK_IN (the same token the for-header consumes) — `arena`
 * is NOT a keyword. On entry the runtime pushes arena_expr onto the
 * thread-local active-arena stack (innermost wins, ARENA-11); on exit it pops.
 * The analyzer increments a lexical in_arena_block_depth across the body so
 * `rc`/`weak rc` allocations inside emit E0301 (ARENA-08). Codegen is Plan 04;
 * this struct is the front-end surface only. */
typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;      /* IRON_NODE_IN_ARENA */
    Iron_Node    *arena_expr; /* the arena expression after `in` */
    Iron_Node    *body;       /* IRON_NODE_BLOCK */
} Iron_InArenaBlock;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;        /* IRON_NODE_FOR */
    const char        *var_name;
    /* `for (k, v) in m`: the second binding; NULL for the one-variable form. */
    const char        *var_name2;
    Iron_Node         *iterable;
    Iron_Node         *body;
    bool               is_parallel;
    Iron_Node         *pool_expr;   /* NULL if default pool */
    Iron_CaptureEntry *pfor_captures;      /* set by capture analysis for parallel-for; NULL otherwise */
    int                pfor_capture_count; /* 0 for non-capturing pfor bodies */
    bool               is_comptime;        /* `comptime for ... in fields(T)` */
} Iron_ForStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;       /* IRON_NODE_MATCH */
    Iron_Node    *subject;
    Iron_Node   **cases;
    int           case_count;
    Iron_Node    *else_body;  /* NULL if no else */
    bool          is_comptime; /* subject and cases are type annotations */
} Iron_MatchStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;     /* IRON_NODE_MATCH_CASE */
    Iron_Node    *pattern;
    Iron_Node    *body;
} Iron_MatchCase;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_DEFER */
    Iron_Node    *expr;
} Iron_DeferStmt;

/* `break` / `continue`: kind is IRON_NODE_BREAK or IRON_NODE_CONTINUE. */
typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;
} Iron_LoopJumpStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_FREE */
    Iron_Node    *expr;
} Iron_FreeStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_LEAK */
    Iron_Node    *expr;
} Iron_LeakStmt;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;          /* IRON_NODE_SPAWN */
    const char        *name;
    Iron_Node         *pool_expr;     /* NULL if default */
    Iron_Node         *body;
    const char        *handle_name;  /* NULL if no handle */
    Iron_CaptureEntry *captures;      /* set by capture analysis; NULL before analysis */
    int                capture_count; /* 0 for non-capturing spawn blocks */
    struct Iron_Type  *result_type;   /* set by the type checker: the body's first return value */
    bool               surely_awaited; /* set by capture analysis: the block that starts it always awaits it */
} Iron_SpawnStmt;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_BLOCK */
    Iron_Node   **stmts;
    int           stmt_count;
} Iron_Block;

/* ── Expressions ─────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_INT_LIT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    const char        *value;
    /* Set by the type checker: the value is above the largest Int but fits
     * 64 bits unsigned, so the literal is valid only where it takes UInt64
     * or UInt (manual 1.4). */
    bool               exceeds_int;
} Iron_IntLit;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_FLOAT_LIT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    const char        *value;
} Iron_FloatLit;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_STRING_LIT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    const char        *value;
    size_t             len;    /* byte length of value, which may hold zero
                                * bytes (`\0`, #453); 0 means strlen(value) */
} Iron_StringLit;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;       /* IRON_NODE_INTERP_STRING */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node        **parts;      /* alternating string lit and expr */
    int                part_count;
} Iron_InterpString;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_BOOL_LIT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    bool               value;
} Iron_BoolLit;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_NULL_LIT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
} Iron_NullLit;

typedef struct {
    Iron_Span           span;
    Iron_NodeKind       kind;  /* IRON_NODE_IDENT */
    struct Iron_Type   *resolved_type;  /* set by type checker */
    const char         *name;
    struct Iron_Symbol *resolved_sym;   /* set by resolver; NULL = unresolved */
    const char         *constraint_name;  /* generic param constraint; NULL if unconstrained */
    /* The type checker resolved this use to an integer parameter. */
    bool                integer_value_arg;
    bool                integer_writeback_arg;
    /* Set by the type checker on a place given to a `var` parameter (an
     * identifier, a field access or an index): the call may write it. */
    bool                is_var_arg;
    /* Cloned from the body of a reflection loop (expand.c): the span is the
     * reflected field's, which may be in another file than the code. What
     * is visible is decided by the file of the enclosing function (#1539). */
    bool                in_reflection_body;
    /* Written by the compiler in place of `Self` in an interface default
     * copied into an implementor: the target of Fields[Self]() (expand.c)
     * or a `Self` the type checker replaced by the implementor's name. It
     * is not a use of the name by the interface's file, so the cross-file
     * private check skips it as it skips `Self` (#1594). The parser never
     * sets it and printing drops it, so a reparsed copy is checked again. */
    bool                stands_for_self;
    /* Column of constraint_name, which is on the line of span (0 if none). */
    uint32_t            constraint_col;
    /* Set by the type checker on the callee it writes for a method of the
     * prelude's Result (`r.is_ok()` becomes `__result_is_ok(r)`, #1868):
     * the method's name. The name is the library's own, so the private
     * check skips it, and the call is printed in its method form (an
     * instance of a generic is made from the printed template). */
    const char         *result_method;
    /* With result_method, on the callee of a checked integer conversion
     * (`n.to_int32()` becomes `__int_to_int32(Int(n))`, #2160): the first
     * argument is the receiver inside a conversion the checker wrote, and
     * the method form is printed with the receiver alone. */
    bool                recv_widened;
    /* With result_method "expect": the receiver is a temporary whose value
     * is never copied implicitly, and the value of its Ok moves out of it
     * (#2245). The call is lowered as that move, not as a call. */
    bool                result_moves;
    /* Set by the type checker on `self` where a field of it is named
     * (`self.x`) or a method is called on it (`self.m()`): not a use of the
     * object as a whole (E0249 in an `init`, #3241). */
    bool                names_part;
    /* Receiver written by inference for B.of(v) or B.init(v). */
    bool                inferred_init;
} Iron_Ident;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_BINARY */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *left;
    Iron_OpKind        op;
    Iron_Node         *right;
    /* Phase 96 STR-01: set true by typecheck when op == IRON_TOK_PLUS AND
     * both operands resolve to IRON_TYPE_STRING. hir_lower reads this bit
     * to lower the binop as a runtime call to iron_string_concat instead
     * of an HIR ADD opcode. Default false at every parser allocation site
     * (parser.c:1357, where bin->kind = IRON_NODE_BINARY); explicit
     * assignment mirrors the Phase 93 is_pub explicit-assignment audit
     * convention so future maintainers can grep all init sites at once. */
    bool               is_string_concat;
    unsigned char      operand_proof;  /* see Iron_OperandProof */
} Iron_BinaryExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;     /* IRON_NODE_UNARY */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_OpKind        op;
    Iron_Node         *operand;
    const char        *address_reason; /* diagnostic context of an implicit address */
} Iron_UnaryExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;     /* IRON_NODE_CALL */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *callee;
    Iron_Node        **args;
    int                arg_count;
    /* A checked integer method rewritten into its standard library
     * function, or the widening of its receiver (#2370). */
    bool               is_integer_method;
    bool               is_primitive_cast; /* true when Float(x), Int(x), etc. */
    /* Set by typecheck.c when the callee is a runtime-backed stdlib
     * container (`Channel[Int](4)`, `Box(v)`, `Arena(n)`): the namespace
     * method call the rest of the pipeline already lowers. */
    Iron_Node         *desugared;
    /* Set by typecheck.c when a construction of a generic object without
     * written type arguments (`Gb(1)`) is pointed at the instance its
     * arguments inferred: the template's name as written. A later check
     * against an expected instance of the same template (an argument
     * typed before its method was known, then against the parameter)
     * redoes the inference from it (#1279). */
    Iron_Node         *generic_callee;
} Iron_CallExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;        /* IRON_NODE_METHOD_CALL */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *object;
    const char        *method;
    Iron_Node        **args;
    int                arg_count;
    /* Phase 20 PTR-06 (Plan 20-02a): set by typecheck.c when the receiver
     * `object` resolves to IRON_TYPE_PTR. HIR lowering (Plan 20-02b) reads
     * this bit to emit `iron_check_pointer_gen` + load before dispatching the
     * method against the pointee type. Default false (arena zero-init). */
    bool               is_auto_deref;
    /* Set by typecheck.c for `x.to_string()` on a numeric or Bool receiver
     * with no declared to_string method: lowered exactly like "{x}". */
    bool               is_builtin_to_string;
    /* Set by typecheck.c for `x.copy()` on an object that declares no
     * method named copy: an explicit duplicate (copy glue runs, list
     * fields are cloned, the user copy block runs). */
    bool               is_builtin_copy;
    /* Set by typecheck.c on the method call it synthesizes for a runtime
     * container constructor (`Channel[Int](4)` becomes `Channel.new(4)`
     * internally). User code spelling the `.new` form is rejected. */
    bool               is_ctor_desugar;
    /* Set by typecheck.c when the call is a compiler intrinsic
     * (analyzer/intrinsics.h: Iron_Intrinsic, 0 = none): a bit operation,
     * wide or overflow arithmetic, a bit cast, a branch hint or a view
     * operation, lowered by hir_to_lir.c without a function call. */
    uint16_t           intrinsic;
    /* Parsed from compiler-generated source (an interface default body
     * copied into an implementor): may use the generated-code forms such
     * as `T.__fields(...)` (#455). */
    bool               is_generated : 1;
    /* Set by typecheck.c on a generated `T.__fields(v1, ..., vn)`: built
     * from its field values in declaration order, without any init. */
    bool               is_memberwise : 1;
    bool               is_builtin_len : 1;  /* list or hash container length, without user code */
    bool               is_task_take : 1;  /* consumes a Task[T] ticket */
    /* The `to_string()` call typecheck.c writes for an interpolated `T?` of
     * an object (#451, #3686). The receiver is typed `T`, as a null check
     * would leave it, so every rule reads the call of a plain value; its
     * value is the `T?`. hir_lower.c gives "null" when there is none, and
     * the call runs only when there is one. */
    bool               receiver_is_optional : 1;
    /* `x.copy()` on a type that is copied implicitly (#1846): the value
     * itself, copied by whatever receives it as naming `x` would be. */
    bool               is_value_copy : 1;
    /* `x.take()` that moves the value of a local binding of a type that
     * is never copied implicitly (#1473), set by typecheck.c: the binding
     * ends until it is assigned again. A list, a map, a set and a task
     * handle keep their own take(). */
    bool               moves_binding : 1;
    /* With moves_binding, written by typecheck.c and never by a program
     * (#2245): the receiver is the one payload a match arm binds, the
     * subject of the match is a value nothing else owns, and this is the
     * value the arm gives. The payload moves out and the subject, which
     * then holds nothing, is not dropped. */
    bool               moves_payload : 1;
    /* With moves_payload: the receiver is instead the hidden binding of
     * a value match, read once: to initialize the binding the program
     * declared (`val x = match r { Ok(x) -> x ... }`), or in a position
     * that keeps the value (`xs.push(match k { ... })`, #2964). */
    bool               moves_match_result : 1;
    /* A take() of such a type that was reported (E0338): it moves
     * nothing, and no rule reads it as an unknown method. */
    bool               take_rejected : 1;
    /* The one `place.take()` in the body of the prelude's `__opt_take`
     * (#1473): the value of the optional its `var` parameter refers to
     * moves to the result and the place keeps null. A program's
     * `p.take()` on an optional field, element, `var` parameter or global
     * is the call of that function (typecheck.c), so every rule reads it
     * as a place given to a `var` parameter that the callee assigns. */
    bool               moves_place : 1;
    /* The standard library's `x.__moved()` in a generic body, which has to
     * hand on a T whether or not a T is copied implicitly: this take()
     * moves a value of any type out of a local binding. */
    bool               moves_any : 1;
    /* Set by iron_match_value_lower: a value match among the arguments runs
     * before this call's statement and may change the receiver. That keeps
     * program order only for a receiver the method uses where it lives, so
     * the type checker requires one (E0399). */
    bool               receiver_before_match : 1;
    /* `T.m(x, a)` on an instance method, set by typecheck.c: args[0] is the
     * receiver. It is the call `x.m(a)`, and the borrow checker reads it as
     * that one (iron_borrow_check_cached). */
    bool               receiver_is_arg : 1;
    /* Keep pointer-aligned fields after the compact flags above. Besides
     * saving tail padding, this preserves the resolver's checked in-place
     * rewrite from Iron_EnumConstruct as these nodes gain flags. */
    int                generic_arg_count;
    Iron_Node        **generic_args;
} Iron_MethodCallExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_FIELD_ACCESS */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *object;
    const char        *field;
    /* `value.(f)`: f names the active reflected field. */
    const char        *reflected_field;
    /* Phase 83-02 ACCESS-05: set to true by the typechecker when the matched
     * field on the object has is_pub=true. HIR reads this bit to lower the
     * access as a zero-arg method call on the synthesized getter instead of
     * emitting a direct field load. Default false at every construction
     * site; arena zero-init covers non-pub field accesses. */
    bool               is_pub_access;
    /* Phase 20 PTR-06 (Plan 20-02a): set by typecheck.c when the receiver
     * `object` resolves to IRON_TYPE_PTR (read side) OR when this field-access
     * is the LHS of an assignment whose receiver is *unchecked T (OQ-A write side).
     * HIR lowering (Plan 20-02b) reads this bit on read-side accesses to
     * emit `iron_check_pointer_gen` + field-load and on write-side LHS to
     * emit a deref-store. Default false (arena zero-init). */
    bool               is_auto_deref;
    /* Parsed from compiler-generated source (see Iron_MethodCallExpr):
     * may assign a `val` field of a local being built (#455). */
    bool               is_generated;
    /* A reflected field read x.(f), distinct from x.name in a copied default. */
    bool               via_reflection;
    /* The parser cannot distinguish `Enum.lowercase_variant` from a static
     * member access. The resolver uses this bit to reinterpret the node once
     * it knows that the receiver names an enum. */
    const char        *target_text; /* constant platform name when reading Target.arch or Target.os */
    int                simd_query; /* Positive = target query, negative = CPU feature bit. */
    bool               is_enum_candidate;
    bool               is_var_arg; /* given to a `var` parameter (see Iron_Ident) */
} Iron_FieldAccess;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_INDEX */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *object;
    Iron_Node         *index;
    /* `X[A, B]`: every bracketed expression when there is more than one
     * (index is the first). Only meaningful as the type arguments of a
     * generic construct or call, `Map[String, Int]()`; NULL / 0 for the
     * single-index form. */
    Iron_Node        **type_args;
    int                type_arg_count;
    bool               is_var_arg; /* given to a `var` parameter (see Iron_Ident) */
    unsigned char      operand_proof;  /* see Iron_OperandProof */
} Iron_IndexExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_SLICE */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *object;
    Iron_Node         *start;  /* NULL if omitted */
    Iron_Node         *end;    /* NULL if omitted */
} Iron_SliceExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;         /* IRON_NODE_LAMBDA */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node        **params;
    int                param_count;
    Iron_Node         *return_type;  /* NULL if inferred */
    Iron_Node         *body;
    Iron_CaptureEntry *captures;      /* set by capture analysis; NULL before analysis */
    int                capture_count; /* 0 for non-capturing lambdas */
} Iron_LambdaExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_HEAP */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *inner;
    bool               auto_free;  /* set by escape analyzer */
    bool               escapes;    /* set by escape analyzer */
    /* Phase 28 ARENA-02 (Plan 28-03): named-option list after `heap`.
     * `heap(in: arena_expr, allow_drop_skip: true) T(...)`. */
    Iron_Node         *arena_expr;      /* NULL = no `in:` (TLS active-arena default at lowering) */
    bool               allow_drop_skip; /* `allow_drop_skip: true` suppresses W0605 (ARENA-09) */
} Iron_HeapExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_RC */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *inner;
    /* `shared [..]`: the list literal as written, once the type checker
     * has wrapped `inner` into an `__RcList[T](literal)` construction. A
     * later check against an expected shared list type unwraps it, so the
     * literal takes the element type expected of it (#1256, #1257). */
    Iron_Node         *list_literal;
} Iron_RcExpr;

/* Phase 27 POL-08 (Plan 27-02): `weak rc null` constructor expression.
 * Produces a null weak rc — lowered by HIR to IRON_HIR_EXPR_WEAK_RC_NULL
 * and by emit_c to a literal NULL pointer in the weak slot. The inner
 * type is inferred from the variable annotation context (no inner-type
 * field here in Plan 27-02; future syntax `weak rc Foo:null` may add one). */
typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_WEAK_RC_NULL */
    struct Iron_Type  *resolved_type;  /* set by type checker — IRON_TYPE_WEAK_RC(inner) when context-typed */
    /* Phase 28 ARENA-08 (Plan 28-03): true when this node was produced by the
     * `weak rc <expr>` allocation form (NOT `weak rc null`). The parser cannot
     * know the lexical arena depth, so it defers: typecheck emits E0301 when
     * in_arena_block_depth>0, otherwise E0298 (the closed-policy rejection that
     * the parser used to emit directly for this form). false for true
     * `weak rc null`. */
    bool               is_alloc_form;
    Iron_Node         *alloc_inner;    /* the <expr> for is_alloc_form (recovery / span) */
} Iron_WeakRcNullExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;   /* IRON_NODE_COMPTIME */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *inner;
} Iron_ComptimeExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;       /* IRON_NODE_IS */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    Iron_Node         *expr;
    const char        *type_name;
    /* Set by the type checker for a type test (#179): the object or
     * interface type named by type_name. NULL for `is Null`. */
    struct Iron_Type  *target_type;
} Iron_IsExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;            /* IRON_NODE_AWAIT */
    struct Iron_Type  *resolved_type;   /* set by type checker */
    Iron_Node         *handle;
} Iron_AwaitExpr;

/* `match` where a value is expected. The parser makes it; the analyzer
 * never sees it: iron_match_value_lower rewrites it into the statement
 * match that assigns each arm's value (manual 4.7.1). */
typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;           /* IRON_NODE_MATCH_EXPR */
    struct Iron_Type  *resolved_type;
    Iron_Node         *match;          /* Iron_MatchStmt */
    /* Left in the tree by iron_match_value_lower with an error reported
     * (E0398). One the type checker meets without this was never offered
     * to the pass: it reports that itself. */
    bool               reported;
} Iron_MatchExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;           /* IRON_NODE_CONSTRUCT */
    struct Iron_Type  *resolved_type;  /* set by type checker */
    const char        *type_name;
    Iron_Node        **args;
    int                arg_count;
    Iron_Node        **generic_args;
    int                generic_arg_count;
    /* Set by typecheck.c when the constructed type is a runtime-backed
     * stdlib container (Channel, Mutex, RWLock, Box, Arena): the
     * equivalent method call the rest of the pipeline already lowers. */
    Iron_Node         *desugared;
} Iron_ConstructExpr;

typedef struct {
    Iron_Span          span;
    Iron_NodeKind      kind;          /* IRON_NODE_ARRAY_LIT */
    struct Iron_Type  *resolved_type; /* set by type checker */
    Iron_Node         *type_ann;      /* NULL if inferred */
    Iron_Node         *size;          /* NULL if dynamic */
    Iron_Node        **elements;
    int                element_count;
    /* Set by the type checker when the literal's type comes from its
     * context (`xs.push([])`, `val xs: [Shape] = [Sq(1), Dot()]`): later
     * re-checks keep it instead of re-inferring from the elements. */
    struct Iron_Type  *context_type;
} Iron_ArrayLit;

typedef struct {
    Iron_Span     span;
    Iron_NodeKind kind;  /* IRON_NODE_ERROR */
    /* Always NULL. An error node stands in for an expression, and passes
     * read `((Iron_ExprNode *)n)->resolved_type` from expressions; without
     * this slot that read ran past the node. */
    struct Iron_Type *resolved_type;
} Iron_ErrorNode;

/* The name of a binding iron_match_value_lower makes for a value match
 * used as an operand (`__match_N`): it is not written in the source, so
 * editors and messages do not show it. */
static inline bool iron_is_match_result_name(const char *name) {
    return name && name[0] == '_' && name[1] == '_' && name[2] == 'm' && name[3] == 'a' &&
           name[4] == 't' && name[5] == 'c' && name[6] == 'h' && name[7] == '_';
}

/* ── Visitor pattern ─────────────────────────────────────────────────────── */

typedef struct Iron_Visitor {
    void *ctx;
    /* Called before visiting children. Return true to recurse into children. */
    bool (*visit_node)(struct Iron_Visitor *v, Iron_Node *node);
    /* Called after visiting children. May be NULL. */
    void (*post_visit)(struct Iron_Visitor *v, Iron_Node *node);
} Iron_Visitor;

/* Visit the direct children in walk order. The callback may replace a
 * child through its slot. It decides whether to visit that child's own
 * children. Optional children that are absent are skipped. */
typedef void (*Iron_VisitSlot)(Iron_Node **slot, void *ctx);
void iron_ast_visit_children(Iron_Node *root, Iron_VisitSlot visit, void *ctx);

/* Walk the AST rooted at `root`, calling v->visit_node on each node.
 * If visit_node returns true, children are visited recursively.
 * After children, v->post_visit is called (if non-NULL). */
void iron_ast_walk(Iron_Node *root, Iron_Visitor *v);

/* Does the tree below `root` name the binding `sym`? An identifier that was
 * not resolved counts when it is spelled `name`. */
struct Iron_Symbol;
bool iron_ast_names_binding(Iron_Node *root, const struct Iron_Symbol *sym, const char *name);

/* True when a type annotation names `Self` anywhere (`Self`, `Self?`,
 * `[Self]`, `Map[String, Self]`, `func(Self) -> Int`, ...). */
/* A deep copy of `node` in `arena`: every node and node array below it is
 * new (shared subtrees stay shared within the copy), names, directives and
 * documentation are shared. Meant for a tree no pass has annotated yet:
 * the semantic fields are copied as they are, capture lists are dropped.
 * `generated`: mark the copy as compiler-generated code, as the parser does
 * with Iron_Parser.generated (the field accesses, method calls and enum
 * constructions it makes may use the generated-code forms, #455). */
Iron_Node *iron_ast_clone(Iron_Arena *arena, const Iron_Node *node, bool generated);

bool iron_type_ann_mentions_self(Iron_Node *n);

/* True when interface signature `sig` can be called through a value of the
 * interface type: not static, no parameter mentions `Self`, and the result
 * is either free of `Self` or exactly `Self` (boxed back into the
 * interface). Other signatures are only callable on a concrete type or a
 * constrained type parameter, and get no run-time dispatcher. */
bool iron_iface_sig_dispatchable(const Iron_FuncDecl *sig);

/* Return a human-readable name for the node kind. */
const char *iron_node_kind_str(Iron_NodeKind kind);

/* The documentation and directives of a node (see Iron_Directive). Returns
 * false, with *doc = NULL, *dirs = NULL and *count = 0, for a node kind
 * that carries none. Any out pointer may be NULL. */
bool iron_node_doc(const Iron_Node *n, const char **doc,
                   const Iron_Directive **dirs, int *count);

/* ── Expression prefix layout enforcement (PROT-01) ──────────────────────────
 * Each expression AST type must begin with {Iron_Span span; Iron_NodeKind kind;
 * struct Iron_Type *resolved_type;} in that exact order. The compile-time
 * asserts below lock this layout so that `Iron_ExprNode *` reads correctly
 * regardless of the concrete expression type, and so that any future expression
 * type is forced to adopt the prefix.
 *
 * If one of these asserts fires: either the new type is not an expression
 * (remove it from the list) or its fields need reordering to match the prefix.
 */
#define IRON_ASSERT_EXPR_PREFIX(T)                                              \
    _Static_assert(offsetof(T, span) == offsetof(Iron_ExprNode, span),          \
                   #T " must begin with Iron_Span span");                       \
    _Static_assert(offsetof(T, kind) == offsetof(Iron_ExprNode, kind),          \
                   #T " must have Iron_NodeKind kind after span");              \
    _Static_assert(offsetof(T, resolved_type) ==                                \
                       offsetof(Iron_ExprNode, resolved_type),                  \
                   #T " must have resolved_type after kind");                   \
    _Static_assert(sizeof(((T*)0)->span) == sizeof(Iron_Span),                  \
                   #T " span field size mismatch");                             \
    _Static_assert(sizeof(((T*)0)->kind) == sizeof(Iron_NodeKind),              \
                   #T " kind field size mismatch")

IRON_ASSERT_EXPR_PREFIX(Iron_IntLit);
IRON_ASSERT_EXPR_PREFIX(Iron_FloatLit);
IRON_ASSERT_EXPR_PREFIX(Iron_StringLit);
IRON_ASSERT_EXPR_PREFIX(Iron_InterpString);
IRON_ASSERT_EXPR_PREFIX(Iron_BoolLit);
IRON_ASSERT_EXPR_PREFIX(Iron_NullLit);
IRON_ASSERT_EXPR_PREFIX(Iron_Ident);
IRON_ASSERT_EXPR_PREFIX(Iron_BinaryExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_UnaryExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_CallExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_MethodCallExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_FieldAccess);
IRON_ASSERT_EXPR_PREFIX(Iron_IndexExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_SliceExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_LambdaExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_HeapExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_RcExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_WeakRcNullExpr);  /* Phase 27 POL-08 (Plan 27-02) */
IRON_ASSERT_EXPR_PREFIX(Iron_ComptimeExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_IsExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_AwaitExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_MatchExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_ConstructExpr);
IRON_ASSERT_EXPR_PREFIX(Iron_ArrayLit);
IRON_ASSERT_EXPR_PREFIX(Iron_EnumConstruct);

#undef IRON_ASSERT_EXPR_PREFIX

#endif /* IRON_AST_H */
