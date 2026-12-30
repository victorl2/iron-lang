/* Phase 3 Plan 02 Task 01 (NAV-01, D-01) -- workspace index core.
 *
 * Per-file cache keyed on canonical_path.  Extends HARD-06 per-request
 * arena to a per-file entry arena: invalidate = iron_arena_free + shdel.
 *
 * The ONLY iron_analyze_buffer call site reachable from this TU is via
 * ilsp_facade_compile_pure (single-call-site invariant).  Warm-seed uses
 * parse-only primitives (iron_lexer_create/iron_lex_all/iron_parse) --
 * those are public compiler APIs, NOT iron_analyze_buffer, so the
 * invariant holds.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lsp/store/workspace_index.h"

#include "analyzer/analyzer.h"
#include "cli/toml.h"                          /* Phase 5 Plan 05-02: iron_toml_parse */
#include "diagnostics/diagnostics.h"
#include "fmt/config_load.h"                   /* Phase 5 Plan 05-02: iron_fmt_options_from_toml */
#include "fmt/options.h"                       /* Phase 5 Plan 05-02: defaults */
#include "lexer/lexer.h"
#include "lsp/facade/compile.h"
#include "lsp/facade/nav/references_index.h"  /* Plan 04: ref-index hooks */
#include "lsp/facade/nav/iface_workspace.h"   /* Plan 05: iface aggregator */
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"
#include "lsp/store/sha256.h"
#include "lsp/store/workspace.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "runtime/iron_runtime.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include "util/os.h"
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "util/os.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ── Private helpers ─────────────────────────────────────────────────── */

static uint64_t hash_prefix_from_bytes(const char *data, size_t len) {
    uint8_t digest[32];
    ilsp_sha256((const uint8_t *)data, len, digest);
    uint64_t h = 0;
    for (int i = 0; i < 8; i++) {
        h = (h << 8) | (uint64_t)digest[i];
    }
    return h;
}

/* Read a file into a freshly malloc'd buffer. Returns NULL on error.
 * On success *out_len receives the byte count (no NUL terminator
 * counted but the buffer has one appended for safety). */
static char *slurp_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (n != (size_t)sz) { free(buf); return NULL; }
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

/* Stored keys already have the index's spelling and can be borrowed. */
static const char *lookup_key(IronLsp_WorkspaceIndex *wi, const char *path_or_uri, char **owned) {
    *owned = NULL;
    if (shgeti(wi->entries, path_or_uri) >= 0) return path_or_uri;
    if (strncmp(path_or_uri, "file://", 7) == 0) {
        char *path = ilsp_workspace_path_from_uri(path_or_uri);
        *owned = ilsp_workspace_canonical_path(path);
        free(path);
        return *owned;
    }
    *owned = ilsp_workspace_canonical_path(path_or_uri);
    return *owned;
}

static int str_ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s);
    size_t fl = strlen(suf);
    if (fl > sl) return 0;
    return memcmp(s + sl - fl, suf, fl) == 0;
}

/* Exclude directories we never want to walk into. */
static int is_excluded_dir(const char *name) {
    if (!name || name[0] == '.') return 1;            /* .git, .hidden, etc */
    /* build, build-release, build_asan...: build trees hold generated and
     * copied sources, thousands of them in a compiler checkout. */
    if (strncmp(name, "build", 5) == 0 &&
        (name[5] == '\0' || name[5] == '-' || name[5] == '_')) return 1;
    if (strcmp(name, "node_modules") == 0) return 1;
    if (strcmp(name, "target")       == 0) return 1;
    return 0;
}

/* Parse-only pipeline. Returns NULL on OOM or missing source; otherwise
 * returns the root Iron_Program (allocated in `arena`). `diags` is
 * caller-owned. */
