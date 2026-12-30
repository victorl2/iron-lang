/* Phase 2 Plan 05 Task 02 -- Compilation facade.
 *
 * This file is the SINGLE call site for iron_analyze_buffer from
 * anywhere under src/lsp. Every hover / goto / diagnostic path in the
 * LSP must flow through one of the three entry points below. The
 * CORE-22 parity harness enforces this structurally (grep check).
 *
 *   - ilsp_facade_compile_pure  : analyzer-only; caller owns arena + diags.
 *   - ilsp_facade_compile       : + translate Iron_Diagnostic[] -> LSP
 *                                  Diagnostic[] + enqueue publishDiagnostics.
 *   - ilsp_facade_pull_diagnostic : synchronous pull; builds
 *                                   DocumentDiagnosticReport response
 *                                   and enqueues at ILSP_PRIO_RESPONSE.
 *
 * Pure compilation uses the caller's arena. Diagnostics and navigation
 * share reference-counted checked programs. A navigation request pins
 * its program until the request arena is freed. */

#include "lsp/facade/compile.h"
#include "lsp/facade/diagnostics.h"
#include "lsp/store/document.h"
#include "lsp/server/server.h"
#include "lsp/transport/writer.h"
#include "lsp/transport/types.h"
#include "lsp/transport/json.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow_config.h"
#include "analyzer/stdlib_prepend.h"
#include "analyzer/stdlib_reach.h"
#include "cli/toml.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "vendor/yyjson/yyjson.h"
#include "vendor/stb_ds.h"

#include "util/pthread_compat.h"
#include "util/os.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Internal helper: enqueue a heap-copied JSON body onto the writer. */
static void enqueue_body(IronLsp_Writer *w, IronLsp_Priority prio,
                          const char *arena_body, size_t body_len) {
    if (!w || !arena_body || body_len == 0) return;
    char *heap = (char *)malloc(body_len);
    if (!heap) return;
    memcpy(heap, arena_body, body_len);
    ilsp_writer_enqueue(w, prio, heap, body_len);
    /* Ownership transferred; do not touch `heap` after this. */
}

/* Keep only the diagnostics of the edited document: the stdlib prelude's
 * carry their own file names. (The analyzer orders the program's decls the
 * same way; see Iron_Program.prelude_decl_count.) */
static bool same_diag(const Iron_Diagnostic *a, const Iron_Diagnostic *b) {
    return a->code == b->code && a->level == b->level &&
           a->span.line == b->span.line && a->span.col == b->span.col &&
           a->span.end_line == b->span.end_line && a->span.end_col == b->span.end_col &&
           strcmp(a->message ? a->message : "", b->message ? b->message : "") == 0;
}

/* Also drops exact repeats: the parser reports every recovery error in LSP
 * mode, and a recovery path that meets the same token twice reports it
 * twice; editors show both. */
