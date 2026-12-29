/* borrow_ratchet.c — reasons on vouches, the ratchet of verified code
 * (#1128). See borrow_ratchet.h. */
#include "analyzer/borrow_ratchet.h"
#include "analyzer/borrow_config.h"
#include "analyzer/method_index.h"

#include <ctype.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

static _Thread_local Iron_VouchReasons g_reasons;
static _Thread_local char             *g_file;
static _Thread_local bool              g_update;
static _Thread_local bool              g_report_new;

void iron_borrow_ratchet_config_reset(void) {
    g_reasons = IRON_VOUCH_REASON_OPTIONAL;
    free(g_file);
    g_file = NULL;
    g_update = false;
    g_report_new = false;
}

void iron_borrow_ratchet_config_set_reasons(Iron_VouchReasons reasons) { g_reasons = reasons; }

bool iron_borrow_ratchet_config_set_reasons_arg(const char *arg) {
    if (!arg) return false;
    if (strcmp(arg, "required") == 0) g_reasons = IRON_VOUCH_REASON_REQUIRED;
    else if (strcmp(arg, "issue") == 0) g_reasons = IRON_VOUCH_REASON_ISSUE;
    else return false;
    return true;
}

bool iron_borrow_ratchet_config_set_file(const char *path) {
    free(g_file);
    g_file = path && path[0] ? strdup(path) : NULL;
    return g_file != NULL;
}

void iron_borrow_ratchet_config_set_update(bool update) { g_update = update; }
bool iron_borrow_ratchet_config_file_set(void) { return g_file != NULL; }
void iron_borrow_ratchet_config_set_report_new(bool report) { g_report_new = report; }

/* ── Vouches ─────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_Node      *owner;    /* the function, method or object */
    const Iron_Directive *dir;
    const char           *name;     /* `f`, `T.m` or `object T` */
    bool                  needed;   /* some function it covers has a finding */
} Vouch;

static Iron_Span directive_span(const Iron_Node *owner, const Iron_Directive *d) {
    Iron_Span s;
    memset(&s, 0, sizeof(s));
    s.filename = owner->span.filename;
    s.line = s.end_line = d->line ? d->line : owner->span.line;
    s.col = s.end_col = 1;
    return s;
}

/* `#123`, or a link. */
static bool names_issue(const char *r, size_t n) {
    for (size_t i = 0; i + 1 < n; i++)
        if (r[i] == '#' && isdigit((unsigned char)r[i + 1])) return true;
    for (size_t i = 0; i + 3 <= n; i++)
        if (memcmp(r + i, "://", 3) == 0) return true;
    return false;
}

