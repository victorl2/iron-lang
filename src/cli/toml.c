#include "cli/toml.h"

#include "util/os.h"   /* dirname(): operates on a mutable copy */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

/* ── Minimal iron.toml parser ────────────────────────────────────────────── */
/*
 * Supports only the fields used by Iron:
 *   [package]    (or [project] for backward compat)
 *     name        = "my_game"
 *     version     = "0.1.0"
 *     entry       = "src/main.iron"  (kept for compat, ignored by iron)
 *     type        = "bin"            (or "lib")
 *     description = "A cool project"
 *
 * [dependencies] is not supported: Iron has no package manager. The table
 * is still recognised so the iron CLI can explain how to vendor instead.
 *
 * Comments: # to end of line.
 * String values: "quoted" or bare words.
 * Inline tables: { key = "value", key2 = "value2" }
 * Not a full TOML parser — just what we need.
 */

/* ── Helper: trim leading and trailing whitespace in-place ───────────────── */

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)*(end - 1))) end--;
    *end = '\0';
    return s;
}

/* ── Helper: strip inline comment (everything from # onwards) ───────────── */

static void strip_comment(char *s) {
    bool in_quote = false;
    for (char *p = s; *p; p++) {
        if (in_quote && *p == '\\' && p[1]) {
            p++;                      /* an escaped character, \" included */
        } else if (*p == '"') {
            in_quote = !in_quote;
        } else if (*p == '#' && !in_quote) {
            *p = '\0';
            break;
        }
    }
}

/* ── Helper: extract string value from   key = "value"  or  key = bare ──── */
/*
 * A quoted value is a TOML basic string: the escapes \" \\ \t \n and \r
 * are decoded, and nothing but whitespace may follow the closing quote.
 * On a malformed quoted value, returns NULL and points *err at the reason.
 */
static char *extract_value_err(const char *raw, const char **err) {
    /* raw points to the value portion (after '='), already stripped */
    const char *v = raw;
    *err = NULL;
    while (*v && isspace((unsigned char)*v)) v++;
    if (*v == '"') {
        v++;
        char *result = (char *)malloc(strlen(v) + 1);
        if (!result) return NULL;
        size_t n = 0;
        for (;;) {
            if (*v == '\0') { free(result); *err = "unterminated string"; return NULL; }
            if (*v == '"') break;
            if (*v == '\\') {
                char c = v[1];
                char out = c == '"' ? '"' : c == '\\' ? '\\' : c == 't' ? '\t' :
                           c == 'n' ? '\n' : c == 'r' ? '\r' : 0;
                if (!out) { free(result); *err = "unsupported escape in string"; return NULL; }
                result[n++] = out;
                v += 2;
                continue;
            }
            if ((unsigned char)*v < 0x20 && *v != '\t') {
                free(result); *err = "control character in string"; return NULL;
            }
            result[n++] = *v++;
        }
        result[n] = '\0';
        v++;   /* closing quote */
        while (*v && isspace((unsigned char)*v)) v++;
        if (*v) { free(result); *err = "unexpected text after the closing quote"; return NULL; }
        return result;
    } else {
        /* Bare word */
        size_t len = strlen(v);
        if (len == 0) return NULL;
        char *result = (char *)malloc(len + 1);
        if (!result) return NULL;
        memcpy(result, v, len);
        result[len] = '\0';
        return result;
    }
}

static char *extract_value(const char *raw) {
    const char *err;
    return extract_value_err(raw, &err);
}

/* A `caps` value: `none`, `all`, or capability names separated by spaces or
 * commas (the list analyzer/caps.c reads). */
