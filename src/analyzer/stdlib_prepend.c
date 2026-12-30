/* stdlib_prepend.c -- the standard library prelude a source file is analyzed
 * with: the always-available modules (string, list, int, float, box, arena,
 * hashable, map, set, mutex, rwlock, channel, filehandle, ptr) and the
 * ones its `import` lines name, each prepended under a `-- @file:` marker so
 * diagnostics map back to the right file and line.
 *
 * `ironc check` and the language server share this, so the editor analyzes a
 * buffer exactly as the compiler does (the language server analyzed buffers
 * with no prelude at all, and reported Map, String methods and every
 * imported module as undefined). Moved from src/cli/check.c. */

#include "analyzer/check_ifaces.h"
#include "analyzer/stdlib_prepend.h"
#include "analyzer/int_convert.h"
#include "analyzer/ml_prune.h"
#include "hir/stdlib_origin.h"
#include "diagnostics/diagnostics.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"
#include "util/arena.h"
#include "util/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#ifdef __APPLE__
  #include <mach-o/dyld.h>
#endif
#include "util/io_record.h"   /* last: what is read here is recorded */

/* Phase 93 VIS-03 stdlib carve-out: count '\n' bytes in a buffer. Mirrors
 * the helper in build.c so check.c can plumb an equivalent
 * user_source_start_line to the parser without depending on build.c. */
static int check_count_newlines(const char *buf, size_t len) {
    int n = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') n++;
    }
    return n;
}

/* ── Helper: read a file into a heap-allocated string ────────────────────── */

/* ── Runtime path resolution ─────────────────────────────────────────────── */

/* resolve_self_dir: fills buf with the directory containing this binary.
   Returns 0 on success, -1 on error. */
static int resolve_self_dir(char *buf, size_t buf_size) {
#ifdef __APPLE__
    uint32_t size = (uint32_t)buf_size;
    if (_NSGetExecutablePath(buf, &size) != 0) return -1;
    { /* resolve a symlinked binary, like /proc/self/exe on Linux */
        char resolved[PATH_MAX];
        if (realpath(buf, resolved) != NULL && strlen(resolved) < buf_size)
            memcpy(buf, resolved, strlen(resolved) + 1);
    }
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, buf_size - 1);
    if (n < 0) return -1;
    buf[n] = '\0';
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)buf_size);
    if (n == 0 || n >= (DWORD)buf_size) return -1;
#else
    return -1;
#endif
    /* Truncate at last path separator to get directory */
    char *last = strrchr(buf, '/');
#ifdef _WIN32
    char *last_win = strrchr(buf, '\\');
    if (last_win > last) last = last_win;
#endif
    if (last) *last = '\0';
    return 0;
}

/* iron_lib_dir_has_stdlib: a candidate base directory only counts as the
   Iron lib root when the stdlib is actually inside it (sentinel:
   stdlib/string.iron). Existence of the directory alone is not enough —
   a binary living in a filesystem-root build dir (e.g. /build) would
   otherwise resolve ../lib to the system /lib and mask the
   IRON_SOURCE_DIR fallback. */
static int iron_lib_dir_has_stdlib(const char *base) {
    char probe[4096];
    int n = snprintf(probe, sizeof(probe), "%s/stdlib/string.iron", base);
    if (n < 0 || (size_t)n >= sizeof(probe)) return 0;
    struct stat st;
    return stat(probe, &st) == 0 && S_ISREG(st.st_mode);
}

/* get_iron_lib_dir: returns malloc'd path to the lib/ or src/ base directory.
   Resolution order: $IRON_LIB_DIR override, sibling ../lib/ of the binary
   directory (installed layout), then the IRON_SOURCE_DIR compile-time
   define (dev builds). Every candidate must contain the stdlib; returns
   NULL (with a diagnostic) when none does. Caller must free(). */
