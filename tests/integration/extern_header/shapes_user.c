/* shapes_user.c: the C side of shapes.iron, enough of it to show that the
 * header compiles where some declarations have no C form. */
#include "runtime/iron_runtime.h"

typedef struct { double x, y; } Point;
typedef struct { Point *origin; Iron_Closure on_close; Iron_String label; } Hooks;

#include "shapes_extern.h"

/* An object without a C layout is a type C can only point to. */
double pathLength(Path *path) { return path ? 1.0 : 0.0; }
