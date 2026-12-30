/* caps.h — checked capabilities (#1131).
 *
 * What a function may do beyond computing: the capability set the effects
 * pass (effects.c) infers for every function and method over the call
 * graph, in the same fixed point as the purity tiers. The initializer of
 * a global, which runs before `main`, is one more function there: it has
 * the package's bound (#3264). A function, an
 * object (its methods) or a package claims a bound with `//iron:caps` or
 * the `caps` key of iron.toml; a function whose inferred capabilities
 * exceed its bound is an error that names the call adding the capability
 * (E0384). Manual section 5.11.
 *
 * A function without an Iron body cannot be inferred: the standard library
 * and a library stub declare its capabilities with the same hint, and a
 * program's own `extern func` has all of them. */
#ifndef IRON_CAPS_H
#define IRON_CAPS_H

#include "parser/ast.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    IRON_CAP_IO     = 1u << 0,  /* files, standard streams, the process environment, devices */
    IRON_CAP_NET    = 1u << 1,  /* sockets and the protocols over them */
    IRON_CAP_SPAWN  = 1u << 2,  /* starts a thread or a task */
    IRON_CAP_TIME   = 1u << 3,  /* reads a clock or sleeps */
    IRON_CAP_RANDOM = 1u << 4,  /* draws random numbers */
    IRON_CAP_FFI    = 1u << 5,  /* calls a program's own foreign function */
    IRON_CAP_PANIC  = 1u << 6,  /* may stop the program on purpose */
} Iron_Cap;

#define IRON_CAP_COUNT 7
#define IRON_CAP_ALL   ((uint8_t)((1u << IRON_CAP_COUNT) - 1u))

/* `io`, `net`, ... for bit index 0 .. IRON_CAP_COUNT-1. */
const char *iron_cap_name(int index);

/* Parses a capability list: `none`, `all`, or names separated by spaces or
 * commas. On failure returns false and points `bad` at the first word that
 * is not a capability (or at the text when it is empty or mixes `none` with
 * names), with its length in `bad_len`. */
bool iron_caps_parse(const char *text, uint8_t *out, const char **bad, size_t *bad_len);

/* The list of the `//iron:caps` line above the declaration; false when it has
 * none, or one that is malformed (which the effects pass reports). */
bool iron_caps_stated(const Iron_Node *decl, uint8_t *caps);

/* `none`, or the names in a fixed order separated by spaces. */
const char *iron_caps_text(uint8_t caps, char *buf, size_t size);

/* ── The package default ─────────────────────────────────────────────────
 * Per thread, like the borrow-check configuration: `--caps=<list>` (iron
 * writes it from the `caps` key of iron.toml) and path rules
 * `--caps-path=<prefix>=<list>`, which iron writes for vendored packages
 * and for the package's tests. `all` claims nothing. */
void iron_caps_config_reset(void);
void iron_caps_config_set_default(uint8_t caps);
bool iron_caps_config_set_default_text(const char *text);
bool iron_caps_config_add_path_arg(const char *arg);

/* The bound that holds for code in `filename` before hints: false when
 * there is none (the standard library, a library stub, no default). */
bool iron_caps_bound_for_file(const char *filename, uint8_t *bound);
/* The program's own bound, without the path rules for source files. */
bool iron_caps_default_bound(uint8_t *bound);

/* ── Limits on vendored libraries ────────────────────────────────────────
 * `--caps-limit=vendor/<name>/=<list>`, which iron writes from the
 * [vendor.NAME] tables of the program's iron.toml (#3275): a ceiling on
 * every function of the library, whatever its own iron.toml and its hints
 * say. */
bool iron_caps_config_add_limit_arg(const char *arg);
bool iron_caps_has_limits(void);

/* The limit that holds for the code in `filename`, and the name of the
 * library (valid until the configuration is reset); false when there is
 * none. */
bool iron_caps_limit_for_file(const char *filename, uint8_t *limit, const char **library);

/* Is `filename` a source of a vendored library? iron names the files of a
 * package from its root, so those under `vendor/`. */
bool iron_caps_file_is_vendored(const char *filename);

/* ── Results ────────────────────────────────────────────────────────────── */

/* Where a capability comes from: the call (or `spawn`) in the function's
 * own body that adds it. */
typedef struct {
    const char *what;  /* the callee as written in the report, `spawn` */
    uint32_t    line;
} Iron_CapVia;

typedef struct {
    const Iron_Node *decl;
    const char      *name;
    const char      *file;
    uint32_t         line;
    uint8_t          caps;
    uint8_t          bound;
    bool             has_bound;
    uint8_t          limit;           /* of a vendored library, set by the program */
    bool             has_limit;
    bool             is_initializer;  /* `name` is a global: its initializer */
    Iron_CapVia      via[IRON_CAP_COUNT];
} Iron_CapsFunc;

typedef struct Iron_CapsResult {
    /* The functions of the package and of vendored code, and the
     * initializers of their globals that have a capability. */
    Iron_CapsFunc *funcs;
    int            count;
} Iron_CapsResult;

/* `--report-caps`: one line per entry of the result with its capabilities, then the totals; `json` for the JSON form. */
void iron_caps_report(const Iron_CapsResult *result, FILE *out, bool json);

#endif /* IRON_CAPS_H */