static char *get_iron_lib_dir(void) {
    const char *env_dir = getenv("IRON_LIB_DIR");
    if (env_dir && *env_dir) {
        if (iron_lib_dir_has_stdlib(env_dir)) return strdup(env_dir);
        fprintf(stderr,
                "warning: IRON_LIB_DIR='%s' does not contain stdlib/string.iron; "
                "falling back to auto-detection\n",
                env_dir);
    }
    char self_dir[4096];
    if (resolve_self_dir(self_dir, sizeof(self_dir)) == 0) {
        /* Try sibling ../lib/ directory (installed layout) */
        size_t dlen = strlen(self_dir);
        /* Truncate to parent dir (go up from bin/) */
        char *parent_slash = strrchr(self_dir, '/');
#ifdef _WIN32
        char *parent_slash_win = strrchr(self_dir, '\\');
        if (parent_slash_win > parent_slash) parent_slash = parent_slash_win;
#endif
        if (parent_slash) {
            *parent_slash = '\0';
            dlen = strlen(self_dir);
        }
        size_t lib_len = dlen + strlen("/lib") + 1;
        char *lib_path = (char *)malloc(lib_len);
        if (lib_path) {
            snprintf(lib_path, lib_len, "%s/lib", self_dir);
            if (iron_lib_dir_has_stdlib(lib_path)) {
                return lib_path;
            }
            free(lib_path);
        }
    }
    /* Fallback: compile-time IRON_SOURCE_DIR (dev builds) */
    if (iron_lib_dir_has_stdlib(IRON_SOURCE_DIR)) {
        return strdup(IRON_SOURCE_DIR);
    }
    fprintf(stderr,
            "error: cannot locate the Iron stdlib: no stdlib/string.iron under "
            "$IRON_LIB_DIR, next to the binary (../lib), or in '%s'.\n"
            "Reinstall Iron or set IRON_LIB_DIR to a directory containing "
            "stdlib/.\n",
            IRON_SOURCE_DIR);
    return NULL;
}

/* ── Helper: build a path from a base directory and relative path ─────────── */

static char *check_make_path(const char *base, const char *rel) {
    size_t base_len = strlen(base);
    size_t rel_len  = strlen(rel);
    char *out = (char *)malloc(base_len + 1 + rel_len + 1);
    if (!out) return NULL;
    memcpy(out, base, base_len);
    out[base_len] = '/';
    memcpy(out + base_len + 1, rel, rel_len + 1);
    return out;
}

/* ── Helper: read a file with size output ────────────────────────────────── */

static char *check_read_stdlib(const char *path, long *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f);
    rewind(f);
    char *buf = (char *)malloc((size_t)(size + 1));
    if (!buf) { fclose(f); return NULL; }
    size_t nread = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[nread] = '\0';
    if (out_size) *out_size = (long)nread;
    return buf;
}

/* ── 2026-07 diagnostics remediation: stdlib-prepend line mapping ──────────
 * Mirrors build.c (see the block comment above prepend_marked_file there):
 * every prepended stdlib file is wrapped in a `-- @file: "<path>" @line: 1`
 * marker and one final marker naming the user's own file re-enters user
 * code, so the lexer reports per-file 1-based line numbers instead of
 * concatenated-TU numbers. Prepending logic is duplicated per the
 * established build.c/check.c mirroring convention (Pitfall 4 comments
 * below). */

static int check_path_marker_safe(const char *path) {
    return path && *path && strchr(path, '"') == NULL &&
           strchr(path, '\n') == NULL && strchr(path, '\r') == NULL;
}

/* Prepend `-- @file: "<source_path>" @line: 1` to *source_io. Returns lines
 * added (1) or 0 on failure/unsafe path (source left unchanged). */
static int check_prepend_user_line_marker(char **source_io, const char *source_path,
                                          bool packed) {
    if (!source_io || !*source_io || !check_path_marker_safe(source_path)) return 0;
    /* `@packed`: the user's source is itself several files under markers. */
    const char *tail = packed ? "\" @line: 1 @packed\n" : "\" @line: 1\n";
    size_t mlen = strlen(IRON_FILE_MARKER_OPEN) + strlen(source_path) + strlen(tail);
    char *combined = (char *)malloc(mlen + strlen(*source_io) + 1);
    if (!combined) return 0;
    int n = snprintf(combined, mlen + 1, IRON_FILE_MARKER_OPEN "%s%s", source_path, tail);
    if (n < 0 || (size_t)n != mlen) { free(combined); return 0; }
    strcpy(combined + mlen, *source_io);
    free(*source_io);
    *source_io = combined;
    return 1;
}

char *iron_stdlib_lib_dir(void) {
    return get_iron_lib_dir();
}

