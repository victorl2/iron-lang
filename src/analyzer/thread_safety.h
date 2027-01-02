#ifndef IRON_THREAD_SAFETY_H
#define IRON_THREAD_SAFETY_H
#include "analyzer/scope.h"
#include "parser/ast.h"

typedef enum {
    IRON_THREAD_PART_NONE = 0,
    IRON_THREAD_PART_POINTER,   /* *T, *var T */
    IRON_THREAD_PART_VIEW,      /* View[T], ViewMut[T], Bytes */
    IRON_THREAD_PART_RC,        /* rc T */
    IRON_THREAD_PART_WEAK,      /* weak T */
    IRON_THREAD_PART_OPAQUE,    /* requires a checked promise */
    IRON_THREAD_PART_HIDDEN     /* a func or interface value that may hide state one thread owns */
} Iron_ThreadPartKind;

#define IRON_THREAD_PATH_MAX_FIELDS 6

/* The first part of a type that is not sendable, and the fields that lead
 * to it. */
typedef struct {
    Iron_ThreadPartKind         kind;
    const Iron_Type *type;
    const char      *fields[IRON_THREAD_PATH_MAX_FIELDS];
    const char      *writable_field;
    int              depth;
    /* IRON_THREAD_PART_HIDDEN: what a value of the type may hide. */
    const char      *hidden;
    /* The library type in it that keeps what its methods write in C. */
    const char      *native;
} Iron_ThreadPart;

/* What a function value or an interface value may hide (#1467). Its type
 * does not show what it holds; the program does: a `func` value is one of
 * the program's lambdas of that type, and an interface value an object of
 * a type that implements the interface. A lambda that captures a `var`, a
 * `heap` value, a pointer or a view (or a value that hides one of these)
 * shares that with every copy of the closure, with no lock; so does an
 * implementor that holds such a value in a field. A `func` type with such
 * a lambda, and an interface with such an implementor, is then not
 * thread-safe wherever a value of it crosses to another thread, unless
 * the type is written `threadsafe`, which is checked where the value is
 * made (5.3.1).
 *
 * The table is built for the thread rule (and its task facts) and is off
 * everywhere else. `arena` holds the texts of the reasons; NULL when only
 * the hash is wanted. */
void iron_thread_hidden_build(const Iron_Program *program, Iron_Arena *arena);
void iron_thread_hidden_free(void);
uint64_t iron_thread_hidden_hash(void);
bool iron_thread_may_hide(const Iron_Type *t);
bool iron_thread_holds_pointer(const Iron_Type *t, Iron_ThreadPart *out);


bool iron_sync_type(const Iron_Type *t);
bool iron_thread_written_by_value(const Iron_Type *t);
/* Is `inner` a lock, a channel, an atomic, an arena or a pool: what a
 * `shared` or `weak` handle may name on any thread (#1405)? */
bool iron_sync_handle_target(const Iron_Type *inner);
bool iron_thread_unsafe_type(const Iron_Type *type, bool allow_ro_ptr, bool require_proof, Iron_ThreadPart *out);
void iron_describe_thread_part(Iron_Arena *arena, const Iron_ThreadPart *p, char *buf, size_t n);
bool iron_thread_unsafe_value(const Iron_Node *value, bool require_proof, Iron_Arena *arena,
                              char *why, size_t size);
typedef struct Iron_ThreadSafetyCheck {
    struct Iron_ThreadSafetyCheck *next;
    const Iron_Node *value;
    const Iron_Field *field;
    const char *owner;
} Iron_ThreadSafetyCheck;

/* Does the object own a tensor, a module or something made of them, which
 * LibTorch keeps behind a number? Its type says nothing of who writes it:
 * each native entry does (borrow_tensors.h, #4184). */
bool iron_thread_native_decl(const Iron_ObjectDecl *od);
bool iron_thread_native_owner(const Iron_Type *t);
/* Is it an archive that is written to? It keeps the tensors it is given and
 * does not change them: a write of the archive is none of theirs. */
bool iron_thread_native_archive(const Iron_Type *t);

const Iron_Field *iron_thread_field(const Iron_FieldAccess *access, const char **owner);
const char *iron_thread_interface(const Iron_ObjectDecl *od, Iron_Scope *scope);
void iron_thread_check_declarations(Iron_Program *program, Iron_Scope *scope, Iron_Arena *arena,
                                    Iron_DiagList *diags);
void iron_thread_check_stores(Iron_Program *program, Iron_Arena *arena,
                                Iron_DiagList *diags);
/* The values listed in Iron_Program.thread_checks that begin inside
 * `span`: a run of Iron_Program.thread_sites, which is in source order.
 * Returns how many, and the first in `first`. A binary search: a function
 * that holds none costs a few comparisons. */
int iron_thread_sites_in(const Iron_Program *program, const Iron_Span *span,
                         const Iron_Node *const **first);
#endif
