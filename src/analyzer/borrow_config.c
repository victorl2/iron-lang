#include "analyzer/borrow_config.h"
#include "analyzer/method_index.h"
#include "hir/stdlib_origin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

#define IRON_BORROW_PATH_MAX 64

typedef struct {
    char           *prefix;
    size_t          len;
    Iron_BorrowMode mode;
} BorrowPathRule;

static _Thread_local Iron_BorrowMode g_default = IRON_BORROW_DEFAULT;
static _Thread_local bool            g_waived;   /* `--no-borrow-check` was given */
static _Thread_local BorrowPathRule  g_rules[IRON_BORROW_PATH_MAX];
static _Thread_local int             g_rule_count;

typedef struct {
    char    *file;
    uint32_t first, last;   /* last 0: the whole file */
} ChangedRange;

static _Thread_local ChangedRange *g_changed;
static _Thread_local int           g_changed_count;
static _Thread_local bool          g_changed_loaded;
static _Thread_local bool          g_changed_only;

static void changed_clear(void) {
    for (int i = 0; i < g_changed_count; i++) free(g_changed[i].file);
    free(g_changed);
    g_changed = NULL;
    g_changed_count = 0;
    g_changed_loaded = false;
}

void iron_borrow_config_reset(void) {
    for (int i = 0; i < g_rule_count; i++) free(g_rules[i].prefix);
    g_rule_count = 0;
    g_default = IRON_BORROW_DEFAULT;
    g_waived = false;
    changed_clear();
    g_changed_only = false;
}

void iron_borrow_config_set_changed_only(bool only) { g_changed_only = only; }
bool iron_borrow_config_changed_only(void) { return g_changed_only; }
bool iron_borrow_config_changed_loaded(void) { return g_changed_loaded; }

bool iron_borrow_config_load_changed(const char *path, const char **error) {
    changed_clear();
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) { *error = "cannot be read"; return false; }
    char line[4400];
    int cap = 0;
    bool ok = true;
    while (ok && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0) continue;
        /* The file name may hold spaces: the numbers are the last words. */
        char *sp2 = strrchr(line, ' ');
        if (!sp2 || sp2 == line) { ok = false; break; }
        ChangedRange r = { NULL, 0, 0 };
        if (strcmp(sp2 + 1, "*") == 0) {
            *sp2 = '\0';
        } else {
            char *sp1 = NULL;
            *sp2 = '\0';
            sp1 = strrchr(line, ' ');
            char *end1 = NULL, *end2 = NULL;
            if (!sp1 || sp1 == line) { ok = false; break; }
            unsigned long a = strtoul(sp1 + 1, &end1, 10), b = strtoul(sp2 + 1, &end2, 10);
            if (*end1 || *end2 || end1 == sp1 + 1 || end2 == sp2 + 1 || a == 0 || b < a) {
                ok = false;
                break;
            }
            *sp1 = '\0';
            r.first = (uint32_t)a;
            r.last = (uint32_t)b;
        }
        if (g_changed_count == cap) {
            int ncap = cap ? cap * 2 : 16;
            ChangedRange *grown = (ChangedRange *)realloc(g_changed, sizeof(*grown) * (size_t)ncap);
            if (!grown) { ok = false; break; }
            g_changed = grown;
            cap = ncap;
        }
        r.file = strdup(line);
        if (!r.file) { ok = false; break; }
        g_changed[g_changed_count++] = r;
    }
    fclose(f);
    if (!ok) {
        changed_clear();
        *error = "has a line that is not `<file> <first> <last>` or `<file> *`";
        return false;
    }
    g_changed_loaded = true;
    return true;
}

bool iron_borrow_config_lines_changed(const char *filename, uint32_t first, uint32_t last) {
    if (!filename) return false;
    for (int i = 0; i < g_changed_count; i++) {
        const ChangedRange *r = &g_changed[i];
        /* A package of one file is compiled under its absolute path; the
         * ranges are relative to the package. */
        if (strcmp(r->file, filename) != 0) {
            size_t fl = strlen(filename), rl = strlen(r->file);
            bool absolute = filename[0] == '/' || (fl > 2 && filename[1] == ':');
            if (!absolute || fl <= rl || strcmp(filename + fl - rl, r->file) != 0 ||
                (filename[fl - rl - 1] != '/' && filename[fl - rl - 1] != '\\'))
                continue;
        }
        if (r->last == 0 || (r->first <= last && first <= r->last)) return true;
    }
    return false;
}

