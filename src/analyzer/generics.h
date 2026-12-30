#ifndef IRON_ANALYZER_GENERICS_H
#define IRON_ANALYZER_GENERICS_H

/* User generics by monomorphisation.
 *
 * A generic function `func f[T](...)` or object `object C[T] { ... }` in
 * user code is a template. The type checker requests an instance for each
 * set of concrete type arguments it meets (explicit `f[Int](x)`,
 * `C[Int](x)`, a `C[Int]` annotation, or arguments inferred from a call).
 * After a type-check round, iron_generics_materialize clones each new
 * instance: the template is printed, renamed to a mangled name, its type
 * parameters replaced by the concrete types' source text, and the result
 * parsed and appended to the program. The analyzer then re-runs name
 * resolution and type checking so the instances are checked like
 * hand-written code, and finally drops the templates so no later pass
 * sees them.
 */

#include "parser/ast.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdbool.h>

/* Forget every instance. The table is per thread and its names and type
 * arguments live in the analysis arena: iron_analyze_with_mode calls this
 * at the start of an analysis and again when the analysis's arena is freed
 * (or iron_analysis_thread_release does). Anything that runs resolve and
 * typecheck itself, outside iron_analyze, calls it before each analysis
 * too: an entry left by an analysis whose arena was freed is read by the
 * next lookup. */
struct Iron_Scope;
void iron_generics_reset(void);

/* Is `decl` a user generic template (function, object, or a method of a
 * generic object)? Stdlib generics are compiler-handled and are not.
 * `index` holds the objects of the program's declarations
 * decls[0..decl_count), where the object of a method or patch is looked
 * up. */
struct Iron_ObjectIndex;
bool iron_generics_is_template(const struct Iron_ObjectIndex *index, Iron_Node *decl);

/* The mangled name of the instance of template `decl` (a FuncDecl or
 * ObjectDecl) for `args`, recording it if new. NULL when an argument has
 * no source spelling (error / unresolved types). */
const char *iron_generics_request(Iron_Node *decl, Iron_Type **args, int argc,
                                  Iron_Span site, Iron_Arena *arena);

/* The template an instance named `mangled` was made from, with its type
 * arguments (so `swap(p)` with `p: Pair[Int]` can bind T). NULL when the
 * name is not an instance. */
Iron_Node *iron_generics_instance_of(const char *mangled, Iron_Type ***out_args, int *out_argc);

/* Is `od` an instance the program made of a generic object of a library
 * that implements `iface`? The instance itself does not implement an
 * interface of the library (#1625): no value of the interface holds one. It
 * has the methods, so it satisfies a bound `[T: iface]`. */
bool iron_generics_library_implementor(const Iron_ObjectDecl *od, const char *iface);
/* Source spellings substituted into an instance, or NULL for a non-instance. */
const char *const *iron_generics_argument_texts(const char *mangled, int *count);
const char *iron_generics_prettify(const char *text, Iron_Arena *arena);

/* Clone every requested, not yet materialised instance into the program.
 * Returns the number of instances added. */
int iron_generics_materialize(Iron_Program *program, Iron_Arena *arena,
                              Iron_DiagList *diags);

/* Report the name of a generic function used as a value (E0202, #1936). Run
 * on the instances, after the templates are dropped. */
void iron_generics_check_values(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

/* Remove templates from the program (after the last type-check round). */
void iron_generics_drop_templates(Iron_Program *program, struct Iron_Scope *scope, Iron_Arena *arena);

#endif /* IRON_ANALYZER_GENERICS_H */
