#include "analyzer/borrow.h"
#include "analyzer/check_reuse.h"
#include "analyzer/borrow_lent.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_elide.h"
#include "analyzer/borrow_entry.h"
#include "analyzer/borrow_contract.h"
#include "analyzer/borrow_ratchet.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/method_index.h"
#include "hir/stdlib_origin.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline bool cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

const char *iron_borrow_stamp_name(Iron_BorrowStamp stamp) {
    switch (stamp) {
        case IRON_BORROW_STAMP_VERIFIED:   return "verified";
        case IRON_BORROW_STAMP_VOUCHED:    return "vouched";
        case IRON_BORROW_STAMP_UNVERIFIED: return "unverified";
        case IRON_BORROW_STAMP_FOREIGN:    return "foreign";
    }
    return "?";
}

const char *iron_borrow_group_name(Iron_BorrowGroup g) {
    return g == IRON_BORROW_GROUP_STDLIB ? "stdlib"
         : g == IRON_BORROW_GROUP_LIBRARY ? "library"
         : g == IRON_BORROW_GROUP_VENDOR ? "vendor" : "package";
}

/* ── Which declarations are analyzed ─────────────────────────────────────── */

static bool empty_block(const Iron_Node *body) {
    return body && body->kind == IRON_NODE_BLOCK && ((const Iron_Block *)body)->stmt_count == 0;
}

static bool is_stub_file(const char *filename) {
    size_t len = filename ? strlen(filename) : 0;
    if (len >= 10 && strcmp(filename + len - 10, ".iron-stub") == 0) return true;
    return iron_stdlib_origin_is_stub_file(filename);
}

/* No Iron body to analyze: an `extern func`, a runtime stub of the standard
 * library, a declaration read from a library's `.iron-stub`. The test for a
 * runtime stub is the one lowering uses (hir_lower.c): a generic instance made
 * from a stub has its body here, even an empty one (#1694). */
bool iron_borrow_decl_is_foreign(const Iron_Node *d) {
    /* A body set aside (stdlib_reach.h) is still an Iron body: calls
     * resolve to it as they would to the whole function. */
    if (iron_decl_body_elided(d)) return false;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        if (fd->is_extern || !fd->body) return true;
        return !fd->is_generic_instance && empty_block(fd->body) && is_stub_file(fd->span.filename);
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (!md->body) return true;
        return !md->is_generic_instance && empty_block(md->body) && is_stub_file(md->span.filename);
    }
    return false;
}

/* A `drop` or `copy` block declared in a library's `.iron-stub`: the block
 * is in the library's archive and a consumer runs it for each value of the
 * type (#1611). */
bool iron_borrow_decl_is_library_block(const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_METHOD_DECL) return false;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
    return (md->is_drop || md->is_copy) && empty_block(md->body) &&
           iron_origin_is_other_library(md->span.filename);
}

static bool decl_is_unit(const Iron_Node *d) {
    if (!d) return false;
    /* The stamps above its object speak for a block of a library stub, and
     * the reach pass makes a unit of each (borrow_reach.c): the declaration
     * states nothing of its own. */
    if (iron_borrow_decl_is_library_block(d)) return false;
    /* Nor does the function a stub lists the types of its `//iron:changes`
     * lines with: it is no function of the library. */
    if (d->kind == IRON_NODE_FUNC_DECL &&
        iron_origin_is_stub_changes_types(d->span.filename, ((const Iron_FuncDecl *)d)->name))
        return false;
    /* Nor the one a stub declares the library's initialization with
     * (#1612): no code of the program calls it. */
    if (d->kind == IRON_NODE_FUNC_DECL &&
        iron_origin_is_stub_library_init(d->span.filename, ((const Iron_FuncDecl *)d)->name))
        return false;
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:
        case IRON_NODE_METHOD_DECL:
            return true;
        case IRON_NODE_VAL_DECL:
            return ((const Iron_ValDecl *)d)->init != NULL;
        case IRON_NODE_VAR_DECL:
            return ((const Iron_VarDecl *)d)->init != NULL;
        default:
            return false;
    }
}

static const char *unit_name(const Iron_Node *d, Iron_Arena *arena) {
    char buf[512];
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL: {
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
            if (fd->is_test)
                snprintf(buf, sizeof(buf), "test \"%s\"", fd->test_name ? fd->test_name : "");
            else
                snprintf(buf, sizeof(buf), "%s", fd->name ? fd->name : "?");
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
            snprintf(buf, sizeof(buf), "%s.%s", md->type_name ? md->type_name : "?",
                     md->is_drop ? "drop" : md->is_copy ? "copy"
                                 : md->method_name ? md->method_name : "?");
            break;
        }
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            snprintf(buf, sizeof(buf), "global %s", vd->name ? vd->name : "(tuple)");
            break;
        }
        default: {
            const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
            snprintf(buf, sizeof(buf), "global %s", vd->name ? vd->name : "?");
            break;
        }
    }
    return iron_arena_strdup(arena, buf, strlen(buf));
}