static void keep_document_diags(Iron_DiagList *diags, const char *doc_file) {
    int n = 0, errors = 0, warnings = 0;
    for (int i = 0; i < diags->count; i++) {
        Iron_Diagnostic *dg = &diags->items[i];
        if (dg->span.filename && strcmp(dg->span.filename, doc_file) != 0) continue;
        bool repeat = false;
        for (int k = n - 1; k >= 0 && !repeat; k--) repeat = same_diag(&diags->items[k], dg);
        if (repeat) continue;
        if (dg->level == IRON_DIAG_ERROR) errors++;
        else if (dg->level == IRON_DIAG_WARNING) warnings++;
        diags->items[n++] = *dg;
    }
    if (diags->items) arrsetlen(diags->items, n);
    diags->count = n;
    diags->error_count = errors;
    diags->warning_count = warnings;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Lower case, '/' separators: Windows URIs spell the drive letter in lower
 * case (`file:///c%3A/...`) while the lib dir has `C:\...`. */
static char norm_path_char(char c) {
    if (c == '\\') return '/';
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

/* True when `uri` (a file:// URI or a path) names a file under
 * <lib_dir>/stdlib/. */
static bool is_stdlib_file(const char *uri, const char *lib_dir) {
    char path[4096];
    const char *src = uri;
    bool is_uri = strncmp(src, "file://", 7) == 0;
    if (is_uri) src += 7;
    size_t n = 0;
    for (; *src && n + 1 < sizeof(path); src++) {
        int hi, lo;
        if (is_uri && src[0] == '%' && (hi = hex_val(src[1])) >= 0 &&
            (lo = hex_val(src[2])) >= 0) {
            path[n++] = (char)(hi * 16 + lo);
            src += 2;
        } else {
            path[n++] = *src;
        }
    }
    path[n] = '\0';
    const char *p = path;
    if (p[0] == '/' && p[1] && p[2] == ':') p++;  /* /c:/... */

    size_t i = 0;
    for (; lib_dir[i]; i++) {
        if (!p[i] || norm_path_char(p[i]) != norm_path_char(lib_dir[i])) return false;
    }
    const char *rest = p + i;
    if (*rest == '/' || *rest == '\\') rest++;
    return strncmp(rest, "stdlib/", 7) == 0 || strncmp(rest, "stdlib\\", 7) == 0;
}

/* ── The other files of the document's package ───────────────────────────
 * `iron build` compiles a package as one unit: every .iron file under
 * vendor/ and src/ (target/combined.iron). A document of a package is
 * analyzed the same way, the other files ahead of it under `-- @file:`
 * markers, so a name declared in another file resolves and the visibility
 * rules between files apply as they do in a build. The other files are
 * read from disk (their saved contents). */

#define ILSP_PACKAGE_MAX_FILES 4000
#define ILSP_PACKAGE_MAX_BYTES (32u * 1024u * 1024u)

/* The file system path of a `file://` URI (percent escapes decoded, the
 * slash before a Windows drive letter dropped), or `uri` itself when it is
 * already a path. False when it does not fit. */
static bool doc_fs_path(const char *uri, char *out, size_t cap) {
    const char *src = uri;
    bool is_uri = strncmp(src, "file://", 7) == 0;
    if (is_uri) src += 7;
    size_t n = 0;
    for (; *src; src++) {
        if (n + 1 >= cap) return false;
        int hi, lo;
        if (is_uri && src[0] == '%' && (hi = hex_val(src[1])) >= 0 &&
            (lo = hex_val(src[2])) >= 0) {
            out[n++] = (char)(hi * 16 + lo);
            src += 2;
        } else {
            out[n++] = *src == '\\' ? '/' : *src;
        }
    }
    out[n] = '\0';
    if (is_uri && out[0] == '/' && out[1] && out[2] == ':') memmove(out, out + 1, n);
    return n > 0;
}

static bool path_is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool path_is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool same_path(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
#ifdef _WIN32
        if (norm_path_char(*a) != norm_path_char(*b)) return false;
#else
        if (*a != *b) return false;
#endif
    }
    return *a == *b;
}

static int path_ptr_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The .iron files under `dir`, as `iron build` collects them: hidden
 * directories skipped; under vendor/ also target, tests and examples, and a
 * vendored package (iron.toml and src/) gives its src/ only. */
static void collect_package_dir(const char *dir, bool vendor, char ***out) {
    char child[4096];
    if (vendor) {
        snprintf(child, sizeof(child), "%s/iron.toml", dir);
        if (path_is_file(child)) {
            snprintf(child, sizeof(child), "%s/src", dir);
            if (path_is_dir(child)) {
                collect_package_dir(child, true, out);
                return;
            }
        }
    }
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        if (arrlen(*out) >= ILSP_PACKAGE_MAX_FILES) break;
        int w = snprintf(child, sizeof(child), "%s/%s", dir, n);
        if (w <= 0 || (size_t)w >= sizeof(child)) continue;
        if (path_is_dir(child)) {
            if (vendor && (strcmp(n, "target") == 0 || strcmp(n, "tests") == 0 ||
                           strcmp(n, "examples") == 0)) continue;
            collect_package_dir(child, vendor, out);
        } else {
            size_t len = strlen(n);
            if (len > 5 && strcmp(n + len - 5, ".iron") == 0 && path_is_file(child)) {
                char *copy = strdup(child);
                if (copy) arrput(*out, copy);
            }
        }
    }
    closedir(dp);
}

bool ilsp_package_source_root(const char *path, char *root, size_t cap) {
    /* The nearest directory above the file that holds an iron.toml. */
    if (strlen(path) >= cap) return false;
    memcpy(root, path, strlen(path) + 1);
    const char *rel = NULL;
    for (;;) {
        char *slash = strrchr(root, '/');
        if (!slash || slash == root) return false;
        *slash = '\0';
        char manifest[4200];
        snprintf(manifest, sizeof(manifest), "%s/iron.toml", root);
        if (path_is_file(manifest)) {
            rel = path + strlen(root) + 1;
            break;
        }
    }
    return strncmp(rel, "src/", 4) == 0 || strncmp(rel, "vendor/", 7) == 0;
}

char **ilsp_package_sources(const char *root) {
    char **files = NULL;
    char dir[4200];
    snprintf(dir, sizeof(dir), "%s/vendor", root);
    if (path_is_dir(dir)) collect_package_dir(dir, true, &files);
    ptrdiff_t vendored = arrlen(files);
    snprintf(dir, sizeof(dir), "%s/src", root);
    collect_package_dir(dir, false, &files);
    if (vendored > 1) qsort(files, (size_t)vendored, sizeof(char *), path_ptr_cmp);
    if (arrlen(files) - vendored > 1)
        qsort(files + vendored, (size_t)(arrlen(files) - vendored), sizeof(char *), path_ptr_cmp);
    return files;
}