/* The prelude being built: the stdlib files to put above the source, in
 * the order they are added (each goes above the ones before it, as if
 * prepended one by one), and the modules imported so far. Each part is
 * lexed once, when it is added, for its imports: the import tokens of the
 * whole are those of its parts, and the user's source is read once, without
 * making tokens (iron_lex_imports). This used to prepend each file to the whole source and lex all of it again
 * for every module asked about, which took most of the time of a warm
 * `iron check` on a package. */
typedef struct {
    char       **parts;   /* stb_ds, malloc'd: marker line, file, line break */
    size_t      *lens;    /* stb_ds */
    const char **names;   /* stb_ds; token values in `arena` */
    Iron_Arena  *arena;
    const char  *path;    /* the source's file name, for the lexer */
} Prelude;

static void prelude_scan(Prelude *pre, const char *text) {
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(text, pre->path ? pre->path : "<import-detect>",
                                         pre->arena, &diags);
    const char **names = iron_lex_imports(&lexer);
    for (ptrdiff_t i = 0; i < arrlen(names); i++) arrput(pre->names, names[i]);
    arrfree(names);
    iron_diaglist_free(&diags);
}

/* The imports of a standard library file: its `import x` lines. The
 * library is not lexed for them (that cost as much as checking what a
 * program reaches of it, #1288); its imports are plain lines at the top. */
static void prelude_scan_stdlib(Prelude *pre, const char *text, size_t len) {
    size_t i = 0;
    while (i < len) {
        size_t e = i;
        while (e < len && text[e] != '\n') e++;
        if (e - i > 7 && memcmp(text + i, "import ", 7) == 0) {
            size_t b = i + 7, k = b;
            while (k < e && (isalnum((unsigned char)text[k]) || text[k] == '_')) k++;
            if (k > b) {
                char *name = (char *)iron_arena_alloc(pre->arena, k - b + 1, 1);
                if (name) {
                    memcpy(name, text + b, k - b);
                    name[k - b] = '\0';
                    arrput(pre->names, name);
                }
            }
        }
        i = e + 1;
    }
}

static bool prelude_imports(const Prelude *pre, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(pre->names); i++)
        if (strcmp(pre->names[i], name) == 0) return true;
    return false;
}

/* Read base_dir/rel and add it above what the prelude holds (marker line
 * first when `markers`). Returns physical lines added (marker + content +
 * separator), or 0 on read/alloc failure (nothing added — legacy skip). */
/* Add src (sz bytes, read from path) above what the prelude holds
 * (marker line first when `markers`). Returns physical lines added (marker +
 * content + separator), or 0 on alloc failure (nothing added). */
static int prelude_add_text(Prelude *pre, const char *path, const char *src, size_t sz,
                            bool markers) {
    char marker[4224];
    size_t mlen = 0;
    if (markers && check_path_marker_safe(path)) {
        int n = snprintf(marker, sizeof(marker), IRON_FILE_MARKER_OPEN "%s\" @line: 1\n", path);
        if (n > 0 && (size_t)n < sizeof(marker)) mlen = (size_t)n;
    }
    /* Declarations from this file carry the marker path as their span
     * filename; without a marker they carry the user file's name. */
    if (mlen > 0) iron_stdlib_origin_add(path);
    else iron_stdlib_origin_mark_unknown();

    size_t len = mlen + sz + 1;
    char *part = (char *)malloc(len + 1);
    int added = 0;
    if (part) {
        if (mlen > 0) memcpy(part, marker, mlen);
        memcpy(part + mlen, src, sz);
        part[len - 1] = '\n';
        part[len] = '\0';
        arrput(pre->parts, part);
        arrput(pre->lens, len);
        prelude_scan_stdlib(pre, part, len);
        added = (mlen > 0 ? 1 : 0) + check_count_newlines(src, sz) + 1;
    }
    return added;
}

/* Read base_dir/rel and add it above what the prelude holds. Returns
 * physical lines added, or 0 on read/alloc failure (nothing added — legacy
 * skip). */
static int prelude_add(Prelude *pre, const char *base_dir, const char *rel, bool markers) {
    char *path = check_make_path(base_dir, rel);
    if (!path) return 0;
    long sz = 0;
    char *src = check_read_stdlib(path, &sz);
    if (!src) { free(path); return 0; }
    int added = prelude_add_text(pre, path, src, strlen(src), markers);
    free(src);
    free(path);
    return added;
}

