/* borrow_contract.c — committed borrow-check contracts (#1134). */
#include "analyzer/borrow_contract.h"

#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/generics.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

/* ── Configuration ───────────────────────────────────────────────────────── */

#define CONTRACT_VENDOR_MAX 64

typedef struct {
    char  *prefix;
    size_t len;
    char  *path;
} VendorContract;

static _Thread_local char          *g_own_path;
static _Thread_local bool           g_files, g_update, g_stale_error;
static _Thread_local VendorContract g_vendor[CONTRACT_VENDOR_MAX];
static _Thread_local int            g_vendor_count;

void iron_borrow_contract_config_reset(void) {
    free(g_own_path);
    g_own_path = NULL;
    for (int i = 0; i < g_vendor_count; i++) {
        free(g_vendor[i].prefix);
        free(g_vendor[i].path);
    }
    g_vendor_count = 0;
    g_files = g_update = g_stale_error = false;
}

bool iron_borrow_contract_config_set_own(const char *path) {
    if (!path || !path[0]) return false;
    char *copy = strdup(path);
    if (!copy) return false;
    free(g_own_path);
    g_own_path = copy;
    return true;
}

void iron_borrow_contract_config_set_files(bool files) { g_files = files; }
void iron_borrow_contract_config_set_update(bool update) { g_update = update; }
void iron_borrow_contract_config_set_stale_error(bool error) { g_stale_error = error; }

bool iron_borrow_contract_config_add_path_arg(const char *arg) {
    /* The file follows the first `=` after the prefix's trailing `/`. */
    const char *eq = arg ? strstr(arg, "/=") : NULL;
    if (!eq || !eq[2] || g_vendor_count >= CONTRACT_VENDOR_MAX) return false;
    size_t len = (size_t)(eq - arg) + 1;
    char *prefix = (char *)malloc(len + 1);
    char *path = strdup(eq + 2);
    if (!prefix || !path) {
        free(prefix);
        free(path);
        return false;
    }
    memcpy(prefix, arg, len);
    prefix[len] = '\0';
    g_vendor[g_vendor_count++] = (VendorContract){ prefix, len, path };
    return true;
}

bool iron_borrow_contract_config_active(void) {
    return g_own_path != NULL || g_vendor_count > 0;
}

int iron_borrow_contract_package_of(const char *filename) {
    if (!filename) return 0;
    if (iron_stdlib_origin_classify(filename) == 1 || iron_origin_is_library_stub(filename))
        return -1;
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < g_vendor_count; i++)
        if (g_vendor[i].len > best_len && strncmp(filename, g_vendor[i].prefix, g_vendor[i].len) == 0) {
            best = i;
            best_len = g_vendor[i].len;
        }
    if (best >= 0) return best + 1;
    if (strncmp(filename, "vendor/", 7) == 0) return -2;
    return 0;
}

/* ── Which functions have a contract ─────────────────────────────────────── */

/* A public function, method or `init` with an Iron body, not generic: a
 * generic one is analyzed per instance, which its callers make. */
static bool has_contract(const Iron_Node *d) {
    if (!d || iron_borrow_decl_is_foreign(d)) return false;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        return fd->is_pub && !fd->is_extern && !fd->is_test && fd->body && fd->name &&
               fd->generic_param_count == 0 && !iron_generics_instance_of(fd->name, NULL, NULL);
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        return md->is_pub && md->body && md->type_name && md->method_name &&
               md->generic_param_count == 0 && !md->is_synth_accessor && !md->is_drop &&
               !md->is_copy && !md->is_array_extension &&
               !iron_generics_instance_of(md->type_name, NULL, NULL) &&
               !iron_generics_instance_of(md->method_name, NULL, NULL);
    }
    return false;
}

static void key_put(char **b, const char *s) {
    for (; s && *s; s++) arrput(*b, *s);
}