Iron_Program *ilsp_workspace_index_parse_buffer(
    const char *source, size_t len,
    const char *filename,
    Iron_Arena *arena,
    Iron_DiagList *diags,
    const _Atomic bool *cancel) {
    if (!source || !arena || !diags) return NULL;
    Iron_Lexer lex = iron_lexer_create(source, filename ? filename : "<index>",
                                        arena, diags);
    iron_lexer_set_cancel_flag(&lex, cancel);
    (void)len;  /* lexer reads until NUL; slurp_file appends one */
    Iron_Token *tokens = iron_lex_all(&lex);
    if (!tokens) return NULL;
    int tok_count = (int)arrlen(tokens);
    Iron_Parser p = iron_parser_create(tokens, tok_count, source,
                                        filename ? filename : "<index>",
                                        arena, diags);
    iron_parser_set_mode(&p, IRON_ANALYSIS_MODE_LSP);
    iron_parser_set_cancel_flag(&p, cancel);
    Iron_Node *root = iron_parse(&p);
    arrfree(tokens);
    if (!root || root->kind != IRON_NODE_PROGRAM) return NULL;
    return (Iron_Program *)root;
}

/* Free one entry's heap resources. Removes it from the map under the
 * assumption the caller already holds wi->lock. The `canonical_path`
 * pointer is freed by stb_ds via shdel's key-duplication discipline. */
static void free_entry(IronLsp_IndexEntry *e) {
    if (!e) return;
    if (e->arena) {
        iron_arena_free(e->arena);
        free(e->arena);
    }
    ilsp_line_index_destroy(&e->line_idx);
    /* Plan 04 Task 01: Pitfall 6 -- the refs sidemap's stb_ds array
     * (`ref_contributed_hashes`) is freed by ilsp_refs_drop_for_entry
     * via the caller prior to free_entry (see invalidate_path_locked);
     * guard with a defensive arrfree in case a direct caller forgot. */
    if (e->ref_contributed_hashes) {
        arrfree(e->ref_contributed_hashes);
        e->ref_contributed_hashes = NULL;
    }
    if (e->canonical_path) free(e->canonical_path);
    if (e->source_bytes)   free(e->source_bytes);
    free(e);
}

/* Walk wi->entries looking for the lowest last_used_tick among analyzed
 * entries. Returns the key (path) of the LRU or NULL when none. Caller
 * must hold wi->lock. */
static const char *find_lru_analyzed_path(IronLsp_WorkspaceIndex *wi) {
    const char *lru_key = NULL;
    int64_t     lru_tick = INT64_MAX;
    for (ptrdiff_t i = 0; i < shlen(wi->entries); i++) {
        IronLsp_IndexEntry *e = wi->entries[i].value;
        if (!e || !e->analyzed) continue;
        if (e->last_used_tick < lru_tick) {
            lru_tick = e->last_used_tick;
            lru_key  = wi->entries[i].key;
        }
    }
    return lru_key;
}

/* Detach an entry from the map and free it. Caller holds wi->lock. */
static void invalidate_path_locked(IronLsp_WorkspaceIndex *wi,
                                    const char *canonical_path) {
    if (!wi || !wi->entries || !canonical_path) return;
    ptrdiff_t idx = shgeti(wi->entries, canonical_path);
    if (idx < 0) return;
    IronLsp_IndexEntry *e = wi->entries[idx].value;
    bool was_analyzed = e ? e->analyzed : false;
    /* Plan 04 Task 01 (NAV-06, Pitfall 6): remove this entry's
     * reverse-ref contributions BEFORE freeing its arena. The
     * ilsp_refs_drop_for_entry helper tolerates NULL refs state. */
    if (e) ilsp_refs_drop_for_entry(wi, e);
    /* Plan 05 Task 01 (D-07): drop this entry's iface-workspace
     * contributions before freeing its arena. */
    if (e && wi->iface_ws) ilsp_iface_ws_drop_for_entry(wi->iface_ws, e);
    shdel(wi->entries, canonical_path);
    if (e && e->loading) {
        e->discarded = true;  /* parser owns it until completion */
        IRON_COND_BROADCAST(wi->parse_changed);
    } else free_entry(e);
    if (was_analyzed && wi->analyzed_count > 0) wi->analyzed_count--;
}

/* Check whether a parsed program imports a given module name.  NULL
 * name means "any import at all". */