static Iron_BorrowGroup unit_group(const char *filename) {
    if (!filename) return IRON_BORROW_GROUP_PACKAGE;
    size_t len = strlen(filename);
    if (len >= 10 && strcmp(filename + len - 10, ".iron-stub") == 0)
        return IRON_BORROW_GROUP_LIBRARY;
    if (iron_stdlib_origin_classify(filename) == 1) return IRON_BORROW_GROUP_STDLIB;
    if (strncmp(filename, "vendor/", 7) == 0) return IRON_BORROW_GROUP_VENDOR;
    return IRON_BORROW_GROUP_PACKAGE;
}

/* ── The pass ────────────────────────────────────────────────────────────── */

/* The violations found in one function, in the order the rules reported
 * them (arena-owned). */
typedef struct Iron_BorrowLog {
    Iron_BorrowViolation *items;
    int                   count;
    int                   cap;
    bool                  failed;
} Iron_BorrowLog;

/* Every rule, on one function. */
static void run_rules(Iron_BorrowFunc *fn, Iron_Program *program,
                      struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                      Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    iron_borrow_rule_raw(fn, arena, diags);
    iron_borrow_rule_empty(fn, arena, diags, cancel_flag);
    iron_borrow_rule_consume(fn, summaries, arena, diags, cancel_flag);
    iron_borrow_rule_loans(fn, program, summaries, arena, diags, cancel_flag);
    iron_borrow_rule_structural(fn, program, summaries, arena, diags);
    iron_borrow_rule_operands(fn, summaries, arena, diags);
    iron_borrow_rule_threads(fn, program, summaries, arena, diags, cancel_flag);
}

bool iron_borrow_violation_at(const Iron_BorrowFunc *fn, int code, Iron_Span span) {
    for (int i = 0; fn && fn->log && i < fn->log->count; i++) {
        const Iron_BorrowViolation *v = &fn->log->items[i];
        if (v->code == code && v->span.line == span.line && v->span.col == span.col) return true;
    }
    return false;
}

bool iron_borrow_violation_within(const Iron_BorrowFunc *fn, int code, Iron_Span span) {
    for (int i = 0; fn && fn->log && i < fn->log->count; i++) {
        const Iron_BorrowViolation *v = &fn->log->items[i];
        Iron_Span at = v->span;
        if (v->code != code || at.line < span.line || (at.line == span.line && at.col < span.col) ||
            at.line > span.end_line || (at.line == span.end_line && at.col > span.end_col))
            continue;
        if (at.filename == span.filename ||
            (at.filename && span.filename && strcmp(at.filename, span.filename) == 0))
            return true;
    }
    return false;
}

/* A violation already recorded for this place becomes an error on every
 * build: a second rule found the same place wrong, and its finding is one
 * (the turns of a parallel `for`, #2216). False when none is recorded. */
bool iron_borrow_violation_promote(Iron_BorrowFunc *fn, int code, Iron_Span span) {
    for (int i = 0; fn && fn->log && i < fn->log->count; i++) {
        Iron_BorrowViolation *v = &fn->log->items[i];
        if (v->code == code && v->span.line == span.line && v->span.col == span.col) {
            v->always = true;
            return true;
        }
    }
    return false;
}

/* Takes back the violations recorded at `span` for one that is an error of
 * every build. False when one of them is that already, or none is there. */
bool iron_borrow_violation_yield(Iron_BorrowFunc *fn, int code, Iron_Span span) {
    if (!iron_borrow_violation_at(fn, code, span)) return false;
    for (int pass = 0; pass < 2; pass++) {
        int kept = 0;
        for (int i = 0; i < fn->log->count; i++) {
            const Iron_BorrowViolation *v = &fn->log->items[i];
            bool there = v->code == code && v->span.line == span.line && v->span.col == span.col;
            if (pass == 0) {
                if (there && v->always) return false;
            } else if (!there) {
                fn->log->items[kept++] = *v;
            }
        }
        if (pass == 1) {
            fn->violations -= fn->log->count - kept;
            fn->log->count = kept;
        }
    }
    return true;
}

int iron_borrow_violations_always(const Iron_BorrowFunc *fn) {
    int n = 0;
    for (int i = 0; fn->log && i < fn->log->count; i++) n += fn->log->items[i].always;
    return n;
}

/* What a violation does to the function's stamp, whatever the enforcement. */
static void account(Iron_BorrowFunc *fn, Iron_Arena *arena, int code, Iron_Span span,
                    const char *message) {
    if (fn->violations++ == 0) {
        fn->reason_code = code;
        fn->reason_span = span;
        fn->reason_message = message ? iron_arena_strdup(arena, message, strlen(message)) : NULL;
    }
    if (!fn->enforcement.vouched) fn->stamp = IRON_BORROW_STAMP_UNVERIFIED;
}

