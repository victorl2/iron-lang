/* borrow_audit.c: the stamp table of a build with the borrow audit on.
 *
 * The table is C appended to the program: one row per Iron function with a
 * body (file, first and last line, name, stamp, fully verified), whether
 * main and the global initializers are fully verified, the same for each
 * test of a test build, and a constructor that hands it to the runtime
 * (iron_borrow_audit_install in iron_runtime.h). The run-time checks read
 * it only when they stop the program (iron_borrow_audit_note in
 * iron_panic.c), so a run that passes them does what it did without it.
 * docs/dev/BORROW-CHECK.md, "Run-time checks as an oracle". */
#include "cli/borrow_audit.h"

#include "analyzer/borrow.h"
#include "parser/ast.h"
#include "util/strbuf.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

bool iron_borrow_audit_requested(bool flag) {
    if (flag) return true;
    const char *env = getenv("IRON_BORROW_AUDIT");
    return env && *env && strcmp(env, "0") != 0;
}

static const Iron_Node *unit_body(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:   return ((const Iron_FuncDecl *)d)->body;
        case IRON_NODE_METHOD_DECL: return ((const Iron_MethodDecl *)d)->body;
        case IRON_NODE_VAL_DECL:    return ((const Iron_ValDecl *)d)->init;
        case IRON_NODE_VAR_DECL:    return ((const Iron_VarDecl *)d)->init;
        default:                    return NULL;
    }
}

/* The last line of a unit: the end of its declaration or of its body,
 * whichever is later; 0 when neither is known. */
static uint32_t unit_last(const Iron_BorrowFunc *f) {
    if (!f->decl) return 0;
    uint32_t last = f->decl->span.end_line;
    const Iron_Node *body = unit_body(f->decl);
    if (body && body->span.end_line > last) last = body->span.end_line;
    return last;
}

static void put_cstring(Iron_StrBuf *sb, const char *s) {
    iron_strbuf_appendf(sb, "\"");
    for (const unsigned char *c = (const unsigned char *)(s ? s : ""); *c; c++) {
        if (*c == '\\' || *c == '"') iron_strbuf_appendf(sb, "\\%c", *c);
        else if (*c < 0x20 || *c == '?') iron_strbuf_appendf(sb, "\\%03o", *c);
        else iron_strbuf_appendf(sb, "%c", *c);
    }
    iron_strbuf_appendf(sb, "\"");
}

static bool full(const Iron_BorrowFunc *f) {
    return f->stamp == IRON_BORROW_STAMP_VERIFIED && f->fully_verified;
}

char *iron_borrow_audit_table(const struct Iron_BorrowResult *r,
                              const struct Iron_Node *const *tests, int test_count) {
    if (!r || r->count == 0) return NULL;
    Iron_StrBuf sb = iron_strbuf_create(4096);
    iron_strbuf_appendf(&sb,
        "\n/* The borrow audit: the stamp of each Iron function (docs/dev/BORROW-CHECK.md,\n"
        " * \"Run-time checks as an oracle\"). */\n"
        "#if defined(__GNUC__) || defined(__clang__)\n"
        "static const IronBorrowAuditFn iron_borrow_audit_fns[] = {\n");
    int rows = 0;
    bool main_full = false, have_main = false, globals_full = true;
    for (int i = 0; i < r->count; i++) {
        const Iron_BorrowFunc *f = &r->funcs[i];
        if (f->name && strncmp(f->name, "global ", 7) == 0 && !full(f)) globals_full = false;
        if (f->name && strcmp(f->name, "main") == 0 && f->group == IRON_BORROW_GROUP_PACKAGE &&
            f->decl && f->decl->kind == IRON_NODE_FUNC_DECL) {
            have_main = true;
            main_full = full(f);
        }
        if (f->stamp == IRON_BORROW_STAMP_FOREIGN || !f->file || f->line == 0 || f->library)
            continue;
        uint32_t last = unit_last(f);
        /* Without a known end, the unit runs to the next one in its file. */
        if (last < f->line) {
            last = UINT32_MAX;
            for (int k = 0; k < r->count; k++) {
                const Iron_BorrowFunc *g = &r->funcs[k];
                if (g->file && strcmp(g->file, f->file) == 0 && g->line > f->line &&
                    g->line - 1 < last)
                    last = g->line - 1;
            }
        }
        iron_strbuf_appendf(&sb, "    {");
        put_cstring(&sb, f->file);
        iron_strbuf_appendf(&sb, ", %uu, %uu, ", (unsigned)f->line, (unsigned)last);
        put_cstring(&sb, f->name);
        iron_strbuf_appendf(&sb, ", %d, %d},\n", (int)f->stamp, full(f) ? 1 : 0);
        rows++;
    }
    if (rows == 0) iron_strbuf_appendf(&sb, "    {0, 0, 0, 0, 0, 0},\n");
    iron_strbuf_appendf(&sb, "};\n");

    /* A test build runs the tests instead of main: the whole run is
     * verified when every test is. */
    bool tests_full = true;
    if (test_count > 0) {
        iron_strbuf_appendf(&sb, "static const unsigned char iron_borrow_audit_tests[] = {");
        for (int t = 0; t < test_count; t++) {
            bool tf = false;
            for (int i = 0; i < r->count; i++)
                if (r->funcs[i].decl == tests[t]) { tf = full(&r->funcs[i]); break; }
            tf = tf && globals_full;
            tests_full = tests_full && tf;
            iron_strbuf_appendf(&sb, "%s%d", t ? ", " : "", tf ? 1 : 0);
        }
        iron_strbuf_appendf(&sb, "};\n");
    }
    bool entry = test_count > 0 ? tests_full : (have_main && main_full && globals_full);
    iron_strbuf_appendf(&sb,
        "static const IronBorrowAudit iron_borrow_audit_table = {\n"
        "    iron_borrow_audit_fns, %du, %d, %s, %du\n"
        "};\n"
        "__attribute__((constructor)) static void iron_borrow_audit_init(void) {\n"
        "    iron_borrow_audit_install(&iron_borrow_audit_table);\n"
        "}\n"
        "#endif\n",
        rows, entry ? 1 : 0, test_count > 0 ? "iron_borrow_audit_tests" : "0",
        test_count > 0 ? test_count : 0);
    char *out = strdup(iron_strbuf_get(&sb));
    iron_strbuf_free(&sb);
    return out;
}