static bool program_imports(const Iron_Program *p, const char *dep_name) {
    if (!p) return false;
    for (int i = 0; i < p->decl_count; i++) {
        Iron_Node *n = p->decls[i];
        if (!n || n->kind != IRON_NODE_IMPORT_DECL) continue;
        if (!dep_name) return true;
        Iron_ImportDecl *imp = (Iron_ImportDecl *)n;
        const char *path = imp->path;
        if (!path) continue;
        /* Accept exact match or last-path-component match so "foo.bar"
         * and "bar" both hit when the user invalidates "bar". */
        if (strcmp(path, dep_name) == 0) return true;
        const char *dot = strrchr(path, '.');
        if (dot && strcmp(dot + 1, dep_name) == 0) return true;
    }
    return false;
}

/* ── Warm-seed walker ───────────────────────────────────────────────── */

typedef struct {
    IronLsp_WorkspaceIndex *wi;
    _Atomic bool           *cancel;
    int                     files_seen;     /* for T-03-04 cap */
    bool                    cap_hit;
} WalkCtx;

/* Consume path and source on every return path. The resulting entry is private
 * until its complete syntax tree and line index can be published together. */
static IronLsp_IndexEntry *parse_entry(char *canon, char *src, size_t src_len,
                                       const _Atomic bool *cancel) {
    /* 1. Allocate heap arena (entry owns it). */
    Iron_Arena *arena = (Iron_Arena *)malloc(sizeof(Iron_Arena));
    if (!arena) { free(src); free(canon); return NULL; }
    *arena = iron_arena_create(64 * 1024);

    /* 2. Throw-away diaglist for parse-only; we don't emit to the client
     *    at warm-seed time (D-01 leaves analyze for on-demand). */
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Program *prog  = ilsp_workspace_index_parse_buffer(
        src, src_len, canon, arena, &diags, cancel);
    iron_diaglist_free(&diags);
    if (!prog) {
        iron_arena_free(arena);
        free(arena);
        free(src);
        free(canon);
        return NULL;
    }

    /* 3. LineIndex for span translation. */
    IronLsp_IndexEntry *e = (IronLsp_IndexEntry *)calloc(1, sizeof(*e));
    if (!e) {
        iron_arena_free(arena);
        free(arena);
        free(src);
        free(canon);
        return NULL;
    }
    ilsp_line_index_init(&e->line_idx);
    ilsp_line_index_rebuild(&e->line_idx, src, src_len);

    e->canonical_path   = canon;
    e->source_bytes     = src;
    e->source_len       = src_len;
    e->arena            = arena;
    e->source_program   = prog;
    e->program          = prog;
    e->content_hash     = hash_prefix_from_bytes(src, src_len);
    e->analyzed         = false;
    return e;
}

static void add_or_replace_owned_entry(IronLsp_WorkspaceIndex *wi, char *canon,
                                       char *src, size_t len, bool open_buffer) {
    IronLsp_IndexEntry *e = parse_entry(canon, src, len, NULL);
    if (!e) return;
    e->open_buffer = open_buffer;
    e->last_used_tick = atomic_fetch_add(&wi->tick, 1);
    /* Insert under mutex and supersede any pending disk parse. */
    IRON_MUTEX_LOCK(wi->lock);
    invalidate_path_locked(wi, e->canonical_path);
    shput(wi->entries, e->canonical_path, e);
    wi->bulk_analyze_done = false;
    IRON_MUTEX_UNLOCK(wi->lock);
}

/* Insert or replace an entry for `full_path` with freshly-parsed disk
 * contents. */
static void add_or_replace_entry(IronLsp_WorkspaceIndex *wi,
                                  const char *full_path) {
    char *canon = ilsp_workspace_canonical_path(full_path);
    if (!canon) return;

    size_t src_len = 0;
    char *src = slurp_file(canon, &src_len);
    if (!src) { free(canon); return; }

    add_or_replace_owned_entry(wi, canon, src, src_len, false);
}

/* Startup and folder notifications register paths immediately. A reader
 * of a newly discovered file waits only for its own entry. */
