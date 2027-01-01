/* c_names.h -- the C name of an Iron type in the generated program.
 *
 * One function spells the C name of every type. The emitter declares each
 * type under it (emit_type_to_c), and lowering names the helpers of a list,
 * a table or a box after it (`Iron_List_<suffix>_push`,
 * `Iron_Box_<elem>_new`), so the two can no longer spell a type
 * differently: a type whose name is a reserved C identifier (`object I`,
 * emitted as Iron_Iron__id_49) named list helpers that did not exist
 * (#1283), as did a weak handle in a table (#1254).
 *
 * The functions only compute names: declaring the types is the emitter's
 * job. */

#ifndef IRON_LIR_C_NAMES_H
#define IRON_LIR_C_NAMES_H

#include "analyzer/types.h"
#include "lir/lir.h"
#include "util/arena.h"

/* The C type of `t`: "int64_t", "Iron_String", "Iron_List_Iron_P",
 * "Iron_Map_Iron_String_int64_t", "Iron_P*" for a `shared P`, ... An
 * object passed to or returned from an extern function of `mod` keeps its
 * own name (the C header declares it). */
const char *iron_c_type_name(const Iron_Type *t, const IronLIR_Module *mod,
                             Iron_Arena *arena);

/* The C type of `t` as part of an identifier. Two types with different glue
 * never share it, also when their C type is the same (#4151): spaces and
 * `*` become `_`, a `weak T` is prefixed weak_ (it has the C type of
 * `shared T` but releases differently), a lock or a channel names its value
 * (handle_Mutex_<T>; its C type is `Iron_Mutex *` for every T), and a type
 * whose own name ends in `_` is prefixed named_. The element part of the
 * name of every type and helper built over an element: spell it with this
 * function, never from the C type. */
const char *iron_c_type_escaped(const Iron_Type *t, const IronLIR_Module *mod,
                                Iron_Arena *arena);

/* The names of the types built over an element type, as iron_c_type_name
 * spells them: a dynamic list of `elem` (Iron_List_<elem>, a split list
 * Iron_SplitList_<Iface> for an interface, Iron_List_rc_<T> for shared
 * handles), a bounded vector of `n` elements, `elem?`, Box[elem], and the
 * hash table of a Map[key, value] or, with no value, a Set[key]. */
const char *iron_c_list_name(const Iron_Type *elem, const IronLIR_Module *mod,
                             Iron_Arena *arena);
const char *iron_c_bvec_name(const Iron_Type *elem, int n, const IronLIR_Module *mod,
                             Iron_Arena *arena);
const char *iron_c_optional_name(const Iron_Type *inner, const IronLIR_Module *mod,
                                 Iron_Arena *arena);
const char *iron_c_box_name(const Iron_Type *elem, const IronLIR_Module *mod,
                            Iron_Arena *arena);
const char *iron_c_table_name(const Iron_Type *key, const Iron_Type *value,
                              const IronLIR_Module *mod, Iron_Arena *arena);
/* View[elem] / ViewMut[elem]: one struct for both. */
const char *iron_c_view_name(const Iron_Type *elem, const IronLIR_Module *mod,
                             Iron_Arena *arena);
/* A user object by name: Iron_<name> (a reserved C identifier encoded),
 * or the name itself for an object of an extern function's signature. */
const char *iron_c_object_name(const char *name, const IronLIR_Module *mod,
                               Iron_Arena *arena);

/* The name of a list of `elem` after its `Iron_List_` prefix, or its
 * `Iron_SplitList_` prefix for a list of an interface: the list helpers
 * are `Iron_List_<suffix>_<method>`. */
const char *iron_c_list_suffix(const Iron_Type *elem, const IronLIR_Module *mod,
                               Iron_Arena *arena);

#endif /* IRON_LIR_C_NAMES_H */
