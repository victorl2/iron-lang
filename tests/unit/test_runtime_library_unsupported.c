/* The real loader of iron_library_open off Windows (#1455): there is none,
 * and open says so by name without touching the slots' meaning. */
#include "runtime/iron_runtime.h"
#include <stdio.h>
#include <string.h>

typedef int (*Fn)(int);
static Fn g_fn;
static const Iron_LibraryExport g_exports[] = { IRON_LIBRARY_EXPORT("Fn", g_fn) };
static Iron_Library g_lib;

int main(void) {
    g_fn = (Fn)(void *)main;   /* open writes null before it fails */
    if (iron_library_open(&g_lib, "libvendor.so", g_exports, 1) != IRON_LIBRARY_UNSUPPORTED) return 1;
    if (strcmp(iron_library_error(&g_lib),
               "loading a library at run time is not supported on this platform") != 0) return 2;
    if (g_fn != NULL) return 3;
    if (iron_library_enter(&g_lib)) return 4;
    if (iron_library_close(&g_lib) != IRON_LIBRARY_NOT_OPEN) return 5;
    puts("ok");
    return 0;
}