/* `Slot.set(x: *P)`: the name and the parameters after the receiver. */
static const char *contract_key(const Iron_Node *d, Iron_Arena *arena) {
    char *b = NULL;
    Iron_Node **params = NULL;
    int count = 0, first = 0;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        key_put(&b, fd->name);
        params = fd->params;
        count = fd->param_count;
    } else {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        key_put(&b, md->type_name);
        key_put(&b, ".");
        key_put(&b, md->method_name);
        params = md->params;
        count = md->param_count;
        first = iron_method_recv_count(md);
    }
    arrput(b, '(');
    for (int i = first; i < count; i++) {
        if (i > first) key_put(&b, ", ");
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) { key_put(&b, "?"); continue; }
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (p->is_var) key_put(&b, "var ");
        key_put(&b, p->name ? p->name : "_");
        key_put(&b, ": ");
        key_put(&b, p->resolved_type ? iron_type_to_string(p->resolved_type, arena) : "?");
    }
    arrput(b, ')');
    const char *key = iron_arena_strdup(arena, b, (size_t)arrlen(b));
    arrfree(b);
    if (!key) iron_oom_abort("borrow contract key");
    return key;
}

/* ── The file ────────────────────────────────────────────────────────────── */

typedef struct {
    const char      *key;
    const char      *stamp;     /* `verified full` */
    const char      *summary;   /* `x>self`, `none` */
    uint32_t         line;
    const Iron_Node *decl;
} Line;

typedef struct { const Iron_Node *key; int value; } DeclLine;

typedef struct {
    int          package;
    bool         own;
    const char  *path;
    const char  *display;      /* as diagnostics name it: `iron.borrow` */
    bool         usable;       /* read, and written by these rules */
    Line        *lines;        /* arena-owned */
    int          line_count;
    DeclLine    *by_decl;      /* stb_ds */
} Loaded;

static _Thread_local Loaded *g_loaded;
static _Thread_local int     g_loaded_count;

static void free_loaded(void *ctx) {
    Loaded *l = (Loaded *)ctx;
    hmfree(l->by_decl);
}

/* A diagnostic about a line of the file, which is not part of the source
 * the compiler reads: no excerpt is printed for it. */
static void file_diag(Iron_DiagList *diags, Iron_Arena *arena, Iron_DiagLevel level, int code,
                      const Loaded *l, uint32_t line, const char *message, const char *help) {
    Iron_Span span = iron_span_make(l->display, line, 1, line, 1);
    iron_diag_emit_outside(diags, arena, level, code, span, message, help);
}

static const char UPDATE_HELP[] =
    "run `iron check --update-contracts` and commit `iron.borrow`";

static void stale_diag(Iron_DiagList *diags, Iron_Arena *arena, const Loaded *l, uint32_t line,
                       const char *message) {
    bool error = l->own && g_stale_error;
    file_diag(diags, arena, error ? IRON_DIAG_ERROR : IRON_DIAG_WARNING,
              error ? IRON_ERR_BORROW_CONTRACT_FILE : IRON_WARN_BORROW_CONTRACT_STALE, l, line,
              message,
              l->own ? UPDATE_HELP
                     : "the vendored package's contracts are written by its own build: run "
                       "`iron check --update-contracts` there");
}

static char *trim_line(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = '\0';
    return s;
}

/* `verified`, `vouched` or `unverified`, then ` full` after one of the
 * first two: the words of a stub's `//iron:stamp`. */
static bool parse_stamp(const char *text, Iron_BorrowStamp *stamp, bool *full) {
    static const struct { const char *text; Iron_BorrowStamp stamp; bool full; } k_stamps[] = {
        { "verified", IRON_BORROW_STAMP_VERIFIED, false },
        { "verified full", IRON_BORROW_STAMP_VERIFIED, true },
        { "vouched", IRON_BORROW_STAMP_VOUCHED, false },
        { "vouched full", IRON_BORROW_STAMP_VOUCHED, true },
        { "unverified", IRON_BORROW_STAMP_UNVERIFIED, false },
    };
    for (size_t i = 0; i < sizeof(k_stamps) / sizeof(k_stamps[0]); i++)
        if (strcmp(text, k_stamps[i].text) == 0) {
            *stamp = k_stamps[i].stamp;
            *full = k_stamps[i].full;
            return true;
        }
    return false;
}

