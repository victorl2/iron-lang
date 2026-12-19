/* The extern funcs of shapes.iron, written by `check --extern-header`.
 * Do not edit: write it again when a declaration changes.
 *
 * Include it in the C file that defines these functions, after the header
 * of the foreign library. The C compiler then refuses a function whose
 * definition does not match its `extern func`, and a record whose size,
 * alignment or fields do not match the Iron object of the same name.
 *
 * Each object below must be a C type of the same name before this file is
 * included, with fields of the same names. For a record the library
 * declares under another name, write `typedef LibraryName Name;`. For a
 * record only the Iron program declares, write
 * `typedef struct IronExtern_Name Name;`, which this file completes. */
#ifndef IRON_EXTERN_HEADER_SHAPES_EXTERN_H
#define IRON_EXTERN_HEADER_SHAPES_EXTERN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "runtime/iron_runtime.h"

#ifndef IRON_EXTERN_RECORD
#define IRON_EXTERN_SIGNED 1
#define IRON_EXTERN_UNSIGNED 2
#define IRON_EXTERN_FLOATING 3
#define IRON_EXTERN_BOOL 4
#define IRON_EXTERN_ANY 0
/* `char` is whichever of the two the platform makes it. */
#define IRON_EXTERN_KIND(x, want) _Generic((x), \
    signed char: 1, short: 1, int: 1, long: 1, long long: 1, \
    unsigned char: 2, unsigned short: 2, unsigned int: 2, unsigned long: 2, \
    unsigned long long: 2, char: ((want) == 1 || (want) == 2 ? (want) : -1), \
    float: 3, double: 3, _Bool: 4, default: -1)
#define IRON_EXTERN_RECORD(T) \
    _Static_assert(sizeof(T) == sizeof(struct IronExtern_##T), \
        "the C type " #T " does not have the size of the Iron object " #T); \
    _Static_assert(_Alignof(T) == _Alignof(struct IronExtern_##T), \
        "the C type " #T " does not have the alignment of the Iron object " #T)
#define IRON_EXTERN_FIELD(T, f, kind) \
    _Static_assert(offsetof(T, f) == offsetof(struct IronExtern_##T, f), \
        "the field " #f " of the C type " #T " is not at the offset of the Iron field"); \
    _Static_assert(sizeof(((T *)0)->f) == sizeof(((struct IronExtern_##T *)0)->f), \
        "the field " #f " of the C type " #T " does not have the size of the Iron field"); \
    _Static_assert((kind) == IRON_EXTERN_ANY || \
                   IRON_EXTERN_KIND(((T *)0)->f, (kind)) == (kind), \
        "the field " #f " of the C type " #T " is not " #kind " as the Iron field is")
#endif

/* object Path: no layout is asserted, because the field `points`: the type [Point] has no C declaration.
 * C code may hold a pointer to it and nothing more. */
typedef struct IronExternOpaque_Path Path;

/* object Grid: no layout is asserted, because the field `cells`: the type [Int32; 4] has no C declaration.
 * C code may hold a pointer to it and nothing more. */
typedef struct IronExternOpaque_Grid Grid;

/* object Named: no layout is asserted, because the field name `short` is not a name C can use.
 * C code may hold a pointer to it and nothing more. */
typedef struct IronExternOpaque_Named Named;

/* object Point */
struct IronExtern_Point {
    double x;
    double y;
};
IRON_EXTERN_RECORD(Point);
IRON_EXTERN_FIELD(Point, x, IRON_EXTERN_FLOATING);
IRON_EXTERN_FIELD(Point, y, IRON_EXTERN_FLOATING);

/* object Hooks */
struct IronExtern_Hooks {
    void *origin;
    Iron_Closure on_close;
    Iron_String label;
};
IRON_EXTERN_RECORD(Hooks);
IRON_EXTERN_FIELD(Hooks, origin, IRON_EXTERN_ANY);
IRON_EXTERN_FIELD(Hooks, on_close, IRON_EXTERN_ANY);
IRON_EXTERN_FIELD(Hooks, label, IRON_EXTERN_ANY);

/* extern func init_window */
void InitWindow(int32_t width, int32_t height, const char *title);

/* extern func scalars */
uint8_t scalars(int8_t a, uint16_t b, uint64_t c, float d, bool e);

/* extern func raw */
void *raw(int32_t *p, void *q, void *r);

/* extern func maybeName */
const char *maybeName(int64_t id);

/* extern func pathLength */
double pathLength(Path *path);

/* extern func pathCopy: no prototype is written, because of the parameter `path`: the object Path has no C layout here (the field `points`: the type [Point] has no C declaration). */

/* extern func pointSum: no prototype is written, because of the parameter `points`: the type [Point] has no C declaration. */

/* extern func gridOf */
int64_t gridOf(Grid *g);

/* extern func namedOf */
int64_t namedOf(Named *n);

/* extern func hooksOpen */
bool hooksOpen(Hooks hooks);

/* extern func listen: no prototype is written, because of the parameter `listener`: the type Listener has no C declaration. */

/* extern func onPoint */
bool onPoint(Iron_Closure handler);

/* extern func onText */
/* threadsafe func(String, Int32) -> String: call `handler.fn` through this type, `handler.env` first. */
typedef Iron_String (*IronExtern_onText_handler)(void *env, Iron_String, int32_t);
bool onText(Iron_Closure handler, int64_t _p1);

#endif /* IRON_EXTERN_HEADER_SHAPES_EXTERN_H */