/* When the document is a source file of a package (under the src/ or
 * vendor/ of the nearest directory with an iron.toml), prepend the
 * package's other files to *source_io, each under a marker naming its
 * path, with a marker for the document itself before its text. Returns
 * false (source untouched) when the document is not part of a package. */
static bool package_prepend(char **source_io, const char *doc_file) {
    char path[4096], root[4096];
    if (!doc_fs_path(doc_file, path, sizeof(path))) return false;
    if (strchr(doc_file, '"') || strchr(doc_file, '\n') || strchr(doc_file, '\r')) return false;
    /* The canonical path, as the workspace index names files: the other
     * files' paths derive from it, and a declaration must carry one name
     * whichever file's analysis reaches it. */
    {
        char resolved[PATH_MAX];
        if (realpath(path, resolved) != NULL && strlen(resolved) < sizeof(path)) {
            memcpy(path, resolved, strlen(resolved) + 1);
            for (char *c = path; *c; c++) if (*c == '\\') *c = '/';
        }
    }

    if (!ilsp_package_source_root(path, root, sizeof(root))) return false;

    char **files = ilsp_package_sources(root);

    size_t cap = 4096, len = 0, total = 0;
    char *buf = (char *)malloc(cap);
    bool any = false;
    for (ptrdiff_t i = 0; buf && i < arrlen(files); i++) {
        const char *fp = files[i];
        if (same_path(fp, path) || strpbrk(fp, "\"\n\r")) continue;
        FILE *f = fopen(fp, "rb");
        if (!f) continue;
        long size = 0;
        if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
        rewind(f);
        if (size < 0 || total + (size_t)size > ILSP_PACKAGE_MAX_BYTES) { fclose(f); continue; }
        size_t need = len + strlen(fp) + (size_t)size + 64;
        if (need > cap) {
            while (cap < need) cap *= 2;
            char *grown = (char *)realloc(buf, cap);
            if (!grown) { fclose(f); free(buf); buf = NULL; break; }
            buf = grown;
        }
        /* The marker gives the file's length (`@lines:`): the lexer honors
         * a marker only between the packed files, so a comment inside one
         * of them that looks like a marker stays a comment. The text is
         * read past the room the marker needs, then moved up against it. */
        size_t room = strlen(fp) + 63;
        size_t got = fread(buf + len + room, 1, (size_t)size, f);
        fclose(f);
        unsigned long lines = 1; /* the line break added after the file */
        for (size_t k = 0; k < got; k++) {
            char *c = &buf[len + room + k];
            /* A NUL would end the source early, before the document. */
            if (*c == '\0') *c = ' ';
            if (*c == '\n') lines++;
        }
        size_t mlen = (size_t)snprintf(buf + len, room, IRON_FILE_MARKER_OPEN "%s\" @line: 1 @lines: %lu", fp, lines);
        buf[len + mlen] = '\n'; /* over the terminator snprintf wrote */
        mlen++;
        memmove(buf + len + mlen, buf + len + room, got);
        len += mlen + got;
        buf[len++] = '\n';
        total += got;
        any = true;
    }
    for (ptrdiff_t i = 0; i < arrlen(files); i++) free(files[i]);
    arrfree(files);
    if (!buf) return false;
    if (!any) { free(buf); return false; }

    size_t doc_len = strlen(*source_io);
    size_t need = len + strlen(doc_file) + doc_len + 64;
    char *grown = (char *)realloc(buf, need);
    if (!grown) { free(buf); return false; }
    buf = grown;
    /* The document comes last: its marker has no length and its file runs
     * to the end of the buffer. */
    len += (size_t)snprintf(buf + len, need - len, IRON_FILE_MARKER_OPEN "%s\" @line: 1\n", doc_file);
    memcpy(buf + len, *source_io, doc_len + 1);
    free(*source_io);
    *source_io = buf;
    return true;
}

/* Where the stdlib is, resolved once per process: every document worker
 * analyzes with it, and a failed lookup should be reported once, not on
 * every keystroke. NULL when there is none; the buffer is then analyzed
 * alone. */
static pthread_once_t g_lib_dir_once = PTHREAD_ONCE_INIT;
static char          *g_lib_dir;

static void resolve_lib_dir(void) {
    g_lib_dir = iron_stdlib_lib_dir();
}

/* Shared analyze primitive -- the SINGLE iron_analyze_buffer call site
 * for the entire src/lsp tree. Both ilsp_facade_compile_pure (discards
 * the program pointer) and ilsp_facade_compile_for_nav (returns it)
 * route through this helper so the CORE-22 grep check stays at 1 hit.
 *
 * The buffer is analyzed with the same stdlib prelude `ironc check` uses
 * (iron_stdlib_prepend), so Map, String methods and imported modules
 * resolve in the editor as they do in the compiler. */
/* The text a document is analyzed as: its package's other files and the
 * stdlib prelude above it, malloc'd, with the number of lines the prelude
 * added in *prepended. NULL when there is no stdlib: the buffer is then
 * analyzed alone. */
