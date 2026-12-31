#ifndef IRON_METHOD_INDEX_H
#define IRON_METHOD_INDEX_H

/* Methods of a declaration list by type and method name.
 *
 * Passes that look up a method call's target by name used to scan every
 * declaration for each call, which is quadratic in the size of a program
 * that imports a large module (the ml operator layer declares thousands of
 * methods). The index answers the same questions from a hash lookup.
 *
 * Every list it returns keeps declaration order, so a caller that walks a
 * list with the conditions of its old scan finds the same declaration the
 * scan found. Only method declarations with a type name and a method name
 * are indexed, and object declarations for their patch target and their
 * impl list. A `copy` or `drop` block is in the list of its type and not
 * under the name: a call `x.copy()` never means the block. */

#include "parser/ast.h"

typedef struct Iron_MethodIndex Iron_MethodIndex;

/* Index the declarations decls[0..count). */
Iron_MethodIndex *iron_method_index_new(Iron_Node **decls, int count);

/* Bring the index up to date with decls[0..count): declarations appended
 * since the last call are added; a shorter list is indexed again. */
void iron_method_index_sync(Iron_MethodIndex *index, Iron_Node **decls, int count);

/* The first declaration of type_name.method_name, or NULL; *count (when
 * not NULL) receives how many declarations have that name. */
Iron_MethodDecl *iron_method_index_find(const Iron_MethodIndex *index, const char *type_name,
                                        const char *method_name, int *count);

/* The declarations of type_name.method_name, in declaration order. */
Iron_MethodDecl **iron_method_index_methods(const Iron_MethodIndex *index, const char *type_name,
                                            const char *method_name, int *count);

/* Every method declaration of type_name, in declaration order. */
Iron_MethodDecl **iron_method_index_type_methods(const Iron_MethodIndex *index,
                                                 const char *type_name, int *count);

/* The inits (anonymous and named) of type_name, in declaration order. */
Iron_MethodDecl **iron_method_index_inits(const Iron_MethodIndex *index, const char *type_name,
                                          int *count);

/* The `patch object` declarations whose target is target (the target type
 * name, or the name when there is none), in declaration order. */
Iron_ObjectDecl **iron_method_index_patches(const Iron_MethodIndex *index, const char *target,
                                            int *count);

/* The object declarations (patches included) whose impl list names
 * iface_name, each once, in declaration order. */
Iron_ObjectDecl **iron_method_index_implementors(const Iron_MethodIndex *index,
                                                 const char *iface_name, int *count);

/* Can a call of the method method_name, which the interface iface_name
 * declares with no tier, change the value it is called on? The program is
 * compiled whole, so every implementor is known: it can when some
 * implementation of the method is neither `readonly` nor `pure`, or when
 * there is none to go by. E0235 and the thread rule both ask this. */
bool iron_method_index_iface_may_mutate(const Iron_MethodIndex *index, const char *iface_name,
                                        const char *method_name);

void iron_method_index_free(Iron_MethodIndex *index);

/* Object declarations by name, for the passes that need the object a
 * method or patch belongs to and not the methods (cheaper to build than a
 * method index: only object declarations are added). */
typedef struct Iron_ObjectIndex Iron_ObjectIndex;

/* Index the object declarations of decls[0..count). */
Iron_ObjectIndex *iron_object_index_new(Iron_Node **decls, int count);

/* Bring the index up to date with decls[0..count), as
 * iron_method_index_sync does. */
void iron_object_index_sync(Iron_ObjectIndex *index, Iron_Node **decls, int count);

/* The first object declaration named name that is not a `patch object`,
 * or NULL. */
Iron_ObjectDecl *iron_object_index_find(const Iron_ObjectIndex *index, const char *name);

void iron_object_index_free(Iron_ObjectIndex *index);

#endif
