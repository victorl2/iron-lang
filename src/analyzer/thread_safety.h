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
    IRON_THREAD_PART_OPAQUE     /* requires a checked promise */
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
} Iron_ThreadPart;


bool iron_sync_type(const Iron_Type *t);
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
const Iron_Field *iron_thread_field(const Iron_FieldAccess *access, const char **owner);
const char *iron_thread_interface(const Iron_ObjectDecl *od, Iron_Scope *scope);
void iron_thread_check_declarations(Iron_Program *program, Iron_Scope *scope, Iron_Arena *arena,
                                    Iron_DiagList *diags);
void iron_thread_check_stores(Iron_Program *program, Iron_Arena *arena,
                                Iron_DiagList *diags);
#endif