static const char *stamp_text(const Iron_BorrowFunc *fn) {
    if (fn->stamp == IRON_BORROW_STAMP_UNVERIFIED || !fn->full)
        return iron_borrow_stamp_name(fn->stamp);
    return fn->stamp == IRON_BORROW_STAMP_VOUCHED ? "vouched full" : "verified full";
}

/* One entry: `<key> <stamp>[: <summary>]`. The key ends at the bracket
 * that closes its parameter list. */
static bool parse_entry(char *s, Line *out, const char **why) {
    char *open = strchr(s, '(');
    if (!open || open == s) { *why = "an entry starts with a function and its parameters"; return false; }
    int depth = 0;
    char *close = NULL;
    for (char *p = open; *p; p++) {
        if (*p == '(' || *p == '[') depth++;
        else if ((*p == ')' || *p == ']') && --depth == 0) { close = p; break; }
    }
    if (!close) { *why = "the parameter list is not closed"; return false; }
    char *rest = close + 1;
    if (*rest != ' ') { *why = "a stamp follows the parameters"; return false; }
    *rest++ = '\0';
    char *colon = strchr(rest, ':');
    if (colon) *colon = '\0';
    char *stamp = trim_line(rest);
    char *summary = colon ? trim_line(colon + 1) : "none";
    Iron_BorrowStamp st;
    bool full;
    if (!parse_stamp(stamp, &st, &full)) {
        *why = "the stamp is `verified`, `vouched` or `unverified`, with ` full` after one of "
               "the first two";
        return false;
    }
    if (!*summary) { *why = "nothing follows `:`"; return false; }
    out->key = s;
    out->stamp = stamp;
    out->summary = summary;
    return true;
}

/* Reads the file of `l`; false when there is none. Sets `usable`. */
static bool read_file(Loaded *l, Iron_Arena *arena, Iron_DiagList *diags) {
    FILE *f = fopen(l->path, "rb");
    if (!f) {
        if (errno == ENOENT) return false;
        char msg[600];
        snprintf(msg, sizeof(msg), "cannot read `%s`: %s", l->display, strerror(errno));
        file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE, l, 0, msg, NULL);
        return true;
    }
    char *text = NULL;
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0)
        for (size_t i = 0; i < n; i++) arrput(text, chunk[i]);
    fclose(f);
    arrput(text, '\0');
    char *copy = iron_arena_strdup(arena, text, (size_t)arrlen(text) - 1);
    arrfree(text);
    if (!copy) iron_oom_abort("borrow contract file");

    int capacity = 1;
    for (const char *p = copy; *p; p++) capacity += *p == '\n';
    l->lines = BORROW_ARRAY(arena, Line, (size_t)capacity);
    long format = -1, rules = -1;
    uint32_t lineno = 0;
    bool malformed = false;
    char *save = copy;
    while (save) {
        char *s = save;
        char *nl = strchr(s, '\n');
        if (nl) { *nl = '\0'; save = nl + 1; } else save = NULL;
        lineno++;
        s = trim_line(s);
        if (!*s || *s == '#') continue;
        const char *why = NULL;
        if (strncmp(s, "format ", 7) == 0 || strncmp(s, "rules ", 6) == 0) {
            bool is_format = s[0] == 'f';
            char *end = NULL;
            long v = strtol(s + (is_format ? 7 : 6), &end, 10);
            if (end && *end == '\0' && v > 0 && (is_format ? format : rules) < 0) {
                if (is_format) format = v; else rules = v;
                continue;
            }
            why = "`format` and `rules` each take one number, once";
        } else if (format < 0 || rules < 0) {
            why = "the file starts with `format` and `rules`";
        } else {
            Line *e = &l->lines[l->line_count];
            memset(e, 0, sizeof(*e));
            if (parse_entry(s, e, &why)) {
                e->line = lineno;
                l->line_count++;
                continue;
            }
        }
        char msg[700];
        snprintf(msg, sizeof(msg), "line %u of `%s` is not one the compiler writes: %s", lineno,
                 l->display, why);
        file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE, l, lineno, msg,
                  l->own ? "the file is not edited by hand: run `iron check --update-contracts`"
                         : NULL);
        malformed = true;
        break;
    }
    if (malformed) return true;
    if (format < 0 || rules < 0) {
        char msg[600];
        snprintf(msg, sizeof(msg), "`%s` does not state its `format` and `rules`", l->display);
        file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE, l, 1, msg,
                  l->own ? UPDATE_HELP : NULL);
        return true;
    }
    if (format != IRON_STUB_BORROW_VERSION || (uint32_t)rules != iron_borrow_cache_rules_version()) {
        char msg[700];
        snprintf(msg, sizeof(msg),
                 "`%s` was written for borrow format %ld and rules %ld, and this compiler uses "
                 "format %d and rules %u: its contracts are not used",
                 l->display, format, rules, IRON_STUB_BORROW_VERSION,
                 (unsigned)iron_borrow_cache_rules_version());
        stale_diag(diags, arena, l, 0, msg);
        return true;
    }
    l->usable = true;
    return true;
}