static char *facade_source(struct IronLsp_Document *doc, const char *doc_file, int *prepended) {
    *prepended = 0;
    pthread_once(&g_lib_dir_once, resolve_lib_dir);
    if (!g_lib_dir) return NULL;
    size_t len = doc->text ? doc->text_len : 0;
    char *source = (char *)malloc(len + 1);
    if (!source) return NULL;
    if (len) memcpy(source, doc->text, len);
    source[len] = '\0';
    /* A stdlib file is analyzed as itself, whatever directory with
     * an iron.toml lies above it. */
    bool packed = !is_stdlib_file(doc_file, g_lib_dir) &&
                  package_prepend(&source, doc_file);
    /* With a package packed above the document, the prelude says
     * so, and the markers between its files are honored. */
    /* The ml operators the document names, as `ironc check` analyzes
     * them (ml_prune.h); completion offers the others from the list of
     * those removed (#1284). */
    *prepended = iron_stdlib_prepend_mode(&source, doc_file, g_lib_dir, packed, false);
    return source;
}

/* The mode `borrow_check` gives in the iron.toml of `root`: *mode is left
 * alone when the manifest has no such key, or a value a build refuses.
 * `"changed"` needs `git diff`, which the editor does not run: the lines
 * it would check are not known here, so nothing is enforced. */
static void manifest_borrow_mode(const char *root, Iron_BorrowMode *mode) {
    char manifest[4200];
    snprintf(manifest, sizeof(manifest), "%s/iron.toml", root);
    IronProject *project = iron_toml_parse(manifest);
    if (!project) return;
    if (project->borrow_check && strcmp(project->borrow_check, "changed") == 0)
        *mode = IRON_BORROW_OFF;
    else
        iron_borrow_mode_parse(project->borrow_check, mode);
    iron_toml_free(project);
}

/* Cut `path` to the nearest directory above it that holds an iron.toml. */
static bool cut_to_package(char *path) {
    for (;;) {
        char *slash = strrchr(path, '/');
        if (!slash || slash == path) return false;
        *slash = '\0';
        char manifest[4200];
        snprintf(manifest, sizeof(manifest), "%s/iron.toml", path);
        if (path_is_file(manifest)) return true;
    }
}

/* The borrow checker's settings for an analysis of `doc_file`, those of an
 * `iron check` with no flag (add_borrow_args in project_build.c): the
 * package's `borrow_check`, or the default; vendored code is off unless its
 * own manifest says otherwise. Only the document's diagnostics are kept, so
 * a vendored package's own setting is read for the document alone. Set
 * before every analysis: the settings are per thread, and a worker thread
 * analyzes documents of several packages. Returns the document's mode. */
static Iron_BorrowMode facade_borrow_config(const char *doc_file) {
    iron_borrow_config_reset();
    char path[4096], root[4096];
    if (!doc_fs_path(doc_file, path, sizeof(path))) return iron_borrow_config_default();
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL && strlen(resolved) < sizeof(path)) {
        memcpy(path, resolved, strlen(resolved) + 1);
        for (char *c = path; *c; c++) if (*c == '\\') *c = '/';
    }
    memcpy(root, path, strlen(path) + 1);
    if (!cut_to_package(root)) return iron_borrow_config_default();

    /* A package under the vendor/ of another one is vendored code. */
    char outer[4096];
    memcpy(outer, root, strlen(root) + 1);
    bool vendored = cut_to_package(outer) &&
                    strncmp(root + strlen(outer), "/vendor/", 8) == 0;
    Iron_BorrowMode mode = vendored ? IRON_BORROW_OFF : iron_borrow_config_default();
    manifest_borrow_mode(root, &mode);
    iron_borrow_config_set_default(mode);

    char vendor[4200];
    snprintf(vendor, sizeof(vendor), "%s/vendor/", root);
    iron_borrow_config_add_path(vendor, IRON_BORROW_OFF);
    /* The document carries the name the editor gave it, not its path. */
    if (strncmp(path, vendor, strlen(vendor)) == 0) {
        mode = IRON_BORROW_OFF;
        iron_borrow_config_add_path(doc_file, mode);
    }
    return mode;
}

/* Analyze `source` (from facade_source; NULL or without a prelude: the
 * document's own text) as `doc`. */