/* The ml files pruned with stdlib/ml_ops.iron (ml_prune.h), pruned
 * together against the source and the files the prelude holds so far
 * (ml.iron among them) unless whole_ml. */
static int prelude_add_ml_ops(Prelude *pre, const char *base_dir, const char *source,
                              bool markers, bool whole_ml) {
    enum { N = IRON_ML_PRUNED_FILE_COUNT };
    int added = 0;
    if (whole_ml) {
        /* Each goes above the ones before: the last of the prelude order
         * first. */
        for (int f = N - 1; f >= 0; f--)
            added += prelude_add(pre, base_dir, IRON_ML_PRUNED_FILES[f], markers);
        return added;
    }
    char *paths[N] = { 0 };
    char *texts[N] = { 0 };
    size_t lens[N] = { 0 };
    char *outs[N] = { 0 };
    size_t out_lens[N] = { 0 };
    int n = 0;
    for (int f = 0; f < N; f++) {
        paths[n] = check_make_path(base_dir, IRON_ML_PRUNED_FILES[f]);
        long sz = 0;
        texts[n] = paths[n] ? check_read_stdlib(paths[n], &sz) : NULL;
        if (!texts[n]) { free(paths[n]); paths[n] = NULL; continue; }
        lens[n] = strlen(texts[n]);
        n++;
    }
    const char **roots = NULL;
    size_t *root_lens = NULL;
    arrput(roots, source);
    arrput(root_lens, strlen(source));
    for (ptrdiff_t i = 0; i < arrlen(pre->parts); i++) {
        arrput(roots, pre->parts[i]);
        arrput(root_lens, pre->lens[i]);
    }
    if (iron_ml_prune_files((const char *const *)texts, lens, (const char *const *)paths, n,
                            roots, root_lens, (int)arrlen(roots), outs, out_lens)) {
        for (int f = n - 1; f >= 0; f--)
            added += prelude_add_text(pre, paths[f], outs[f], out_lens[f], markers);
    }
    arrfree(roots);
    arrfree(root_lens);
    for (int f = 0; f < n; f++) {
        free(outs[f]);
        free(texts[f]);
        free(paths[f]);
    }
    return added;
}

typedef size_t (*PreludePruneFn)(char *text, size_t len, const char *const *roots,
                                 const size_t *root_lens, int nroots);

/* Let `prune` remove what no other text of the program asks for from part
 * `part`: the roots are the source and every other part. */
static void prelude_prune(Prelude *pre, ptrdiff_t part, const char *source, PreludePruneFn prune) {
    const char **roots = NULL;
    size_t *root_lens = NULL;
    arrput(roots, source);
    arrput(root_lens, strlen(source));
    for (ptrdiff_t i = 0; i < arrlen(pre->parts); i++) {
        if (i == part) continue;
        arrput(roots, pre->parts[i]);
        arrput(root_lens, pre->lens[i]);
    }
    pre->lens[part] = prune(pre->parts[part], pre->lens[part], roots, root_lens, (int)arrlen(roots));
    pre->parts[part][pre->lens[part]] = '\0';
    arrfree(roots);
    arrfree(root_lens);
}

/* The parts above the source, the last added first. */
static void prelude_join(Prelude *pre, char **source_io) {
    size_t total = strlen(*source_io);
    for (ptrdiff_t i = 0; i < arrlen(pre->parts); i++) total += pre->lens[i];
    char *joined = arrlen(pre->parts) ? (char *)malloc(total + 1) : NULL;
    if (joined) {
        size_t at = 0;
        for (ptrdiff_t i = arrlen(pre->parts) - 1; i >= 0; i--) {
            memcpy(joined + at, pre->parts[i], pre->lens[i]);
            at += pre->lens[i];
        }
        strcpy(joined + at, *source_io);
        free(*source_io);
        *source_io = joined;
    }
    for (ptrdiff_t i = 0; i < arrlen(pre->parts); i++) free(pre->parts[i]);
    arrfree(pre->parts);
    arrfree(pre->lens);
    arrfree(pre->names);
}

int iron_stdlib_prepend(char **source_io, const char *source_path, const char *base_dir) {
    return iron_stdlib_prepend_packed(source_io, source_path, base_dir,
                                      iron_file_markers_packed_source());
}