typedef struct { char *key; int value; } KeyLine;

void iron_borrow_contracts_load(Iron_Program *program, struct Iron_BorrowSummaries *summaries,
                                Iron_Arena *arena, Iron_DiagList *diags) {
    g_loaded = NULL;
    g_loaded_count = 0;
    if (!program || !iron_borrow_contract_config_active()) return;
    int n = 1 + g_vendor_count;
    g_loaded = BORROW_ARRAY(arena, Loaded, (size_t)n);
    for (int i = 0; i < n; i++) {
        Loaded *l = &g_loaded[g_loaded_count++];
        memset(l, 0, sizeof(*l));
        l->package = i;
        l->own = i == 0;
        l->path = i == 0 ? g_own_path : g_vendor[i - 1].path;
        char display[600];
        snprintf(display, sizeof(display), "%s%s", i == 0 ? "" : g_vendor[i - 1].prefix,
                 IRON_BORROW_CONTRACT_FILE);
        l->display = iron_arena_strdup(arena, display, strlen(display));
        if (!iron_arena_on_free(arena, free_loaded, l)) iron_oom_abort("borrow contracts");
        /* Being written: every call reads the bodies, as without a file. */
        if (!l->path || (l->own && g_update)) continue;
        read_file(l, arena, diags);
    }

    /* The contract of each public function, by its key. */
    KeyLine **index = BORROW_ARRAY(arena, KeyLine *, (size_t)n);
    for (int i = 0; i < n; i++) {
        index[i] = NULL;
        if (!g_loaded[i].usable) continue;
        sh_new_strdup(index[i]);
        for (int k = 0; k < g_loaded[i].line_count; k++) {
            if (shgeti(index[i], g_loaded[i].lines[k].key) >= 0) {
                char msg[600];
                snprintf(msg, sizeof(msg), "`%s` states two contracts for `%.300s`",
                         g_loaded[i].display, g_loaded[i].lines[k].key);
                file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE,
                          &g_loaded[i], g_loaded[i].lines[k].line, msg, NULL);
                continue;
            }
            shput(index[i], g_loaded[i].lines[k].key, k);
        }
    }
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!has_contract(d)) continue;
        int package = iron_borrow_contract_package_of(d->span.filename);
        if (package < 0 || package >= n || !g_loaded[package].usable) continue;
        Loaded *l = &g_loaded[package];
        ptrdiff_t at = shgeti(index[package], contract_key(d, arena));
        if (at < 0) continue;
        Line *e = &l->lines[index[package][at].value];
        if (e->decl) continue;
        e->decl = d;
        hmput(l->by_decl, d, index[package][at].value);
        const char *why = NULL;
        Iron_BorrowSummary *contract = strcmp(e->summary, "none") == 0
            ? iron_borrow_summary_default(d, arena)
            : iron_borrow_summary_parse(d, e->summary, program, arena, &why);
        if (!contract) {
            char msg[700];
            snprintf(msg, sizeof(msg), "line %u of `%s` is not one the compiler writes: %s",
                     e->line, l->display, why ? why : "malformed summary");
            file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE, l, e->line,
                      msg, l->own ? "the file is not edited by hand: run `iron check "
                                    "--update-contracts`" : NULL);
            continue;
        }
        iron_borrow_summaries_set_contract(summaries, d, contract, package, l->own && g_files);
    }
    for (int i = 0; i < n; i++) shfree(index[i]);
}