static Iron_Program *facade_analyze_source(struct IronLsp_Document      *doc,
                                           const char                   *source,
                                           int                           prepended,
                                           const IronLsp_CompileRequest *req,
                                           Iron_Arena                   *arena,
                                           Iron_DiagList                *diags) {
    const _Atomic bool *cancel = req ? req->cancel_flag : NULL;
    const char *doc_file = doc->uri ? doc->uri : "<buffer>";
    /* With no stdlib found, the buffer is analyzed alone. */
    bool with_prelude = source && prepended > 0;
    const char *text = with_prelude ? source : (doc->text ? doc->text : "");
    size_t      text_len = with_prelude ? strlen(source) : doc->text_len;
    facade_borrow_config(doc_file);
    Iron_AnalyzeResult r = iron_analyze_buffer(
        text, text_len, doc_file, IRON_ANALYSIS_MODE_LSP, arena, diags, cancel,
        with_prelude ? prepended + 1 : 0);
    if (req && req->borrow_out) *req->borrow_out = r.borrow;
    keep_document_diags(diags, doc_file);
    /* A stdlib file opened in the editor (go to definition lands there) is
     * analyzed with a prelude that already contains it, so every
     * declaration in it reports as a duplicate. It is not the user's
     * code: report nothing for it. */
    if (g_lib_dir && is_stdlib_file(doc_file, g_lib_dir)) {
        keep_document_diags(diags, "");
    }
    return r.program;
}

/* Shared analyze primitive -- the SINGLE iron_analyze_buffer call site
 * for the entire src/lsp tree (facade_analyze_source). Both
 * ilsp_facade_compile_pure (discards the program pointer) and
 * ilsp_facade_compile_for_nav (returns it) route through this helper, and
 * the borrow-check commands through ilsp_facade_analysis_acquire, so the
 * CORE-22 grep check stays at 1 hit.
 *
 * The buffer is analyzed with the same stdlib prelude `ironc check` uses
 * (iron_stdlib_prepend), so Map, String methods and imported modules
 * resolve in the editor as they do in the compiler. */
static Iron_Program *facade_analyze(struct IronLsp_Document      *doc,
                                      const IronLsp_CompileRequest *req,
                                      Iron_Arena                   *arena,
                                      Iron_DiagList                *diags) {
    if (!doc || !arena || !diags) return NULL;
    const char *doc_file = doc->uri ? doc->uri : "<buffer>";
    int prepended = 0;
    char *source = facade_source(doc, doc_file, &prepended);
    /* Only the standard library the document reaches is analyzed
     * (stdlib_reach.h): an edit pays for the user's code, not for every
     * body of every module it imports. */
    iron_stdlib_elide_request(true);
    Iron_Program *program = facade_analyze_source(doc, source, prepended, req, arena, diags);
    iron_stdlib_elide_request(false);
    /* The arena keeps no pointers into the source text (tokens and the AST
     * copy what they keep), so the prelude buffer can go now. */
    free(source);
    return program;
}

/* ── The analysis kept for the borrow-check commands (#1154) ──────────────
 * One analysis, the last one made for `iron.borrowWhy` or
 * `iron.borrowWhySummary`, kept with the exact text it was made from: the
 * document's URI and the whole source analyzed, its package's other files
 * and the stdlib prelude included, as read for this request. A request
 * whose text is the same byte for byte reuses it: the analysis reads
 * nothing else but the package's `borrow_check`, which is kept beside it
 * (the editor keeps no borrow results on disk and runs no comptime file
 * reads), so it is the analysis this text would get again. Any other text replaces it. */
static pthread_mutex_t g_kept_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool                      valid;
    char                     *uri;
    char                     *text;     /* the analyzed source, or the document's text */
    size_t                    len;
    Iron_BorrowMode           mode;
    Iron_Arena                arena;
    Iron_DiagList             diags;
    Iron_Program             *program;
    struct Iron_BorrowResult *borrow;
} g_kept;

static void kept_clear(void) {
    if (!g_kept.valid) return;
    free(g_kept.uri);
    free(g_kept.text);
    iron_diaglist_free(&g_kept.diags);
    iron_arena_free(&g_kept.arena);
    memset(&g_kept, 0, sizeof(g_kept));
}

bool ilsp_facade_analysis_acquire(struct IronLsp_Document *doc, IronLsp_Analysis *out,
                                  bool *reused) {
    memset(out, 0, sizeof(*out));
    if (reused) *reused = false;
    if (!doc) return false;
    const char *doc_file = doc->uri ? doc->uri : "<buffer>";
    int prepended = 0;
    char *source = facade_source(doc, doc_file, &prepended);
    bool with_prelude = source && prepended > 0;
    const char *text = with_prelude ? source : (doc->text ? doc->text : "");
    size_t len = with_prelude ? strlen(source) : doc->text_len;
    Iron_BorrowMode mode = facade_borrow_config(doc_file);
    pthread_mutex_lock(&g_kept_lock);
    bool hit = g_kept.valid && g_kept.mode == mode && g_kept.uri && strcmp(g_kept.uri, doc_file) == 0 &&
               g_kept.len == len && memcmp(g_kept.text, text, len) == 0;
    if (!hit) {
        kept_clear();
        char *copy = (char *)malloc(len + 1);
        char *uri = strdup(doc_file);
        if (!copy || !uri) {
            free(copy);
            free(uri);
            free(source);
            pthread_mutex_unlock(&g_kept_lock);
            return false;
        }
        memcpy(copy, text, len);
        copy[len] = '\0';
        g_kept.arena = iron_arena_create(64 * 1024);
        g_kept.diags = iron_diaglist_create();
        IronLsp_CompileRequest req = { .version = doc->version, .cancel_flag = NULL,
                                       .borrow_out = &g_kept.borrow };
        /* The borrow-check commands explain any function, the standard
         * library's included: the whole library is analyzed. */
        iron_stdlib_elide_request(false);
        g_kept.program = facade_analyze_source(doc, source, prepended, &req, &g_kept.arena,
                                               &g_kept.diags);
        g_kept.uri = uri;
        g_kept.text = copy;
        g_kept.len = len;
        g_kept.mode = mode;
        g_kept.valid = true;
    }
    free(source);
    out->program = g_kept.program;
    out->borrow = g_kept.borrow;
    out->diags = &g_kept.diags;
    if (reused) *reused = hit;
    return true;   /* held until ilsp_facade_analysis_release */
}