/* A violation is an error only where the checker is enforced. */
static void emit(const Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                 const Iron_BorrowViolation *v) {
    if (fn->enforcement.vouched) return;
    if (fn->enforcement.mode == IRON_BORROW_OFF && (!v->always || iron_borrow_config_waived())) return;
    /* (iron_borrow_call_unproved) */
    if (v->code == IRON_ERR_BORROW_STRICT_CALL && fn->enforcement.mode != IRON_BORROW_STRICT) return;
    Iron_DiagLevel level = v->code == IRON_WARN_BORROW_EMPTY_LIST ? IRON_DIAG_WARNING : IRON_DIAG_ERROR;
    /* B3 in the body of a lambda that was read with its arguments in the
     * place of its parameters (#2677): the step that says where it runs and
     * what stands for what is the note, since the names of the message are
     * those of the arguments. */
    const char *note = NULL;
    for (int i = 0; v->code == IRON_ERR_BORROW_STRUCTURAL && !note && i < v->step_count; i++)
        if (v->steps[i].role && strcmp(v->steps[i].role, "related") == 0) note = v->steps[i].label;
    iron_diag_emit_path(diags, arena, level, v->code, v->span, v->message, v->label,
                        v->related_span, v->related_label, note, v->hint, v->steps,
                        v->step_count);
}

static const char *log_str(Iron_Arena *arena, const char *s) {
    return s ? iron_arena_strdup(arena, s, strlen(s)) : NULL;
}

static bool log_add(Iron_BorrowLog *log, Iron_Arena *arena, const Iron_BorrowViolation *v) {
    if (log->count == log->cap) {
        int cap = log->cap ? log->cap * 2 : 4;
        Iron_BorrowViolation *items = (Iron_BorrowViolation *)iron_arena_alloc(
            arena, sizeof(Iron_BorrowViolation) * (size_t)cap, _Alignof(Iron_BorrowViolation));
        if (!items) { log->failed = true; return false; }
        if (log->count) memcpy(items, log->items, sizeof(Iron_BorrowViolation) * (size_t)log->count);
        log->items = items;
        log->cap = cap;
    }
    Iron_BorrowViolation *dst = &log->items[log->count++];
    *dst = *v;
    dst->message = log_str(arena, v->message);
    dst->label = log_str(arena, v->label);
    dst->related_label = log_str(arena, v->related_label);
    dst->hint = log_str(arena, v->hint);
    /* The steps were built in the arena by the door: they live as long. */
    return true;
}

Iron_BorrowResult *iron_borrow_check(Iron_Program *program, Iron_Arena *arena,
                                     Iron_DiagList *diags,
                                     const _Atomic bool *cancel_flag) {
    return iron_borrow_check_cached(program, arena, diags, cancel_flag, false);
}

/* Analyzes one function, or replays its result from the cache. */
static void check_unit(Iron_BorrowResult *result, int u, Iron_Program *program,
                       Iron_Arena *arena, Iron_DiagList *diags, const _Atomic bool *cancel_flag,
                       Iron_BorrowCache *cache, const Iron_BorrowKeys *keys) {
    Iron_BorrowFunc *fn = &result->funcs[u];
    /* No body: a library function keeps the stamp its stub recorded. */
    if (fn->stamp == IRON_BORROW_STAMP_FOREIGN || fn->library) return;
    /* Known to have nothing to report (check_reuse.h). */
    if (iron_check_reuse_held(fn->decl)) {
        result->loaded++;
        fn->loaded = true;
        return;
    }
    /* A summary that may lack facts proves nothing about the function it
     * belongs to, nor about a function that calls it. */
    const Iron_BorrowSummary *own = iron_borrow_summary_of(result->summaries, fn->decl);
    if (own && own->incomplete) fn->incomplete = true;
    bool cacheable = !fn->incomplete && cache && keys && iron_borrow_keys_cacheable(keys, u);
    uint64_t key = 0;
    if (cacheable) {
        key = iron_borrow_key(keys, u);
        Iron_BorrowViolation *found = NULL;
        int count = 0;
        if (iron_borrow_cache_lookup(cache, keys, u, key, fn, arena, &found, &count)) {
            for (int i = 0; i < count; i++) {
                /* The stored path comes back as noted steps: the door then
                 * builds the same path it built when the rule ran. */
                for (int k = 0; k < found[i].step_count; k++)
                    iron_borrow_note_step(fn, found[i].steps[k].role, found[i].steps[k].span,
                                          found[i].steps[k].label);
                /* An error of every build is one when it is replayed. */
                if (found[i].always)
                    iron_borrow_violation_always(fn, arena, diags, found[i].code, found[i].span,
                                                 found[i].message, found[i].label,
                                                 found[i].related_span, found[i].related_label,
                                                 found[i].hint);
                else
                    iron_borrow_violation_labeled(fn, arena, diags, found[i].code, found[i].span,
                                                  found[i].message, found[i].label,
                                                  found[i].related_span, found[i].related_label,
                                                  found[i].hint);
            }
            result->loaded++;
            fn->loaded = true;
            return;
        }
    }
    /* A call in the body reads the callee's contract when it comes from
     * outside the callee's package (borrow_contract.h). */
    iron_borrow_summaries_set_caller(result->summaries, fn->decl);
    run_rules(fn, program, result->summaries, arena, diags, cancel_flag);
    iron_borrow_summaries_set_caller(result->summaries, NULL);
    result->analyzed++;
    if (fn->incomplete || fn->log->count > 0 || fn->log->failed) iron_check_reuse_told(fn->decl);
    if (fn->incomplete) {
        if (!fn->enforcement.vouched) fn->stamp = IRON_BORROW_STAMP_UNVERIFIED;
        return;
    }
    /* A rule that was cancelled stopped early: its result is not one. */
    if (cacheable && !cancel_requested(cancel_flag) && !fn->log->failed) {
        uint64_t layout = fn->log->count ? iron_borrow_key_layout(keys, u) : 0;
        iron_borrow_cache_store(cache, key, layout, fn, fn->log->items, fn->log->count);
    }
}

