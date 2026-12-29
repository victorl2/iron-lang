/* caps.c — capability names, lists, the package default and the report
 * (#1131). The inference is in effects.c. */
#include "analyzer/caps.h"
#include "hir/stdlib_origin.h"

#include <stdlib.h>
#include <string.h>

static const char *const k_names[IRON_CAP_COUNT] = {
    "io", "net", "spawn", "time", "random", "ffi", "panic",
};

const char *iron_cap_name(int index) {
    return index >= 0 && index < IRON_CAP_COUNT ? k_names[index] : "?";
}

static bool is_sep(char c) { return c == ' ' || c == '\t' || c == ','; }

bool iron_caps_parse(const char *text, uint8_t *out, const char **bad, size_t *bad_len) {
    uint8_t caps = 0;
    bool none = false, named = false;
    const char *p = text ? text : "";
    if (bad) { *bad = p; *bad_len = 0; }
    while (*p) {
        while (is_sep(*p)) p++;
        if (!*p) break;
        const char *w = p;
        while (*p && !is_sep(*p)) p++;
        size_t n = (size_t)(p - w);
        int found = -1;
        for (int i = 0; i < IRON_CAP_COUNT; i++)
            if (strlen(k_names[i]) == n && memcmp(w, k_names[i], n) == 0) found = i;
        if (found >= 0) {
            caps |= (uint8_t)(1u << found);
            named = true;
        } else if (n == 4 && memcmp(w, "none", 4) == 0) {
            none = true;
        } else if (n == 3 && memcmp(w, "all", 3) == 0) {
            caps = IRON_CAP_ALL;
            named = true;
        } else {
            if (bad) { *bad = w; *bad_len = n; }
            return false;
        }
    }
    /* Nothing at all, or `none` with names: neither says one thing. */
    if ((!none && !named) || (none && named)) return false;
    if (out) *out = caps;
    return true;
}

const char *iron_caps_text(uint8_t caps, char *buf, size_t size) {
    if (!buf || size == 0) return "";
    buf[0] = '\0';
    if (!caps) {
        snprintf(buf, size, "none");
        return buf;
    }
    size_t at = 0;
    for (int i = 0; i < IRON_CAP_COUNT; i++) {
        if (!(caps & (1u << i))) continue;
        int n = snprintf(buf + at, size - at, "%s%s", at ? " " : "", k_names[i]);
        if (n < 0 || (size_t)n >= size - at) break;
        at += (size_t)n;
    }
    return buf;
}

/* ── The package default ─────────────────────────────────────────────────── */

#define IRON_CAPS_PATH_MAX 64

typedef struct {
    char   *prefix;
    size_t  len;
    uint8_t bound;
} CapsPathRule;

static _Thread_local bool         g_has_default;
static _Thread_local uint8_t      g_default;
static _Thread_local CapsPathRule g_rules[IRON_CAPS_PATH_MAX];
static _Thread_local int          g_rule_count;

typedef struct {
    char   *prefix;   /* vendor/<name>/ */
    size_t  len;
    char   *library;
    uint8_t caps;
} CapsLimit;

static _Thread_local CapsLimit *g_limits;
static _Thread_local int        g_limit_count;

#define VENDOR_PREFIX "vendor/"

void iron_caps_config_reset(void) {
    for (int i = 0; i < g_limit_count; i++) {
        free(g_limits[i].prefix);
        free(g_limits[i].library);
    }
    free(g_limits);
    g_limits = NULL;
    g_limit_count = 0;
    for (int i = 0; i < g_rule_count; i++) free(g_rules[i].prefix);
    g_rule_count = 0;
    g_has_default = false;
    g_default = 0;
}

void iron_caps_config_set_default(uint8_t caps) {
    g_has_default = true;
    g_default = caps;
}

bool iron_caps_config_set_default_text(const char *text) {
    uint8_t caps;
    if (!iron_caps_parse(text, &caps, NULL, NULL)) return false;
    iron_caps_config_set_default(caps);
    return true;
}