static const Iron_Directive *decl_directives(const Iron_Node *decl, int *count) {
    *count = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        *count = ((const Iron_FuncDecl *)decl)->directive_count;
        return ((const Iron_FuncDecl *)decl)->directives;
    }
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        *count = ((const Iron_MethodDecl *)decl)->directive_count;
        return ((const Iron_MethodDecl *)decl)->directives;
    }
    if (decl->kind == IRON_NODE_OBJECT_DECL) {
        *count = ((const Iron_ObjectDecl *)decl)->directive_count;
        return ((const Iron_ObjectDecl *)decl)->directives;
    }
    return NULL;
}

bool iron_borrow_decl_changed(const Iron_Node *decl) {
    if (!decl || !g_changed_loaded) return false;
    uint32_t first = decl->span.line, last = decl->span.end_line;
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL
                              ? ((const Iron_MethodDecl *)decl)->body : NULL;
    if (body && body->span.end_line > last) last = body->span.end_line;
    if (last < first) last = first;
    int count = 0;
    const Iron_Directive *dirs = decl_directives(decl, &count);
    for (int i = 0; i < count; i++)
        if (dirs[i].line && dirs[i].line < first) first = dirs[i].line;
    return iron_borrow_config_lines_changed(decl->span.filename, first, last);
}

void iron_borrow_config_set_default(Iron_BorrowMode mode) { g_default = mode; }

Iron_BorrowMode iron_borrow_config_default(void) { return g_default; }

void iron_borrow_config_set_waived(bool waived) { g_waived = waived; }
bool iron_borrow_config_waived(void) { return g_waived; }

bool iron_borrow_config_add_path(const char *prefix, Iron_BorrowMode mode) {
    if (!prefix || !prefix[0] || g_rule_count >= IRON_BORROW_PATH_MAX) return false;
    char *copy = strdup(prefix);
    if (!copy) return false;
    g_rules[g_rule_count].prefix = copy;
    g_rules[g_rule_count].len = strlen(copy);
    g_rules[g_rule_count].mode = mode;
    g_rule_count++;
    return true;
}

bool iron_borrow_mode_parse(const char *text, Iron_BorrowMode *out) {
    if (!text) return false;
    Iron_BorrowMode mode;
    if (strcmp(text, "off") == 0) mode = IRON_BORROW_OFF;
    else if (strcmp(text, "on") == 0) mode = IRON_BORROW_ON;
    else if (strcmp(text, "strict") == 0) mode = IRON_BORROW_STRICT;
    else return false;
    if (out) *out = mode;
    return true;
}

const char *iron_borrow_mode_name(Iron_BorrowMode mode) {
    return mode == IRON_BORROW_STRICT ? "strict" : mode == IRON_BORROW_ON ? "on" : "off";
}

bool iron_borrow_config_add_path_arg(const char *arg) {
    /* The mode follows the last `=`, so a prefix may itself contain one. */
    const char *eq = arg ? strrchr(arg, '=') : NULL;
    Iron_BorrowMode mode;
    if (!eq || eq == arg || !iron_borrow_mode_parse(eq + 1, &mode)) return false;
    size_t len = (size_t)(eq - arg);
    char *prefix = (char *)malloc(len + 1);
    if (!prefix) return false;
    memcpy(prefix, arg, len);
    prefix[len] = '\0';
    bool ok = iron_borrow_config_add_path(prefix, mode);
    free(prefix);
    return ok;
}

/* The mode of `filename`, and whether it is the package default (no path
 * rule, not the standard library). */
static Iron_BorrowMode file_mode(const char *filename, bool *is_default) {
    *is_default = false;
    if (!filename) { *is_default = true; return g_default; }
    if (iron_stdlib_origin_classify(filename) == 1) return IRON_BORROW_OFF;
    const BorrowPathRule *best = NULL;
    for (int i = 0; i < g_rule_count; i++) {
        const BorrowPathRule *r = &g_rules[i];
        if (strncmp(filename, r->prefix, r->len) != 0) continue;
        if (!best || r->len > best->len) best = r;
    }
    if (best) return best->mode;
    *is_default = true;
    return g_default;
}

Iron_BorrowMode iron_borrow_mode_for_file(const char *filename) {
    bool is_default;
    return file_mode(filename, &is_default);
}

