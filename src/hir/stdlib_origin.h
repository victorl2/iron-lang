#ifndef IRON_HIR_STDLIB_ORIGIN_H
#define IRON_HIR_STDLIB_ORIGIN_H

#include <stdbool.h>
#include <stddef.h>

/* Which source files are stdlib wrappers.
 *
 * Stdlib .iron files declare runtime-implemented functions and methods with
 * an empty body (`readonly func sqrt(x: Float) -> Float {}`); lowering
 * treats those as extern stubs whose C body lives in the runtime. The same
 * shape written in user code is an ordinary empty function and must get a
 * real (empty) C body. The driver registers every stdlib file it prepends
 * under the path it writes into the `-- @file:` marker, which is the
 * filename the declarations' spans carry.
 *
 * When a stdlib file is prepended without a marker (its path cannot be
 * quoted), its declarations carry the user file's name, so origin is
 * unknown and every empty body is treated as a stub, as before.
 *
 * `.iron-stub` companion files of library packages are always stub files.
 * Pipelines that prepend no stdlib register nothing, so every empty body
 * they see is user code. The registry is per thread; iron_stdlib_prepend
 * resets it before registering a new prelude. */

void iron_stdlib_origin_reset(void);
void iron_stdlib_origin_add(const char *path);
void iron_stdlib_origin_mark_unknown(void);

/* An interface file emitted by a compiled Iron package. */
bool iron_origin_is_library_stub(const char *filename);

/* Is the program being analyzed a slice (analyzer/check_ifaces.h)? Each
 * `.iron-stub` file in it then stands for a file of the program itself, not
 * of a library: it says what its functions do in the whole program, and the
 * names in its lines are the program's. */
void iron_origin_set_slice(bool on);
bool iron_origin_in_slice(void);
/* `filename` is the stub of a library, and not of a file of a slice. */
bool iron_origin_is_other_library(const char *filename);
/* A file of the standard library itself. */
bool iron_origin_is_standard(const char *filename);

/* Two functions a library stub declares for its `//iron:changes` lines
 * (analyzer/borrow_stub.h), named with these prefixes and the package's
 * name: one whose parameters are the types the lines name, and one whose
 * own line is what the library's `drop` and `copy` blocks change. Neither
 * is called and no code is made for either. */
#define IRON_STUB_CHANGES_PREFIX "__iron_changes_"
#define IRON_STUB_CHANGES_TYPES  IRON_STUB_CHANGES_PREFIX "types_"
#define IRON_STUB_CHANGES_BLOCKS IRON_STUB_CHANGES_PREFIX "blocks_"
/* And one for each public global that holds a function that starts a task,
 * with the global's name. */
#define IRON_STUB_GLOBAL_CODE    IRON_STUB_CHANGES_PREFIX "code_"
/* `func_name` in the stub `filename` is one of them. */
bool iron_origin_is_stub_changes_types(const char *filename, const char *func_name);

/* The function a library stub declares for the library's initialization
 * (#1612): `func __iron_library_init_<package>() {}`. Nothing calls it by
 * that name. A program that uses the stub calls the archive's
 * `iron_library_init_<package>` before its own globals are initialized;
 * that runs the initializers of the library's globals, once. */
#define IRON_STUB_LIBRARY_INIT   "__iron_library_init_"
#define IRON_LIBRARY_INIT_C_NAME "iron_library_init_"
bool iron_origin_is_stub_library_init(const char *filename, const char *func_name);
/* The package's name as the word that ends those two names: its letters
 * and digits, `__` for `_`, and `_` with two hex digits for any other
 * byte (`my-lib` is `my_2dlib`). Two names never share a word, so the
 * libraries `a-b` and `a_b` can be used by one program (#1733). Written to
 * `buf` (of `n` bytes). */
void iron_origin_package_word(const char *package, char *buf, size_t n);

/* Whether a declaration from `filename` may carry `//iron:summary`: one of
 * a prepended stdlib file or of a library stub (#1132). Decided by the
 * registered origin, not by the name alone, so a user file named like a
 * stdlib one is user code. When a stdlib file was prepended without a
 * marker its declarations carry the user file's name and cannot be told
 * apart, so everything is accepted, as every empty body is a stub then. */
bool iron_origin_may_declare_summary(const char *filename);

/* True when a declaration from `filename` with an empty body is a runtime
 * stub rather than a user function. Used by lowering (no C body, no self
 * for methods) and by the missing-return check. */
bool iron_stdlib_origin_is_stub_file(const char *filename);

/* Whether `filename` is a prepended stdlib file: 1 yes, 0 no, -1 unknown
 * (nothing registered, or a stdlib file was prepended without a marker so
 * its declarations carry the user file's name). The resolver's visibility
 * carve-out falls back to its line threshold on -1. */
int iron_stdlib_origin_classify(const char *filename);
/* The files `-- @file:` markers named while lexing (iron's combined
 * package source names each package file so, empty files included):
 * import validation matches them. Cleared by iron_stdlib_origin_reset. */
void iron_source_marker_add(const char *path);
const char *iron_source_marker_get(int i);   /* NULL past the last */

/* The borrow format version a library stub states on its
 * `-- iron-stub-borrow: <n>` line, recorded while the stub is lexed. 0 when
 * `filename` stated none (a stub written before stamps existed, or any
 * other file). Cleared by iron_stdlib_origin_reset. */
void iron_stub_borrow_version_set(const char *filename, int version);
int iron_stub_borrow_version(const char *filename);

/* The version of the C interface between a library archive and the program
 * that links it: how an argument and a result are passed, how the functions
 * are named, and how a value of a type is laid out. Raise it by one whenever
 * one of these changes: tests/integration/stub_interface.sh fails then, and
 * says how to write its record again (#2824).
 *
 * A library's build writes it into the stub as `-- iron-stub-abi: <n>`, and
 * a program refuses a stub that states another one or none (E0404). */
#define IRON_LIBRARY_INTERFACE_VERSION 1

/* `filename` starts as the build of a library writes a stub. */
void iron_stub_generated_set(const char *filename);
void iron_stub_interface_version_set(const char *filename, int version);
/* The i-th stub that a library's build wrote, and the version it states (0:
 * none), or NULL past the last. */
const char *iron_stub_generated_get(int i, int *version);

#endif