Iron_BorrowResult *iron_borrow_check_cached(Iron_Program *program, Iron_Arena *arena,
                                            Iron_DiagList *diags,
                                            const _Atomic bool *cancel_flag, bool in_memory) {
    Iron_BorrowResult *result = BORROW_ARRAY(arena, Iron_BorrowResult, 1);
    if (!program || cancel_requested(cancel_flag)) return result;
    const char *trace = getenv("IRON_BORROW_TRACE");
    clock_t started = trace ? clock() : 0;

    int total = program->decl_count + program->prelude_decl_count;
    /* Contracts are compared with, or written from, summaries worth the
     * name: those of a program that has no error yet. */
    bool clean = diags->error_count == 0;
    iron_borrow_stub_check(program, arena, diags);
    result->summaries = iron_borrow_summaries_build(program, arena, diags);
    iron_borrow_contracts_load(program, result->summaries, arena, diags);
    clock_t infer_started = trace ? clock() : 0;
    /* The inference reads the `drop` and `copy` blocks of the program
     * (borrow_operands.c), which are found through the program. What the
     * rules compute from the finished summaries starts again after it. */
    iron_borrow_structural_begin(result->summaries);
    iron_borrow_structural_set_program(program);
    iron_borrow_summaries_infer(program, result->summaries, arena, cancel_flag);
    iron_borrow_structural_begin(result->summaries);
    iron_borrow_structural_set_program(program);
    iron_borrow_structural_stub_check(arena, diags);
    clock_t infer_done = trace ? clock() : 0;
    int units = 0;
    for (int i = 0; i < total; i++)
        if (decl_is_unit(program->decls[i])) units++;
    if (units == 0) return result;
    result->funcs = BORROW_ARRAY(arena, Iron_BorrowFunc, (size_t)units);
    Iron_BorrowLog *logs = BORROW_ARRAY(arena, Iron_BorrowLog, (size_t)units);

    Iron_ObjectIndex *objects = iron_object_index_new(program->decls, total);
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!decl_is_unit(d)) continue;
        Iron_BorrowFunc *fn = &result->funcs[result->count];
        memset(fn, 0, sizeof(*fn));
        fn->decl = d;
        fn->name = unit_name(d, arena);
        fn->file = d->span.filename ? d->span.filename : "";
        fn->line = d->span.line;
        fn->group = unit_group(d->span.filename);
        fn->enforcement = iron_borrow_enforcement(objects, d);
        /* A body set aside is checked by nothing here, nor kept in the
         * cache: no kept function reaches it (stdlib_reach.h). */
        fn->stamp = iron_borrow_decl_is_foreign(d) || iron_decl_body_elided(d)
                                                   ? IRON_BORROW_STAMP_FOREIGN
                  : fn->enforcement.vouched  ? IRON_BORROW_STAMP_VOUCHED
                                             : IRON_BORROW_STAMP_VERIFIED;
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN)
            fn->library = iron_borrow_stub_stamp(d, &fn->stamp, &fn->full);
        const Iron_BorrowSummary *summary = iron_borrow_summary_of(result->summaries, d);
        fn->summary = iron_borrow_summary_text(summary, arena);
        fn->summary_declared = summary && summary->declared;
        fn->log = &logs[result->count];
        result->count++;
    }
    iron_object_index_free(objects);

    /* With a cache the functions are taken callees first, since a key
     * reads the stamps of what the function calls. No rule reads another
     * function's result while it runs, so without one the order does not
     * matter and no key is computed. */
    clock_t open_started = trace ? clock() : 0;
    int bodies = 0;
    for (int u = 0; u < result->count; u++) {
        const Iron_BorrowFunc *fn = &result->funcs[u];
        if (fn->stamp != IRON_BORROW_STAMP_FOREIGN && !fn->library &&
            (fn->decl->kind == IRON_NODE_FUNC_DECL || fn->decl->kind == IRON_NODE_METHOD_DECL))
            bodies++;
    }
    /* (In a check that keeps which functions have nothing to report, that
     * table takes the place of this one, whose keys cost what the rules do.) */
    Iron_BorrowCache *cache = iron_check_reuse_active() ? NULL
                                                        : iron_borrow_cache_open(in_memory, bodies);
    clock_t keys_started = trace ? clock() : 0;
    Iron_BorrowKeys *keys = cache ? iron_borrow_keys_build(program, result->funcs,
                                                           result->count, result->summaries,
                                                           arena) : NULL;
    if (cache && !keys) {
        iron_borrow_cache_close(cache);
        cache = NULL;
    }
    result->cached = cache != NULL;
    clock_t rules_started = trace ? clock() : 0;
    if (keys) {
        int groups = iron_borrow_keys_group_count(keys);
        for (int g = 0; g < groups && !cancel_requested(cancel_flag); g++) {
            int n;
            const int *members = iron_borrow_keys_group(keys, g, &n);
            for (int i = 0; i < n; i++)
                check_unit(result, members[i], program, arena, diags, cancel_flag, cache, keys);
        }
    } else {
        for (int u = 0; u < result->count && !cancel_requested(cancel_flag); u++)
            check_unit(result, u, program, arena, diags, cancel_flag, NULL, NULL);
    }
    clock_t close_started = trace ? clock() : 0;
    iron_borrow_keys_free(keys);
    iron_borrow_cache_close(cache);
    /* What a task is lent and the code beside it uses under another name:
     * read off the whole program on every check, never from the table. */
    iron_borrow_lent_check(program, result, arena, diags, cancel_flag);
    /* The rules are done: the effect table and the method index they
     * shared go with them, not with the next check on this thread. */
    iron_borrow_structural_end();
    clock_t close_done = trace ? clock() : 0;

    /* Reported in declaration order, whatever order they were found in. */
    for (int u = 0; u < result->count; u++) {
        Iron_BorrowFunc *fn = &result->funcs[u];
        for (int i = 0; i < fn->log->count; i++) emit(fn, arena, diags, &fn->log->items[i]);
        fn->log = NULL;
    }
    clock_t reach_started = trace ? clock() : 0;
    iron_borrow_reach(program, result, arena, diags, cancel_flag);
    if (!cancel_requested(cancel_flag)) {
        iron_borrow_contracts_check(program, result, arena, diags, clean);
        /* Reasons on vouches and the ratchet (borrow_ratchet.h). */
        iron_borrow_ratchet_check(program, result, arena, diags, clean);
    }

    if (trace) {
#define BORROW_MS(a, b) ((double)((b) - (a)) * 1000.0 / (double)CLOCKS_PER_SEC)
        clock_t done = clock();
        fprintf(stderr, "borrow-check: %.3f ms (summaries %.3f ms), %d analyzed, %d loaded; "
                "table read %.3f, keys %.3f, rules %.3f, table write %.3f, reach %.3f ms; "
                "%d stdlib bodies elided, %d fall-backs\n",
                BORROW_MS(started, done), BORROW_MS(infer_started, infer_done),
                result->analyzed, result->loaded, BORROW_MS(open_started, keys_started),
                BORROW_MS(keys_started, rules_started), BORROW_MS(rules_started, close_started),
                BORROW_MS(close_started, close_done), BORROW_MS(reach_started, done),
                iron_stdlib_elided_count(), iron_stdlib_elide_fallbacks());
#undef BORROW_MS
    }
    return result;
}