static void check_vouches(const Iron_Program *program, Iron_BorrowResult *result,
                          Iron_Arena *arena, Iron_DiagList *diags, bool ratchet) {
    Vouch *vouches = NULL;
    int count = 0, cap = 0;
    bool changed = iron_borrow_config_changed_loaded();
    Iron_ObjectIndex *objects = NULL;   /* built for the first vouched function */
    for (int u = 0; u < result->count; u++) {
        Iron_BorrowFunc *fn = &result->funcs[u];
        if (!fn->enforcement.vouched || fn->library) continue;
        if (!objects)
            objects = iron_object_index_new(program->decls,
                                            program->decl_count + program->prelude_decl_count);
        const Iron_Node *owner = NULL;
        const Iron_Directive *dir = iron_borrow_vouch_directive(objects, fn->decl, &owner);
        if (!dir) continue;
        size_t len = 0;
        const char *reason = iron_borrow_vouch_reason(dir, &len);
        fn->vouch_reason = iron_arena_strdup(arena, reason, len);
        fn->vouch_needed = fn->violations > 0 || fn->incomplete || fn->unproved;
        fn->vouch_new = changed && iron_borrow_config_lines_changed(owner->span.filename,
                                                                    dir->line, dir->line);
        if (fn->group != IRON_BORROW_GROUP_PACKAGE) continue;
        int k = 0;
        while (k < count && vouches[k].owner != owner) k++;
        if (k == count) {
            if (count == cap) {
                int ncap = cap ? cap * 2 : 8;
                Vouch *grown = (Vouch *)realloc(vouches, sizeof(*grown) * (size_t)ncap);
                if (!grown) break;
                vouches = grown;
                cap = ncap;
            }
            const char *name = fn->name;
            if (owner->kind == IRON_NODE_OBJECT_DECL) {
                const char *on = ((const Iron_ObjectDecl *)owner)->name;
                char buf[300];
                snprintf(buf, sizeof(buf), "object %s", on ? on : "?");
                name = iron_arena_strdup(arena, buf, strlen(buf));
            }
            vouches[count++] = (Vouch){ owner, dir, name, false };
        }
        if (fn->vouch_needed) vouches[k].needed = true;
    }

    for (int k = 0; k < count; k++) {
        const Vouch *v = &vouches[k];
        Iron_Span span = directive_span(v->owner, v->dir);
        size_t len = 0;
        const char *reason = iron_borrow_vouch_reason(v->dir, &len);
        char msg[800];
        if (g_reasons != IRON_VOUCH_REASON_OPTIONAL && len == 0) {
            snprintf(msg, sizeof(msg),
                     "`//iron:noborrow` on `%s` gives no reason: this package asks every vouch "
                     "to say why the checker cannot verify the code", v->name);
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_VOUCH_REASON, span,
                           iron_arena_strdup(arena, msg, strlen(msg)),
                           g_reasons == IRON_VOUCH_REASON_ISSUE
                               ? "write `//iron:noborrow: #123 <why>`, naming the issue that tracks it"
                               : "write `//iron:noborrow: <why the checker cannot verify it>`");
        } else if (g_reasons == IRON_VOUCH_REASON_ISSUE && !names_issue(reason, len)) {
            snprintf(msg, sizeof(msg),
                     "`//iron:noborrow` on `%s` names no issue: this package asks every vouch "
                     "to name the issue that tracks it", v->name);
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_VOUCH_REASON, span,
                           iron_arena_strdup(arena, msg, strlen(msg)),
                           "add `#<number>` or a link to the issue to the reason");
        }
        if (ratchet && !v->needed) {
            snprintf(msg, sizeof(msg),
                     "`//iron:noborrow` on `%s` is not needed: the checker finds nothing in it "
                     "to vouch for", v->name);
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_VOUCH_UNNEEDED, span,
                           iron_arena_strdup(arena, msg, strlen(msg)),
                           "remove it: the code is then verified, and counts toward the ratchet");
        }
        if (g_report_new && changed &&
            iron_borrow_config_lines_changed(v->owner->span.filename, v->dir->line, v->dir->line)) {
            snprintf(msg, sizeof(msg), "`%s` is newly vouched for: %.*s", v->name,
                     len ? (int)(len > 500 ? 500 : len) : 15, len ? reason : "no reason given");
            iron_diag_emit(diags, arena, IRON_DIAG_NOTE, IRON_ERR_BORROW_VOUCH_REASON, span,
                           iron_arena_strdup(arena, msg, strlen(msg)), NULL);
        }
    }
    free(vouches);
    iron_object_index_free(objects);
}

/* ── The ratchet ─────────────────────────────────────────────────────────── */

typedef struct {
    const char *key;
    long        value;   /* -1 when absent */
    int         line;    /* 1-based, 0 when absent */
} Setting;

static char *read_all(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    for (size_t n; buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0;) {
        len += n;
        if (cap - len < 2) {
            char *grown = (char *)realloc(buf, cap * 2);
            if (!grown) { free(buf); buf = NULL; break; }
            buf = grown;
            cap *= 2;
        }
    }
    fclose(f);
    if (buf) buf[len] = '\0';
    return buf;
}