bool iron_caps_config_add_path_arg(const char *arg) {
    /* The list follows the last `=`, so a prefix may itself contain one. */
    const char *eq = arg ? strrchr(arg, '=') : NULL;
    uint8_t caps;
    if (!eq || eq == arg || !iron_caps_parse(eq + 1, &caps, NULL, NULL)) return false;
    if (g_rule_count >= IRON_CAPS_PATH_MAX) return false;
    size_t len = (size_t)(eq - arg);
    char *prefix = (char *)malloc(len + 1);
    if (!prefix) return false;
    memcpy(prefix, arg, len);
    prefix[len] = '\0';
    g_rules[g_rule_count].prefix = prefix;
    g_rules[g_rule_count].len = len;
    g_rules[g_rule_count].bound = caps;
    g_rule_count++;
    return true;
}

bool iron_caps_file_is_vendored(const char *filename) {
    return filename && strncmp(filename, VENDOR_PREFIX, sizeof(VENDOR_PREFIX) - 1) == 0;
}

bool iron_caps_config_add_limit_arg(const char *arg) {
    const char *eq = arg ? strrchr(arg, '=') : NULL;
    const size_t head = sizeof(VENDOR_PREFIX) - 1;
    uint8_t caps;
    if (!eq || !iron_caps_file_is_vendored(arg) || !iron_caps_parse(eq + 1, &caps, NULL, NULL))
        return false;
    size_t len = (size_t)(eq - arg);
    if (len < head + 2 || arg[len - 1] != '/') return false;
    CapsLimit *grown = (CapsLimit *)realloc(g_limits, sizeof(*grown) * (size_t)(g_limit_count + 1));
    if (!grown) return false;
    g_limits = grown;
    CapsLimit l = { (char *)malloc(len + 1), len, (char *)malloc(len), caps };
    if (!l.prefix || !l.library) {
        free(l.prefix);
        free(l.library);
        return false;
    }
    memcpy(l.prefix, arg, len);
    l.prefix[len] = '\0';
    memcpy(l.library, arg + head, len - head - 1);
    l.library[len - head - 1] = '\0';
    g_limits[g_limit_count++] = l;
    return true;
}

bool iron_caps_has_limits(void) { return g_limit_count > 0; }

bool iron_caps_limit_for_file(const char *filename, uint8_t *limit, const char **library) {
    for (int i = 0; filename && i < g_limit_count; i++) {
        if (strncmp(filename, g_limits[i].prefix, g_limits[i].len) != 0) continue;
        *limit = g_limits[i].caps;
        *library = g_limits[i].library;
        return true;
    }
    return false;
}

bool iron_caps_default_bound(uint8_t *bound) {
    if (!g_has_default || g_default == IRON_CAP_ALL) return false;
    *bound = g_default;
    return true;
}

bool iron_caps_bound_for_file(const char *filename, uint8_t *bound) {
    if (!filename) return false;
    if (iron_stdlib_origin_classify(filename) == 1 || iron_origin_is_library_stub(filename))
        return false;
    const CapsPathRule *best = NULL;
    for (int i = 0; i < g_rule_count; i++) {
        const CapsPathRule *r = &g_rules[i];
        if (strncmp(filename, r->prefix, r->len) != 0) continue;
        if (!best || r->len > best->len) best = r;
    }
    if (!best) return iron_caps_default_bound(bound);
    if (best->bound == IRON_CAP_ALL) return false;
    *bound = best->bound;
    return true;
}

/* ── The report ──────────────────────────────────────────────────────────── */