/* ── Checking ────────────────────────────────────────────────────────────── */

static bool has_item(const char *const *items, int count, const char *item) {
    for (int i = 0; i < count; i++)
        if (strcmp(items[i], item) == 0) return true;
    return false;
}

/* A `replaces` item lets a caller forget what a place held: a contract
 * that states it while the body does not would claim too much. Every
 * other item is a "may" fact, which a contract may state beyond the body. */
static bool is_replaces(const char *item) { return strncmp(item, "replaces(", 9) == 0; }

static void list_add(char **b, const char *item) {
    if (arrlen(*b)) key_put(b, ", ");
    key_put(b, item);
}

static const char *list_done(char **b, Iron_Arena *arena) {
    if (!*b) return NULL;
    const char *s = iron_arena_strdup(arena, *b, (size_t)arrlen(*b));
    arrfree(*b);
    *b = NULL;
    return s;
}

/* Is the stamp of the body below the one the contract states? */
static bool stamp_worse(Iron_BorrowStamp contract, bool contract_full, const Iron_BorrowFunc *fn) {
    if (contract == IRON_BORROW_STAMP_VERIFIED && fn->stamp != IRON_BORROW_STAMP_VERIFIED) return true;
    if (contract == IRON_BORROW_STAMP_VOUCHED && fn->stamp == IRON_BORROW_STAMP_UNVERIFIED) return true;
    return contract_full && !(fn->full && fn->stamp != IRON_BORROW_STAMP_UNVERIFIED);
}

typedef enum { SAME, NARROWER, WIDER } Comparison;

/* Compares one body with its contract: WIDER is reported here as an error
 * at the function, NARROWER as a note in the package's own file. */