void ilsp_facade_analysis_release(void) {
    pthread_mutex_unlock(&g_kept_lock);
}

bool ilsp_facade_is_stdlib_path(const char *uri_or_path) {
    if (!uri_or_path || !*uri_or_path) return false;
    if (strncmp(uri_or_path, "stdlib://", 9) == 0) return true;
    pthread_once(&g_lib_dir_once, resolve_lib_dir);
    return g_lib_dir && is_stdlib_file(uri_or_path, g_lib_dir);
}

void ilsp_facade_compile_pure(struct IronLsp_Document      *doc,
                               const IronLsp_CompileRequest *req,
                               Iron_Arena                   *arena,
                               Iron_DiagList                *diags) {
    (void)facade_analyze(doc, req, arena, diags);
}

/* Navigation pins checked programs also used for diagnostics. Keep recently
 * used files so checking a second buffer does not evict the first. Apart
 * from the largest retained program, allow 64 MiB of arena chunks and
 * source bytes. Package invalidation drops all cache references. */
typedef struct IronLsp_CheckedFile {
    _Atomic unsigned refs;
    char *path;
    char *text;
    size_t len;
    char *source;  /* document with its package and prelude */
    Iron_BorrowMode mode;
    size_t retained_bytes;
    Iron_Arena arena;
    Iron_DiagList diags;
    Iron_Program *program;
    struct Iron_BorrowResult *borrow;
} IronLsp_CheckedFile;

static pthread_mutex_t checked_lock = PTHREAD_MUTEX_INITIALIZER;

static void release_checked(void *ptr) {
    IronLsp_CheckedFile *file = ptr;
    if (!file || atomic_fetch_sub(&file->refs, 1) != 1) return;
    iron_diaglist_free(&file->diags);
    iron_arena_free(&file->arena);
    free(file->path);
    free(file->text);
    free(file->source);
    free(file);
}

void ilsp_facade_invalidate_checked(IronLsp_Server *server) {
    IronLsp_CheckedFile *old[ILSP_CHECKED_FILE_LIMIT];
    pthread_mutex_lock(&checked_lock);
    memcpy(old, server->checked_files, sizeof(old));
    memset(server->checked_files, 0, sizeof(old));
    server->checked_revision++;
    pthread_mutex_unlock(&checked_lock);
    for (size_t i = 0; i < ILSP_CHECKED_FILE_LIMIT; i++) release_checked(old[i]);
}

/* Member completion analyzes a copy with the unfinished member removed.
 * Keep both texts in the same bounded LRU so that a completion does not
 * replace the analysis used by hover and definition at the same path. */
static bool checked_matches(const IronLsp_CheckedFile *file, const char *path,
                            const char *text, size_t len) {
    return file->len == len && !strcmp(file->path, path) && !memcmp(file->text, text, len);
}

