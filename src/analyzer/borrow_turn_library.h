/* borrow_turn_library.h: what a function of the library that only calculates gives for
 * values that are known (#4263). `Math.sin(Float(i)) < 2.0` and `"{i}abc".contains("abc")`
 * have one answer in each turn of a parallel `for`, and borrow_turn_run.c takes it from here. */
#ifndef IRON_BORROW_TURN_LIBRARY_H
#define IRON_BORROW_TURN_LIBRARY_H

#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    IRON_LIBRARY_NOTHING,   /* not known, or the program ends there */
    IRON_LIBRARY_NUMBER,    /* `n`, of an `Int` or a `Bool` */
    IRON_LIBRARY_REAL,      /* `real`; `rough`: another C library may give one next to it */
    IRON_LIBRARY_TEXT,      /* `text`, which has no zero byte and only ASCII characters */
    IRON_LIBRARY_LIST       /* `parts`, all of them such texts; only given back */
} Iron_LibraryKind;

typedef struct {
    Iron_LibraryKind is;
    long long        n;
    double           real;
    bool             rough;
    const char      *text;
    const char     **parts;   /* arena */
    int              count;
} Iron_LibraryValue;

/* `Math.name(args)`. */
Iron_LibraryValue iron_turn_math(const char *name, const Iron_LibraryValue *args, int argc);

/* What `String._parse_status()` says after `of._parse_int()`: 0 for a number, or why it is none. */
long long iron_turn_parse_status(const char *of);

/* `of.name(args)`, a method of String whose body is native. What is longer than `most`
 * bytes is not known. */
Iron_LibraryValue iron_turn_text(const char *name, const char *of, const Iron_LibraryValue *args, int argc, int most, Iron_Arena *arena);

/* How a `Float` is printed (iron_fmt.c), or a `Float32`; false: that is not told. `buf`: 32 bytes. */
bool iron_turn_real_text(double d, bool is_f32, char *buf, size_t size);

/* `of.to_float_or(or_else)`: `or_else` where the text is no number, and nothing where that is not
 * known. */
Iron_LibraryValue iron_turn_to_real(const char *of, const Iron_LibraryValue *or_else);

#endif /* IRON_BORROW_TURN_LIBRARY_H */