static bool caps_list_valid(const char *v) {
    static const char *const k_words[] = { "io", "net", "spawn", "time", "random", "ffi",
                                           "panic", "all", NULL };
    bool none = false, named = false;
    const char *p = v ? v : "";
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *w = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ',') p++;
        size_t n = (size_t)(p - w);
        bool known = false;
        for (int i = 0; k_words[i]; i++)
            if (strlen(k_words[i]) == n && memcmp(w, k_words[i], n) == 0) known = true;
        if (known) named = true;
        else if (n == 4 && memcmp(w, "none", 4) == 0) none = true;
        else return false;
    }
    return none != named;
}

/* ── Helper: Levenshtein distance, to suggest what a wrong name meant ───── */
/*
 * Naive single-row rolling DP.  Input strings are bounded by line length
 * (< 1024) so a 66-element stack array is sufficient given the 64-char cap.
 * Returns INT_MAX if either string exceeds 64 characters (unreasonable for
 * a name).  Characters are compared case-sensitively; TOML section
 * headers are case-sensitive ([Web] ≠ [web]).
 */
static int levenshtein(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la > 64 || lb > 64) return INT_MAX;

    /* v0[j] = edit distance between a[0..i-1] and b[0..j-1] */
    int v0[66];
    int v1[66];

    /* Initialize: distance from empty string to b[0..j] */
    for (size_t j = 0; j <= lb; j++) v0[j] = (int)j;

    for (size_t i = 0; i < la; i++) {
        v1[0] = (int)(i + 1);
        for (size_t j = 0; j < lb; j++) {
            int del_cost  = v0[j + 1] + 1;
            int ins_cost  = v1[j]     + 1;
            int sub_cost  = v0[j] + (a[i] != b[j] ? 1 : 0);
            int best = del_cost < ins_cost ? del_cost : ins_cost;
            v1[j + 1] = best < sub_cost ? best : sub_cost;
        }
        /* swap rows */
        for (size_t j = 0; j <= lb; j++) v0[j] = v1[j];
    }
    return v0[lb];
}

/* ── Tables and keys iron.toml may hold ──────────────────────────────────── */
static const char *const KNOWN_SECTIONS[] = {
    "package", "project", "web", "fmt", "build", "borrow", "ml", "vendor", NULL
};
static const char *const VENDOR_KEYS[] = { "caps", NULL };
static const char *const PACKAGE_KEYS[] = {
    "name", "version", "entry", "type", "description", "iron", "caps", "borrow_check",
    "elide_checks", "warnings_as_errors", NULL
};
static const char *const BUILD_KEYS[] = { "target_cpu", "simd", "check_overflow", NULL };

/* The name of `known` within two edits of `name`, or NULL. */
static const char *did_you_mean(const char *name, const char *const *known) {
    int best = 3;
    const char *match = NULL;
    for (int i = 0; known[i]; i++) {
        int d = levenshtein(name, known[i]);
        /* Not one short name for another (`os`, `ml`). */
        if (d < best && d < (int)strlen(known[i])) { best = d; match = known[i]; }
    }
    return match;
}

static bool in_list(const char *name, const char *const *known) {
    for (int i = 0; known[i]; i++) if (strcmp(name, known[i]) == 0) return true;
    return false;
}

/* The first error of the manifest: `line N: <what> '<name>'<rest>`. A name
 * nobody reads is an error and not a warning: the keys include limits
 * (`caps`, `borrow_check`), and a misspelled limit would limit nothing
 * (#3265). */
static void name_error(IronProject *proj, int lineno, const char *what, const char *name,
                       const char *rest, const char *meant) {
    if (proj->error) return;
    char msg[512];
    snprintf(msg, sizeof(msg), "line %d: %s '%.200s'%s%s%s%s", lineno, what, name, rest,
             meant ? "; did you mean '" : "", meant ? meant : "", meant ? "'?" : "");
    proj->error = strdup(msg);
}

static void caps_error(IronProject *proj, int lineno) {
    if (proj->error) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "line %d: caps must be \"none\", \"all\" or capabilities from io, "
             "net, spawn, time, random, ffi and panic (E0385)", lineno);
    proj->error = strdup(msg);
}