/* The object declaration a method was written in. A method flattened out of
 * a `patch object` has none: a patch may come from another package than the
 * type it extends, so it does not take that type's hint. */
static const Iron_ObjectDecl *method_object(const Iron_ObjectIndex *objects,
                                            const Iron_MethodDecl *md) {
    if (!objects || !md->type_name || md->is_patch_member) return NULL;
    return iron_object_index_find(objects, md->type_name);
}

Iron_BorrowEnforcement iron_borrow_enforcement(const Iron_ObjectIndex *objects,
                                               const Iron_Node *decl) {
    Iron_BorrowEnforcement e = { IRON_BORROW_OFF, false };
    if (!decl) return e;
    bool is_default = false;
    Iron_BorrowMode file_mode_v = file_mode(decl->span.filename, &is_default);
    /* `borrow_check = "changed"`: the package default holds for what changed
     * since the base revision, and the rest of the package is off. A
     * method takes its object's range when it was declared in its body. */
    if (is_default && g_changed_only) {
        bool changed = iron_borrow_decl_changed(decl);
        if (!changed && decl->kind == IRON_NODE_METHOD_DECL) {
            const Iron_ObjectDecl *od = method_object(objects, (const Iron_MethodDecl *)decl);
            /* Only the object's own lines (its header and directives), not
             * its other methods: those are their own declarations. */
            if (od) {
                int count = 0;
                const Iron_Directive *dirs = decl_directives((const Iron_Node *)od, &count);
                uint32_t first = od->span.line;
                for (int i = 0; i < count; i++)
                    if (dirs[i].line && dirs[i].line < first) first = dirs[i].line;
                changed = iron_borrow_config_lines_changed(od->span.filename, first, od->span.line);
            }
        }
        if (!changed) file_mode_v = IRON_BORROW_OFF;
    }

    unsigned hints = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        hints = ((const Iron_FuncDecl *)decl)->hints;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        hints = md->hints;
        if (!(hints & (IRON_HINT_BORROW | IRON_HINT_NOBORROW))) {
            const Iron_ObjectDecl *od = method_object(objects, md);
            if (od) hints = od->hints;
        }
    }
    /* Both hints is E0373 at the declaration; treat it as vouched so one
     * mistake is reported once. */
    if (hints & IRON_HINT_NOBORROW) {
        e.vouched = true;
        return e;
    }
    if (hints & IRON_HINT_BORROW) {
        e.mode = file_mode_v == IRON_BORROW_STRICT ? IRON_BORROW_STRICT : IRON_BORROW_ON;
        return e;
    }
    e.mode = file_mode_v;
    return e;
}

static bool is_vouch(const Iron_Directive *d) {
    return d->key && d->value && !d->trailing && strcmp(d->key, "iron") == 0 &&
           strncmp(d->value, "noborrow", 8) == 0 && (d->value[8] == '\0' || d->value[8] == ':');
}

const Iron_Directive *iron_borrow_vouch_directive(const Iron_ObjectIndex *objects,
                                                  const Iron_Node *decl,
                                                  const Iron_Node **owner) {
    *owner = NULL;
    if (!decl) return NULL;
    int count = 0;
    const Iron_Directive *dirs = decl_directives(decl, &count);
    for (int i = 0; i < count; i++)
        if (is_vouch(&dirs[i])) { *owner = decl; return &dirs[i]; }
    if (decl->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    /* The object's hint stands only when the method has none of its own. */
    if (md->hints & (IRON_HINT_BORROW | IRON_HINT_NOBORROW)) return NULL;
    const Iron_ObjectDecl *od = method_object(objects, md);
    if (!od) return NULL;
    dirs = decl_directives((const Iron_Node *)od, &count);
    for (int i = 0; i < count; i++)
        if (is_vouch(&dirs[i])) { *owner = (const Iron_Node *)od; return &dirs[i]; }
    return NULL;
}

const char *iron_borrow_vouch_reason(const Iron_Directive *d, size_t *len) {
    *len = 0;
    if (!d || !d->value || d->value[8] != ':') return "";
    const char *r = d->value + 9;
    while (*r == ' ' || *r == '\t') r++;
    size_t n = strlen(r);
    while (n && (r[n - 1] == ' ' || r[n - 1] == '\t')) n--;
    *len = n;
    return r;
}