static const char *trim(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

/* Is this line `[borrow]`, another header, or neither (0)? */
static int header_kind(const char *line, size_t n) {
    const char *p = trim(line);
    if (*p != '[') return 0;
    return (strncmp(p, "[borrow]", 8) == 0 && (size_t)(p - line) + 8 <= n) ? 1 : 2;
}

/* The settings in the text's `[borrow]` table. `iron` validated the
 * values before ironc ran. */
static void read_settings(const char *text, Setting *s, int ns) {
    int lineno = 0;
    bool in_borrow = false;
    for (const char *p = text; *p;) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p) : strlen(p);
        lineno++;
        int h = header_kind(p, n);
        if (h) {
            in_borrow = h == 1;
        } else if (in_borrow) {
            const char *k = trim(p);
            for (int i = 0; i < ns; i++) {
                size_t kl = strlen(s[i].key);
                if (strncmp(k, s[i].key, kl) != 0) continue;
                const char *v = trim(k + kl);
                if (*v != '=') continue;
                s[i].value = strtol(trim(v + 1), NULL, 10);
                s[i].line = lineno;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
}

/* The text with each setting's line replaced by `key = value`, or added
 * after the `[borrow]` header, or a `[borrow]` table at the end. */
static char *rewrite(const char *text, const Setting *s, const long *values, int ns) {
    size_t tl = strlen(text);
    size_t cap = tl + 256 + (size_t)ns * 64;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t o = 0;
    int lineno = 0;
    bool seen_header = false;
    for (const char *p = text; *p;) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p) : strlen(p);
        lineno++;
        bool replaced = false;
        for (int i = 0; i < ns; i++) {
            if (s[i].line != lineno) continue;
            o += (size_t)snprintf(out + o, cap - o, "%s = %ld", s[i].key, values[i]);
            replaced = true;
        }
        if (!replaced) {
            memcpy(out + o, p, n);
            o += n;
        }
        if (eol) out[o++] = '\n';
        if (!seen_header && header_kind(p, n) == 1) {
            seen_header = true;
            if (!eol) out[o++] = '\n';
            for (int i = 0; i < ns; i++)
                if (!s[i].line) o += (size_t)snprintf(out + o, cap - o, "%s = %ld\n", s[i].key, values[i]);
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (!seen_header) {
        if (o && out[o - 1] != '\n') out[o++] = '\n';
        o += (size_t)snprintf(out + o, cap - o, "\n[borrow]\n");
        for (int i = 0; i < ns; i++) o += (size_t)snprintf(out + o, cap - o, "%s = %ld\n", s[i].key, values[i]);
    }
    out[o] = '\0';
    return out;
}

static bool write_text(const char *path, const char *text) {
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fputs(text, f) >= 0;
    ok = fclose(f) == 0 && ok;
#ifdef _WIN32
    ok = ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    ok = ok && rename(tmp, path) == 0;
#endif
    if (!ok) remove(tmp);
    return ok;
}

/* The numbers in the file, whose text goes to `*text` (NULL: none). Is
 * there a ratchet? */
static bool ratchet_open(Setting s[2], char **text) {
    s[0] = (Setting){ "min_verified", -1, 0 };
    s[1] = (Setting){ "min_fully_verified", -1, 0 };
    *text = g_file ? read_all(g_file) : NULL;
    if (*text) read_settings(*text, s, 2);
    return *text && (g_update || s[0].line || s[1].line);
}

bool iron_borrow_ratchet_counts(void) {
    Setting s[2];
    char *text = NULL;
    bool ratchet = ratchet_open(s, &text);
    free(text);
    return ratchet;
}

void iron_borrow_ratchet_check(const Iron_Program *program, Iron_BorrowResult *result,
                               Iron_Arena *arena, Iron_DiagList *diags, bool clean) {
    if (!result) return;
    Setting s[2];
    char *text = NULL;
    bool ratchet = ratchet_open(s, &text);
    check_vouches(program, result, arena, diags, ratchet && clean);
    if (!ratchet || !clean) {
        free(text);
        return;
    }

    long counts[2] = { 0, 0 };
    for (int u = 0; u < result->count; u++) {
        const Iron_BorrowFunc *fn = &result->funcs[u];
        if (fn->group != IRON_BORROW_GROUP_PACKAGE) continue;
        if (fn->stamp == IRON_BORROW_STAMP_VERIFIED) counts[0]++;
        if (fn->fully_verified) counts[1]++;
    }
    static const char *const what[2] = { "verified", "fully verified" };
    long values[2];
    for (int i = 0; i < 2; i++) {
        values[i] = s[i].value > counts[i] ? s[i].value : counts[i];
        Iron_Span span;
        memset(&span, 0, sizeof(span));
        span.filename = "iron.toml";
        span.line = span.end_line = (uint32_t)s[i].line;
        char msg[400], help[300];
        if (s[i].line && counts[i] < s[i].value) {
            snprintf(msg, sizeof(msg),
                     "the package has %ld %s functions, fewer than `%s = %ld`", counts[i], what[i],
                     s[i].key, s[i].value);
            snprintf(help, sizeof(help),
                     "`iron check --report-borrow` lists the functions that are not %s: make the "
                     "one that lost it pass again, or lower `%s` in the same change", what[i],
                     s[i].key);
            iron_diag_emit_outside(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_RATCHET, span,
                                   iron_arena_strdup(arena, msg, strlen(msg)),
                                   iron_arena_strdup(arena, help, strlen(help)));
        } else if (s[i].line && counts[i] > s[i].value && !g_update) {
            snprintf(msg, sizeof(msg), "the package has %ld %s functions, more than `%s = %ld`",
                     counts[i], what[i], s[i].key, s[i].value);
            iron_diag_emit_outside(diags, arena, IRON_DIAG_NOTE, IRON_ERR_BORROW_RATCHET, span,
                                   iron_arena_strdup(arena, msg, strlen(msg)),
                                   "run `iron check --update-ratchet` to raise it");
        }
    }
    if (g_update && (values[0] != s[0].value || values[1] != s[1].value)) {
        char *out = rewrite(text, s, values, 2);
        if (out && write_text(g_file, out)) {
            fprintf(stderr, "Updated iron.toml: min_verified = %ld, min_fully_verified = %ld\n",
                    values[0], values[1]);
        } else {
            Iron_Span span;
            memset(&span, 0, sizeof(span));
            span.filename = "iron.toml";
            iron_diag_emit_outside(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_RATCHET, span,
                                   "`iron.toml` could not be written", NULL);
        }
        free(out);
    }
    free(text);
}