/* ── [vendor.NAME] ───────────────────────────────────────────────────────── */
/* NAME is the name of a directory in vendor/: a bare key, or quoted when it
 * has other characters (`[vendor."my.lib"]`). Starts the table and returns
 * true, or records the error. `rest` is the header after `vendor`. */
static bool vendor_table(IronProject *proj, int lineno, char *rest) {
    static const char bare[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    rest = trim(rest);
    if (*rest != '.') {
        name_error(proj, lineno, "table", "vendor",
                   " needs the name of a library: [vendor.NAME] for vendor/NAME", NULL);
        return false;
    }
    char *name = trim(rest + 1);
    size_t n = strlen(name);
    bool ok;
    if (n >= 2 && (name[0] == '"' || name[0] == '\'') && name[n - 1] == name[0]) {
        name[n - 1] = '\0';
        name++;
        ok = *name && !strpbrk(name, "/\\\"'") && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
    } else {
        ok = n > 0 && strspn(name, bare) == n;
    }
    if (!ok) {
        name_error(proj, lineno, "the name in [vendor.NAME] is that of one directory in vendor/, "
                   "quoted unless it is letters, digits, '_' and '-', not", name, "", NULL);
        return false;
    }
    for (int i = 0; i < proj->vendor_count; i++) {
        if (strcmp(proj->vendor[i].name, name) != 0) continue;
        name_error(proj, lineno, "a second [vendor] table for", name, "", NULL);
        return false;
    }
    struct IronVendorLimit *grown = (struct IronVendorLimit *)realloc(
        proj->vendor, sizeof(*grown) * (size_t)(proj->vendor_count + 1));
    if (grown) proj->vendor = grown;
    char *copy = grown ? strdup(name) : NULL;
    if (!copy) {
        name_error(proj, lineno, "out of memory reading table", name, "", NULL);
        return false;
    }
    struct IronVendorLimit limit = { copy, NULL, lineno };
    proj->vendor[proj->vendor_count++] = limit;
    return true;
}

/* ── Helper: parse TOML inline string array into char** + count ─────────── */
/*
 * Given a string starting with '[', parses comma-separated quoted strings.
 * Example: ["a.png", "b.png"]
 * Fills *out_arr (malloc'd array of strdup'd strings) and *out_count.
 * Returns 0 on success, non-zero on malformed input (frees partial results).
 * The helper is kept static; do NOT expose in any header.
 */
static int parse_toml_string_array(const char *val, char ***out_arr, int *out_count) {
    const char *p = val;
    /* skip leading whitespace and '[' */
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '[') return 1;
    p++; /* skip '[' */

    char **arr = NULL;
    int count  = 0;
    int cap    = 0;

    while (1) {
        /* skip whitespace */
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) goto fail; /* unexpected end */
        if (*p == ']') break; /* end of array */

        /* expect opening quote */
        if (*p != '"') goto fail;
        p++; /* skip '"' */
        const char *elem_start = p;
        while (*p && *p != '"') p++;
        if (*p != '"') goto fail; /* unclosed quote */
        size_t elem_len = (size_t)(p - elem_start);
        p++; /* skip closing '"' */

        /* grow array if needed */
        if (count >= cap) {
            int new_cap = cap == 0 ? 4 : cap * 2;
            char **new_arr = (char **)realloc(arr, sizeof(char *) * (size_t)new_cap);
            if (!new_arr) goto fail;
            arr = new_arr;
            cap = new_cap;
        }
        char *elem = (char *)malloc(elem_len + 1);
        if (!elem) goto fail;
        memcpy(elem, elem_start, elem_len);
        elem[elem_len] = '\0';
        arr[count++] = elem;

        /* skip whitespace then optional ',' */
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ',') p++;
    }

    *out_arr   = arr;
    *out_count = count;
    return 0;

fail:
    for (int fi = 0; fi < count; fi++) free(arr[fi]);
    free(arr);
    *out_arr   = NULL;
    *out_count = 0;
    return 1;
}

