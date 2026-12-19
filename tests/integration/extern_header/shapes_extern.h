/* The extern funcs of an Iron program, written by `check --extern-header`.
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
 * `typedef struct IronExtern_Name Name;`, which this file completes.
 *
 * Not seen by these assertions: a field the C record has where the Iron
 * object has padding, and what a `void *` or a pointer to a scalar points
 * to. */
#ifndef IRON_EXTERN_HEADER_SHAPES_EXTERN_H
#define IRON_EXTERN_HEADER_SHAPES_EXTERN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "runtime/iron_runtime.h"

#ifdef __cplusplus
#error "this header is C (C11): include it in the C file that defines the extern funcs"
#endif

#ifndef IRON_EXTERN_RECORD
#define IRON_EXTERN_SIGNED 1
#define IRON_EXTERN_UNSIGNED 2
#define IRON_EXTERN_FLOATING 3
#define IRON_EXTERN_BOOL 4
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
#define IRON_EXTERN_PLACE(T, f) \
    _Static_assert(offsetof(T, f) == offsetof(struct IronExtern_##T, f), \
        "the field " #f " of the C type " #T " is not at the offset of the Iron field"); \
    _Static_assert(sizeof(((T *)0)->f) == sizeof(((struct IronExtern_##T *)0)->f), \
        "the field " #f " of the C type " #T " does not have the size of the Iron field")
/* A scalar: signed, unsigned, floating or bool, as the Iron field is. */
#define IRON_EXTERN_FIELD(T, f, kind) \
    IRON_EXTERN_PLACE(T, f); \
    _Static_assert(IRON_EXTERN_KIND(((T *)0)->f, (kind)) == (kind), \
        "the field " #f " of the C type " #T " is not " #kind " as the Iron field is")
/* A record, a String or a function value: the C field has the type F. */
#define IRON_EXTERN_FIELD_OF(T, f, F) \
    IRON_EXTERN_PLACE(T, f); \
    _Static_assert(_Generic((((T *)0)->f), F: 1, default: 0), \
        "the field " #f " of the C type " #T " is not a " #F " as the Iron field is")
/* An array of the size of a pointer is not one: its type is not the
 * type it has as a value. (Told apart by clang and gcc only.) */
#if defined(__clang__) || defined(__GNUC__)
#define IRON_EXTERN_NOT_ARRAY(x) \
    __builtin_types_compatible_p(__typeof__(x), __typeof__(0 ? (x) : (x)))
#else
#define IRON_EXTERN_NOT_ARRAY(x) 1
#endif
/* A pointer to the object F: the C field points to F, or to void. */
#define IRON_EXTERN_FIELD_TO(T, f, F) \
    IRON_EXTERN_PLACE(T, f); \
    _Static_assert(IRON_EXTERN_NOT_ARRAY(((T *)0)->f) && \
                   _Generic((((T *)0)->f), F *: 1, const F *: 1, volatile F *: 1, \
                            const volatile F *: 1, void *: 1, const void *: 1, \
                            volatile void *: 1, const volatile void *: 1, default: 0), \
        "the field " #f " of the C type " #T " is not a pointer to " #F " as the Iron field is")
/* Any other pointer: the C field is a pointer. A floating number or a
 * record there does not compile (`incompatible operand types`); an
 * integer of the size of a pointer, a handle, gets the compiler's
 * warning about a pointer and an integer and no error. */
#define IRON_EXTERN_FIELD_POINTER(T, f) \
    IRON_EXTERN_PLACE(T, f); \
    _Static_assert(IRON_EXTERN_NOT_ARRAY(((T *)0)->f) && \
                   sizeof(0 ? (((T *)0)->f) : (void *)0) == sizeof(void *), \
        "the field " #f " of the C type " #T " is not a pointer as the Iron field is")
#endif

struct IronExternPacking_SHAPES_EXTERN_H { char c; int64_t x; };
_Static_assert(offsetof(struct IronExternPacking_SHAPES_EXTERN_H, x) == _Alignof(int64_t),
    "this header is included while #pragma pack or -fpack-struct is in force: "
    "an Iron object has the natural layout, so restore the packing before the include");

/* object Path: no layout is asserted, because the field `points`: the type [Point] has no C declaration.
 * C code may hold a pointer to it and nothing more. When the C side
 * declares a type of this name itself, define IRON_EXTERN_HAVE_Path
 * before this file is included: nothing then checks that type. */
#ifndef IRON_EXTERN_HAVE_Path
typedef struct IronExternOpaque_Path Path;
#endif

/* object Grid: no layout is asserted, because the field `cells`: the type [Int32; 4] has no C declaration.
 * C code may hold a pointer to it and nothing more. When the C side
 * declares a type of this name itself, define IRON_EXTERN_HAVE_Grid
 * before this file is included: nothing then checks that type. */
#ifndef IRON_EXTERN_HAVE_Grid
typedef struct IronExternOpaque_Grid Grid;
#endif

/* object Named: no layout is asserted, because the field name `short` is not a name C can use.
 * C code may hold a pointer to it and nothing more. When the C side
 * declares a type of this name itself, define IRON_EXTERN_HAVE_Named
 * before this file is included: nothing then checks that type. */
#ifndef IRON_EXTERN_HAVE_Named
typedef struct IronExternOpaque_Named Named;
#endif

/* object Hooks */
struct IronExtern_Hooks {
    void *origin;
    void *path;
    Iron_Closure on_close;
    Iron_String label;
};
IRON_EXTERN_RECORD(Hooks);
IRON_EXTERN_FIELD_TO(Hooks, origin, Point);
IRON_EXTERN_FIELD_POINTER(Hooks, path);
IRON_EXTERN_FIELD_OF(Hooks, on_close, Iron_Closure);
IRON_EXTERN_FIELD_OF(Hooks, label, Iron_String);

/* object Point */
struct IronExtern_Point {
    double x;
    double y;
};
IRON_EXTERN_RECORD(Point);
IRON_EXTERN_FIELD(Point, x, IRON_EXTERN_FLOATING);
IRON_EXTERN_FIELD(Point, y, IRON_EXTERN_FLOATING);

/* object Order */
struct IronExtern_Order {
    void *first;
    int64_t id;
};
IRON_EXTERN_RECORD(Order);
IRON_EXTERN_FIELD_TO(Order, first, Leg);
IRON_EXTERN_FIELD(Order, id, IRON_EXTERN_SIGNED);

/* object Leg */
struct IronExtern_Leg {
    struct IronExtern_Order parent;
    int32_t quantity;
};
IRON_EXTERN_RECORD(Leg);
IRON_EXTERN_FIELD_OF(Leg, parent, Order);
IRON_EXTERN_FIELD(Leg, quantity, IRON_EXTERN_SIGNED);

/* object Session: no layout is asserted, because it has no field.
 * C code may hold a pointer to it and nothing more. When the C side
 * declares a type of this name itself, define IRON_EXTERN_HAVE_Session
 * before this file is included: nothing then checks that type. */
#ifndef IRON_EXTERN_HAVE_Session
typedef struct IronExternOpaque_Session Session;
#endif

/* extern func init_window(width: Int32, height: Int32, title: String) */
void InitWindow(int32_t _p0, int32_t _p1, const char *_p2);

/* extern func scalars(a: Int8, b: UInt16, c: UInt, d: Float32, e: Bool) -> UInt8 */
uint8_t scalars(int8_t _p0, uint16_t _p1, uint64_t _p2, float _p3, bool _p4);

/* extern func raw(p: *unchecked Int32, q: ?*unchecked Void, r: *unchecked Void) -> ?*unchecked Void */
void *raw(int32_t *_p0, void *_p1, void *_p2);

/* extern func maybeName(id: Int) -> String? */
const char *maybeName(int64_t _p0);

/* extern func pathLength(path: *unchecked Path) -> Float */
double pathLength(Path *_p0);

/* extern func pathCopy(path: Path) -> Int
 * No prototype is written, because of the parameter `path`: the object Path has no C layout here (the field `points`: the type [Point] has no C declaration). */

/* extern func pointSum(points: [Point]) -> Float
 * No prototype is written, because of the parameter `points`: the type [Point] has no C declaration. */

/* extern func gridOf(g: *unchecked Grid) -> Int */
int64_t gridOf(Grid *_p0);

/* extern func namedOf(n: *unchecked Named) -> Int */
int64_t namedOf(Named *_p0);

/* extern func hooksOpen(hooks: Hooks) -> Bool */
bool hooksOpen(Hooks _p0);

/* extern func listen(listener: Listener) -> Bool
 * No prototype is written, because of the parameter `listener`: the type Listener has no C declaration. */

/* extern func onPoint(handler: threadsafe func(Point, Int) -> Void) -> Bool */
bool onPoint(Iron_Closure _p0);

/* extern func onText(handler: threadsafe func(String, Int32) -> String, struct: Int) -> Bool */
/* The parameter `handler`: call its `fn` through this type, its `env` first. */
typedef Iron_String (*IronExtern_onText_handler)(void *env, Iron_String, int32_t);
bool onText(Iron_Closure _p0, int64_t _p1);

/* extern func submit(order: *unchecked Order, unix: Int, NULL: Int) -> Int */
int64_t submit(Order *_p0, int64_t _p1, int64_t _p2);

/* extern func sessionOpen() -> *unchecked Session */
Session *sessionOpen(void);

/* extern func InitWindow: the C function InitWindow is declared above; this declaration of it is not written. */

#endif /* IRON_EXTERN_HEADER_SHAPES_EXTERN_H */