static Comparison compare(const Loaded *l, const Line *e, const Iron_BorrowFunc *fn,
                          const struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                          Iron_DiagList *diags) {
    const Iron_BorrowSummary *body = iron_borrow_summary_of(summaries, fn->decl);
    const Iron_BorrowSummary *contract = iron_borrow_summary_contract_of(summaries, fn->decl);
    if (!contract) return SAME;   /* reported when it was read */
    const char **bi, **ci;
    Iron_Span *bs, *cs;
    int bn = iron_borrow_summary_items(body, arena, &bi, &bs);
    int cn = iron_borrow_summary_items(contract, arena, &ci, &cs);
    char *wider = NULL, *narrower = NULL, *lost = NULL;
    Iron_Span cause;
    memset(&cause, 0, sizeof(cause));
    const char *cause_item = NULL;
    for (int i = 0; i < bn; i++) {
        if (has_item(ci, cn, bi[i])) continue;
        if (is_replaces(bi[i])) { list_add(&narrower, bi[i]); continue; }
        list_add(&wider, bi[i]);
        if (!cause.line && bs[i].line) { cause = bs[i]; cause_item = bi[i]; }
    }
    for (int i = 0; i < cn; i++) {
        if (has_item(bi, bn, ci[i])) continue;
        if (is_replaces(ci[i])) list_add(&lost, ci[i]);
        else list_add(&narrower, ci[i]);
    }
    Iron_BorrowStamp st = IRON_BORROW_STAMP_VERIFIED;
    bool full = false;
    parse_stamp(e->stamp, &st, &full);
    bool worse = stamp_worse(st, full, fn);
    const char *now = stamp_text(fn);
    bool stamp_differs = strcmp(now, e->stamp) != 0;
    const char *w = list_done(&wider, arena), *nw = list_done(&narrower, arena);
    const char *ls = list_done(&lost, arena);

    char label[320];
    snprintf(label, sizeof(label), "its contract is line %u of `%s`", e->line, l->display);
    Iron_Span at = iron_span_make(fn->decl->span.filename, fn->decl->span.line,
                                  fn->decl->span.col, fn->decl->span.line, fn->decl->span.col);
    if (w || ls || worse) {
        char msg[1800];
        int len = snprintf(msg, sizeof(msg), "`%s` ", fn->name);
        const char *sep = "";
        if (w) {
            len += snprintf(msg + len, sizeof(msg) - (size_t)len,
                            "does more with what it is given than its contract says: %.500s", w);
            sep = "; and it ";
        }
        if (ls && len < (int)sizeof(msg)) {
            len += snprintf(msg + len, sizeof(msg) - (size_t)len,
                            "%sno longer does what its contract lets callers rely on: %.400s",
                            sep, ls);
            sep = "; and it ";
        }
        if (worse && len < (int)sizeof(msg))
            snprintf(msg + len, sizeof(msg) - (size_t)len,
                     "%sis `%s`, where its contract says `%s`", sep, now, e->stamp);
        char related[400];
        Iron_Span rel;
        memset(&rel, 0, sizeof(rel));
        if (cause.line) {
            rel = cause;
            snprintf(related, sizeof(related), "`%s` comes from here", cause_item);
        } else if (worse && fn->stamp == IRON_BORROW_STAMP_UNVERIFIED && fn->reason_code) {
            rel = fn->reason_span;
            snprintf(related, sizeof(related), "E%04d: %.300s", fn->reason_code,
                     fn->reason_message ? fn->reason_message : "");
        }
        char help[700];
        if (worse && !fn->full && fn->unverified_path && fn->stamp != IRON_BORROW_STAMP_UNVERIFIED)
            snprintf(help, sizeof(help), "it reaches %.300s. If the change is meant, run "
                     "`iron check --update-contracts`: calls from outside are then checked "
                     "against the new contract", fn->unverified_path);
        else
            snprintf(help, sizeof(help), "if the change is meant, run `iron check "
                     "--update-contracts`%s: calls from outside are then checked against the "
                     "new contract", l->own ? "" : " in the vendored package");
        iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT, at, msg,
                               label, rel, rel.line ? related : NULL, NULL, help);
        return WIDER;
    }
    if (!nw && !stamp_differs) return SAME;
    if (l->own) {
        char msg[1600];
        int len = snprintf(msg, sizeof(msg), "`%s` ", fn->name);
        if (nw)
            len += snprintf(msg + len, sizeof(msg) - (size_t)len,
                            "does less than its contract says, which still states: %.600s", nw);
        if (nw && stamp_differs) len += snprintf(msg + len, sizeof(msg) - (size_t)len, "; and it ");
        if (stamp_differs)
            snprintf(msg + len, sizeof(msg) - (size_t)len, "is `%s`, where its contract says `%s`",
                     now, e->stamp);
        Iron_Span none;
        memset(&none, 0, sizeof(none));
        iron_diag_emit_labeled(diags, arena, IRON_DIAG_NOTE, IRON_ERR_BORROW_CONTRACT, at, msg,
                               label, none, NULL, NULL, NULL);
    }
    return NARROWER;
}

static int cmp_lines(const void *a, const void *b) {
    return strcmp(((const Line *)a)->key, ((const Line *)b)->key);
}

static void write_file(const Loaded *l, const Iron_BorrowResult *result, Iron_Arena *arena,
                       Iron_DiagList *diags) {
    Line *lines = BORROW_ARRAY(arena, Line, (size_t)(result->count ? result->count : 1));
    int count = 0;
    for (int i = 0; i < result->count; i++) {
        const Iron_BorrowFunc *fn = &result->funcs[i];
        if (!has_contract(fn->decl) ||
            iron_borrow_contract_package_of(fn->decl->span.filename) != l->package)
            continue;
        lines[count].key = contract_key(fn->decl, arena);
        lines[count].stamp = stamp_text(fn);
        lines[count].summary = fn->summary ? fn->summary : "none";
        count++;
    }
    qsort(lines, (size_t)count, sizeof(Line), cmp_lines);
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", l->path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        fprintf(f, "# Borrow-check contracts of the public functions of this package (manual 6.9.17).\n"
                   "# Written by `iron check --update-contracts`: commit it with the code, do not edit it.\n"
                   "format %d\nrules %u\n\n", IRON_STUB_BORROW_VERSION,
                (unsigned)iron_borrow_cache_rules_version());
        for (int i = 0; i < count; i++) {
            if (strcmp(lines[i].summary, "none") == 0)
                fprintf(f, "%s %s\n", lines[i].key, lines[i].stamp);
            else
                fprintf(f, "%s %s: %s\n", lines[i].key, lines[i].stamp, lines[i].summary);
        }
    }
    bool ok = f && fclose(f) == 0;