/* ── iron_toml_parse ─────────────────────────────────────────────────────── */

IronProject *iron_toml_parse(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;

    IronProject *proj = (IronProject *)calloc(1, sizeof(IronProject));
    if (!proj) {
        fclose(f);
        return NULL;
    }
    proj->borrow_min_verified = -1;
    proj->borrow_min_fully_verified = -1;

    /* Phase 5 Plan 05-01 (D-02, FMT-05): seed [fmt] defaults so that an
     * iron.toml without a [fmt] section yields the v1-locked defaults
     * (line_width=100, indent_width=4, use_tabs=false). The section==4
     * branch below overwrites individual fields when keys are present. */
    proj->fmt = iron_fmt_options_default();

    /* Compute toml_dir: the directory containing iron.toml (WEB-ASSET-04).
     * Used by web builds to resolve [web].assets paths relative to iron.toml
     * rather than the shell's cwd.
     * dirname() may mutate its input (glibc) so we operate on a strdup'd copy;
     * the result is then strdup'd again so proj owns it independently. */
    char *path_copy = strdup(path);
    if (path_copy) {
        char *dir = dirname(path_copy);   /* may mutate path_copy */
        if (dir) proj->toml_dir = strdup(dir);
        free(path_copy);
    }
    if (!proj->toml_dir) {
        proj->toml_dir = strdup(".");     /* sentinel: same directory */
    }

    /* Track current section: 0 = none, 1 = [package]/[project],
     * 2 = [dependencies] (legacy), 3 = [web], 4 = [fmt], 5 = [build],
     * 6 = [borrow], 7 = [ml], 8 = [vendor.NAME] (the last of
     * proj->vendor), -1 = unknown (an error already) */
    int section = 0;

    char line[1024];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n' && !feof(f)) {
            /* Longer than the buffer: the rest would read as lines of their
             * own. Skip it and remember the error. */
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            if (!proj->error) {
                char msg[96];
                snprintf(msg, sizeof(msg), "line %d is longer than %d bytes", lineno,
                         (int)sizeof(line) - 2);
                proj->error = strdup(msg);
            }
            continue;
        }
        /* Strip trailing newline */
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        /* Strip inline comment */
        strip_comment(line);

        /* Trim whitespace */
        char *s = trim(line);

        /* Skip empty lines */
        if (*s == '\0') continue;

        /* Section header: [package], [project], [web], [fmt], or the
         * legacy [dependencies] */
        if (*s == '[') {
            char *end = strchr(s, ']');
            if (end) {
                *end = '\0';
                char *sec_name = trim(s + 1);
                if (strcmp(sec_name, "package") == 0 || strcmp(sec_name, "project") == 0) {
                    section = 1;
                } else if (strcmp(sec_name, "dependencies") == 0) {
                    section = 2;
                    proj->legacy_deps_section = true;
                } else if (strcmp(sec_name, "web") == 0) {
                    section = 3;
                } else if (strcmp(sec_name, "fmt") == 0) {   /* Phase 5 Plan 05-01 (D-02) */
                    section = 4;
                } else if (!strcmp(sec_name, "build")) {
                    section = 5;
                } else if (!strcmp(sec_name, "borrow")) {
                    section = 6;
                } else if (!strcmp(sec_name, "ml")) {
                    section = 7;
                } else if (strncmp(sec_name, "vendor", 6) == 0 &&
                           strchr(". \t", sec_name[6])) {   /* its end too */
                    section = vendor_table(proj, lineno, sec_name + 6) ? 8 : -1;
                } else {
                    /* `[vendro.csv]`: the first part is what is misspelled. */
                    char first[80];
                    snprintf(first, sizeof(first), "%.*s", (int)strcspn(sec_name, "."), sec_name);
                    name_error(proj, lineno, "unknown table", sec_name, "",
                               did_you_mean(first, KNOWN_SECTIONS));
                    section = -1;   /* its keys are not reported as well */
                }
            } else {
                name_error(proj, lineno, "a table name without its ']':", s, "", NULL);
                section = -1;
            }
            continue;
        }

        /* Key = value line */
        char *eq = strchr(s, '=');
        if (!eq) {
            /* [web] and [fmt] keep reading what they do not know: an array
             * written over several lines ends up here. */
            if (section != -1 && section != 2 && section != 3 && section != 4)
                name_error(proj, lineno, "expected 'key = value', found", s, "", NULL);
            continue;
        }

        *eq = '\0';
        char *key = trim(s);
        char *val_str = trim(eq + 1);

        if (section == 0)
            name_error(proj, lineno, "key", key,
                       in_list(key, PACKAGE_KEYS) ? " stands before any table: it belongs under [package]"
                                                  : " stands before any table", NULL);
        /* A key of [package] written below another table. [borrow], [ml] and
         * [build] refuse every key they do not have. */
        else if ((section == 3 || section == 4) && in_list(key, PACKAGE_KEYS))
            name_error(proj, lineno, "key", key,
                       section == 3 ? " belongs under [package], not [web]"
                                    : " belongs under [package], not [fmt]", NULL);

        if ((section == 1 || section == 5 || section == 6 || section == 7 ||
             section == 8) && !proj->error) {
            /* A malformed string in [package] stops iron (proj->error). */
            const char *verr = NULL;
            char *probe = extract_value_err(val_str, &verr);
            free(probe);
            if (verr) {
                char msg[256];
                snprintf(msg, sizeof(msg), "line %d: %s in the value of '%s'", lineno, verr, key);
                proj->error = strdup(msg);
            }
        }
        if (section == 1) {
            /* [package]/[project] section */
            if (strcmp(key, "name") == 0) {
                free(proj->name);
                proj->name = extract_value(val_str);
            } else if (strcmp(key, "version") == 0) {
                free(proj->version);
                proj->version = extract_value(val_str);
            } else if (strcmp(key, "entry") == 0) {
                free(proj->entry);
                proj->entry = extract_value(val_str);
            } else if (strcmp(key, "type") == 0) {
                free(proj->type);
                proj->type = extract_value(val_str);
            } else if (strcmp(key, "description") == 0) {
                free(proj->description);
                proj->description = extract_value(val_str);
            } else if (strcmp(key, "iron") == 0) {
                /* Phase 95 PIN-01: optional Cargo-style semver constraint
                 * (e.g. iron = ">= 3.2.0"). Stored verbatim; parsed and
                 * compared by project_build.c's check_iron_version helper. */
                free(proj->iron_constraint);
                proj->iron_constraint = extract_value(val_str);
            } else if (strcmp(key, "caps") == 0) {
                free(proj->caps);
                proj->caps = extract_value(val_str);
                if (!caps_list_valid(proj->caps)) caps_error(proj, lineno);
            } else if (strcmp(key, "borrow_check") == 0) {
                free(proj->borrow_check);
                proj->borrow_check = extract_value(val_str);
                const char *b = proj->borrow_check;
                if (!proj->error && (!b || (strcmp(b, "off") != 0 && strcmp(b, "on") != 0 &&
                                            strcmp(b, "strict") != 0 && strcmp(b, "changed") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: borrow_check must be \"off\", \"on\", \"strict\" or "
                             "\"changed\" (E0373)",
                             lineno);
                    proj->error = strdup(msg);
                }
            } else if (strcmp(key, "elide_checks") == 0) {
                free(proj->elide_checks);
                proj->elide_checks = extract_value(val_str);
                const char *e = proj->elide_checks;
                if (!proj->error && (!e || (strcmp(e, "off") != 0 && strcmp(e, "on") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: elide_checks must be \"off\" or \"on\" (E0373)", lineno);
                    proj->error = strdup(msg);
                }
            } else if (strcmp(key, "warnings_as_errors") == 0) {
                free(proj->warnings_as_errors);
                proj->warnings_as_errors = extract_value(val_str);
                const char *w = proj->warnings_as_errors;
                if (!proj->error && (!w || (strcmp(w, "off") != 0 && strcmp(w, "on") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: warnings_as_errors must be \"off\" or \"on\"", lineno);
                    proj->error = strdup(msg);
                }
            } else {
                name_error(proj, lineno, "unknown [package] key", key, "",
                           did_you_mean(key, PACKAGE_KEYS));
            }
        } else if (section == 6) {
            /* [borrow]: the package's borrow-check contracts (manual 6.9.17). */
            if (strcmp(key, "contracts") == 0) {
                free(proj->borrow_contracts);
                proj->borrow_contracts = extract_value(val_str);
                const char *c = proj->borrow_contracts;
                if (!proj->error && (!c || (strcmp(c, "packages") != 0 && strcmp(c, "files") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: [borrow] contracts must be \"packages\" or \"files\"", lineno);
                    proj->error = strdup(msg);
                }
            } else if (strcmp(key, "vouch_reasons") == 0) {
                char *v = extract_value(val_str);
                free(proj->borrow_vouch_reasons);
                proj->borrow_vouch_reasons = NULL;
                if (v && strcmp(v, "true") == 0) proj->borrow_vouch_reasons = strdup("required");
                else if (v && strcmp(v, "issue") == 0) proj->borrow_vouch_reasons = strdup("issue");
                else if (!(v && strcmp(v, "false") == 0) && !proj->error) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: [borrow] vouch_reasons must be true, false or \"issue\"", lineno);
                    proj->error = strdup(msg);
                }
                free(v);
            } else if (strcmp(key, "min_verified") == 0 || strcmp(key, "min_fully_verified") == 0) {
                char *v = extract_value(val_str);
                char *end = NULL;
                long n = v && v[0] ? strtol(v, &end, 10) : -1;
                if ((!end || *end || n < 0) && !proj->error) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: [borrow] %s must be a whole number, 0 or more", lineno, key);
                    proj->error = strdup(msg);
                } else if (strcmp(key, "min_verified") == 0) {
                    proj->borrow_min_verified = n;
                } else {
                    proj->borrow_min_fully_verified = n;
                }
                free(v);
            } else if (!proj->error) {
                char msg[320];
                snprintf(msg, sizeof(msg), "line %d: unknown [borrow] key '%.200s'", lineno, key);
                proj->error = strdup(msg);
            }
        } else if (section == 7) {
            /* [ml]: the backend of `import ml` (cli/ml_backend.h). */
            if (strcmp(key, "backend") == 0) {
                free(proj->ml_backend);
                proj->ml_backend = extract_value(val_str);
                const char *b = proj->ml_backend;
                bool word = b && *b;
                for (const char *c = b; word && *c; c++)
                    word = (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9');
                if (!word && !proj->error) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: [ml] backend must be \"cpu\", a CUDA flavor such as \"cu132\", "
                             "or \"auto\"", lineno);
                    proj->error = strdup(msg);
                }
            } else if (!proj->error) {
                char msg[320];
                snprintf(msg, sizeof(msg), "line %d: unknown [ml] key '%.200s'", lineno, key);
                proj->error = strdup(msg);
            }
        } else if (section == 8) {
            struct IronVendorLimit *limit = &proj->vendor[proj->vendor_count - 1];
            if (strcmp(key, "caps") == 0) {
                if (limit->caps) name_error(proj, lineno, "a second key", key, "", NULL);
                free(limit->caps);
                limit->caps = extract_value(val_str);
                if (!caps_list_valid(limit->caps)) caps_error(proj, lineno);
            } else {
                name_error(proj, lineno, "unknown [vendor] key", key, "",
                           did_you_mean(key, VENDOR_KEYS));
            }
        } else if (section == 5) {
            if (!strcmp(key, "target_cpu")) {
                free(proj->target_cpu);
                proj->target_cpu = extract_value(val_str);
            } else if (!strcmp(key, "simd")) {
                free(proj->simd);
                proj->simd = extract_value(val_str);
            } else if (!strcmp(key, "check_overflow")) {
                free(proj->check_overflow);
                proj->check_overflow = extract_value(val_str);
                const char *o = proj->check_overflow;
                if (!proj->error && (!o || (strcmp(o, "off") != 0 && strcmp(o, "on") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "line %d: check_overflow must be \"off\" or \"on\" (E0373)", lineno);
                    proj->error = strdup(msg);
                }
            } else if (!strcmp(key, "dev")) {
                free(proj->dev);
                proj->dev = extract_value(val_str);
                const char *d = proj->dev;
                if (!proj->error && (!d || (strcmp(d, "off") != 0 && strcmp(d, "on") != 0))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "line %d: [build] dev must be \"off\" or \"on\"", lineno);
                    proj->error = strdup(msg);
                }
            } else {
                name_error(proj, lineno, "unknown [build] key", key, "",
                           did_you_mean(key, BUILD_KEYS));
            }
        } else if (section == 2) {
            /* Legacy [dependencies]: remember the first real entry so the
             * iron CLI can reject it. `raylib = true` is harmless (raylib
             * is enabled by `import raylib`), so it is not recorded. */
            bool is_raylib_flag = strcmp(key, "raylib") == 0 &&
                                  strcmp(val_str, "true") == 0;
            if (!is_raylib_flag && !proj->legacy_dep_name) {
                proj->legacy_dep_name = strdup(key);
            }
        } else if (section == 3) {
            /* [web] section (Phase 2 — WEB-MANIFEST-01..08) */
            if (strcmp(key, "title") == 0) {
                free(proj->web.title);
                proj->web.title = extract_value(val_str);
            } else if (strcmp(key, "shell") == 0) {
                free(proj->web.shell);
                proj->web.shell = extract_value(val_str);
            } else if (strcmp(key, "initial_memory") == 0) {
                char *endp = NULL;
                long v = strtol(val_str, &endp, 10);
                if (endp == val_str || v <= 0) {
                    fprintf(stderr, "warning: [web].initial_memory must be a positive integer (got '%s', ignored)\n", val_str);
                } else {
                    proj->web.initial_memory = (int)v;
                }
            } else if (strcmp(key, "stack_size") == 0) {
                char *endp = NULL;
                long v = strtol(val_str, &endp, 10);
                if (endp == val_str || v <= 0) {
                    fprintf(stderr, "warning: [web].stack_size must be a positive integer (got '%s', ignored)\n", val_str);
                } else {
                    proj->web.stack_size = (int)v;
                }
            } else if (strcmp(key, "pthread_pool_size") == 0) {
                char *endp = NULL;
                long v = strtol(val_str, &endp, 10);
                if (endp == val_str || v <= 0) {
                    fprintf(stderr, "warning: [web].pthread_pool_size must be a positive integer (got '%s', ignored)\n", val_str);
                } else {
                    proj->web.pthread_pool_size = (int)v;
                }
            } else if (strcmp(key, "assets") == 0) {
                /* Free previously-set assets (last-write-wins) */
                for (int ai = 0; ai < proj->web.asset_count; ai++) free(proj->web.assets[ai]);
                free(proj->web.assets);
                proj->web.assets = NULL;
                proj->web.asset_count = 0;
                /* Determine array vs scalar form */
                const char *trimmed = val_str;
                while (*trimmed && isspace((unsigned char)*trimmed)) trimmed++;
                if (*trimmed == '[') {
                    if (parse_toml_string_array(trimmed, &proj->web.assets, &proj->web.asset_count) != 0) {
                        fprintf(stderr, "warning: [web].assets malformed (ignored)\n");
                        proj->web.assets = NULL;
                        proj->web.asset_count = 0;
                    }
                } else {
                    /* Scalar string form — normalize to one-element array */
                    char *one = extract_value(val_str);
                    if (one) {
                        proj->web.assets = (char **)malloc(sizeof(char *));
                        if (proj->web.assets) {
                            proj->web.assets[0] = one;
                            proj->web.asset_count = 1;
                        } else {
                            free(one);
                        }
                    }
                }
            } else {
                fprintf(stderr, "warning: unknown [web] key '%s' (ignored)\n", key);
            }
        } else if (section == 4) {
            /* Phase 5 Plan 05-01 (D-02, FMT-05): [fmt] section.
             * Unknown keys silently ignored (forward-compat). */
            if (strcmp(key, "line_width") == 0) {
                char *endp = NULL;
                long v = strtol(val_str, &endp, 10);
                if (endp == val_str || v <= 0) {
                    fprintf(stderr,
                        "warning: [fmt].line_width must be a positive integer "
                        "(got '%s', ignored)\n", val_str);
                } else {
                    proj->fmt.line_width = (int)v;
                }
            } else if (strcmp(key, "indent_width") == 0) {
                char *endp = NULL;
                long v = strtol(val_str, &endp, 10);
                if (endp == val_str || v <= 0) {
                    fprintf(stderr,
                        "warning: [fmt].indent_width must be a positive integer "
                        "(got '%s', ignored)\n", val_str);
                } else {
                    /* Defensive clamp per RESEARCH Security V10:
                     * indent_width > 16 is almost certainly a typo. */
                    if (v > 16) v = 16;
                    proj->fmt.indent_width = (int)v;
                }
            } else if (strcmp(key, "use_tabs") == 0) {
                if (strcmp(val_str, "true") == 0) {
                    proj->fmt.use_tabs = true;
                } else if (strcmp(val_str, "false") == 0) {
                    proj->fmt.use_tabs = false;
                } else {
                    fprintf(stderr,
                        "warning: [fmt].use_tabs must be 'true' or 'false' "
                        "(got '%s', ignored)\n", val_str);
                }
            }
            /* Unknown keys silently ignored (D-02 forward-compat). */
        }
    }

    fclose(f);
    /* A table that says nothing limits nothing: not what it was written for. */
    for (int i = 0; i < proj->vendor_count; i++)
        if (!proj->vendor[i].caps)
            name_error(proj, proj->vendor[i].line, "no caps in the [vendor] table of",
                       proj->vendor[i].name, "", NULL);
    return proj;
}

/* ── iron_toml_free ──────────────────────────────────────────────────────── */

void iron_toml_free(IronProject *proj) {
    if (!proj) return;
    free(proj->name);
    free(proj->version);
    free(proj->entry);
    free(proj->type);
    free(proj->description);
    free(proj->iron_constraint);   /* Phase 95 PIN-01 */
    free(proj->borrow_check);
    free(proj->elide_checks);
    free(proj->warnings_as_errors);
    free(proj->borrow_contracts);
    free(proj->caps);
    free(proj->borrow_vouch_reasons);
    free(proj->target_cpu);
    free(proj->simd);
    free(proj->check_overflow);
    free(proj->dev);
    free(proj->ml_backend);
    free(proj->legacy_dep_name);
    for (int i = 0; i < proj->vendor_count; i++) {
        free(proj->vendor[i].name);
        free(proj->vendor[i].caps);
    }
    free(proj->vendor);
    /* [web] section (Phase 2 — WEB-MANIFEST-01) */
    free(proj->web.title);
    free(proj->web.shell);
    for (int wi = 0; wi < proj->web.asset_count; wi++) {
        free(proj->web.assets[wi]);
    }
    free(proj->web.assets);
    free(proj->toml_dir);
    free(proj->error);
    free(proj);
}