void iron_borrow_violation(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                           int code, Iron_Span span, const char *message, const char *hint) {
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(fn, arena, diags, code, span, message, NULL, none, NULL, hint);
}

/* ── The loan path ───────────────────────────────────────────────────────── */

const char *iron_borrow_rule_of_code(int code) {
    switch (code) {
        case IRON_ERR_BORROW_RAW_MEMORY:   return "B5";
        case IRON_ERR_BORROW_CONSUMED:     return "B2";
        case IRON_ERR_BORROW_OUTLIVES:     return "B1";
        case IRON_ERR_BORROW_STRUCTURAL:   return "B3";
        case IRON_ERR_BORROW_LONG_LIVED:   return "B4";
        case IRON_ERR_BORROW_NOT_SENDABLE:
        case IRON_ERR_BORROW_GLOBAL_RACE:  return "B7";
        case IRON_ERR_BORROW_STRICT_CALL:  return "strict";
        case IRON_WARN_BORROW_EMPTY_LIST:  return "empty";
        default:                           return NULL;
    }
}

void iron_borrow_note_step(Iron_BorrowFunc *fn, const char *role, Iron_Span span,
                           const char *label) {
    if (!fn || !role || span.line == 0 || fn->noted_count >= IRON_BORROW_MAX_NOTED) return;
    Iron_DiagStep *st = &fn->noted[fn->noted_count++];
    st->role = role;
    st->span = span;
    st->label = label;
}

static int role_rank(const char *role) {
    static const char *const order[] = { "creation", "origin", "end", "use", "related" };
    for (int i = 0; i < 5; i++)
        if (strcmp(role, order[i]) == 0) return i;
    return 5;
}

static bool same_span(Iron_Span a, Iron_Span b) {
    return a.line == b.line && a.col == b.col && a.end_line == b.end_line &&
           a.end_col == b.end_col;
}

/* The steps of one violation: what the rule noted, then its own span and
 * its related span in the role they play for that rule, sorted into path
 * order. B3's span is the change that ends the loan and its related span
 * the loop or the call that holds it; for B1 and B2 the span is the use and
 * the related span what ended the storage or the binding. */
