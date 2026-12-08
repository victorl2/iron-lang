#include "analyzer/borrow_config.h"
#include "hir/stdlib_origin.h"

#include <stdlib.h>
#include <string.h>

#define IRON_BORROW_PATH_MAX 64

typedef struct {
    char           *prefix;
    size_t          len;
    Iron_BorrowMode mode;
} BorrowPathRule;

static _Thread_local Iron_BorrowMode g_default = IRON_BORROW_OFF;
static _Thread_local BorrowPathRule  g_rules[IRON_BORROW_PATH_MAX];
static _Thread_local int             g_rule_count;

void iron_borrow_config_reset(void) {
    for (int i = 0; i < g_rule_count; i++) free(g_rules[i].prefix);
    g_rule_count = 0;
    g_default = IRON_BORROW_OFF;
}

void iron_borrow_config_set_default(Iron_BorrowMode mode) { g_default = mode; }

Iron_BorrowMode iron_borrow_config_default(void) { return g_default; }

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

Iron_BorrowMode iron_borrow_mode_for_file(const char *filename) {
    if (!filename) return g_default;
    if (iron_stdlib_origin_classify(filename) == 1) return IRON_BORROW_OFF;
    const BorrowPathRule *best = NULL;
    for (int i = 0; i < g_rule_count; i++) {
        const BorrowPathRule *r = &g_rules[i];
        if (strncmp(filename, r->prefix, r->len) != 0) continue;
        if (!best || r->len > best->len) best = r;
    }
    return best ? best->mode : g_default;
}

/* The object declaration a method was written in. A method flattened out of
 * a `patch object` has none: a patch may come from another package than the
 * type it extends, so it does not take that type's hint. */
static const Iron_ObjectDecl *method_object(const Iron_Program *program,
                                            const Iron_MethodDecl *md) {
    if (!program || !md->type_name || md->is_patch_member) return NULL;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (od->is_patch || !od->name || strcmp(od->name, md->type_name) != 0) continue;
        return od;
    }
    return NULL;
}

Iron_BorrowEnforcement iron_borrow_enforcement(const Iron_Program *program,
                                               const Iron_Node *decl) {
    Iron_BorrowEnforcement e = { IRON_BORROW_OFF, false };
    if (!decl) return e;
    Iron_BorrowMode file_mode = iron_borrow_mode_for_file(decl->span.filename);

    unsigned hints = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        hints = ((const Iron_FuncDecl *)decl)->hints;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        hints = md->hints;
        if (!(hints & (IRON_HINT_BORROW | IRON_HINT_NOBORROW))) {
            const Iron_ObjectDecl *od = method_object(program, md);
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
        e.mode = file_mode == IRON_BORROW_STRICT ? IRON_BORROW_STRICT : IRON_BORROW_ON;
        return e;
    }
    e.mode = file_mode;
    return e;
}