static void json_str(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\t') fputs("\\t", out);
        else if (*p < 0x20) fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

static void json_caps(FILE *out, uint8_t caps) {
    fputc('[', out);
    bool first = true;
    for (int i = 0; i < IRON_CAP_COUNT; i++) {
        if (!(caps & (1u << i))) continue;
        fprintf(out, "%s\"%s\"", first ? "" : ", ", k_names[i]);
        first = false;
    }
    fputc(']', out);
}

void iron_caps_report(const Iron_CapsResult *result, FILE *out, bool json) {
    int count = result ? result->count : 0;
    int per_cap[IRON_CAP_COUNT] = { 0 };
    int none = 0, bounded = 0, inits = 0;
    for (int i = 0; i < count; i++) {
        const Iron_CapsFunc *f = &result->funcs[i];
        if (f->is_initializer) inits++;
        else if (!f->caps) none++;
        if (f->has_bound && !f->is_initializer) bounded++;
        for (int c = 0; c < IRON_CAP_COUNT; c++)
            if (f->caps & (1u << c)) per_cap[c]++;
    }
    char buf[96];
    if (json) {
        fputs("{\n  \"functions\": [", out);
        for (int i = 0; i < count; i++) {
            const Iron_CapsFunc *f = &result->funcs[i];
            fputs(i ? ",\n    {" : "\n    {", out);
            fputs("\"name\": ", out);
            json_str(out, f->name);
            fprintf(out, ", \"kind\": \"%s\"", f->is_initializer ? "initializer" : "function");
            fputs(", \"file\": ", out);
            json_str(out, f->file);
            fprintf(out, ", \"line\": %u, \"caps\": ", f->line);
            json_caps(out, f->caps);
            fputs(", \"bound\": ", out);
            if (f->has_bound) json_caps(out, f->bound);
            else fputs("null", out);
            fputs(", \"limit\": ", out);
            if (f->has_limit) json_caps(out, f->limit);
            else fputs("null", out);
            fputs(", \"via\": {", out);
            bool first = true;
            for (int c = 0; c < IRON_CAP_COUNT; c++) {
                if (!(f->caps & (1u << c))) continue;
                fprintf(out, "%s\"%s\": {\"call\": ", first ? "" : ", ", k_names[c]);
                json_str(out, f->via[c].what);
                fprintf(out, ", \"line\": %u}", f->via[c].line);
                first = false;
            }
            fputs("}}", out);
        }
        fputs(count ? "\n  ],\n" : "],\n", out);
        fprintf(out, "  \"totals\": {\"functions\": %d, \"none\": %d, \"bounded\": %d, "
                "\"initializers\": %d", count - inits, none, bounded, inits);
        for (int c = 0; c < IRON_CAP_COUNT; c++) fprintf(out, ", \"%s\": %d", k_names[c], per_cap[c]);
        fputs("}\n}\n", out);
        return;
    }
    int width = 4;
    for (int i = 0; i < count; i++) {
        int n = (int)strlen(iron_caps_text(result->funcs[i].caps, buf, sizeof(buf)));
        if (n > width) width = n;
    }
    for (int i = 0; i < count; i++) {
        const Iron_CapsFunc *f = &result->funcs[i];
        fprintf(out, "%-*s  %s%s  %s:%u", width, iron_caps_text(f->caps, buf, sizeof(buf)),
                f->name ? f->name : "?", f->is_initializer ? " (initializer)" : "",
                f->file ? f->file : "", f->line);
        if (f->has_bound) fprintf(out, "  [caps %s]", iron_caps_text(f->bound, buf, sizeof(buf)));
        if (f->has_limit) fprintf(out, "  [limit %s]", iron_caps_text(f->limit, buf, sizeof(buf)));
        fputc('\n', out);
    }
    fprintf(out, "functions: %d, %d with no capability, %d bounded\n", count - inits, none, bounded);
    if (inits) fprintf(out, "initializers of globals with a capability: %d\n", inits);
    bool any = false;
    for (int c = 0; c < IRON_CAP_COUNT; c++) {
        if (!per_cap[c]) continue;
        fprintf(out, "%s%s %d", any ? ", " : "capabilities: ", k_names[c], per_cap[c]);
        any = true;
    }
    if (any) fputc('\n', out);
}