static void *parse_queued_files(void *argument) {
    IronLsp_WorkspaceIndex *wi = argument;
    IRON_MUTEX_LOCK(wi->lock);
    for (;;) {
        while (!arrlen(wi->parse_queue) && !atomic_load(&wi->parse_stop))
            IRON_COND_WAIT(wi->parse_changed, wi->lock);
        if (!arrlen(wi->parse_queue)) break;
        IronLsp_IndexEntry *slot = arrpop(wi->parse_queue);
        wi->parse_busy = true;
        char *path = !slot->discarded && !atomic_load(&wi->parse_stop)
            ? strdup(slot->canonical_path) : NULL;
        IRON_MUTEX_UNLOCK(wi->lock);

        size_t len = 0;
        char *source = path ? slurp_file(path, &len) : NULL;
        IronLsp_IndexEntry *parsed = source ? parse_entry(path, source, len, &wi->parse_stop) : NULL;
        if (!source) free(path);

        IRON_MUTEX_LOCK(wi->lock);
        wi->parse_busy = false;
        if (slot->discarded) {
            free_entry(parsed);
            free_entry(slot);
        } else if (parsed) {
            free(slot->canonical_path);
            *slot = *parsed;
            free(parsed);
        } else {
            slot->loading = false;
        }
        IRON_COND_BROADCAST(wi->parse_changed);
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    return NULL;
}

static void queue_file(IronLsp_WorkspaceIndex *wi, const char *path) {
    char *key = ilsp_workspace_canonical_path(path);
    if (!key) return;
    IRON_MUTEX_LOCK(wi->lock);
    if (shgeti(wi->entries, key) >= 0) {
        IRON_MUTEX_UNLOCK(wi->lock);
        free(key);
        return;
    }
    if (!wi->parse_started)
        wi->parse_started = IRON_THREAD_CREATE(wi->parse_thread, parse_queued_files, wi) == 0;
    IronLsp_IndexEntry *slot = wi->parse_started ? calloc(1, sizeof(*slot)) : NULL;
    if (slot) {
        slot->canonical_path = key;
        slot->loading = true;
        shput(wi->entries, key, slot);
        arrput(wi->parse_queue, slot);
        wi->bulk_analyze_done = false;
        IRON_COND_SIGNAL(wi->parse_changed);
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    if (!slot) {
        free(key);
        add_or_replace_entry(wi, path);
    }
}

/* Recursive readdir walker. Follows directories (skipping excluded
 * names) and registers `*.iron` files into the index. */
static void walk_dir(WalkCtx *ctx, const char *dir_path) {
    if (!ctx || ctx->cap_hit) return;
    if (ctx->cancel && atomic_load(ctx->cancel)) return;

    DIR *dp = opendir(dir_path);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (ctx->cancel && atomic_load(ctx->cancel)) break;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;

        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", dir_path, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;

        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (is_excluded_dir(de->d_name)) continue;
            walk_dir(ctx, child);
        } else if (S_ISREG(st.st_mode)) {
            if (!str_ends_with(de->d_name, ".iron")) continue;
            if (ctx->files_seen >= ILSP_WORKSPACE_INDEX_WARMSEED_CAP) {
                ctx->cap_hit = true;
                break;
            }
            queue_file(ctx->wi, child);
            ctx->files_seen++;
        }
    }
    closedir(dp);
}

/* ── Public API ─────────────────────────────────────────────────────── */

IronLsp_WorkspaceIndex *ilsp_workspace_index_create(const char *workspace_root) {
    IronLsp_WorkspaceIndex *wi =
        (IronLsp_WorkspaceIndex *)calloc(1, sizeof(*wi));
    if (!wi) return NULL;
    wi->entries        = NULL;
    sh_new_strdup(wi->entries);
    IRON_MUTEX_INIT(wi->lock);
    IRON_COND_INIT(wi->parse_changed);
    atomic_init(&wi->parse_stop, false);
    atomic_store(&wi->tick, 0);
    wi->analyzed_count = 0;
    wi->stdlib = NULL;
    /* Plan 04 Task 01: zero-init reverse-ref state. The refs map is
     * lazily populated on first hmput inside references_index.c. */
    wi->refs = NULL;
    wi->bulk_analyze_done = false;
    /* Plan 05 Task 01: create the iface workspace aggregator. NULL
     * on OOM is tolerated by all query paths (they no-op). */
    wi->iface_ws = ilsp_iface_ws_create();
    if (workspace_root) ilsp_workspace_add_folder(wi, workspace_root, NULL, false);
    return wi;
}