static void build_steps(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_BorrowViolation *v) {
    Iron_DiagStep steps[IRON_BORROW_MAX_NOTED + 2];
    int n = 0;
    for (int i = 0; i < fn->noted_count; i++) steps[n++] = fn->noted[i];
    fn->noted_count = 0;
    const char *own = v->code == IRON_ERR_BORROW_STRUCTURAL ? "end" : "use";
    const char *rel = v->code == IRON_ERR_BORROW_STRUCTURAL ? "creation"
                    : (v->code == IRON_ERR_BORROW_CONSUMED || v->code == IRON_ERR_BORROW_OUTLIVES)
                        ? "end" : "related";
    bool have_own = false, have_rel = v->related_span.line == 0;
    for (int i = 0; i < n; i++) {
        if (same_span(steps[i].span, v->span)) have_own = true;
        if (!have_rel && same_span(steps[i].span, v->related_span)) have_rel = true;
    }
    if (!have_own) steps[n++] = (Iron_DiagStep){ own, v->span, v->label };
    if (!have_rel) steps[n++] = (Iron_DiagStep){ rel, v->related_span, v->related_label };
    /* Stable insertion sort: a handful of steps. */
    for (int i = 1; i < n; i++) {
        Iron_DiagStep x = steps[i];
        int j = i - 1;
        while (j >= 0 && role_rank(steps[j].role) > role_rank(x.role)) {
            steps[j + 1] = steps[j];
            j--;
        }
        steps[j + 1] = x;
    }
    Iron_DiagStep *out = (Iron_DiagStep *)iron_arena_alloc(arena, sizeof(Iron_DiagStep) * (size_t)n,
                                                           _Alignof(Iron_DiagStep));
    if (!out) return;
    for (int i = 0; i < n; i++) {
        out[i] = steps[i];
        out[i].label = log_str(arena, steps[i].label);
    }
    v->steps = out;
    v->step_count = n;
}

static void violation(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                      int code, Iron_Span span, const char *message,
                      const char *label, Iron_Span related_span,
                      const char *related_label, const char *hint, bool always) {
    if (!fn || fn->stamp == IRON_BORROW_STAMP_FOREIGN) { if (fn) fn->noted_count = 0; return; }
    Iron_BorrowViolation v = { code, span, message, label, related_span, related_label, hint,
                               NULL, 0, always };
    build_steps(fn, arena, &v);
    /* Kept for the end of the pass when the pass is running; if it cannot
     * be kept it is reported now, and the function is not cached. */
    bool kept = fn->log && log_add(fn->log, arena, &v);
    if (code == IRON_ERR_BORROW_STRICT_CALL) {
        if (!fn->unproved) {
            fn->unproved = message ? iron_arena_strdup(arena, message, strlen(message)) : "";
            fn->unproved_span = span;
        }
    } else if (code != IRON_WARN_BORROW_EMPTY_LIST) {
        account(fn, arena, code, span, message);
    }
    if (!kept) emit(fn, arena, diags, &v);
}

void iron_borrow_violation_labeled(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                                   int code, Iron_Span span, const char *message,
                                   const char *label, Iron_Span related_span,
                                   const char *related_label, const char *hint) {
    violation(fn, arena, diags, code, span, message, label, related_span, related_label, hint,
              false);
}

void iron_borrow_violation_always(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                                  int code, Iron_Span span, const char *message,
                                  const char *label, Iron_Span related_span,
                                  const char *related_label, const char *hint) {
    violation(fn, arena, diags, code, span, message, label, related_span, related_label, hint,
              true);
}

void iron_borrow_call_unproved(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                               Iron_Span span, const char *message, const char *label,
                               const char *hint) {
    Iron_Span none = { 0 };
    violation(fn, arena, diags, IRON_ERR_BORROW_STRICT_CALL, span, message, label, none, NULL, hint,
              false);
}

/* ── Report ──────────────────────────────────────────────────────────────── */

static int cmp_funcs(const void *a, const void *b) {
    const Iron_BorrowFunc *x = *(const Iron_BorrowFunc *const *)a;
    const Iron_BorrowFunc *y = *(const Iron_BorrowFunc *const *)b;
    if (x->group != y->group) return (int)x->group - (int)y->group;
    int c = strcmp(x->file, y->file);
    if (c) return c;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    return strcmp(x->name, y->name);
}