void iron_stdlib_prelude_release(void) {
    iron_stdlib_origin_reset();
    iron_ml_pruned_reset();
}

int iron_stdlib_prepend_packed(char **source_io, const char *source_path,
                               const char *base_dir, bool packed) {
    return iron_stdlib_prepend_mode(source_io, source_path, base_dir, packed, false);
}

int iron_stdlib_prepend_mode(char **source_io, const char *source_path,
                             const char *base_dir, bool packed, bool whole_ml) {
    /* Detect stdlib imports and prepend .iron wrappers (same as build.c).
     * Use a temporary arena for the token-level import detection. */
    Iron_Arena detect_arena = iron_arena_create(32 * 1024);

    /* A long-lived process (the language server) prepends once per
     * analysis; forget the previous prelude's files. */
    iron_stdlib_origin_reset();
    iron_ml_pruned_reset();

    /* Phase 93 VIS-03 stdlib carve-out: total lines added to the prefix by
     * all stdlib prepends. Mirrors build.c. */
    int stdlib_prepended_lines = 0;

    /* 2026-07 diagnostics remediation: seat the user-file line-mapping marker
     * directly above the user's source BEFORE any stdlib prepend (mirrors
     * build.c — see prepend_user_line_marker there). */
    bool line_markers = check_prepend_user_line_marker(source_io, source_path, packed) == 1;
    if (line_markers) stdlib_prepended_lines += 1;
    Prelude pre = { NULL, NULL, NULL, &detect_arena, source_path };
    /* `iron check` knows them of the files that did not change. */
    const char *own = line_markers ? strchr(*source_io, '\n') : NULL;
    if (!iron_check_ifaces_imports(*source_io, own ? (size_t)(own + 1 - *source_io) : 0,
                                   &detect_arena, &pre.names))
        prelude_scan(&pre, *source_io);

    if (prelude_imports(&pre, "raylib")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/raylib.iron",
                                      line_markers);
    }

    if (prelude_imports(&pre, "math")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/math.iron",
                                      line_markers);
    }

    /* csv.iron reads a MappedFile, so importing csv seats io.iron too. */
    bool imports_csv = prelude_imports(&pre, "csv");
    if (imports_csv || prelude_imports(&pre, "io")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/io.iron",
                                      line_markers);
    }

    if (prelude_imports(&pre, "time")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/time.iron",
                                      line_markers);
        /* Mirrors build.c: the generated time zone table comes with time. */
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/time_zones.iron",
                                      line_markers);
    }

    if (prelude_imports(&pre, "log")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/log.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import atomic` prepends atomic.iron. regex_engine.iron
     * names AtomicInt. */
    if (prelude_imports(&pre, "atomic") || prelude_imports(&pre, "regex")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/atomic.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import os` prepends os.iron. */
    if (prelude_imports(&pre, "os")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/os.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import hint` prepends hint.iron. */
    if (prelude_imports(&pre, "hint")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/hint.iron",
                                      line_markers);
    }

    /* Phase 59 02: detect "import net" and prepend net.iron so `iron check`
     * sees the Net/TcpSocket/TcpListener/NetError decls that live in stdlib
     * rather than in user source. */
    /* websocket.iron names NetError (WebSocketError.Connect), so importing
     * websocket seats net.iron too, exactly once. */
    bool imports_http = prelude_imports(&pre, "http");
    bool imports_websocket = prelude_imports(&pre, "websocket");
    if (prelude_imports(&pre, "net") || imports_websocket) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/net.iron",
                                      line_markers);
    }

    if (imports_http || imports_websocket || prelude_imports(&pre, "mysql")) {
        /* TlsError, which the errors of the three modules carry: no module
         * of its own, so the program names it under any of the imports. */
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/tls.iron",
                                      line_markers);
    }
    if (imports_http || imports_websocket) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/http.iron",
                                      line_markers);
    }

    if (imports_websocket) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/websocket.iron",
                                      line_markers);
    }

    /* Hex and Base64 codecs, and the crypto module (OpenSSL backed). */
    if (prelude_imports(&pre, "encoding")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/encoding.iron",
                                      line_markers);
    }
    if (prelude_imports(&pre, "crypto")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/crypto.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import json` prepends json.iron. */
    if (prelude_imports(&pre, "json")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/json.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import mysql` prepends mysql.iron. */
    if (prelude_imports(&pre, "mysql")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/mysql.iron",
                                      line_markers);
    }

    /* Mirrors build.c: `import ml` prepends ml.iron. Checking needs no
     * backend package; only a build links one. */
    if (prelude_imports(&pre, "ml")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/ml.iron",
                                      line_markers);
        /* The generated operators (src/ml/gen/ml_ops.py), those the
         * program and the files above it can reach (ml_prune.h). */
        stdlib_prepended_lines +=
            prelude_add_ml_ops(&pre, base_dir, *source_io, line_markers, whole_ml);
    }

    /* Phase 59 05: detect "import url" and prepend url.iron (pure Iron,
     * no C backing) so `iron check` sees the Url/Url_Builder/UrlError
     * decls. String primitives rindex_of / byte_at / from_byte used by
     * url.iron come from the unconditional string.iron prepend below. */
    if (prelude_imports(&pre, "url")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/url.iron",
                                      line_markers);
    }

    /* decimal.iron is pure Iron (#1900), like url.iron. */
    if (prelude_imports(&pre, "decimal")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/decimal.iron",
                                      line_markers);
    }

    /* binary.iron is pure Iron (#3267). */
    if (prelude_imports(&pre, "binary")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/binary.iron",
                                      line_markers);
    }

    /* csv.iron is pure Iron (#3377). */
    if (imports_csv) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/csv.iron",
                                      line_markers);
    }

    /* compress.iron (#2694): its runtime is linked by cli/build.c. */
    bool imports_image = prelude_imports(&pre, "image");
    if (prelude_imports(&pre, "compress") || imports_image) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/compress.iron",
                                      line_markers);
    }

    /* The image module (#3374) is pure Iron over the deflate of
     * compress.iron, in one file for each format. */
    if (imports_image) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/image.iron",
                                      line_markers);
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/image_png.iron",
                                      line_markers);
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/image_jpeg.iron",
                                      line_markers);
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/image_webp.iron",
                                      line_markers);
    }

    /* sqlite.iron and sqlite_sql.iron are pure Iron (#3381). */
    if (prelude_imports(&pre, "sqlite")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/sqlite.iron",
                                      line_markers);
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/sqlite_sql.iron",
                                      line_markers);
    }

    /* regex.iron (#3291), whose engine in C is linked by cli/build.c, and
     * the engine written in Iron (#3396). */
    if (prelude_imports(&pre, "regex")) {
        static const char *const files[] = {
            "stdlib/regex_unicode.iron", "stdlib/regex_parse.iron", "stdlib/regex_program.iron",
            "stdlib/regex_search.iron", "stdlib/regex_engine.iron", "stdlib/regex.iron",
        };
        for (size_t i = 0; i < sizeof files / sizeof *files; i++)
            stdlib_prepended_lines += prelude_add(&pre, base_dir, files[i], line_markers);
    }

    /* testing.iron (#3262): its runtime is linked by cli/build.c. */
    if (prelude_imports(&pre, "testing")) {
        stdlib_prepended_lines +=
            prelude_add(&pre, base_dir, "stdlib/testing.iron",
                                      line_markers);
    }

    /* Always prepend string.iron — String methods are available without import */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/string.iron",
                                  line_markers);

    /* String.to_float and to_float_or, in Iron (#3395). Mirror of build.c. */
    ptrdiff_t parts_before_float = arrlen(pre.parts);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/float_text.iron",
                                  line_markers);
    ptrdiff_t float_part = arrlen(pre.parts) - 1;
    bool float_part_added = arrlen(pre.parts) > parts_before_float;

    /* Result[T, E] and the functions behind its methods are part of the
     * prelude (#1868): String.to_int and every other operation that can
     * fail return one. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/result.iron",
                                  line_markers);

    /* Always prepend list.iron, as build.c does: without it `iron check`
     * did not know map / filter / reduce / forEach / sum and diverged from
     * `iron build` (now an unknown-method error rather than a silent
     * mistyping). */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/list.iron",
                                  line_markers);

    ptrdiff_t parts_before_int = arrlen(pre.parts);
    /* Phase 78 FMT: always prepend int.iron — Int.to_string / Int32.to_string
     * available without an explicit import. Mirror of build.c block 1j. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/int.iron",
                                  line_markers);
    /* The checked integer conversions of int.iron that nothing calls are
     * removed once the whole prelude is known (int_convert.h). */
    ptrdiff_t int_part = arrlen(pre.parts) - 1;
    bool int_part_added = int_part >= 0 && arrlen(pre.parts) > parts_before_int;

    /* Phase 78 FMT: always prepend float.iron — Float.to_string available
     * without an explicit import. Mirror of build.c block 1k. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/float.iron",
                                  line_markers);

    /* Phase 25 STDLIB-05: always prepend box.iron — Box[T] is available on
     * any source file that uses Box.new / Box.unwrap / Box.free / Box.null /
     * Box.is_null without an explicit import. Mirror of build.c arm 1l.
     * ANTI-PATTERN: prepending ONLY in build.c misses the check.c arm;
     * iron_analyze_buffer (CORE-22 LSP facade) calls check.c path and would
     * fail to resolve Box[T] usage if this block is absent. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/box.iron",
                                  line_markers);

    /* Phase 28 STDLIB-06 (Plan 28-03): always prepend arena.iron — Arena /
     * ArenaSave + Arena.new / new_threadsafe / with_capacity / save / restore /
     * reset / used / capacity are available on any source file that uses an
     * arena without an explicit import. Mirror of build.c arm 1m.
     * ANTI-PATTERN (Pitfall 4): prepending ONLY in build.c misses the check.c
     * arm; iron_analyze_buffer (CORE-22 LSP facade) routes through this path
     * and would fail to resolve Arena usage if this block is absent. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/arena.iron",
                                  line_markers);

    /* Phase 33 OQ-01 (Plan 33-02): always prepend hashable.iron — the Hashable
     * constraint interface must resolve as IRON_SYM_INTERFACE BEFORE any Map/Set
     * instantiation is checked, else the K: Hashable bound silently passes
     * (type_satisfies_constraint returns true for an unresolved constraint).
     * Ordered before map.iron/set.iron below. Mirror of build.c arm 1n.
     * ANTI-PATTERN (Pitfall 4, Phase 25-03 / 28-03): prepending ONLY in build.c
     * misses the check.c arm; iron_analyze_buffer (CORE-22 LSP facade) routes
     * through this path and would fail to resolve the Hashable bound. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/hashable.iron",
                                  line_markers);

    /* Phase 33 STDLIB-03/04 (Plan 33-02): always prepend map.iron + set.iron —
     * Map[K: Hashable, V] / Set[T: Hashable] declare the generic bound so the
     * OQ-01 constraint check fires at user instantiation sites. MUST come after
     * hashable.iron above (the Hashable interface must resolve first). Mirror of
     * build.c arms 1o/1p. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/map.iron",
                                  line_markers);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/set.iron",
                                  line_markers);

    /* Phase 33 STDLIB-07/08/09 (Plan 33-05): always prepend the nocopy resource
     * types — Mutex[T] / RWLock[T] / Channel[T] / FileHandle. Each is a nocopy
     * object surface whose C backing is synthesized by emit_ensure_* in
     * emit_helpers.c; the by-name dispatch in typecheck.c recognizes
     * Mutex.new / m.lock / Channel.new / FileHandle.open / etc. Mirror of build.c.
     * ANTI-PATTERN (Pitfall 4): prepending ONLY in build.c misses the check.c arm;
     * iron_analyze_buffer (CORE-22 LSP facade) routes through this path. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/mutex.iron",
                                  line_markers);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/rwlock.iron",
                                  line_markers);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/channel.iron",
                                  line_markers);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/concurrency.iron",
                                  line_markers);
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/filehandle.iron",
                                  line_markers);

    /* Ptr.of declaration and borrow summary. */
    stdlib_prepended_lines +=
        prelude_add(&pre, base_dir, "stdlib/ptr.iron",
                                  line_markers);

    if (int_part_added) prelude_prune(&pre, int_part, *source_io, iron_int_convert_prune);
    /* So is the code of float_text.iron, when no text is read as a Float. */
    if (float_part_added) prelude_prune(&pre, float_part, *source_io, iron_float_text_prune);
    prelude_join(&pre, source_io);
    iron_arena_free(&detect_arena);
    return stdlib_prepended_lines;
}