static IronLsp_CheckedFile *check_file(IronLsp_Server *server, const char *path,
                                       const char *text, size_t len,
                                       const IronLsp_CompileRequest *req, bool allow_hit) {
    /* Prepare the same input even on a hit. This also establishes this
     * thread's library origins and pruned declarations: a worker may have
     * checked the file on another thread or since checked a different
     * package. Never hold the cache mutex while reading files. */
    IronLsp_Document input = { .uri = (char *)path, .text = (char *)text, .text_len = len };
    int prepended = 0;
    char *source = facade_source(&input, path, &prepended);
    Iron_BorrowMode mode = facade_borrow_config(path);
    pthread_mutex_lock(&checked_lock);
    uint64_t revision = server->checked_revision;
    IronLsp_CheckedFile *file;
    for (size_t i = 0; allow_hit && i < ILSP_CHECKED_FILE_LIMIT; i++) {
        file = server->checked_files[i];
        if (!file) break;
        if (!checked_matches(file, path, text, len) || mode != file->mode) continue;
        if (source != file->source && (!source || !file->source || strcmp(source, file->source)))
            continue;
        memmove(server->checked_files + 1, server->checked_files, i * sizeof(file));
        server->checked_files[0] = file;
        atomic_fetch_add(&file->refs, 1);
        pthread_mutex_unlock(&checked_lock);
        free(source);
        return file;
    }
    pthread_mutex_unlock(&checked_lock);

    file = calloc(1, sizeof(*file));
    if (!file) {
        free(source);
        return NULL;
    }
    file->source = source;
    file->mode = mode;
    atomic_init(&file->refs, 1);
    file->arena = iron_arena_create(64 * 1024);
    file->diags = iron_diaglist_create();
    file->path = strdup(path);
    file->text = malloc(len + 1);
    if (!file->path || !file->text) {
        release_checked(file);
        return NULL;
    }
    memcpy(file->text, text, len);
    file->text[len] = 0;
    file->len = len;
    input.uri = file->path;
    input.text = file->text;
    IronLsp_CompileRequest analysis = req ? *req : (IronLsp_CompileRequest){0};
    analysis.borrow_out = &file->borrow;
    iron_stdlib_elide_request(true);
    file->program = facade_analyze_source(&input, source, prepended, &analysis,
                                          &file->arena, &file->diags);
    iron_stdlib_elide_request(false);

    file->retained_bytes = len + (source ? strlen(source) + 1 : 0);
    for (Iron_ArenaChunk *chunk = file->arena.first; chunk; chunk = chunk->next)
        file->retained_bytes += chunk->capacity;
    IronLsp_CheckedFile *evicted[ILSP_CHECKED_FILE_LIMIT];
    size_t evicted_count = 0;
    pthread_mutex_lock(&checked_lock);
    if (file->program && server->checked_revision == revision &&
        !(req && req->cancel_flag && atomic_load(req->cancel_flag))) {
        atomic_fetch_add(&file->refs, 1);
        IronLsp_CheckedFile *next[ILSP_CHECKED_FILE_LIMIT] = {file};
        size_t count = 1, largest = file->retained_bytes, extra = 0;
        for (size_t i = 0; i < ILSP_CHECKED_FILE_LIMIT && server->checked_files[i]; i++) {
            IronLsp_CheckedFile *old = server->checked_files[i];
            size_t smaller = old->retained_bytes < largest ? old->retained_bytes : largest;
            if (count == ILSP_CHECKED_FILE_LIMIT || checked_matches(old, path, text, len) ||
                extra + smaller > 64u * 1024u * 1024u) {
                evicted[evicted_count++] = old;
                continue;
            }
            next[count++] = old;
            extra += smaller;
            if (old->retained_bytes > largest) largest = old->retained_bytes;
        }
        memcpy(server->checked_files, next, sizeof(next));
    }
    pthread_mutex_unlock(&checked_lock);
    for (size_t i = 0; i < evicted_count; i++) release_checked(evicted[i]);
    return file;
}

Iron_Program *ilsp_facade_checked_program(IronLsp_Server *server, const char *path,
                                          const char *text, size_t len, _Atomic bool *cancel,
                                          Iron_Arena *lifetime) {
    IronLsp_CompileRequest req = { .cancel_flag = cancel };
    IronLsp_CheckedFile *file = check_file(server, path, text, len, &req, true);
    if (!file) return NULL;
    if (!iron_arena_on_free(lifetime, release_checked, file)) {
        release_checked(file);
        return NULL;
    }
    return file->program;
}

static IronLsp_CheckedFile *check_document(IronLsp_Server *server, IronLsp_Document *doc,
                                            const IronLsp_CompileRequest *req, bool allow_hit) {
    char path[PATH_MAX];
    const char *name = doc->uri ? doc->uri : "<buffer>";
    if (doc_fs_path(name, path, sizeof(path))) name = path;
    return check_file(server, name, doc->text ? doc->text : "", doc->text_len, req, allow_hit);
}

Iron_Program *ilsp_facade_compile_for_nav(struct IronLsp_Document      *doc,
                                            const IronLsp_CompileRequest *req,
                                            Iron_Arena                   *arena,
                                            Iron_DiagList                *diags) {
    if (!req || !req->server) return facade_analyze(doc, req, arena, diags);
    if (req->borrow_out) *req->borrow_out = NULL;
    if (!doc || !arena || !diags || (req->cancel_flag && atomic_load(req->cancel_flag)))
        return NULL;
    IronLsp_CheckedFile *file = check_document(req->server, doc, req, true);
    if (!file) return NULL;
    if (!iron_arena_on_free(arena, release_checked, file)) {
        release_checked(file);
        return NULL;
    }
    /* Each caller frees its own array. The spans and messages in it live
     * with the checked file, just like the nodes and the borrow result. */
    for (int i = 0; i < file->diags.count; i++) arrput(diags->items, file->diags.items[i]);
    diags->count += file->diags.count;
    diags->error_count += file->diags.error_count;
    diags->warning_count += file->diags.warning_count;
    if (req->borrow_out) *req->borrow_out = file->borrow;
    return file->program;
}

