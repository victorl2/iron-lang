#ifndef IRON_STDLIB_PRIVATE_H
#define IRON_STDLIB_PRIVATE_H

#include "diagnostics/diagnostics.h"

#include <stdbool.h>

/* What the standard library keeps to itself (manual 5.10, #1524, #1525).
 *
 * The library marks nothing `pub` and its declarations are exempt from
 * E0320. The names listed in stdlib_private.c are the first part of it
 * that is not: top-level helper functions, tables and `extern`
 * declarations, and the fields that hold a runtime handle. A program
 * that names one gets E0320; the library's own files use them freely.
 *
 * The list goes away when the library states its API with `pub` and the
 * exemption is removed. tests/integration/stdlib_private.py reads the
 * list from stdlib_private.c and checks it against the library sources. */

/* A top-level function, `extern` function or global binding of the
 * library that is private to it. */
bool iron_stdlib_private_decl(const char *name);

/* A field of a library object that is private to the library. */
bool iron_stdlib_private_field(const char *object, const char *field);

/* True when `object` has a field private to the library: its field-wise
 * constructor is private with it. */
bool iron_stdlib_private_object(const char *object);

/* True when `span` is in the library's own files. When the library was
 * prepended without file markers (a source path that cannot be quoted),
 * every span carries the user file's name and the library is the lines
 * before `user_start_line`, as in the resolver's carve-out. False when
 * neither is known (a unit test without the library). */
bool iron_stdlib_private_in_library(Iron_Span span, int user_start_line);

#endif
