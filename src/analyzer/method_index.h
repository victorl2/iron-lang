#ifndef IRON_METHOD_INDEX_H
#define IRON_METHOD_INDEX_H

/* Methods of a declaration list by type and method name.
 *
 * Passes that look up a method call's target by name used to scan every
 * declaration for each call, which is quadratic in the size of a program
 * that imports a large module (the ml operator layer declares thousands of
 * methods). The index answers the same question in constant time: the
 * first matching declaration in declaration order, and how many match. */

#include "parser/ast.h"

typedef struct Iron_MethodIndex Iron_MethodIndex;

/* Index the method declarations among decls[0..count). */
Iron_MethodIndex *iron_method_index_new(Iron_Node **decls, int count);

/* The first declaration of type_name.method_name, or NULL; *count (when
 * not NULL) receives how many declarations have that name. */
Iron_MethodDecl *iron_method_index_find(const Iron_MethodIndex *index, const char *type_name,
                                        const char *method_name, int *count);

void iron_method_index_free(Iron_MethodIndex *index);

#endif