void ilsp_facade_compile(struct IronLsp_Server   *server,
                          struct IronLsp_Document *doc,
                          const IronLsp_CompileRequest *req) {
    if (!server || !doc) return;
    /* #360: a client that pulls (textDocument/diagnostic) asks for the
     * diagnostics itself after every open and change. Pushing them as well
     * makes it show each one twice, and the analysis would only feed the
     * push, so skip it. */
    if (server->client_pulls_diagnostics) return;

    IronLsp_CheckedFile *file = check_document(server, doc, req, false);
    if (!file) return;

    /* Cancellation check: if the atomic was tripped (HARD-05), drop the
     * payload silently. The client's next edit will schedule a fresh
     * compile. */
    bool cancelled = (req && req->cancel_flag
                       && atomic_load(req->cancel_flag));
    if (cancelled) {
        release_checked(file);
        return;
    }

    /* Build + enqueue textDocument/publishDiagnostics. */
    Iron_Arena build_arena = iron_arena_create(8 * 1024);
    yyjson_mut_doc *mdoc = ilsp_build_publish_diagnostics(
        &file->diags, doc, server->position_encoding, &build_arena);
    if (mdoc) {
        size_t body_len = 0;
        char *body = ilsp_json_write_mut(mdoc, &build_arena, &body_len);
        enqueue_body(server->writer, ILSP_PRIO_NOTIFICATION, body, body_len);
        yyjson_mut_doc_free(mdoc);
    }

    iron_arena_free(&build_arena);
    release_checked(file);
}

void ilsp_facade_publish_cleared(struct IronLsp_Server *server,
                                 const char            *uri) {
    if (!server || !uri || server->client_pulls_diagnostics) return;
    Iron_Arena build_arena = iron_arena_create(4 * 1024);
    yyjson_alc alc = ilsp_json_alc(&build_arena);
    yyjson_mut_doc *d = yyjson_mut_doc_new(&alc);
    if (d) {
        yyjson_mut_val *root = yyjson_mut_obj(d);
        yyjson_mut_doc_set_root(d, root);
        yyjson_mut_obj_add_strcpy(d, root, "jsonrpc", "2.0");
        yyjson_mut_obj_add_strcpy(d, root, "method", "textDocument/publishDiagnostics");
        yyjson_mut_val *params = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strcpy(d, params, "uri", uri);
        yyjson_mut_obj_add_val(d, params, "diagnostics", yyjson_mut_arr(d));
        yyjson_mut_obj_add_val(d, root, "params", params);
        size_t body_len = 0;
        char *body = ilsp_json_write_mut(d, &build_arena, &body_len);
        enqueue_body(server->writer, ILSP_PRIO_NOTIFICATION, body, body_len);
        yyjson_mut_doc_free(d);
    }
    iron_arena_free(&build_arena);
}

void ilsp_facade_pull_diagnostic_empty(struct IronLsp_Server *server,
                                        const char            *request_id) {
    if (!server || !request_id) return;
    Iron_Arena build_arena = iron_arena_create(4 * 1024);
    yyjson_mut_doc *mdoc = ilsp_build_pull_diagnostic_report(
        NULL, NULL, server->position_encoding, request_id, &build_arena);
    if (mdoc) {
        size_t body_len = 0;
        char *body = ilsp_json_write_mut(mdoc, &build_arena, &body_len);
        enqueue_body(server->writer, ILSP_PRIO_RESPONSE, body, body_len);
        yyjson_mut_doc_free(mdoc);
    }
    iron_arena_free(&build_arena);
}

void ilsp_facade_pull_diagnostic(struct IronLsp_Server   *server,
                                  struct IronLsp_Document *doc,
                                  const char              *request_id) {
    if (!server || !doc || !request_id) return;

    IronLsp_CheckedFile *file = NULL;

    /* Quarantined doc: return an empty-items report with the current
     * version's resultId. */
    if (!atomic_load(&doc->quarantined)) {
        IronLsp_CompileRequest req = { .version = doc->version,
                                        .cancel_flag = NULL };
        file = check_document(server, doc, &req, false);
    }

    Iron_Arena build_arena = iron_arena_create(8 * 1024);
    yyjson_mut_doc *mdoc = ilsp_build_pull_diagnostic_report(
        file ? &file->diags : NULL, doc, server->position_encoding, request_id, &build_arena);
    if (mdoc) {
        size_t body_len = 0;
        char *body = ilsp_json_write_mut(mdoc, &build_arena, &body_len);
        enqueue_body(server->writer, ILSP_PRIO_RESPONSE, body, body_len);
        yyjson_mut_doc_free(mdoc);
    }

    iron_arena_free(&build_arena);
    release_checked(file);
}
