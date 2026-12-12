#ifndef IRON_SCOPE_H
#define IRON_SCOPE_H

#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include <stdbool.h>

/* Forward declare Iron_Node to avoid pulling in all of ast.h. */
struct Iron_Node;

/* ── Scope kind ──────────────────────────────────────────────────────────── */

typedef enum {
    IRON_SCOPE_GLOBAL,
    IRON_SCOPE_MODULE,
    IRON_SCOPE_FUNCTION,
    IRON_SCOPE_BLOCK
} Iron_ScopeKind;

/* ── Symbol kind ─────────────────────────────────────────────────────────── */

typedef enum {
    IRON_SYM_VARIABLE,
    IRON_SYM_FUNCTION,
    IRON_SYM_METHOD,
    IRON_SYM_TYPE,
    IRON_SYM_ENUM,
    IRON_SYM_ENUM_VARIANT,
    IRON_SYM_INTERFACE,
    IRON_SYM_PARAM,
    IRON_SYM_FIELD
} Iron_SymbolKind;

/* ── Symbol ──────────────────────────────────────────────────────────────── */

typedef struct Iron_Symbol {
    const char        *name;
    Iron_SymbolKind    sym_kind;
    Iron_Type         *type;        /* resolved type; NULL until type-checked */
    struct Iron_Node  *decl_node;   /* back-pointer to AST declaration node */
    Iron_Span          span;        /* declaration location */
    bool               is_mutable;  /* true for var, false for val */
    bool               is_private;
    /* Phase 93 VIS-02/03: true when the declaring AST node carried `pub` at
     * top level. Default false. Resolver populates from the Iron_FuncDecl /
     * Iron_ObjectDecl / Iron_EnumDecl is_pub field at collect_decl time.
     * Cross-module reference check (resolve.c IRON_NODE_IDENT arm) reads
     * this bit; stdlib carve-out treats stdlib decls as implicitly pub
     * regardless of the AST bit. */
    bool               is_pub;
    bool               is_extern;       /* true for extern func symbols */
    bool               is_leaked;       /* Phase 21 POL-05: set by leak-stmt pass;
                                         * consumed by Phase 31 DBG-05 lint */
    const char        *extern_c_name;   /* C-side function name for FFI calls */
    /* Declared by a standard library module that the program did not
     * import and that is there only because another module depends on it
     * (http under `import websocket`). The program cannot name it (manual
     * 5.9); the library can. Set by the resolver. */
    bool               is_unimported;
} Iron_Symbol;

/* ── stb_ds hash map entry ───────────────────────────────────────────────── */

typedef struct {
    char         *key;    /* stb_ds string key (strdup-managed) */
    Iron_Symbol  *value;
} Iron_SymbolEntry;

/* ── Scope ───────────────────────────────────────────────────────────────── */

typedef struct Iron_Scope {
    struct Iron_Scope  *parent;
    struct Iron_Scope  *stdlib_scope; /* on the program root, globals visible to the prelude */
    Iron_SymbolEntry   *symbols;    /* stb_ds string-keyed hash map */
    Iron_ScopeKind      kind;
    const char         *owner_name; /* for debugging: function/type name or NULL */
} Iron_Scope;

/* ── Public API ──────────────────────────────────────────────────────────── */

/* Create a new scope with the given parent (NULL for the root/global scope). */
Iron_Scope *iron_scope_create(Iron_Arena *a, Iron_Scope *parent, Iron_ScopeKind kind);

/* Look up a symbol by name, walking the parent chain, as the code that
 * owns the scope may name it: on the program root a declaration of a
 * standard library module the program did not import is not found
 * (Iron_Symbol.is_unimported). Returns NULL if not found. */
Iron_Symbol *iron_scope_lookup(Iron_Scope *s, const char *name);

/* The same without that rule, for the passes after checking, which look a
 * declaration up for itself and not on behalf of the code that names it. */
Iron_Symbol *iron_scope_lookup_any(Iron_Scope *s, const char *name);

/* Look up a symbol in the current scope only (does not walk parents).
 * Returns NULL if not found. */
Iron_Symbol *iron_scope_lookup_local(Iron_Scope *s, const char *name);

/* Define a symbol in the given scope.
 * Returns false (and does not insert) if the name is already defined in
 * this scope (duplicate detection). */
bool iron_scope_define(Iron_Scope *s, Iron_Arena *a, Iron_Symbol *sym);

/* Define a type, enum or interface name. An enum variant registered under
 * the same name earlier gives way: variants are written `Enum.Variant`, so
 * `enum V { Time(Int) }` must not claim the name of a later `object Time`.
 * Returns false for any other duplicate. */
bool iron_scope_define_type(Iron_Scope *s, Iron_Arena *a, Iron_Symbol *sym);

/* Allocate and initialize an Iron_Symbol. */
Iron_Symbol *iron_symbol_create(Iron_Arena *a,
                                 const char *name,
                                 Iron_SymbolKind kind,
                                 struct Iron_Node *decl,
                                 Iron_Span span);

#endif /* IRON_SCOPE_H */