void ilsp_workspace_index_destroy(IronLsp_WorkspaceIndex *wi) {
    if (!wi) return;
    if (wi->parse_started) {
        IRON_MUTEX_LOCK(wi->lock);
        atomic_store(&wi->parse_stop, true);
        IRON_COND_BROADCAST(wi->parse_changed);
        IRON_MUTEX_UNLOCK(wi->lock);
        IRON_THREAD_JOIN(wi->parse_thread);
    }
    arrfree(wi->parse_queue);
    IRON_COND_DESTROY(wi->parse_changed);
    IRON_MUTEX_LOCK(wi->lock);
    if (wi->entries) {
        for (ptrdiff_t i = 0; i < shlen(wi->entries); i++) {
            free_entry(wi->entries[i].value);
        }
        shfree(wi->entries);
    }
    /* Plan 04 Task 01: drain + free the reverse-ref map. */
    ilsp_refs_index_destroy(wi);
    /* Plan 05 Task 01: tear down the iface workspace aggregator. */
    if (wi->iface_ws) {
        ilsp_iface_ws_destroy(wi->iface_ws);
        wi->iface_ws = NULL;
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    IRON_MUTEX_DESTROY(wi->lock);
    for (ptrdiff_t i = 0; i < arrlen(wi->folders); i++) {
        free(wi->folders[i].path);
        free(wi->folders[i].uri);
    }
    arrfree(wi->folders);
    free(wi);
}

/* Plan 05 Task 01: accessor used by facade/nav/implementation.c and
 * facade/nav/type_hierarchy.c.  Keeps workspace_index.h free of any
 * iface_workspace.h include. */
struct IronLsp_IfaceWorkspace *ilsp_workspace_index_iface_ws(
    IronLsp_WorkspaceIndex *wi) {
    return wi ? wi->iface_ws : NULL;
}

void ilsp_workspace_index_warm_seed(IronLsp_WorkspaceIndex *wi,
                                     _Atomic bool          *cancel) {
    if (!wi) return;
    for (ptrdiff_t i = 0; i < arrlen(wi->folders); i++) {
        /* Apply the same per-folder cap as dynamic registration. */
        WalkCtx ctx = { .wi = wi, .cancel = cancel };
        walk_dir(&ctx, wi->folders[i].path);
    }
}

IronLsp_IndexEntry *ilsp_workspace_index_lookup(IronLsp_WorkspaceIndex *wi,
                                                 const char *path_or_uri) {
    if (!wi || !path_or_uri) return NULL;
    char *owned;
    IRON_MUTEX_LOCK(wi->lock);
    const char *key = lookup_key(wi, path_or_uri, &owned);
    if (!key) {
        IRON_MUTEX_UNLOCK(wi->lock);
        return NULL;
    }
    IronLsp_IndexEntry *e;
    for (;;) {
        e = shget(wi->entries, key);
        if (!e || !e->loading) break;
        IRON_COND_WAIT(wi->parse_changed, wi->lock);
    }
    if (e && !e->program) e = NULL;
    if (e) {
        e->last_used_tick = atomic_fetch_add(&wi->tick, 1);
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    free(owned);
    return e;
}

void ilsp_workspace_index_invalidate_path(IronLsp_WorkspaceIndex *wi,
                                           const char *canonical_path) {
    if (!wi || !canonical_path) return;
    char *owned;
    IRON_MUTEX_LOCK(wi->lock);
    const char *key = lookup_key(wi, canonical_path, &owned);
    if (!key) {
        IRON_MUTEX_UNLOCK(wi->lock);
        return;
    }
    invalidate_path_locked(wi, key);
    IRON_MUTEX_UNLOCK(wi->lock);
    free(owned);
}

void ilsp_workspace_index_update_buffer(IronLsp_WorkspaceIndex *wi,
                                         const char *path,
                                         const char *source,
                                         size_t source_len) {
    if (!wi || !path || !source || !str_ends_with(path, ".iron")) return;
    char *canon = ilsp_workspace_canonical_path(path);
    if (!canon) return;

    char *src = (char *)malloc(source_len + 1);
    if (!src) { free(canon); return; }
    memcpy(src, source, source_len);
    src[source_len] = '\0';
    add_or_replace_owned_entry(wi, canon, src, source_len, true);
}

void ilsp_workspace_index_refresh_path(IronLsp_WorkspaceIndex *wi,
                                        const char *path) {
    if (!wi || !path || !str_ends_with(path, ".iron")) return;

    /* A closed unsaved buffer stops shadowing the file. Drop its entry even
     * when the file disappeared, then restore the current disk contents. */
    char *canon = ilsp_workspace_canonical_path(path);
    if (canon) {
        ilsp_workspace_index_invalidate_path(wi, canon);
        free(canon);
    }
    add_or_replace_entry(wi, path);
}

void ilsp_workspace_index_invalidate_dep(IronLsp_WorkspaceIndex *wi,
                                          const char *dep_name) {
    if (!wi) return;
    /* Collect victim paths first so we can mutate the map safely. */
    char **victims = NULL;
    IRON_MUTEX_LOCK(wi->lock);
    /* A named import can only be identified after parsing. Dropping all
     * entries, in contrast, can discard the queued slots immediately. */
    while (dep_name && (wi->parse_busy || arrlen(wi->parse_queue)))
        IRON_COND_WAIT(wi->parse_changed, wi->lock);
    for (ptrdiff_t i = 0; i < shlen(wi->entries); i++) {
        IronLsp_IndexEntry *e = wi->entries[i].value;
        if (!e) continue;
        if (!dep_name || program_imports(e->program, dep_name)) {
            /* strdup the key since invalidate frees the original slot. */
            char *dup = strdup(wi->entries[i].key);
            if (dup) arrput(victims, dup);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(victims); i++) {
        invalidate_path_locked(wi, victims[i]);
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    if (victims) {
        for (ptrdiff_t i = 0; i < arrlen(victims); i++) free(victims[i]);
        arrfree(victims);
    }
}

Iron_Program *ilsp_workspace_index_analyze_lazy(IronLsp_WorkspaceIndex *wi,
                                                 IronLsp_IndexEntry *entry,
                                                 _Atomic bool *cancel) {
    if (!wi || !entry) return NULL;
    if (entry->analyzed) return entry->program;

    /* Build a minimal IronLsp_Document-shaped input for the facade seam.
     * ilsp_facade_compile_for_nav reads doc->text / doc->text_len /
     * doc->uri only -- we synthesise a stack document. */
    IronLsp_Document doc = {0};
    doc.text     = entry->source_bytes;
    doc.text_len = entry->source_len;
    doc.uri      = entry->canonical_path;

    IronLsp_CompileRequest req = { .version = 0, .cancel_flag = cancel };

    /* Plan 04 Task 01: route through ilsp_facade_compile_for_nav so we
     * capture the annotated Iron_Program. Both _pure and _for_nav share
     * the same private static facade_analyze helper in compile.c, so
     * the CORE-22 single-call-site grep stays at 1 hit. We analyze
     * into the ENTRY's arena so the freshly-annotated AST outlives
     * this function -- the entry already owns the parse-only arena
     * from warm-seed; the analyzer just writes annotations onto the
     * same AST root into the same arena. */
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Program *fresh = ilsp_facade_compile_for_nav(
        &doc, &req, entry->arena, &diags);
    iron_diaglist_free(&diags);

    /* Swap in the annotated program on success. If the analyze
     * cancelled or errored badly, fall back to the parse-only
     * program so downstream lookups still have something to walk. */
    if (fresh) entry->program = fresh;

    IRON_MUTEX_LOCK(wi->lock);
    if (!entry->analyzed) {
        entry->analyzed = true;
        wi->analyzed_count++;
        /* LRU eviction: if we've overshot the cap, evict the oldest
         * analyzed entry other than the one we just analyzed. */
        while (wi->analyzed_count > ILSP_WORKSPACE_INDEX_ANALYZE_CAP) {
            const char *victim = find_lru_analyzed_path(wi);
            if (!victim || victim == entry->canonical_path) break;
            /* Collapse the "analyzed" bit on the victim without
             * evicting its parsed form so subsequent lookups still
             * get a valid program (and re-analyze on demand). */
            ptrdiff_t vi = shgeti(wi->entries, victim);
            if (vi < 0) break;
            IronLsp_IndexEntry *ve = wi->entries[vi].value;
            if (ve && ve->analyzed) {
                ve->analyzed = false;
                wi->analyzed_count--;
            } else {
                break;
            }
        }
    }
    entry->last_used_tick = atomic_fetch_add(&wi->tick, 1);
    IRON_MUTEX_UNLOCK(wi->lock);

    /* Plan 04 Task 01 (NAV-06): after a successful re-analyze,
     * walk the annotated AST and re-populate this entry's
     * reverse-ref contributions in the workspace map. The
     * populate call itself drops prior contributions first
     * (Pitfall 6). Held outside wi->lock because populate uses
     * stb_ds macros that may reallocate the map. */
    if (fresh) ilsp_refs_populate_for_entry(wi, entry);

    /* Plan 05 Task 01 (NAV-05, D-07): harvest the per-compile iface
     * registry into the workspace aggregator.  populate_for_entry
     * drops this entry's prior contributions first (Pitfall 6). */
    if (fresh && wi->iface_ws) ilsp_iface_ws_populate_for_entry(wi->iface_ws, entry);

    return entry->program;
}

int ilsp_workspace_index_analyzed_count(IronLsp_WorkspaceIndex *wi) {
    if (!wi) return 0;
    IRON_MUTEX_LOCK(wi->lock);
    int n = wi->analyzed_count;
    IRON_MUTEX_UNLOCK(wi->lock);
    return n;
}

size_t ilsp_workspace_index_entry_count(IronLsp_WorkspaceIndex *wi) {
    if (!wi) return 0;
    IRON_MUTEX_LOCK(wi->lock);
    size_t n = (size_t)shlenu(wi->entries);
    IRON_MUTEX_UNLOCK(wi->lock);
    return n;
}

char **ilsp_workspace_index_snapshot_paths(IronLsp_WorkspaceIndex *wi,
                                             size_t                 *out_n) {
    if (out_n) *out_n = 0;
    if (!wi) return NULL;
    IRON_MUTEX_LOCK(wi->lock);
    ptrdiff_t n = shlen(wi->entries);
    char **paths = NULL;
    if (n > 0) {
        paths = (char **)malloc((size_t)n * sizeof(*paths));
        if (paths) {
            for (ptrdiff_t i = 0; i < n; i++) {
                const char *k = wi->entries[i].key;
                paths[i] = k ? strdup(k) : NULL;
            }
            if (out_n) *out_n = (size_t)n;
        }
    }
    IRON_MUTEX_UNLOCK(wi->lock);
    return paths;
}

void ilsp_workspace_index_bulk_analyze_for_refs(IronLsp_WorkspaceIndex *wi,
                                                  _Atomic bool           *cancel) {
    if (!wi) return;
    if (wi->bulk_analyze_done) return;

    size_t n = 0;
    char **paths = ilsp_workspace_index_snapshot_paths(wi, &n);
    if (!paths) {
        /* No entries; consider bulk done so we don't retry on every
         * request. */
        wi->bulk_analyze_done = true;
        return;
    }

    for (size_t i = 0; i < n; i++) {
        /* D-16: cancel polled between every per-file boundary.
         * Returning early leaves bulk_analyze_done == false so the
         * next request will retry (T-03-09 cap + retry). */
        if (cancel && atomic_load(cancel)) break;
        if (!paths[i]) continue;
        IronLsp_IndexEntry *e = ilsp_workspace_index_lookup(wi, paths[i]);
        if (!e) continue;
        /* analyze_lazy is a no-op if entry->analyzed is already true. */
        (void)ilsp_workspace_index_analyze_lazy(wi, e, cancel);
    }

    /* Only flip the done flag if we didn't bail out due to cancel. */
    if (!(cancel && atomic_load(cancel))) {
        wi->bulk_analyze_done = true;
    }

    for (size_t i = 0; i < n; i++) free(paths[i]);
    free(paths);
}

/* ── Phase 5 Plan 05-02 (D-13): [fmt] options caching ────────────── */

static bool inside(const char *path, const char *root) {
    size_t n = strlen(root);
    return n && strncmp(path, root, n) == 0 &&
           (path[n] == 0 || path[n] == '/' || root[n - 1] == '/');
}

const IronLsp_WorkspaceFolder *ilsp_workspace_folder_for(const IronLsp_WorkspaceIndex *wi,
                                                         const char *path) {
    const IronLsp_WorkspaceFolder *best = NULL;
    for (ptrdiff_t i = 0; wi && path && i < arrlen(wi->folders); i++) {
        const IronLsp_WorkspaceFolder *folder = &wi->folders[i];
        if (inside(path, folder->path) && (!best || strlen(folder->path) > strlen(best->path)))
            best = folder;
    }
    return best;
}

static bool read_format(const char *dir, IronFmtOptions *options) {
    size_t n = strlen(dir) + sizeof("/iron.toml");
    char *path = malloc(n);
    if (!path) return false;
    snprintf(path, n, "%s/iron.toml", dir);
    bool exists = access(path, F_OK) == 0;
    IronProject *project = exists ? iron_toml_parse(path) : NULL;
    free(path);
    if (project) {
        *options = iron_fmt_options_from_toml(project);
        iron_toml_free(project);
    } else if (exists) {
        *options = iron_fmt_options_default();
    }
    return exists;
}

static void read_folder_format(IronLsp_WorkspaceFolder *folder) {
    folder->fmt_opts = iron_fmt_options_default();
    read_format(folder->path, &folder->fmt_opts);
}

bool ilsp_workspace_add_folder(IronLsp_WorkspaceIndex *wi, const char *path,
                               const char *uri, bool seed) {
    if (!wi || !path) return false;
    char *key = ilsp_workspace_canonical_path(path);
    if (!key) return false;
    const IronLsp_WorkspaceFolder *existing = ilsp_workspace_folder_for(wi, key);
    if (existing && strcmp(key, existing->path) == 0) { free(key); return false; }
    IronLsp_WorkspaceFolder folder = { .path = key, .uri = uri ? strdup(uri) : NULL };
    read_folder_format(&folder);
    arrput(wi->folders, folder);
    if (seed) {
        WalkCtx ctx = { .wi = wi };
        walk_dir(&ctx, key);
    }
    return true;
}

void ilsp_workspace_remove_folder(IronLsp_WorkspaceIndex *wi, const char *path) {
    for (ptrdiff_t i = 0; wi && path && i < arrlen(wi->folders); i++) {
        if (strcmp(wi->folders[i].path, path)) continue;
        free(wi->folders[i].uri);
        char *removed = wi->folders[i].path;
        arrdel(wi->folders, i);
        size_t n = 0;
        char **paths = ilsp_workspace_index_snapshot_paths(wi, &n);
        for (size_t j = 0; j < n; j++) {
            if (paths[j] && inside(paths[j], removed) && !ilsp_workspace_folder_for(wi, paths[j])) {
                IRON_MUTEX_LOCK(wi->lock);
                IronLsp_IndexEntry *entry = shget(wi->entries, paths[j]);
                if (entry && !entry->open_buffer) invalidate_path_locked(wi, paths[j]);
                IRON_MUTEX_UNLOCK(wi->lock);
            }
            free(paths[j]);
        }
        free(paths);
        free(removed);
        return;
    }
}

void ilsp_workspace_reload_manifest(IronLsp_WorkspaceIndex *wi, const char *path) {
    if (!path) return;
    for (ptrdiff_t i = 0; wi && path && i < arrlen(wi->folders); i++) {
        size_t n = strlen(wi->folders[i].path);
        if (n && wi->folders[i].path[n - 1] == '/') n--;
        if (strncmp(path, wi->folders[i].path, n) == 0 && !strcmp(path + n, "/iron.toml"))
            read_folder_format(&wi->folders[i]);
    }
}

IronFmtOptions ilsp_workspace_format_options(const IronLsp_WorkspaceIndex *wi, const char *uri) {
    char *path = ilsp_workspace_path_from_uri(uri);
    const IronLsp_WorkspaceFolder *folder = ilsp_workspace_folder_for(wi, path ? path : uri);
    IronFmtOptions options = folder ? folder->fmt_opts : iron_fmt_options_default();
    /* A folder can contain several packages. Check for a closer manifest
     * below the folder, without inheriting settings from outside it. */
    if (folder && path) {
        size_t limit = strlen(folder->path);
        char *slash;
        while ((slash = strrchr(path, '/')) && (size_t)(slash - path) > limit) {
            *slash = '\0';
            if (read_format(path, &options)) break;
        }
    }
    free(path);
    return options;
}