#ifdef _WIN32
    ok = ok && MoveFileExA(tmp, l->path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    ok = ok && rename(tmp, l->path) == 0;
#endif
    if (!ok) {
        remove(tmp);
        char msg[700];
        snprintf(msg, sizeof(msg), "cannot write `%s`: %s", l->display, strerror(errno));
        file_diag(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_CONTRACT_FILE, l, 0, msg, NULL);
        return;
    }
    fprintf(stderr, "Updated %s: %d contract%s\n", l->display, count, count == 1 ? "" : "s");
}

bool iron_borrow_contracts_compare(void) {
    for (int k = 0; g_loaded && k < g_loaded_count; k++)
        if (g_loaded[k].usable || (g_loaded[k].own && g_update)) return true;
    return false;
}

void iron_borrow_contracts_check(Iron_Program *program, const Iron_BorrowResult *result,
                                 Iron_Arena *arena, Iron_DiagList *diags, bool clean) {
    (void)program;
    if (!g_loaded || !result) return;
    iron_borrow_summaries_set_caller(result->summaries, NULL);
    for (int k = 0; k < g_loaded_count; k++) {
        Loaded *l = &g_loaded[k];
        if (l->own && g_update) {
            if (clean && l->path) write_file(l, result, arena, diags);
            continue;
        }
        if (!l->usable || !clean) continue;
        int stale = 0;
        for (int i = 0; i < result->count; i++) {
            const Iron_BorrowFunc *fn = &result->funcs[i];
            if (!has_contract(fn->decl) ||
                iron_borrow_contract_package_of(fn->decl->span.filename) != l->package)
                continue;
            ptrdiff_t at = hmgeti(l->by_decl, fn->decl);
            if (at < 0) {
                if (!l->own) continue;
                stale++;
                char msg[600];
                snprintf(msg, sizeof(msg), "`%s` is public and `%s` states no contract for it",
                         fn->name, l->display);
                Iron_Span sp = iron_span_make(fn->decl->span.filename, fn->decl->span.line,
                                              fn->decl->span.col, fn->decl->span.line,
                                              fn->decl->span.col);
                iron_diag_emit(diags, arena, IRON_DIAG_NOTE, IRON_ERR_BORROW_CONTRACT, sp,
                               iron_arena_strdup(arena, msg, strlen(msg)), NULL);
                continue;
            }
            /* A widening is its own error; anything else only dates the file. */
            if (compare(l, &l->lines[l->by_decl[at].value], fn, result->summaries, arena,
                        diags) == NARROWER && l->own)
                stale++;
        }
        for (int i = 0; l->own && i < l->line_count; i++) {
            if (l->lines[i].decl) continue;
            stale++;
            char msg[700];
            snprintf(msg, sizeof(msg), "`%s` states a contract for `%.300s`, which is not a "
                     "public function of the package", l->display, l->lines[i].key);
            file_diag(diags, arena, IRON_DIAG_NOTE, IRON_ERR_BORROW_CONTRACT, l, l->lines[i].line,
                      msg, NULL);
        }
        if (stale > 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "`%s` is out of date: %d contract%s differ%s from the "
                     "public functions of the package", l->display, stale,
                     stale == 1 ? "" : "s", stale == 1 ? "s" : "");
            stale_diag(diags, arena, l, 0, msg);
        }
    }
}