void iron_borrow_json_string(FILE *out, const char *s) {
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

/* The text report lists what its reader can act on: their own code, and
 * of a library the functions it did not verify. The rest is in the totals. */
static bool listed_in_text(const Iron_BorrowFunc *f) {
    if (f->group == IRON_BORROW_GROUP_STDLIB) return false;
    if (f->group == IRON_BORROW_GROUP_LIBRARY)
        return f->library && f->stamp == IRON_BORROW_STAMP_UNVERIFIED;
    return true;
}

void iron_borrow_report(const Iron_BorrowResult *result, FILE *out, bool json) {
    int count = result ? result->count : 0;
    const Iron_BorrowFunc **sorted =
        (const Iron_BorrowFunc **)malloc(sizeof(*sorted) * (size_t)(count ? count : 1));
    if (!sorted) return;
    int totals[IRON_BORROW_GROUP_COUNT][4] = {{0}};
    int full[IRON_BORROW_GROUP_COUNT] = {0};
    for (int i = 0; i < count; i++) {
        sorted[i] = &result->funcs[i];
        totals[sorted[i]->group][sorted[i]->stamp]++;
        if (sorted[i]->fully_verified) full[sorted[i]->group]++;
    }
    qsort(sorted, (size_t)count, sizeof(*sorted), cmp_funcs);

    if (json) {
        fputs("{\n  \"version\": 2,\n  \"functions\": [", out);
        for (int i = 0; i < count; i++) {
            const Iron_BorrowFunc *f = sorted[i];
            fputs(i ? ",\n    {" : "\n    {", out);
            fputs("\"group\": ", out);        iron_borrow_json_string(out, iron_borrow_group_name(f->group));
            fputs(", \"file\": ", out);       iron_borrow_json_string(out, f->file);
            fprintf(out, ", \"line\": %u", (unsigned)f->line);
            fputs(", \"name\": ", out);       iron_borrow_json_string(out, f->name);
            fputs(", \"stamp\": ", out);      iron_borrow_json_string(out, iron_borrow_stamp_name(f->stamp));
            if (f->library)
                fprintf(out, ", \"library\": true, \"full\": %s", f->full ? "true" : "false");
            fputs(", \"enforcement\": ", out);
            iron_borrow_json_string(out, iron_borrow_mode_name(f->enforcement.mode));
            fputs(", \"summary\": ", out);
            iron_borrow_json_string(out, f->summary ? f->summary : "none");
            fprintf(out, ", \"violations\": %d, \"reason\": ", f->violations);
            if (f->reason_code) {
                fprintf(out, "{\"code\": \"E%04d\", \"line\": %u, \"message\": ",
                        f->reason_code, (unsigned)f->reason_span.line);
                iron_borrow_json_string(out, f->reason_message);
                fputc('}', out);
            } else {
                fputs("null", out);
            }
            if (f->incomplete) fputs(", \"incomplete\": true", out);
            fprintf(out, ", \"fully_verified\": %s", f->fully_verified ? "true" : "false");
            if (f->vouch_reason) {
                fputs(", \"vouch\": {\"reason\": ", out);
                if (f->vouch_reason[0]) iron_borrow_json_string(out, f->vouch_reason);
                else fputs("null", out);
                fprintf(out, ", \"needed\": %s, \"new\": %s}", f->vouch_needed ? "true" : "false",
                        f->vouch_new ? "true" : "false");
            }
            if (f->unverified_path) {
                fputs(", \"unverified_path\": ", out);
                iron_borrow_json_string(out, f->unverified_path);
            }
            if (f->foreign_call_count > 0) {
                fputs(", \"foreign\": [", out);
                for (int k = 0; k < f->foreign_call_count; k++) {
                    if (k) fputs(", ", out);
                    iron_borrow_json_string(out, f->foreign_calls[k]);
                }
                fputc(']', out);
            }
            fprintf(out, ", \"origin\": \"%s\"", iron_borrow_origin_name(f->origin));
            fputc('}', out);
        }
        fputs(count ? "\n  ],\n" : "],\n", out);
        fputs("  \"totals\": {", out);
        for (int g = 0; g < IRON_BORROW_GROUP_COUNT; g++) {
            /* Present only for a program that consumes a library. */
            if (g == IRON_BORROW_GROUP_LIBRARY &&
                totals[g][0] + totals[g][1] + totals[g][2] + totals[g][3] == 0)
                continue;
            fprintf(out, "%s\n    \"%s\": {\"verified\": %d, \"vouched\": %d, "
                         "\"unverified\": %d, \"foreign\": %d}",
                    g ? "," : "", iron_borrow_group_name((Iron_BorrowGroup)g),
                    totals[g][IRON_BORROW_STAMP_VERIFIED], totals[g][IRON_BORROW_STAMP_VOUCHED],
                    totals[g][IRON_BORROW_STAMP_UNVERIFIED], totals[g][IRON_BORROW_STAMP_FOREIGN]);
        }
        fputs("\n  },\n  \"fully_verified\": {", out);
        for (int g = 0; g < 3; g++)
            fprintf(out, "%s\"%s\": %d", g ? ", " : "", iron_borrow_group_name((Iron_BorrowGroup)g), full[g]);
        fprintf(out, "},\n  \"foreign_boundary\": {\"runtime\": %d, \"extern\": %d, "
                     "\"assumed\": %d, \"functions\": [",
                result ? result->foreign_runtime : 0, result ? result->foreign_extern : 0,
                result ? result->foreign_assumed : 0);
        for (int i = 0; result && i < result->foreign_count; i++) {
            fputs(i ? ", {\"name\": " : "{\"name\": ", out);
            iron_borrow_json_string(out, result->foreign[i].name);
            fprintf(out, ", \"kind\": \"%s\"%s}", result->foreign[i].is_extern ? "extern" : "runtime",
                    result->foreign[i].assumed ? ", \"summary\": \"assumed\"" : "");
        }
        fputs("]}", out);
        fputs(",\n  \"entry\": ", out);
        iron_borrow_entry_json(out, result);
        fputs(",\n  \"rule_limits\": ", out);
        iron_borrow_rule_limits_json(out);
        fputs(",\n  \"elision\": ", out);
        iron_borrow_elide_report_rules(out, true);
        if (result && result->cached)
            fprintf(out, ",\n  \"cache\": {\"analyzed\": %d, \"loaded\": %d}",
                    result->analyzed, result->loaded);
        fputs("\n}\n", out);
        free(sorted);
        return;
    }

    /* Text: the functions the author can act on. The standard library is
     * some 1,400 lines of someone else's code, so it gets totals only. */
    int width = 4;
    for (int i = 0; i < count; i++) {
        if (!listed_in_text(sorted[i])) continue;
        int w = (int)strlen(sorted[i]->name);
        if (w > width) width = w;
    }
    if (width > 48) width = 48;
    for (int i = 0; i < count; i++) {
        const Iron_BorrowFunc *f = sorted[i];
        if (!listed_in_text(f)) continue;
        char where[600];
        snprintf(where, sizeof(where), "%s:%u", f->file, (unsigned)f->line);
        fprintf(out, "%-10s  %-*s  %s", iron_borrow_stamp_name(f->stamp), width, f->name, where);
        if (f->library)
            fprintf(out, "  [library%s]", f->full ? ", full" : "");
        else if (f->enforcement.mode != IRON_BORROW_OFF)
            fprintf(out, "  [%s]", iron_borrow_mode_name(f->enforcement.mode));
        fputc('\n', out);
        if (f->summary_declared || (f->summary && strcmp(f->summary, "none") != 0))
            fprintf(out, "            summary: %s\n", f->summary ? f->summary : "none");
        const Iron_BorrowSummary *summary = iron_borrow_summary_of(result->summaries, f->decl);
        for (int j = 0; summary && j < summary->task_fact_count; j++) {
            const Iron_TaskFact *fact = &summary->task_facts[j];
            if (fact->kind != IRON_TASK_TYPE && !iron_task_fact_object(fact->kind))
                fprintf(out, "            note: %s `%s` reaches a task (line %u)\n",
                        fact->kind == IRON_TASK_FIELD ? "field" : "interface", fact->name, fact->at.line);
        }
        if (f->vouch_reason)
            fprintf(out, "            vouch%s: %s%s\n", f->vouch_new ? " (new)" : "",
                    f->vouch_reason[0] ? f->vouch_reason : "no reason given",
                    f->vouch_needed ? "" : "; not needed: the checker finds nothing in it");
        if (f->reason_code && f->stamp == IRON_BORROW_STAMP_UNVERIFIED)
            fprintf(out, "            E%04d at line %u: %s\n", f->reason_code,
                    (unsigned)f->reason_span.line, f->reason_message ? f->reason_message : "");
        if (f->incomplete)
            fputs("            the analysis did not finish: nothing is proved about this function\n",
                  out);
        if (f->unverified_path)
            fprintf(out, "            not fully verified: reaches %s\n", f->unverified_path);
    }
    static const char *const labels[IRON_BORROW_GROUP_COUNT] = { "package", "vendored",
                                                                 "standard library", "libraries" };
    for (int g = 0; g < IRON_BORROW_GROUP_COUNT; g++) {
        int sum = totals[g][0] + totals[g][1] + totals[g][2] + totals[g][3];
        if (sum == 0 && g != IRON_BORROW_GROUP_PACKAGE) continue;
        fprintf(out, "%s: %d verified, %d vouched, %d unverified, %d foreign\n", labels[g],
                totals[g][IRON_BORROW_STAMP_VERIFIED], totals[g][IRON_BORROW_STAMP_VOUCHED],
                totals[g][IRON_BORROW_STAMP_UNVERIFIED], totals[g][IRON_BORROW_STAMP_FOREIGN]);
    }
    /* Every verified function is fully verified unless a line above says
     * otherwise; the total is per group, like the stamps. */
    for (int g = 0; g < 3; g++) {
        if (totals[g][IRON_BORROW_STAMP_VERIFIED] == 0) continue;
        fprintf(out, "%s: %d of %d verified functions are fully verified\n", labels[g], full[g],
                totals[g][IRON_BORROW_STAMP_VERIFIED]);
    }
    if (result && (result->foreign_runtime || result->foreign_extern))
        fprintf(out, "foreign boundary: the package reaches %d runtime functions and %d extern "
                     "functions\n", result->foreign_runtime, result->foreign_extern);
    if (result && result->foreign_assumed)
        fprintf(out, "foreign boundary: %d of them take or return a pointer, a view or a function "
                     "and declare no summary: the checker assumes they keep nothing\n",
                result->foreign_assumed);
    iron_borrow_entry_text(out, result);
    iron_borrow_elide_report_rules(out, false);
    if (result && result->cached)
        fprintf(out, "cache: %d analyzed, %d loaded\n", result->analyzed, result->loaded);
    free(sorted);
}
