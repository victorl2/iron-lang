#include "cli/borrow_audit.h"
#include "cli/build.h"
#include "cli/build_manifest.h"
#include "cli/diag_report.h"
#include "cli/debug_locations.h"
#include "cli/toolchain.h"
#include "cli/target.h"
#include "cli/rtbundle.h"
#include "cli/prereqs.h"
#include "cli/toml.h"
#include "cli/ml_backend.h"
#include "cli/c_units.h"
#include "cli/cc_cache.h"
#include "hir/stdlib_origin.h"
#include "analyzer/stdlib_prepend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include "util/os.h"
#ifdef _WIN32
  #include <process.h>
  #include <io.h>
#else
  #include <spawn.h>
  #include <sys/wait.h>
  #include <dirent.h>
#endif
#ifdef __APPLE__
  #include <mach-o/dyld.h>
#endif

/* IRON_SOURCE_DIR is injected by CMake at build time — absolute path to src/ */
#ifndef IRON_SOURCE_DIR
#define IRON_SOURCE_DIR "src"
#endif

#include "lexer/lexer.h"
#include "parser/parser.h"
#include "parser/ast.h"
#include "parser/printer.h"
#include "analyzer/analyzer.h"
#include "analyzer/library.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/int_convert.h"
#include "analyzer/ml_prune.h"
#include "analyzer/stdlib_prepend.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/capture.h"
#include "hir/hir_lower.h"
#include "hir/hir_to_lir.h"
#include "comptime/comptime.h"
#include "lir/lir_reach.h"
#include "lir/emit_c.h"
#include "lir/emit_web.h"
#include "lir/lir_optimize.h"
#include "lir/fusion_safety.h"
#include "lir/web_main_loop_split.h"
#include "lir/print.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"
#include <ctype.h>
#include "cli/iron_import_detect.h"
#include "cli/build_web.h"
#include "cli/result_cache.h"
#include "util/io_record.h"   /* last: what is read here is recorded */

#ifndef _WIN32
extern char **environ;
#endif

/* basename / dirname come from util/os.h on every platform. */

/* The widest vector clang makes of scalar code (its SLP pass; vectorized
 * loops and Simd values keep the processor's width). At x86-64-v3 it packed
 * the ten pairs of nbody's loop into 256-bit vectors, whose halves only
 * exchange values through instructions of three cycles, and the loop took
 * 36% longer than with 128 bits (#3561). Passed after `-mllvm`. */
#define IRON_SLP_WIDTH "-slp-max-reg-size=128"

/* ── Runtime path resolution ─────────────────────────────────────────────── */

/* --warnings-as-errors (#2078); see build.h. */
static bool g_warnings_as_errors = false;

static bool g_check_overflow_set = false, g_check_overflow = false;

void iron_check_overflow_set(bool on) {
    g_check_overflow_set = true;
    g_check_overflow = on;
}

void iron_warnings_as_errors_set(bool on) { g_warnings_as_errors = on; }
bool iron_warnings_as_errors(void) { return g_warnings_as_errors; }

int iron_warnings_as_errors_count(const Iron_DiagList *diags) {
    if (!g_warnings_as_errors || !diags) return 0;
    int n = 0;
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        if (d->level != IRON_DIAG_WARNING) continue;
        if (d->span.filename && iron_stdlib_origin_classify(d->span.filename) != 0) continue;
        n++;
    }
    if (n > 0)
        fprintf(stderr,
                "error: %d warning%s treated as %s (--warnings-as-errors, or "
                "warnings_as_errors = \"on\" in iron.toml)\n",
                n, n == 1 ? "" : "s", n == 1 ? "an error" : "errors");
    return n;
}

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

char *iron_build_lib_dir(void) { return get_iron_lib_dir(); }

/* ── Helper: read a file into a heap-allocated string ────────────────────── */

static char *read_file(const char *path, long *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fprintf(stderr, "error: cannot seek '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    long size = ftell(f);
    rewind(f);
    char *buf = (char *)malloc((size_t)(size + 1));
    if (!buf) {
        fclose(f);
        fprintf(stderr, "error: out of memory reading '%s'\n", path);
        return NULL;
    }
    size_t read = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[read] = '\0';
    if (out_size) *out_size = (long)read;
    return buf;
}

/* ── Phase 96 RUN-01: tempfile cleanup state ─────────────────────────────── */

/* iron_run_tempfile_path holds the mkstemp-allocated path while the runnable
 * binary is needed; the atexit handler unlinks it on process exit. The handler
 * is idempotent (unlink on empty path is a no-op) so a build that fails before
 * the handler is registered does not leave a stale registration. Registration
 * happens once per process via iron_run_tempfile_atexit_registered. Defense in
 * depth: the run_after branch also unlinks the path immediately at each return
 * site so a long-running parent process does not accumulate stale tempfiles. */
static char iron_run_tempfile_path[4096] = {0};
static char iron_run_debug_object[4200] = {0};
static bool iron_run_tempfile_atexit_registered = false;

static void iron_run_tempfile_cleanup(void) {
    if (iron_run_debug_object[0]) {
        unlink(iron_run_debug_object);
        iron_run_debug_object[0] = '\0';
    }
    if (iron_run_tempfile_path[0] != '\0') {
        unlink(iron_run_tempfile_path);
        iron_run_tempfile_path[0] = '\0';
    }
}

/* ── Helper: derive output binary name from source path ──────────────────── */

static Iron_FuncDecl *program_main(Iron_Program *prog) {
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *f = (Iron_FuncDecl *)d;
        if (!f->is_test && f->name && !strcmp(f->name, "main")) return f;
    }
    return NULL;
}

/* The name of the library an archive path holds: its file name without
 * the `lib` in front and the `.a` behind. A library with no package name
 * is called this in its stub. */
static void archive_base_name(const char *archive_path, char *buf, size_t n) {
    const char *base = strrchr(archive_path, '/');
    base = base ? base + 1 : archive_path;
    snprintf(buf, n, "%s", base);
    size_t blen = strlen(buf);
    if (blen > 2 && strcmp(buf + blen - 2, ".a") == 0) buf[blen - 2] = '\0';
    if (strncmp(buf, "lib", 3) == 0) memmove(buf, buf + 3, strlen(buf) - 3 + 1);
}

static char *derive_output_name(const char *source_path) {
    /* Make a mutable copy for basename calls */
    char *path_copy = strdup(source_path);
    if (!path_copy) return NULL;

    char *base = basename(path_copy);

    /* Strip .iron extension if present */
    size_t len = strlen(base);
    const char *ext = ".iron";
    size_t ext_len = strlen(ext);
    char *out;
    if (len > ext_len && strcmp(base + len - ext_len, ext) == 0) {
        out = (char *)malloc(len - ext_len + 1);
        if (out) {
            memcpy(out, base, len - ext_len);
            out[len - ext_len] = '\0';
        }
    } else {
        out = strdup(base);
    }
    free(path_copy);

#ifdef _WIN32
    /* Append .exe extension on Windows */
    if (out) {
        size_t out_len = strlen(out);
        char *out_exe = (char *)malloc(out_len + 5); /* +4 for ".exe" + nul */
        if (out_exe) {
            memcpy(out_exe, out, out_len);
            memcpy(out_exe + out_len, ".exe", 5);
            free(out);
            out = out_exe;
        }
    }
#endif

    return out;
}

/* ── Runtime C symbols (#524) ─────────────────────────────────────────────── */

/* Every Iron_<name> identifier in the headers of dir (the generated C
 * includes the runtime and standard library headers whether a module is
 * imported or not): a free function of the program with that C name is
 * emitted as Iron_u_<name> instead of colliding with it. */
static void reserve_header_symbols_in(const char *dir) {
    char **files = NULL;
#ifdef _WIN32
    char pat[4200];
    snprintf(pat, sizeof(pat), "%s\\*.h", dir);
    struct _finddata_t fd;
    intptr_t h = _findfirst(pat, &fd);
    if (h == -1) return;
    do {
        size_t cap = strlen(dir) + strlen(fd.name) + 2;
        char *p = malloc(cap);
        if (p) { snprintf(p, cap, "%s/%s", dir, fd.name); arrput(files, p); }
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 3 || strcmp(e->d_name + n - 2, ".h") != 0) continue;
        size_t cap = strlen(dir) + n + 2;
        char *p = malloc(cap);
        if (p) { snprintf(p, cap, "%s/%s", dir, e->d_name); arrput(files, p); }
    }
    closedir(d);
#endif
    for (int i = 0; i < (int)arrlen(files); i++) {
        FILE *f = fopen(files[i], "rb");
        free(files[i]);
        if (!f) continue;
        char line[4096];
        while (fgets(line, sizeof(line), f)) {
            for (char *q = strstr(line, "Iron_"); q; q = strstr(q + 1, "Iron_")) {
                if (q > line && (isalnum((unsigned char)q[-1]) || q[-1] == '_')) continue;
                char id[256];
                size_t k = 0;
                while (k < sizeof(id) - 1 && (isalnum((unsigned char)q[k]) || q[k] == '_')) {
                    id[k] = q[k];
                    k++;
                }
                id[k] = '\0';
                if (k > 5) iron_lir_emit_add_reserved_c_name(id);
            }
        }
        fclose(f);
    }
    arrfree(files);
}

static void reserve_runtime_symbols(void) {
    static bool done = false;
    if (done) return;
    done = true;
    char *lib = get_iron_lib_dir();
    if (!lib) return;
    static const char *const subdirs[] = { "runtime", "stdlib", NULL };
    for (int i = 0; subdirs[i]; i++) {
        char p[4200];
        snprintf(p, sizeof(p), "%s/%s", lib, subdirs[i]);
        reserve_header_symbols_in(p);
    }
    free(lib);
}

/* ── Helper: write C source to a temp file ───────────────────────────────── */

static char *write_temp_c(const char *c_src, bool debug_build,
                           const char *binary_name) {
    char *path = NULL;

    if (debug_build) {
        /* Use .iron-build/ directory */
#ifdef _WIN32
        if (_mkdir(".iron-build") != 0 && errno != EEXIST) {
#else
        if (mkdir(".iron-build", 0755) != 0 && errno != EEXIST) {
#endif
            fprintf(stderr, "error: cannot create .iron-build/: %s\n",
                    strerror(errno));
            return NULL;
        }
        /* binary_name may be a path (`run` builds into a temp directory,
         * `-o dir/name`): keep only its last component. */
        const char *base = binary_name;
        for (const char *c = binary_name; *c; c++)
            if (*c == '/' || *c == '\\') base = c + 1;
        /* The file is named after the program, not after the file the
         * program is linked into: a Windows executable is <name>.exe (the
         * name a build derives there, and what a cross build is given),
         * and its C is .iron-build/<name>.c as on every other host. */
        size_t blen = strlen(base);
        if (blen > 4 && base[blen - 4] == '.' &&
            (base[blen - 3] | 0x20) == 'e' && (base[blen - 2] | 0x20) == 'x' &&
            (base[blen - 1] | 0x20) == 'e')
            blen -= 4;
        size_t plen = blen + 32;
        path = (char *)malloc(plen);
        if (!path) return NULL;
        snprintf(path, plen, ".iron-build/%.*s.c", (int)blen, base);

        FILE *f = fopen(path, "w");
        if (!f) {
            fprintf(stderr, "error: cannot create temp file: %s\n",
                    strerror(errno));
            free(path);
            return NULL;
        }
        size_t total = strlen(c_src);
        if (fwrite(c_src, 1, total, f) != total) {
            fprintf(stderr, "error: write failed: %s\n", strerror(errno));
            fclose(f);
            free(path);
            return NULL;
        }
        fclose(f);
        return path;
    }

#ifdef _WIN32
    /* Windows: a unique file under GetTempPath */
    char tmp_dir[MAX_PATH];
    DWORD dir_len = GetTempPathA(MAX_PATH, tmp_dir);
    if (dir_len == 0) {
        fprintf(stderr, "error: cannot get temp dir\n");
        return NULL;
    }
    /* A name unique to this process, created with CREATE_NEW so it is
     * never shared. GetTempFileName's ironXXXX.tmp reserved a name only
     * while the .tmp existed: deleting it to write ironXXXX.c let a
     * concurrent compile get the same name and overwrite this C file. */
    static unsigned temp_seq = 0;
    path = (char *)malloc(MAX_PATH + 64);
    if (!path) return NULL;
    bool created = false;
    for (int attempt = 0; attempt < 100 && !created; attempt++) {
        snprintf(path, MAX_PATH + 64, "%siron_%lu_%u.c", tmp_dir,
                 (unsigned long)GetCurrentProcessId(), temp_seq++);
        HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            created = true;
        } else if (GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (!created) {
        fprintf(stderr, "error: cannot create temp file in %s\n", tmp_dir);
        free(path);
        return NULL;
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "error: cannot create temp file '%s': %s\n",
                path, strerror(errno));
        free(path);
        return NULL;
    }
    size_t total = strlen(c_src);
    if (fwrite(c_src, 1, total, f) != total) {
        fprintf(stderr, "error: write failed: %s\n", strerror(errno));
        fclose(f);
        free(path);
        return NULL;
    }
    fclose(f);
    return path;
#else
    /* Unix: use /tmp with mkstemps */
    path = strdup("/tmp/iron_XXXXXX.c");
    if (!path) return NULL;
    int fd = mkstemps(path, 2); /* 2 = length of ".c" suffix */

    if (fd < 0) {
        fprintf(stderr, "error: cannot create temp file: %s\n",
                strerror(errno));
        free(path);
        return NULL;
    }

    size_t total = strlen(c_src);
    size_t written = 0;
    while (written < total) {
        ssize_t n = write(fd, c_src + written, total - written);
        if (n < 0) {
            fprintf(stderr, "error: write failed: %s\n", strerror(errno));
            close(fd);
            free(path);
            return NULL;
        }
        written += (size_t)n;
    }
    close(fd);
    return path;
#endif
}

/* Phase 93 VIS-03 stdlib carve-out: count '\n' bytes in a buffer. Used by
 * the stdlib prepend pipeline below to track how many lines the prepended
 * stdlib content adds. The resolver consults the resulting offset to
 * classify decls as stdlib (implicitly pub) when their span.line is below
 * the user's first source line. */
static int iron_count_newlines(const char *buf, size_t len) {
    int n = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') n++;
    }
    return n;
}

/* ── Helper: build a path from a base directory and relative path ─────────── */

static char *make_path(const char *base, const char *rel) {
    size_t base_len = strlen(base);
    size_t rel_len  = strlen(rel);
    char *out = (char *)malloc(base_len + 1 + rel_len + 1);
    if (!out) return NULL;
    memcpy(out, base, base_len);
    out[base_len] = '/';
    memcpy(out + base_len + 1, rel, rel_len + 1);
    return out;
}

/* ── 2026-07 diagnostics remediation: stdlib-prepend line mapping ──────────
 *
 * The stdlib prepend pipeline concatenates stdlib .iron sources ahead of the
 * user's file into one TU, which used to make every diagnostic (and every
 * runtime deref-site string emit_c.c bakes from LIR spans) report
 * concatenated-TU line numbers (e.g. line 576 for user-file line 12) under
 * the user's filename.
 *
 * Fix: each prepended file is wrapped in a `-- @file: "<path>" @line: 1`
 * marker line, and one final marker naming the user's own file re-enters
 * user code. The lexer (lexer.c comment branch) re-tags subsequent tokens
 * with the named file AND resets its logical line counter, so spans carry
 * per-file 1-based line numbers end-to-end. Plain Phase 93 markers (no
 * `@line:`) keep their original semantics (filename re-tag only, physical
 * TU-wide numbering) for the multi-file harness and .iron-stub files.
 *
 * The marker filename is QUOTED (`-- @file: "<path>" @line: 1`) so paths
 * containing spaces round-trip; the lexer strips the quotes.
 * Paths containing '"' or a newline cannot be quoted; markers are skipped
 * entirely in that case (legacy TU-wide numbering, still-correct file
 * names). Marker lines are counted in
 * stdlib_prepended_lines so the resolver's carve-out threshold stays the
 * physical prefix height. */

static bool iron_path_marker_safe(const char *path) {
    return path && *path && strchr(path, '"') == NULL &&
           strchr(path, '\n') == NULL && strchr(path, '\r') == NULL;
}

/* Prepend `-- @file: "<source_path>" @line: 1` to *source_io. Returns lines
 * added (1) or 0 on failure/unsafe path (source left unchanged). */
static int prepend_user_line_marker(char **source_io, const char *source_path,
                                    bool packed) {
    if (!source_io || !*source_io || !iron_path_marker_safe(source_path)) return 0;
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

/* Read base_dir/rel and prepend it (marker line first when `markers`) to
 * *source_io. Returns the number of physical lines added to the prefix
 * (marker + content + separator '\n'), or 0 when the file could not be
 * read / memory could not be allocated — the source is left unchanged in
 * that case, mirroring the legacy per-block skip behavior. */
/* Prepend src (sz bytes, read from path) to *source_io, under a file
 * marker when `markers`. Returns the physical lines added. */
static int prepend_marked_text(char **source_io, const char *path, const char *src,
                               size_t sz, bool markers) {
    char marker[4224];
    size_t mlen = 0;
    if (markers && iron_path_marker_safe(path)) {
        int n = snprintf(marker, sizeof(marker), IRON_FILE_MARKER_OPEN "%s\" @line: 1\n", path);
        if (n > 0 && (size_t)n < sizeof(marker)) mlen = (size_t)n;
    }
    /* Declarations from this file carry the marker path as their span
     * filename; without a marker they carry the user file's name. */
    if (mlen > 0) iron_stdlib_origin_add(path);
    else iron_stdlib_origin_mark_unknown();

    size_t combined_len = mlen + sz + 1 + strlen(*source_io) + 1;
    char *combined = (char *)malloc(combined_len);
    int added = 0;
    if (combined) {
        if (mlen > 0) memcpy(combined, marker, mlen);
        memcpy(combined + mlen, src, sz);
        combined[mlen + sz] = '\n';
        strcpy(combined + mlen + sz + 1, *source_io);
        free(*source_io);
        *source_io = combined;
        added = (mlen > 0 ? 1 : 0) + iron_count_newlines(src, sz) + 1;
    }
    return added;
}

static int prepend_marked_file(char **source_io, const char *base_dir,
                               const char *rel, bool markers) {
    char *path = make_path(base_dir, rel);
    if (!path) return 0;
    long sz = 0;
    char *src = read_file(path, &sz);
    if (!src) { free(path); return 0; }
    int added = prepend_marked_text(source_io, path, src, (size_t)sz, markers);
    free(src);
    free(path);
    return added;
}

/* stdlib/ml_ops.iron, pruned to what the source (the program and the
 * stdlib files prepended so far, ml.iron among them) can reach
 * (analyzer/ml_prune.h). */
static int prepend_ml_ops(char **source_io, const char *base_dir, bool markers) {
    enum { N = IRON_ML_PRUNED_FILE_COUNT };
    char *paths[N] = { 0 };
    char *texts[N] = { 0 };
    size_t lens[N] = { 0 };
    char *outs[N] = { 0 };
    size_t out_lens[N] = { 0 };
    int added = 0;
    int n = 0;
    for (int f = 0; f < N; f++) {
        paths[n] = make_path(base_dir, IRON_ML_PRUNED_FILES[f]);
        long sz = 0;
        texts[n] = paths[n] ? read_file(paths[n], &sz) : NULL;
        if (!texts[n]) { free(paths[n]); paths[n] = NULL; continue; }
        lens[n] = (size_t)sz;
        n++;
    }
    const char *roots[1] = { *source_io };
    size_t root_lens[1] = { strlen(*source_io) };
    if (iron_ml_prune_files((const char *const *)texts, lens, (const char *const *)paths, n,
                            roots, root_lens, 1, outs, out_lens)) {
        /* Prepending puts each file before the text so far: the last file
         * of the prelude order goes first. */
        for (int f = n - 1; f >= 0; f--)
            added += prepend_marked_text(source_io, paths[f], outs[f], out_lens[f], markers);
    }
    for (int f = 0; f < n; f++) {
        free(outs[f]);
        free(texts[f]);
        free(paths[f]);
    }
    return added;
}

/* ── Helper: invoke clang to compile generated C with runtime sources ──────── */

/* Build the source file list shared by both Unix and Windows invoke helpers */
/* iron_os.c: the platform behind the freestanding runtime header (#235);
 * passed to clang with the other runtime sources. */
static char *s_rt_os = NULL;
static char *s_rt_alloc_count = NULL;   /* only for `iron test --allocations` */
/* The encoding codecs (every program) and the crypto module (OpenSSL when
 * the program imports crypto, http or websocket), kept like s_rt_os. */
static char *s_sl_encoding = NULL;
static char *s_sl_crypto = NULL;
/* stdlib/iron_json.c, compiled only into programs that `import json`. */
static char *s_sl_json = NULL;
static bool s_imports_json = false;
/* stdlib/iron_mysql.c: compiled only into programs that import mysql
 * (opts.use_mysql), so other programs do not pay for its compile time. */
static char *s_sl_mysql = NULL;
/* The compress module (#2694): its glue and the vendored zstd, lz4 and
 * zlib it calls, compiled only into programs that import compress. zlib's
 * inflate is three units: see stdlib/iron_compress_zlib.c. */
#define IRON_COMPRESS_SRC_COUNT 7
static const char *const k_sl_compress_rel[IRON_COMPRESS_SRC_COUNT] = {
    "stdlib/iron_compress.c",
    "stdlib/iron_compress_zstd.c",
    "stdlib/iron_compress_lz4.c",
    "stdlib/iron_compress_zlib.c",
    "stdlib/iron_compress_inflate.c",
    "stdlib/iron_compress_inftrees.c",
    "stdlib/iron_compress_inffast.c",
};
static char *s_sl_compress[IRON_COMPRESS_SRC_COUNT];
static bool s_imports_compress = false;
/* The generated input of tests (#3262), compiled only into programs that
 * import testing. */
static char *s_sl_testing = NULL;
static bool s_imports_testing = false;
/* stdlib/iron_ml.c and the backend package it links (ml_backend.h),
 * for programs that import ml (opts.use_ml). */
static char *s_sl_ml = NULL;
#ifndef _WIN32  /* no ml backend for Windows yet */
static IronMlBackend s_ml_backend;
static char s_ml_rpath[4200];
#endif

#ifdef _WIN32
/* --debug on Windows (#312): Visual Studio views of Iron values. A natvis
 * `Type Name` matches only a whole C type name (wildcards are for template
 * arguments), so the generated C is scanned for the list, map, set and
 * optional types the program uses, and the file is linked into the PDB
 * with /NATVIS, where the debugger finds it without configuration. */
static void natvis_type(FILE *f, const char *name) {
    if (strncmp(name, "Iron_List_", 10) == 0) {
        fprintf(f, "  <Type Name=\"%s\">\n"
                   "    <DisplayString>{{ size={count} }}</DisplayString>\n"
                   "    <Expand><ArrayItems><Size>count</Size><ValuePointer>items</ValuePointer></ArrayItems></Expand>\n"
                   "  </Type>\n", name);
    } else if (strncmp(name, "Iron_Map_", 9) == 0) {
        fprintf(f, "  <Type Name=\"%s\">\n"
                   "    <DisplayString>{{ size={count} }}</DisplayString>\n"
                   "    <Expand><CustomListItems><Variable Name=\"i\" InitialValue=\"0\"/>\n"
                   "      <Loop Condition=\"i &lt; cap\"><If Condition=\"st[i] == 1\"><Item Name=\"[{keys[i]}]\">vals[i]</Item></If><Exec>++i</Exec></Loop>\n"
                   "    </CustomListItems></Expand>\n"
                   "  </Type>\n", name);
    } else if (strncmp(name, "Iron_Set_", 9) == 0) {
        fprintf(f, "  <Type Name=\"%s\">\n"
                   "    <DisplayString>{{ size={count} }}</DisplayString>\n"
                   "    <Expand><CustomListItems><Variable Name=\"i\" InitialValue=\"0\"/>\n"
                   "      <Loop Condition=\"i &lt; cap\"><If Condition=\"st[i] == 1\"><Item>items[i]</Item></If><Exec>++i</Exec></Loop>\n"
                   "    </CustomListItems></Expand>\n"
                   "  </Type>\n", name);
    } else if (strncmp(name, "Iron_Optional_", 14) == 0) {
        fprintf(f, "  <Type Name=\"%s\">\n"
                   "    <DisplayString Condition=\"!has_value\">null</DisplayString>\n"
                   "    <DisplayString>{value}</DisplayString>\n"
                   "  </Type>\n", name);
    }
}

/* Writes `<c_file>.natvis`; false when the C file cannot be read. */
static bool write_debug_natvis(const char *c_file, char *out, size_t out_cap) {
    FILE *in = fopen(c_file, "rb");
    if (!in) return false;
    fseek(in, 0, SEEK_END);
    long n = ftell(in);
    rewind(in);
    char *src = (char *)malloc((size_t)n + 1);
    if (!src) { fclose(in); return false; }
    size_t got = fread(src, 1, (size_t)n, in);
    fclose(in);
    src[got] = '\0';
    snprintf(out, out_cap, "%s.natvis", c_file);
    FILE *f = fopen(out, "wb");
    if (!f) { free(src); return false; }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
               "<AutoVisualizer xmlns=\"http://schemas.microsoft.com/vstudio/debugger/natvis/2010\">\n"
               "  <Type Name=\"Iron_String\">\n"
               "    <DisplayString Condition=\"(heap.flags &amp; 1) != 0\">{heap.data,[heap.byte_length]s8}</DisplayString>\n"
               "    <DisplayString>{sso.data,[sso.len]s8}</DisplayString>\n"
               "    <StringView Condition=\"(heap.flags &amp; 1) != 0\">heap.data,[heap.byte_length]s8</StringView>\n"
               "    <StringView>sso.data,[sso.len]s8</StringView>\n"
               "  </Type>\n");
    struct { char *key; int value; } *seen = NULL;
    static const char *const prefixes[] = { "Iron_List_", "Iron_Map_", "Iron_Set_", "Iron_Optional_" };
    for (char *p = src; *p; p++) {
        if (p[0] != 'I' || (p > src && (isalnum((unsigned char)p[-1]) || p[-1] == '_'))) continue;
        for (int k = 0; k < 4; k++) {
            size_t pl = strlen(prefixes[k]);
            if (strncmp(p, prefixes[k], pl) != 0) continue;
            char *e = p + pl;
            while (isalnum((unsigned char)*e) || *e == '_') e++;
            char saved = *e;
            const char *after = e;
            while (*after == ' ' || *after == '\t') after++;
            if (*after == '(') { p = e - 1; break; }  /* a helper function */
            *e = '\0';
            if (shgeti(seen, p) < 0) {
                shput(seen, strdup(p), 1);
                natvis_type(f, p);
            }
            *e = saved;
            p = e - 1;
            break;
        }
    }
    for (ptrdiff_t i = 0; i < shlen(seen); i++) free(seen[i].key);
    shfree(seen);
    fprintf(f, "</AutoVisualizer>\n");
    fclose(f);
    free(src);
    return true;
}
#endif

#ifdef _WIN32
/* Defined with link_windows below. */
static char *windows_library_arg(Iron_Arena *arena, IronBuildOpts opts, const char *arg);
/* Holds the library arguments of the one clang-cl command a build runs. */
static Iron_Arena s_fallback_lib_args;
#else
enum { MAX_EXTRA_CFLAGS = 16 };

/* The program, its runtime and library objects need the same flags
 * (#1735). The arguments live through the spawn after build_src_list. */
static int append_cflags(const char **out) {
    static _Thread_local char copy[1024];
    const char *flags = getenv("IRON_CFLAGS");
    if (!flags || !*flags) return 0;
    snprintf(copy, sizeof(copy), "%s", flags);
    int count = 0;
    char *next = NULL;
    for (char *arg = strtok_r(copy, " \t", &next); arg && count < MAX_EXTRA_CFLAGS;
         arg = strtok_r(NULL, " \t", &next))
        out[count++] = arg;
    return count;
}
#endif

/* IRON_TASKS=virtual (read_tasks_mode below). */
static bool s_virtual_tasks;

static int build_src_list(const char **argv_buf, int *ai_out, char **debug_ir,
                           const char *clang_path,
                           const char *c_file, const char *output,
                           char **src_i_flag_out, char **vendor_i_flag_out,
                           char **stdlib_i_flag_out,
                           char **rt_stb_out, char **rt_arena_out,
                           char **rt_strbuf_out, char **rt_string_out,
                           char **rt_rc_out, char **rt_builtin_out,
                           char **rt_threads_out, char **rt_collect_out,
                           char **rt_netinit_out, char **rt_oom_out,
                           char **rt_fmt_out,            /* Phase 78: numeric → string */
                           char **rt_heap_track_out,     /* Phase 19: generational pointer tracker */
                           char **rt_panic_out,          /* Phase 19-02: stale-pointer panic */
                           char **rt_leakcheck_out,      /* Phase 31 DBG-07: release opt-in leak check */
                           char **rt_arena_rt_out,       /* Phase 37: arena runtime substrate */
                           char **sl_math_out, char **sl_io_out,
                           char **sl_time_out, char **sl_log_out,
                           char **sl_hint_out,
                           char **sl_net_out,
                           char **sl_http_out,
                           char **sl_tls_out,
                           char **sl_websocket_out,
                           char **sl_rl_out,           /* Phase 60: raylib shim */
                           char **sl_rl_layout_out,   /* Phase 60: ABI asserts */
                           IronBuildOpts opts,
                           char **rl_src_out, char **rl_i_flag_out,
                           char **rl_glfw_src_out, char **rl_glfw_i_flag_out,
                           char **base_dir_out) {
    /* Resolve runtime base directory at runtime */
    char *base_dir = get_iron_lib_dir();
    if (!base_dir) return 1;
    *base_dir_out = base_dir;

    /* Build -I flag for headers */
    size_t src_i_len = strlen("-I") + strlen(base_dir) + 1;
    char *src_i_flag = (char *)malloc(src_i_len);
    if (!src_i_flag) return 1;
    snprintf(src_i_flag, src_i_len, "-I%s", base_dir);
    *src_i_flag_out = src_i_flag;

    /* Also add vendor dir for stb_ds.h */
    size_t vendor_i_len = strlen("-I") + strlen(base_dir) + strlen("/vendor") + 1;
    char *vendor_i_flag = (char *)malloc(vendor_i_len);
    if (!vendor_i_flag) return 1;
    snprintf(vendor_i_flag, vendor_i_len, "-I%s/vendor", base_dir);
    *vendor_i_flag_out = vendor_i_flag;

    /* Also add stdlib dir so stdlib *.c files can find their own *.h headers */
    size_t stdlib_i_len = strlen("-I") + strlen(base_dir) + strlen("/stdlib") + 1;
    char *stdlib_i_flag = (char *)malloc(stdlib_i_len);
    if (!stdlib_i_flag) return 1;
    snprintf(stdlib_i_flag, stdlib_i_len, "-I%s/stdlib", base_dir);
    *stdlib_i_flag_out = stdlib_i_flag;

    *rt_stb_out     = make_path(base_dir, "util/stb_ds_impl.c");
    *rt_arena_out   = make_path(base_dir, "util/arena.c");
    *rt_strbuf_out  = make_path(base_dir, "util/strbuf.c");
    *rt_string_out  = make_path(base_dir, "runtime/iron_string.c");
    *rt_rc_out      = make_path(base_dir, "runtime/iron_rc.c");
    *rt_builtin_out = make_path(base_dir, "runtime/iron_builtins.c");
    *rt_threads_out = make_path(base_dir, "runtime/iron_threads.c");
    *rt_collect_out = make_path(base_dir, "runtime/iron_collections.c");
    *rt_netinit_out = make_path(base_dir, "runtime/iron_net_init.c");
    *rt_oom_out     = make_path(base_dir, "runtime/iron_oom.c");
    free(s_rt_os);
    s_rt_os         = make_path(base_dir, "runtime/iron_os.c");
    free(s_rt_alloc_count);
    s_rt_alloc_count = make_path(base_dir, "runtime/iron_alloc_count.c");
    if (!s_rt_alloc_count) return 1;
    *rt_fmt_out     = make_path(base_dir, "runtime/iron_fmt.c");
    *rt_heap_track_out = make_path(base_dir, "runtime/iron_heap_track.c");
    *rt_panic_out   = make_path(base_dir, "runtime/iron_panic.c");
    *rt_leakcheck_out = make_path(base_dir, "runtime/iron_leakcheck.c");
    /* Phase 37 (arena link consolidation): compile the arena runtime substrate
     * (iron_arena_rt_* — ARENA_ALLOC/PUSH/POP, Arena FREE, stub glue bridges)
     * into every user binary. Replaces the emit_c.c workaround that #included
     * runtime/iron_arena_rt.c inside the generated TU; that include was
     * removed in the same change (duplicate non-static definitions otherwise). */
    *rt_arena_rt_out = make_path(base_dir, "runtime/iron_arena_rt.c");
    *sl_math_out    = make_path(base_dir, "stdlib/iron_math.c");
    *sl_io_out      = make_path(base_dir, "stdlib/iron_io.c");
    *sl_time_out    = make_path(base_dir, "stdlib/iron_time.c");
    *sl_log_out     = make_path(base_dir, "stdlib/iron_log.c");
    *sl_hint_out    = make_path(base_dir, "stdlib/iron_hint.c");
    *sl_net_out     = make_path(base_dir, "stdlib/iron_net.c");
    *sl_http_out    = make_path(base_dir, "stdlib/iron_http.c");
    *sl_tls_out     = make_path(base_dir, "stdlib/iron_tls.c");
    *sl_websocket_out = make_path(base_dir, "stdlib/iron_websocket.c");
    free(s_sl_encoding);
    s_sl_encoding   = make_path(base_dir, "stdlib/iron_encoding.c");
    free(s_sl_crypto);
    s_sl_crypto     = make_path(base_dir, "stdlib/iron_crypto.c");
    free(s_sl_json);
    s_sl_json = make_path(base_dir, "stdlib/iron_json.c");
    free(s_sl_mysql);
    s_sl_mysql      = make_path(base_dir, "stdlib/iron_mysql.c");
    free(s_sl_ml);
    s_sl_ml         = make_path(base_dir, "stdlib/iron_ml.c");
    free(s_sl_testing);
    s_sl_testing = make_path(base_dir, "stdlib/iron_testing.c");
    if (!s_sl_testing) return 1;
    for (int ci = 0; ci < IRON_COMPRESS_SRC_COUNT; ci++) {
        free(s_sl_compress[ci]);
        s_sl_compress[ci] = make_path(base_dir, k_sl_compress_rel[ci]);
        if (!s_sl_compress[ci]) return 1;
    }

    if (!*rt_stb_out || !*rt_arena_out || !*rt_strbuf_out || !*rt_string_out ||
        !*rt_rc_out || !*rt_builtin_out || !*rt_threads_out || !*rt_collect_out ||
        !*rt_netinit_out || !*rt_oom_out || !*rt_fmt_out || !*rt_heap_track_out ||
        !*rt_panic_out || !*rt_leakcheck_out || !*rt_arena_rt_out ||
        !*sl_math_out || !*sl_io_out || !*sl_time_out || !*sl_log_out ||
        !*sl_hint_out || !*sl_net_out || !*sl_http_out || !*sl_tls_out ||
        !*sl_websocket_out || !s_sl_encoding || !s_sl_crypto ||
        !s_sl_json || !s_sl_mysql || !s_sl_ml) {
        return 1;
    }

    if (opts.use_raylib) {
        /* Sentinel path — invoke_clang's raylib pre-compile loop (line 644+)
         * builds its own raylib source list and never reads this path. It
         * only checks `rl_src != NULL` to decide whether raylib is enabled.
         * Points at rcore.c (a real raylib source that always exists) rather
         * than the now-deleted raylib.c amalgamation driver. */
        *rl_src_out = make_path(base_dir, "vendor/raylib/rcore.c");
        size_t rl_i_len = strlen("-I") + strlen(base_dir) + strlen("/vendor/raylib") + 1;
        char *rl_i_flag = (char *)malloc(rl_i_len);
        if (!rl_i_flag) return 1;
        snprintf(rl_i_flag, rl_i_len, "-I%s/vendor/raylib", base_dir);
        *rl_i_flag_out = rl_i_flag;

        *rl_glfw_src_out = make_path(base_dir, "vendor/raylib/rglfw.c");
        size_t glfw_i_len = strlen("-I") + strlen(base_dir) + strlen("/vendor/raylib/external/glfw/include") + 1;
        char *glfw_i_flag = (char *)malloc(glfw_i_len);
        if (!glfw_i_flag) return 1;
        snprintf(glfw_i_flag, glfw_i_len, "-I%s/vendor/raylib/external/glfw/include", base_dir);
        *rl_glfw_i_flag_out = glfw_i_flag;

        /* Phase 60 Plan 01: raylib shim scaffold — iron_raylib.c (wrapper
         * impls) and iron_raylib_layout.c (compile-time ABI assertions).
         * Both are unconditional siblings of raylib.h and compile into
         * every native raylib-enabled build. Plan 60-01 ships them as
         * empty scaffolds; Plans 60-02..05 + 60-07 populate them. */
        *sl_rl_out        = make_path(base_dir, "stdlib/iron_raylib.c");
        *sl_rl_layout_out = make_path(base_dir, "stdlib/iron_raylib_layout.c");
        if (!*sl_rl_out || !*sl_rl_layout_out) return 1;
    }

    int ai = 0;
#ifdef _WIN32
    (void)debug_ir;  /* Native CodeView uses the typed _ref_ binding. */
    argv_buf[ai++] = clang_path;
    argv_buf[ai++] = "/std:c11";
    argv_buf[ai++] = "/O2";
    if (opts.count_allocations) argv_buf[ai++] = "-DIRON_COUNT_ALLOCATIONS";
    /* Int overflow wraps (section 10.6): the same -fwrapv the other hosts
     * pass. clang-cl already relaxes strict aliasing, as MSVC does. */
    if (opts.clang_cl_cpu_flag) argv_buf[ai++] = opts.clang_cl_cpu_flag;
    argv_buf[ai++] = "/clang:-fwrapv";
    /* Float arithmetic is IEEE double, rounded after every operation:
     * no fused multiply-add (section 10.6). */
    argv_buf[ai++] = "/clang:-ffp-contract=" IRON_CC_FP_CONTRACT;
    argv_buf[ai++] = "-mllvm";
    argv_buf[ai++] = IRON_SLP_WIDTH;
    /* ...so clang's overflow warnings on the generated C are noise. */
    argv_buf[ai++] = "/clang:-Wno-integer-overflow";
    argv_buf[ai++] = "/clang:-Wno-tautological-compare";
    argv_buf[ai++] = "/clang:-Wno-psabi";
    /* The runtime uses the standard C library by name; the UCRT's
     * "unsafe" deprecation notes are noise on every build. */
    argv_buf[ai++] = "/D_CRT_SECURE_NO_WARNINGS";
    argv_buf[ai++] = "/D_CRT_NONSTDC_NO_DEPRECATE";
    argv_buf[ai++] = c_file;
    argv_buf[ai++] = *rt_stb_out;
    argv_buf[ai++] = *rt_arena_out;
    argv_buf[ai++] = *rt_strbuf_out;
    argv_buf[ai++] = *rt_string_out;
    argv_buf[ai++] = *rt_rc_out;
    argv_buf[ai++] = *rt_builtin_out;
    argv_buf[ai++] = *rt_threads_out;
    argv_buf[ai++] = *rt_collect_out;
    argv_buf[ai++] = *rt_netinit_out;
    argv_buf[ai++] = *rt_oom_out;
    argv_buf[ai++] = s_rt_os;
    argv_buf[ai++] = *rt_fmt_out;
    argv_buf[ai++] = *rt_heap_track_out;
    argv_buf[ai++] = *rt_panic_out;
    argv_buf[ai++] = *rt_leakcheck_out;
    argv_buf[ai++] = *rt_arena_rt_out;
    argv_buf[ai++] = *sl_math_out;
    argv_buf[ai++] = *sl_io_out;
    argv_buf[ai++] = *sl_time_out;
    argv_buf[ai++] = *sl_log_out;
    argv_buf[ai++] = *sl_hint_out;
    argv_buf[ai++] = *sl_net_out;
    argv_buf[ai++] = *sl_http_out;
    argv_buf[ai++] = *sl_tls_out;
    argv_buf[ai++] = *sl_websocket_out;
    argv_buf[ai++] = s_sl_encoding;
    if (opts.wants_tls) argv_buf[ai++] = s_sl_crypto;  /* only importers pay for it */
    if (s_imports_json) argv_buf[ai++] = s_sl_json;
    if (opts.use_mysql) argv_buf[ai++] = s_sl_mysql;
    if (s_imports_testing) argv_buf[ai++] = s_sl_testing;
    if (opts.count_allocations) argv_buf[ai++] = s_rt_alloc_count;
    if (s_imports_compress)
        for (int ci = 0; ci < IRON_COMPRESS_SRC_COUNT; ci++) argv_buf[ai++] = s_sl_compress[ci];
    if (opts.use_tls) {
        argv_buf[ai++] = "/DIRON_HAVE_OPENSSL=1";
#ifdef IRON_CLI_OPENSSL_INCLUDE_DIR
        argv_buf[ai++] = "/I";
        argv_buf[ai++] = IRON_CLI_OPENSSL_INCLUDE_DIR;
#endif
    }
    argv_buf[ai++] = src_i_flag;
    argv_buf[ai++] = vendor_i_flag;
    argv_buf[ai++] = stdlib_i_flag;
    /* The -l<name> libraries passed to `ironc build`, in command-line
     * order. clang-cl ignores -L and -l (#1460): a library is named as a
     * file, which the driver hands to the linker, found in the -L
     * directories as link_windows finds it; the directories themselves
     * follow /link at the end of the command line. */
    if (!s_fallback_lib_args.head) s_fallback_lib_args = iron_arena_create(1024);
    for (int li = 0; li < opts.extra_link_flag_count; li++) {
        if (opts.extra_link_flags[li][1] != 'l') continue;
        char *lib = windows_library_arg(&s_fallback_lib_args, opts, opts.extra_link_flags[li]);
        if (!lib) {
            fprintf(stderr, "error: out of memory building Windows link arguments\n");
            return 1;
        }
        argv_buf[ai++] = lib;
    }
    /* Phase 59 P01c: iron_net_init.c calls WSAStartup/WSACleanup/socket(), so
     * user-facing ironc-compiled binaries must link ws2_32.lib. Phase 59 P02
     * adds iphlpapi.lib — it's reserved for the Phase 59 P03 UDP/DNS path
     * that will call GetAdaptersAddresses, landing a single link flag tail
     * once so P03 doesn't need to touch build.c. */
    argv_buf[ai++] = "ws2_32.lib";
    argv_buf[ai++] = "iphlpapi.lib";
    argv_buf[ai++] = "bcrypt.lib";
    if (opts.use_tls) {
#ifdef IRON_CLI_OPENSSL_SSL_LIBRARY
        argv_buf[ai++] = IRON_CLI_OPENSSL_SSL_LIBRARY;
        argv_buf[ai++] = IRON_CLI_OPENSSL_CRYPTO_LIBRARY;
#else
        argv_buf[ai++] = "libssl.lib";
        argv_buf[ai++] = "libcrypto.lib";
#endif
        argv_buf[ai++] = "crypt32.lib";   /* trusted roots from the system store */
        /* A static libcrypto also needs these (entropy, the service and
         * fatal-error helpers); import libraries pull them in on their own. */
        argv_buf[ai++] = "advapi32.lib";
        argv_buf[ai++] = "user32.lib";
    }
    /* Output flag for clang-cl */
    {
        static char out_flag[1024];
        snprintf(out_flag, sizeof(out_flag), "/Fe%s", output);
        argv_buf[ai++] = out_flag;
    }
    /* --debug (#312): CodeView at /Od, the Windows form of the -g -O0
     * below; the PDB is requested at the end of the command line. */
    if (opts.dev) argv_buf[ai++] = "/Od";
    if (opts.debug_info && !opts.release) {
        argv_buf[ai++] = "/Od";
        argv_buf[ai++] = "/Z7";
        argv_buf[ai++] = "/clang:-fno-eliminate-unused-debug-types";
    }
#else
    argv_buf[ai++] = clang_path;
    argv_buf[ai++] = "-std=gnu17";
    /* Emitted arithmetic is raw C on int64_t and the runtime type-puns rc
     * headers/arena handles; without these two flags, signed overflow and
     * aliasing are UB that -O2/-O3 will exploit (checks deleted, wrong code).
     * Iron semantics: Int overflow wraps; pointer-heavy runtime is exempt
     * from strict aliasing. */
    if (opts.cpu_flag) argv_buf[ai++] = opts.cpu_flag;
    argv_buf[ai++] = "-fwrapv";
    /* Overflow wraps by definition: clang's warning on the C is noise. */
    argv_buf[ai++] = "-Wno-integer-overflow";
    /* `x != x` in Iron (a NaN test, or any comparison of a value with
     * itself) is written as such in the C; clang's warning about it names
     * the generated file, not the program. */
    argv_buf[ai++] = "-Wno-tautological-compare";
    /* A vector in a signature is passed another way when the processor is
     * another. The functions of a program are compiled together, and the
     * analyzer keeps such signatures inside one copy of a multiversioned
     * function. */
    argv_buf[ai++] = "-Wno-psabi";
    argv_buf[ai++] = "-fno-strict-aliasing";
    /* Float arithmetic rounds after every operation (section 10.6): with
     * the default contraction `a * b + c` became one fused multiply-add on
     * arm64 and printed another value than on x86-64. */
    argv_buf[ai++] = "-ffp-contract=" IRON_CC_FP_CONTRACT;
    argv_buf[ai++] = "-mllvm";
    argv_buf[ai++] = IRON_SLP_WIDTH;
    if (iron_toolchain_sysroot()) {
        argv_buf[ai++] = "-isysroot";
        argv_buf[ai++] = iron_toolchain_sysroot();
    }
    /* The same level with and without --release: a release build used to
     * append -O2, which made it the slower of the two. */
    argv_buf[ai++] = "-O3";
    /* --debug (#312): debug info at -O0, so variables stay inspectable and
     * the #line directives in the generated C map stepping to Iron lines.
     * Last wins over the -O3 above. */
    if (opts.debug_info && !opts.release) {
        argv_buf[ai++] = "-O0";
        argv_buf[ai++] = "-g";
        /* Keep the types only sizeof names (a heap value's object), which
         * the formatters look up to show what a pointer points at. */
        argv_buf[ai++] = "-fno-eliminate-unused-debug-types";
        argv_buf[ai++] = "-fno-omit-frame-pointer";
    }
    /* --dev (#3514): the same program, compiled faster. */
    if (opts.dev) argv_buf[ai++] = "-O0";
    /* IRON_CC_FLAGS: extra C compiler flags, after the ones above (so an
     * -O level here wins). For the differential fuzzer (tests/fuzz/
     * cg_fuzz.py), which builds the same program at every -O level, with
     * -Werror and with -fsanitize=undefined. At most 8 flags. */
    {
        static char cc_flags_buf[512];
        const char *env = getenv("IRON_CC_FLAGS");
        if (env && *env && strlen(env) < sizeof(cc_flags_buf)) {
            strcpy(cc_flags_buf, env);
            int n = 0;
            for (char *tok = strtok(cc_flags_buf, " "); tok && n < 8; tok = strtok(NULL, " "), n++)
                argv_buf[ai++] = tok;
        }
    }
    /* Phase 31 GA3 (Plan 31-01): debug builds get the full debug allocator —
     * 64B IronAllocHdr + poison-on-free + leak registry + atexit dump +
     * double-free both-sites. This define was NEVER wired before Phase 31; it
     * is the load-bearing switch that compiles the debug header into the
     * generated user binary's runtime TUs. Release builds keep the 16B header. */
    if (opts.debug_build && !opts.release) {
        argv_buf[ai++] = "-DIRON_DEBUG_ALLOCATOR";
    }
    if (s_virtual_tasks) argv_buf[ai++] = "-DIRON_TASKS_VIRTUAL=1";
    ai += append_cflags(argv_buf + ai);
    if (opts.use_tls) {
        argv_buf[ai++] = "-DIRON_HAVE_OPENSSL=1";
#ifdef IRON_CLI_OPENSSL_INCLUDE_DIR
        argv_buf[ai++] = "-I";
        argv_buf[ai++] = IRON_CLI_OPENSSL_INCLUDE_DIR;
#endif
    }
    if (opts.count_allocations) argv_buf[ai++] = "-DIRON_COUNT_ALLOCATIONS";
    argv_buf[ai++] = src_i_flag;
    argv_buf[ai++] = vendor_i_flag;
    argv_buf[ai++] = stdlib_i_flag;
    if (opts.use_raylib && *rl_src_out) {
        argv_buf[ai++] = *rl_i_flag_out;
        argv_buf[ai++] = *rl_glfw_i_flag_out;
        argv_buf[ai++] = "-DPLATFORM_DESKTOP";
#ifdef __linux__
        argv_buf[ai++] = "-D_GLFW_X11";
#endif
    }
    if (debug_ir) {
        *debug_ir = iron_debug_var_ir(argv_buf, ai, c_file);
        if (!*debug_ir) return 1;
        c_file = *debug_ir;
    }
    argv_buf[ai++] = "-o";
    argv_buf[ai++] = output;
    argv_buf[ai++] = c_file;
    argv_buf[ai++] = *rt_stb_out;
    argv_buf[ai++] = *rt_arena_out;
    argv_buf[ai++] = *rt_strbuf_out;
    argv_buf[ai++] = *rt_string_out;
    argv_buf[ai++] = *rt_rc_out;
    argv_buf[ai++] = *rt_builtin_out;
    argv_buf[ai++] = *rt_threads_out;
    argv_buf[ai++] = *rt_collect_out;
    argv_buf[ai++] = *rt_netinit_out;
    argv_buf[ai++] = *rt_oom_out;
    argv_buf[ai++] = s_rt_os;
    argv_buf[ai++] = *rt_fmt_out;
    argv_buf[ai++] = *rt_heap_track_out;
    argv_buf[ai++] = *rt_panic_out;
    argv_buf[ai++] = *rt_leakcheck_out;
    argv_buf[ai++] = *rt_arena_rt_out;
    argv_buf[ai++] = *sl_math_out;
    argv_buf[ai++] = *sl_io_out;
    argv_buf[ai++] = *sl_time_out;
    argv_buf[ai++] = *sl_log_out;
    argv_buf[ai++] = *sl_hint_out;
    argv_buf[ai++] = *sl_net_out;
    argv_buf[ai++] = *sl_http_out;
    argv_buf[ai++] = *sl_tls_out;
    argv_buf[ai++] = *sl_websocket_out;
    argv_buf[ai++] = s_sl_encoding;
    if (opts.wants_tls) argv_buf[ai++] = s_sl_crypto;  /* only importers pay for it */
    if (s_imports_json) argv_buf[ai++] = s_sl_json;
    if (opts.use_mysql) argv_buf[ai++] = s_sl_mysql;
    if (s_imports_testing) argv_buf[ai++] = s_sl_testing;
    if (opts.count_allocations) argv_buf[ai++] = s_rt_alloc_count;
    if (s_imports_compress)
        for (int ci = 0; ci < IRON_COMPRESS_SRC_COUNT; ci++) argv_buf[ai++] = s_sl_compress[ci];
    if (opts.use_ml) argv_buf[ai++] = s_sl_ml;
    /* Phase 94 LIB-03: extra -L<dir> / -l<name> flags passed to
     * `ironc build`, in command-line order. Placed before -lm so
     * static-archive symbol lookup happens during the main link pass. */
    for (int li = 0; li < opts.extra_link_flag_count; li++) {
        argv_buf[ai++] = opts.extra_link_flags[li];
    }
    argv_buf[ai++] = "-lm";
    argv_buf[ai++] = "-lpthread";
    if (opts.use_tls) {
#ifdef IRON_CLI_OPENSSL_SSL_LIBRARY
        argv_buf[ai++] = IRON_CLI_OPENSSL_SSL_LIBRARY;
        argv_buf[ai++] = IRON_CLI_OPENSSL_CRYPTO_LIBRARY;
#else
        argv_buf[ai++] = "-lssl";
        argv_buf[ai++] = "-lcrypto";
#endif
    }
    /* The ml backend's bridge, found at run time through an rpath to the
     * package, so the program runs from any directory (and `iron run` from
     * its temporary one); the bridge finds LibTorch next to itself. */
    if (opts.use_ml) {
        snprintf(s_ml_rpath, sizeof(s_ml_rpath), "-Wl,-rpath,%s", s_ml_backend.lib_dir);
        argv_buf[ai++] = s_ml_backend.bridge;
        argv_buf[ai++] = s_ml_rpath;
    }
#endif

    /* Raylib-specific args. The source files are compiled individually as
     * separate .o files in a pre-step (see invoke_clang) because rlgl.h/glad.h
     * lack proper include guards for their implementation sections.
     * Only flags (include paths, frameworks, libs) go in the main argv — no
     * raylib .c files here. The pre-compiled .o paths are added to argv in
     * invoke_clang after the pre-step completes. */
    if (opts.use_raylib && *rl_src_out) {
        /* Phase 60 Plan 01: pass the raylib shim + layout TUs to clang
         * alongside the raylib flags. They are Iron-side source files
         * (not vendored raylib), so they go through the normal
         * single-invocation compile path, not the pre-compile loop. */
        argv_buf[ai++] = *sl_rl_out;
        argv_buf[ai++] = *sl_rl_layout_out;
#ifdef _WIN32
        argv_buf[ai++] = *rl_i_flag_out;
        argv_buf[ai++] = *rl_glfw_i_flag_out;
        argv_buf[ai++] = "-DPLATFORM_DESKTOP";
#endif
#ifdef __APPLE__
        argv_buf[ai++] = "-framework";
        argv_buf[ai++] = "OpenGL";
        argv_buf[ai++] = "-framework";
        argv_buf[ai++] = "Cocoa";
        argv_buf[ai++] = "-framework";
        argv_buf[ai++] = "IOKit";
        argv_buf[ai++] = "-framework";
        argv_buf[ai++] = "CoreVideo";
#elif defined(_WIN32)
        /* clang-cl compiles every .c on its command line as its own
         * translation unit, which is all the POSIX pre-compile loop below
         * is for (rlgl.h and glad.h have no guards around their
         * implementation sections), so raylib's sources go straight in.
         * GLFW picks its Win32 backend on its own. */
        {
            static const char *const rl_files[] = {
                "vendor/raylib/rcore.c", "vendor/raylib/rshapes.c",
                "vendor/raylib/rtextures.c", "vendor/raylib/rtext.c",
                "vendor/raylib/rmodels.c", "vendor/raylib/raudio.c",
                "vendor/raylib/rglfw.c",
            };
            static char *rl_paths[sizeof(rl_files) / sizeof(rl_files[0])];
            for (size_t i = 0; i < sizeof(rl_files) / sizeof(rl_files[0]); i++) {
                if (!rl_paths[i]) rl_paths[i] = make_path(base_dir, rl_files[i]);
                if (rl_paths[i]) argv_buf[ai++] = rl_paths[i];
            }
        }
        argv_buf[ai++] = "opengl32.lib";
        argv_buf[ai++] = "gdi32.lib";
        argv_buf[ai++] = "winmm.lib";
        argv_buf[ai++] = "user32.lib";
        argv_buf[ai++] = "shell32.lib";
#elif defined(__linux__)
        /* Pick X11 as raylib's GLFW backend on Linux. rglfw.c hard-errors
         * if neither _GLFW_X11 nor _GLFW_WAYLAND is defined (see
         * src/vendor/raylib/rglfw.c:56-58). X11 is the broader-compat
         * choice — works on both X.Org and Wayland sessions (via XWayland)
         * and only requires libx11-dev at build time. */
        argv_buf[ai++] = "-lGL";
        argv_buf[ai++] = "-ldl";
        argv_buf[ai++] = "-lrt";
        /* GLFW X11 backend link deps. Packages: libx11-dev libxrandr-dev
         * libxinerama-dev libxcursor-dev libxi-dev (+ libasound2-dev if
         * raylib audio is used). pthread is already linked earlier. */
        argv_buf[ai++] = "-lX11";
        argv_buf[ai++] = "-lXrandr";
        argv_buf[ai++] = "-lXinerama";
        argv_buf[ai++] = "-lXcursor";
        argv_buf[ai++] = "-lXi";
#endif
    }
#ifdef _WIN32
    /* /link hands everything after it to the linker, so it comes last. */
    bool link_section = false;
    for (int li = 0; li < opts.extra_link_flag_count; li++) {
        if (opts.extra_link_flags[li][1] != 'L') continue;
        char *dir = windows_library_arg(&s_fallback_lib_args, opts, opts.extra_link_flags[li]);
        if (!dir) {
            fprintf(stderr, "error: out of memory building Windows link arguments\n");
            return 1;
        }
        if (!link_section) argv_buf[ai++] = "/link";
        link_section = true;
        argv_buf[ai++] = dir;
    }
    if (opts.debug_info && !opts.release) {
        static char natvis_path[4200];
        static char natvis_flag[4300];
        if (!link_section) argv_buf[ai++] = "/link";
        argv_buf[ai++] = "/DEBUG";
        /* /DEBUG turns on incremental linking, which routes every call
         * through a jump table; LLDB cannot step into a function through
         * it (lldb-dap on Windows, #388). */
        argv_buf[ai++] = "/INCREMENTAL:NO";
        if (write_debug_natvis(c_file, natvis_path, sizeof(natvis_path))) {
            snprintf(natvis_flag, sizeof(natvis_flag), "/NATVIS:%s", natvis_path);
            argv_buf[ai++] = natvis_flag;
        }
    }
#endif
    argv_buf[ai] = NULL;
    *ai_out = ai;
    return 0;
}

static void free_src_list(char *base_dir,
                           char *src_i_flag, char *vendor_i_flag,
                           char *stdlib_i_flag,
                           char *rt_stb, char *rt_arena, char *rt_strbuf,
                           char *rt_string, char *rt_rc, char *rt_builtin,
                           char *rt_threads, char *rt_collect,
                           char *rt_netinit, char *rt_oom,
                           char *rt_fmt,                  /* Phase 78 */
                           char *rt_heap_track,           /* Phase 19 */
                           char *rt_panic,                /* Phase 19-02 */
                           char *rt_leakcheck,            /* Phase 31 DBG-07 */
                           char *rt_arena_rt,             /* Phase 37 arena runtime */
                           char *sl_math, char *sl_io, char *sl_time,
                           char *sl_log, char *sl_hint, char *sl_net,
                           char *sl_http, char *sl_tls, char *sl_websocket,
                           char *sl_rl, char *sl_rl_layout,    /* Phase 60 */
                           char *rl_src, char *rl_i_flag,
                           char *rl_glfw_src, char *rl_glfw_i_flag) {
    free(base_dir);
    free(src_i_flag); free(vendor_i_flag); free(stdlib_i_flag);
    free(rt_stb); free(rt_arena); free(rt_strbuf);
    free(rt_string); free(rt_rc); free(rt_builtin);
    free(rt_threads); free(rt_collect);
    free(rt_netinit); free(rt_oom);
    free(s_rt_os); s_rt_os = NULL;
    free(s_rt_alloc_count); s_rt_alloc_count = NULL;
    free(s_sl_encoding); s_sl_encoding = NULL;
    free(s_sl_crypto); s_sl_crypto = NULL;
    free(s_sl_json); s_sl_json = NULL;
    free(s_sl_mysql); s_sl_mysql = NULL;
    free(s_sl_ml); s_sl_ml = NULL;
    free(s_sl_testing);
    s_sl_testing = NULL;
    for (int ci = 0; ci < IRON_COMPRESS_SRC_COUNT; ci++) {
        free(s_sl_compress[ci]);
        s_sl_compress[ci] = NULL;
    }
    free(rt_fmt);
    free(rt_heap_track);
    free(rt_panic);
    free(rt_leakcheck);
    free(rt_arena_rt);
    free(sl_math); free(sl_io); free(sl_time); free(sl_log);
    free(sl_hint);
    free(sl_net);
    free(sl_http);
    free(sl_tls);
    free(sl_websocket);
    free(sl_rl); free(sl_rl_layout);
    free(rl_src); free(rl_i_flag);
    free(rl_glfw_src); free(rl_glfw_i_flag);
}

/* Phase 94 LIB-01: compile-only invocation that produces a .o object instead
 * of a fully-linked executable. Mirrors invoke_clang's include/optimization
 * flag construction but stops at `-c` and writes to obj_path. Skips all
 * link-only flags (-lm, -lpthread, raylib link flags, runtime/stdlib .c files
 * — those will be linked in by the consumer of the archive). */
#ifndef _WIN32
static int invoke_clang_compile_only(const char *c_file, const char *obj_path,
                                     IronBuildOpts opts) {
    const IronToolchain *tc = iron_toolchain_get(true);
    if (!tc) return 1;
    const char *clang_path = iron_toolchain_tool(tc, "clang");
    char *base_dir = get_iron_lib_dir();
    if (!base_dir) {
        fprintf(stderr, "error: cannot resolve iron lib directory\n");
        return 1;
    }

    /* -I flags so the emitted C can include runtime/stdlib headers. */
    size_t src_i_len = strlen("-I") + strlen(base_dir) + 1;
    char *src_i_flag = (char *)malloc(src_i_len);
    if (!src_i_flag) { free(base_dir); return 1; }
    snprintf(src_i_flag, src_i_len, "-I%s", base_dir);

    size_t vendor_i_len = strlen("-I") + strlen(base_dir) + strlen("/vendor") + 1;
    char *vendor_i_flag = (char *)malloc(vendor_i_len);
    if (!vendor_i_flag) { free(src_i_flag); free(base_dir); return 1; }
    snprintf(vendor_i_flag, vendor_i_len, "-I%s/vendor", base_dir);

    size_t stdlib_i_len = strlen("-I") + strlen(base_dir) + strlen("/stdlib") + 1;
    char *stdlib_i_flag = (char *)malloc(stdlib_i_len);
    if (!stdlib_i_flag) { free(vendor_i_flag); free(src_i_flag); free(base_dir); return 1; }
    snprintf(stdlib_i_flag, stdlib_i_len, "-I%s/stdlib", base_dir);

    const char *argv_buf[32 + MAX_EXTRA_CFLAGS];
    int ai = 0;
    argv_buf[ai++] = clang_path;
    argv_buf[ai++] = "-std=gnu17";
    /* Mirror invoke_clang: wrap-on-overflow + no strict aliasing for all
     * Iron-emitted C (see the main link path for rationale). */
    if (opts.cpu_flag) argv_buf[ai++] = opts.cpu_flag;
    argv_buf[ai++] = "-fwrapv";
    /* Overflow wraps by definition: clang's warning on the C is noise. */
    argv_buf[ai++] = "-Wno-integer-overflow";
    /* `x != x` in Iron (a NaN test, or any comparison of a value with
     * itself) is written as such in the C; clang's warning about it names
     * the generated file, not the program. */
    argv_buf[ai++] = "-Wno-tautological-compare";
    argv_buf[ai++] = "-Wno-psabi";
    argv_buf[ai++] = "-fno-strict-aliasing";
    /* Float arithmetic rounds after every operation (section 10.6): with
     * the default contraction `a * b + c` became one fused multiply-add on
     * arm64 and printed another value than on x86-64. */
    argv_buf[ai++] = "-ffp-contract=" IRON_CC_FP_CONTRACT;
    argv_buf[ai++] = "-mllvm";
    argv_buf[ai++] = IRON_SLP_WIDTH;
    if (iron_toolchain_sysroot()) {
        argv_buf[ai++] = "-isysroot";
        argv_buf[ai++] = iron_toolchain_sysroot();
    }
    argv_buf[ai++] = "-c";
    /* Default unoptimized; --release adds -O3 (matches bin path). */
    if (opts.release) {
        argv_buf[ai++] = "-O3";
    } else {
        argv_buf[ai++] = "-O0";
    }
    /* Phase 31 GA3 (Plan 31-01): mirror the main-link path — debug archive
     * members must compile the 64B debug IronAllocHdr so the registry/poison/
     * double-free machinery is consistent across the .o objects and the final
     * link. Load-bearing wiring (the define was never set before Phase 31). */
    if (opts.debug_build && !opts.release) {
        argv_buf[ai++] = "-DIRON_DEBUG_ALLOCATOR";
    }
    if (s_virtual_tasks) argv_buf[ai++] = "-DIRON_TASKS_VIRTUAL=1";
    /* Phase 94: archive members must keep the AST-emitted symbols externally
     * visible so consumers can link them. -fvisibility=default is the clang
     * default, but pinned here for clarity and to forestall future global flag
     * changes. */
    argv_buf[ai++] = "-fvisibility=default";
    argv_buf[ai++] = "-DIRON_BUILDING_ARCHIVE";
    ai += append_cflags(argv_buf + ai);
    argv_buf[ai++] = c_file;
    argv_buf[ai++] = "-o";
    argv_buf[ai++] = obj_path;
    argv_buf[ai++] = src_i_flag;
    argv_buf[ai++] = vendor_i_flag;
    argv_buf[ai++] = stdlib_i_flag;
    argv_buf[ai] = NULL;

    if (opts.verbose) {
        fprintf(stderr, "clang -c invocation:");
        for (int i = 0; argv_buf[i]; i++) fprintf(stderr, " %s", argv_buf[i]);
        fprintf(stderr, "\n");
    }

    pid_t pid;
    int spawn_rc = posix_spawnp(&pid, clang_path, NULL, NULL,
                                (char *const *)argv_buf, environ);
    free(stdlib_i_flag);
    free(vendor_i_flag);
    free(src_i_flag);
    free(base_dir);

    if (spawn_rc != 0) {
        fprintf(stderr, "error: failed to spawn clang -c: %s\n", strerror(spawn_rc));
        return 1;
    }
    int status;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "error: clang -c failed (exit %d)\n",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    return 0;
}
#endif

/* Whether the bundle carries raylib (Windows and macOS bundles do). */
static bool bundle_has_raylib(const IronRtBundle *rt) {
    char path[4200];
    snprintf(path, sizeof(path), "%s/%s", rt->lib,
             rt->target->os == IRON_OS_WINDOWS ? "raylib.lib" : "libraylib.a");
    return access(path, F_OK) == 0;
}

/* The bundle's TLS and crypto modules for the link: built against the
 * bundle's static OpenSSL (plus libssl and libcrypto) for a program that
 * imports http, websocket or crypto, the stubs that report them as
 * unavailable otherwise. Appends to
 * ld and returns the new count; paths are kept in `bufs`. */
static int bundle_tls_inputs(const IronRtBundle *rt, bool wants_tls, char **ld, int li,
                             char bufs[3][4200]) {
    bool windows = rt->target->os == IRON_OS_WINDOWS;
    if (wants_tls) {
        snprintf(bufs[0], sizeof(bufs[0]), "%s/%s", rt->lib, windows ? "iron_tls.lib" : "libiron_tls.a");
        snprintf(bufs[1], sizeof(bufs[1]), "%s/%s", rt->lib, windows ? "libssl.lib" : "libssl.a");
        snprintf(bufs[2], sizeof(bufs[2]), "%s/%s", rt->lib, windows ? "libcrypto.lib" : "libcrypto.a");
        for (int i = 0; i < 3; i++) ld[li++] = bufs[i];
    } else {
        snprintf(bufs[0], sizeof(bufs[0]), "%s/%s", rt->lib, windows ? "iron_tls_none.lib" : "libiron_tls_none.a");
        ld[li++] = bufs[0];
    }
    return li;
}

/* Look in each explicit search directory in command-line order. Iron
 * library packages produce libNAME.a; Windows SDKs normally use NAME.lib. */
static char *windows_library_arg(Iron_Arena *arena, IronBuildOpts opts, const char *arg) {
    const char *name = arg + 2;
    size_t len = strlen(name) + 12;
    char *result = iron_arena_alloc(arena, len, 1);
    if (!result) return NULL;
    if (arg[1] == 'L') {
        snprintf(result, len, "-libpath:%s", name);
        return result;
    }
    for (int i = 0; i < opts.extra_link_flag_count; i++) {
        const char *dir = opts.extra_link_flags[i];
        if (dir[1] != 'L') continue;
        dir += 2;
        size_t cap = strlen(dir) + len;
        char *path = iron_arena_alloc(arena, cap, 1);
        if (!path) return NULL;
        snprintf(path, cap, "%s/%s.lib", dir, name);
        if (access(path, F_OK) == 0) return path;
        snprintf(path, cap, "%s/lib%s.a", dir, name);
        if (access(path, F_OK) == 0) return path;
    }
    snprintf(result, len, "%s.lib", name);
    return result;
}

/* Link a Windows program with lld-link against the runtime bundle:
 * the bundle's entry object (src/runtime/iron_win_crt0.c), the runtime,
 * import libraries for the system DLLs it calls and the compiler builtins.
 * -nodefaultlib drops the MSVC libraries clang names in every object, so
 * neither the Build Tools nor the Visual C++ redistributable is needed. */
static int link_windows(const IronToolchain *tc, const IronRtBundle *rt, const char *obj,
                        const char *output, IronBuildOpts opts) {
    static const char *const dlls[] = { "ucrtbase", "kernel32", "ws2_32", "bcrypt",
                                        "crypt32", "advapi32", "user32",
                                        "opengl32", "gdi32", "winmm", "shell32" };
    char raylib[4200];
    snprintf(raylib, sizeof(raylib), "%s/raylib.lib", rt->lib);
    char out_flag[4200], crt0[4200], librt[4200], builtins[4200];
    char implibs[sizeof(dlls) / sizeof(dlls[0])][4200];
    size_t olen = strlen(output);
    bool has_exe = olen >= 4 && (strcmp(output + olen - 4, ".exe") == 0 || strcmp(output + olen - 4, ".EXE") == 0);
    snprintf(out_flag, sizeof(out_flag), "-out:%s%s", output, has_exe ? "" : ".exe");
    snprintf(crt0, sizeof(crt0), "%s/iron_crt0.obj", rt->lib);
    snprintf(librt, sizeof(librt), "%s/iron_rt.lib", rt->lib);
    snprintf(builtins, sizeof(builtins), "%s/clang_rt.builtins.lib", rt->lib);

    char *ld[64];
    int li = 0;
    ld[li++] = (char *)iron_toolchain_tool(tc, "lld-link");
    ld[li++] = "-nologo";
    ld[li++] = "-nodefaultlib";
    ld[li++] = "-subsystem:console";
    ld[li++] = "-entry:mainCRTStartup";
    if (opts.debug_build || (opts.debug_info && !opts.release)) ld[li++] = "-debug";
    if (opts.debug_info && !opts.release) ld[li++] = "-incremental:no";
    ld[li++] = out_flag;
    ld[li++] = crt0;
    ld[li++] = (char *)obj;
    Iron_Arena args = iron_arena_create(1024);
    for (int i = 0; i < opts.extra_link_flag_count; i++) {
        ld[li] = windows_library_arg(&args, opts, opts.extra_link_flags[i]);
        if (!ld[li++]) {
            iron_arena_free(&args);
            fprintf(stderr, "error: out of memory building Windows link arguments\n");
            return 1;
        }
    }
    if (opts.use_raylib) ld[li++] = raylib;
    ld[li++] = librt;
    char tls[3][4200];
    li = bundle_tls_inputs(rt, opts.wants_tls, ld, li, tls);
    for (size_t i = 0; i < sizeof(dlls) / sizeof(dlls[0]); i++) {
        snprintf(implibs[i], sizeof(implibs[i]), "%s/%s.lib", rt->lib, dlls[i]);
        if (access(implibs[i], F_OK) == 0) ld[li++] = implibs[i];
    }
    ld[li++] = builtins;
    ld[li] = NULL;
    if (opts.verbose) {
        fprintf(stderr, "link (%s):", rt->target->name);
        for (int i = 0; ld[i]; i++) fprintf(stderr, " %s", ld[i]);
        fprintf(stderr, "\n");
    }
    int rc = iron_toolchain_run(ld);
    iron_arena_free(&args);
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", rc < 0 ? "failed to start lld-link" : "lld-link failed to link the program");
        return 1;
    }
    return 0;
}

/* Link a macOS program with ld64.lld against the runtime bundle: the
 * runtime archive, a libSystem.tbd text stub naming the symbols it uses
 * and the compiler builtins. No SDK is read; dyld binds the symbols to the
 * real libSystem at run time, and arm64 output is ad-hoc signed by the
 * linker. The minimum OS version matches the target triple. */
static int link_macos(const IronToolchain *tc, const IronRtBundle *rt, const char *obj,
                      const char *output, IronBuildOpts opts) {
    char librt[4200], libsystem[4200], builtins[4200];
    snprintf(librt, sizeof(librt), "%s/libiron_rt.a", rt->lib);
    snprintf(libsystem, sizeof(libsystem), "%s/libSystem.tbd", rt->lib);
    snprintf(builtins, sizeof(builtins), "%s/libclang_rt.builtins.a", rt->lib);
    const char *arch = strcmp(rt->target->arch, "aarch64") == 0 ? "arm64" : rt->target->arch;

    char *ld[64];
    int li = 0;
    ld[li++] = (char *)iron_toolchain_tool(tc, "ld64.lld");
    ld[li++] = "-arch";
    ld[li++] = (char *)arch;
    ld[li++] = "-platform_version";
    ld[li++] = "macos";
    ld[li++] = "11.0";
    ld[li++] = "11.0";
    ld[li++] = "-dead_strip";
    if (!opts.debug_info || opts.release) ld[li++] = "-S";
    ld[li++] = "-o";
    ld[li++] = (char *)output;
    ld[li++] = (char *)obj;
    for (int i = 0; opts.extra_link_flags && i < opts.extra_link_flag_count && li < 56; i++)
        ld[li++] = (char *)opts.extra_link_flags[i];
    /* raylib: the archive plus a .tbd stub for each framework and library
     * it uses (AppKit, OpenGL, IOKit, CoreVideo, libobjc, ...), made by the
     * bundle script from the SDK; frameworks.txt lists them. */
    char raylib[4200], stubs[16][4200];
    if (opts.use_raylib) {
        snprintf(raylib, sizeof(raylib), "%s/libraylib.a", rt->lib);
        ld[li++] = raylib;
        char list[4200];
        snprintf(list, sizeof(list), "%s/frameworks.txt", rt->lib);
        FILE *f = fopen(list, "r");
        char name[256];
        for (int n = 0; f && n < 16 && fscanf(f, "%255s", name) == 1; n++) {
            snprintf(stubs[n], sizeof(stubs[n]), "%s/%s", rt->lib, name);
            ld[li++] = stubs[n];
        }
        if (f) fclose(f);
    }
    ld[li++] = librt;
    char tls[3][4200];
    li = bundle_tls_inputs(rt, opts.wants_tls, ld, li, tls);
    ld[li++] = libsystem;
    ld[li++] = builtins;
    ld[li] = NULL;
    if (opts.verbose) {
        fprintf(stderr, "link (%s):", rt->target->name);
        for (int i = 0; ld[i]; i++) fprintf(stderr, " %s", ld[i]);
        fprintf(stderr, "\n");
    }
    int rc = iron_toolchain_run(ld);
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", rc < 0 ? "failed to start ld64.lld" : "ld64.lld failed to link the program");
        return 1;
    }
    if (opts.debug_info && !opts.release && output != iron_run_tempfile_path) {
        /* The Mach-O debug map points into obj. Link its DWARF into the
         * adjacent dSYM before invoke_cross removes the temporary object. */
        char image[PATH_MAX];
        if (!realpath(output, image)) {
            fprintf(stderr, "error: cannot locate %s for dsymutil: %s\n", output, strerror(errno));
            return 1;
        }
        char *dsym[] = { (char *)iron_toolchain_tool(tc, "dsymutil"), image, NULL };
        if (access(dsym[0], F_OK) != 0) {
            const char *host_tool = getenv("DSYMUTIL");
            dsym[0] = (char *)(host_tool && *host_tool ? host_tool : "dsymutil");
        }
        rc = iron_toolchain_run(dsym);
        if (rc != 0) {
            if (rc < 0)
                fprintf(stderr, "error: macOS --debug builds need dsymutil; add it to PATH or set DSYMUTIL to its executable\n");
            else
                fprintf(stderr, "error: dsymutil failed to create debug symbols for %s\n", output);
            return 1;
        }
    }
    return 0;
}

/* Copies a file (an object out of the cache); false, with nothing left at
 * `dst`, when it cannot. */
static bool copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[65536];
    size_t got;
    bool ok = true;
    while (ok && (got = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, got, out) == got;
    ok = ok && !ferror(in);
    fclose(in);
    ok = fclose(out) == 0 && ok;
    if (!ok) unlink(dst);
    return ok;
}

/* On Windows and macOS a native build links against the precompiled
 * runtime when a bundle for the host is installed (IRON_RT_DIR, next to
 * ironc or under ~/.iron/rt), so programs build without the Visual Studio
 * Build Tools or the Xcode command line tools; the result is the same
 * program, linked against the same system libraries. Without a bundle (or
 * for a raylib program and a bundle without raylib), the runtime is
 * compiled from source against the platform SDK as before. Linux keeps
 * its glibc build: its bundle is a static musl, a different program.
 * Sets opts->cross_target when the bundle is used. */
static bool bundle_native(IronBuildOpts *opts) {
#if defined(_WIN32) || defined(__APPLE__)
    const IronCrossTarget *t = iron_target_lookup(iron_toolchain_host());
    if (!t) return false;
    const IronRtBundle *rt = iron_rt_bundle_find(t);
    if (!rt || (opts->use_raylib && !bundle_has_raylib(rt))) return false;
    /* The ml backend is a C++ shared library linked against the SDK. */
    if (opts->use_ml) return false;
    /* The precompiled runtime does not count. */
    if (opts->count_allocations) return false;
    opts->cross_target = t;
    if (opts->verbose) fprintf(stderr, "note: linking against the precompiled runtime for %s\n", t->name);
    return true;
#else
    (void)opts;
    return false;
#endif
}

/* What became of a program that was cut into units (c_units.h). */
typedef enum { CUT_NONE, CUT_BUILT, CUT_NOT_COMPILED, CUT_NOT_LINKED } CutResult;

/* The C files of the units of a default build, or NULL when the program is
 * compiled as one file: it is small, or the cut is off or not possible. */
static char **cut_program(IronBuildOpts opts, int *n) {
    *n = 0;
    IronCUnitsMode mode = iron_c_units_mode();
    if (!opts.program_c || opts.release || opts.debug_build || opts.debug_info ||
        mode == IRON_C_UNITS_OFF || !iron_cc_cache_enabled()) return NULL;
    const char *why = NULL;
    int count = 0;
    char **units = iron_c_units_cut(opts.program_c, mode == IRON_C_UNITS_FORCE, &count, &why);
    if (!units) {
        if (why && (opts.verbose || mode == IRON_C_UNITS_FORCE))
            fprintf(stderr, "note: the generated C is compiled as one file: %s\n", why);
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        char *path = *n == i ? write_temp_c(units[i], false, NULL) : NULL;
        free(units[i]);
        units[i] = path;
        if (path) (*n)++;
    }
    if (*n == count && count > 0) {
        if (opts.verbose) fprintf(stderr, "note: the program is cut into %d units\n", count);
        return units;
    }
    for (int i = 0; i < *n; i++) { unlink(units[i]); free(units[i]); }
    free(units);
    *n = 0;
    return NULL;
}

/* Removes the units' C, or says where it is when a forced cut failed. */
static void cut_done(char **units, int n, CutResult result) {
    bool keep = result > CUT_BUILT && iron_c_units_mode() == IRON_C_UNITS_FORCE;
    if (n > 0 && keep) fprintf(stderr, "note: the units of the program:");
    for (int i = 0; i < n; i++) {
        if (keep) fprintf(stderr, " %s", units[i]);
        else unlink(units[i]);
        free(units[i]);
    }
    if (n > 0 && keep) fprintf(stderr, "\n");
    free(units);
}

/* Writes the names of the units' objects, one on a line, for a linker's
 * `@file`. */
static bool write_object_list(const char *path, const IronCcUnit *units, int n) {
    FILE *f = fopen(path, "w");
    if (!f) return false;
    for (int i = 0; i < n; i++) {
        fputc('"', f);
        for (const char *c = units[i].obj; *c; c++) {
            if (*c == '"' || *c == '\\') fputc('\\', f);
            fputc(*c, f);
        }
        fputs("\"\n", f);
    }
    return fclose(f) == 0;
}

/* Build for a cross target (target.h): the generated C is freestanding, so
 * it is compiled with the pinned clang for the target's triple against the
 * compiler's own headers only, then linked with lld against the target's
 * runtime bundle (rtbundle.h): the runtime precompiled for the target, its
 * static libc and the compiler builtins. No SDK, no system compiler. */
static int invoke_cross(const char *c_file, const char *output, IronBuildOpts opts, char **debug_ir,
                        CutResult *cut) {
    const IronCrossTarget *t = opts.cross_target;
    if (!t) return 1;
    const IronToolchain *tc = iron_toolchain_get(true);
    if (!tc) return 1;
    const IronRtBundle *rt = iron_rt_bundle_get(t, true);
    if (!rt) return 1;
    if (opts.use_raylib && !bundle_has_raylib(rt)) {
        if (t->os == IRON_OS_LINUX)
            fprintf(stderr, "error: raylib is not available when building for %s: a static "
                            "executable cannot load the system's OpenGL; build on the target "
                            "instead\n", t->name);
        else
            fprintf(stderr, "error: the runtime bundle for %s has no raylib\n", t->name);
        return 1;
    }
    if (opts.debug_build && !opts.release && opts.verbose)
        fprintf(stderr, "note: the debug allocator is not available when building for %s; the runtime bundle is a release build\n", t->name);

    char *base_dir = get_iron_lib_dir();
    char src_i[4200], stdlib_i[4200], resource_inc[4200], obj[4200];
    snprintf(src_i, sizeof(src_i), "-I%s", base_dir);
    snprintf(stdlib_i, sizeof(stdlib_i), "-I%s/stdlib", base_dir);
    /* clang's own headers (stdint.h, stddef.h, ...) are the only ones the
     * generated C includes (#235); they live beside the bundle's compiler-rt. */
    {
        int major = atoi(tc->llvm);
        snprintf(resource_inc, sizeof(resource_inc), "%s/lib/clang/%d/include", tc->root, major);
    }
    snprintf(obj, sizeof(obj), "%s.%s.o", c_file, t->arch);
    char target_flag[128];
    snprintf(target_flag, sizeof(target_flag), "--target=%s", t->triple);

    const char *clang_path = iron_toolchain_tool(tc, "clang");
    char *cc[32];
    int ci = 0;
    cc[ci++] = (char *)clang_path;
    cc[ci++] = target_flag;
    if (opts.cpu_flag) cc[ci++] = (char *)opts.cpu_flag;
    cc[ci++] = "-std=gnu17";
    cc[ci++] = "-fwrapv";
    cc[ci++] = "-Wno-integer-overflow";
    cc[ci++] = "-Wno-tautological-compare";
    cc[ci++] = "-Wno-psabi";
    cc[ci++] = "-fno-strict-aliasing";
    cc[ci++] = "-ffp-contract=" IRON_CC_FP_CONTRACT;
    cc[ci++] = "-mllvm";
    cc[ci++] = IRON_SLP_WIDTH;
    bool source_debug = opts.debug_info && !opts.release;
    if (source_debug) {
        cc[ci++] = "-O0";
        cc[ci++] = "-g";
        cc[ci++] = "-fno-eliminate-unused-debug-types";
        cc[ci++] = "-fno-omit-frame-pointer";
    } else {
        cc[ci++] = "-O3";
    }
    if (opts.dev) cc[ci++] = "-O0";
    cc[ci++] = "-nostdinc";
    cc[ci++] = "-isystem";
    cc[ci++] = resource_inc;
    cc[ci++] = src_i;
    cc[ci++] = stdlib_i;
    if (t->os == IRON_OS_WINDOWS && (source_debug || opts.debug_build)) cc[ci++] = "-gcodeview";
    const char *input = c_file;
#ifdef _WIN32
    (void)debug_ir;
#else
    if (debug_ir && t->os != IRON_OS_WINDOWS) {
        *debug_ir = iron_debug_var_ir((const char *const *)cc, ci, c_file);
        if (!*debug_ir) {
            free(base_dir);
            return 1;
        }
        input = *debug_ir;
    }
#endif
    /* The program's object comes from the object cache (cc_cache.h) when
     * it is not a debug build: an unchanged program only links. */
    bool cached = false;
    /* The object of the program; for a program cut into units (c_units.h) a
     * file that lists theirs, which every linker of the toolchain reads. */
    char link_obj[4300], list[4300] = "";
    IronCcUnit *cut_units = NULL;
    int cut_n = 0;
    snprintf(link_obj, sizeof(link_obj), "%s", obj);
    if (!source_debug && input == c_file && iron_cc_cache_enabled()) {
        bool g = false;
        for (int i = 1; i < ci; i++) g |= strncmp(cc[i], "-g", 2) == 0;
        IronCcUnit unit;
        memset(&unit, 0, sizeof(unit));
        unit.src = input;
        unit.program = true;
        unit.key_path = opts.debug_build;
        char **cut_c = !g ? cut_program(opts, &cut_n) : NULL;
        if (cut_n > 0) {
            snprintf(list, sizeof(list), "%s.objects", obj);
            cut_units = (IronCcUnit *)calloc((size_t)cut_n, sizeof(*cut_units));
            for (int i = 0; cut_units && i < cut_n; i++) {
                cut_units[i].whole = c_file;
                cut_units[i].src = cut_c[i];
                cut_units[i].program = true;
            }
            cached = cut_units &&
                     iron_cc_cache_objects(clang_path, (const char *const *)cc + 1, ci - 1, cut_units,
                                           cut_n, opts.verbose) == 0 &&
                     write_object_list(list, cut_units, cut_n);
            *cut = cached ? CUT_BUILT : CUT_NOT_COMPILED;
            cut_done(cut_c, cut_n, *cut);
            if (cached) snprintf(link_obj, sizeof(link_obj), "@%s", list);
        }
        if (!cached && !g &&
            iron_cc_cache_objects(clang_path, (const char *const *)cc + 1, ci - 1, &unit, 1,
                                  opts.verbose) == 0) {
            unlink(obj);
            cached = copy_file(unit.obj, obj);
            iron_cc_cache_done(&unit, 1);
        }
    }
    cc[ci++] = "-c";
    cc[ci++] = (char *)input;
    cc[ci++] = "-o";
    cc[ci++] = obj;
    cc[ci] = NULL;
    if (opts.verbose) {
        fprintf(stderr, "cross compile (%s):", t->name);
        for (int i = 0; cc[i]; i++) fprintf(stderr, " %s", cc[i]);
        fprintf(stderr, "\n");
    }
    int rc = cached ? 0 : iron_toolchain_run(cc);
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", rc < 0 ? "failed to start clang" : "clang failed to compile the generated C");
        iron_prereqs_compiler_runs(tc);   /* explains a compiler this system cannot run */
        free(base_dir);
        return 1;
    }

    if (t->os == IRON_OS_WINDOWS || t->os == IRON_OS_MACOS) {
        rc = t->os == IRON_OS_WINDOWS ? link_windows(tc, rt, link_obj, output, opts)
                                      : link_macos(tc, rt, link_obj, output, opts);
        if (rc && *cut == CUT_BUILT) *cut = CUT_NOT_LINKED;
        if (*cut >= CUT_BUILT) unlink(list);
        iron_cc_cache_done(cut_units, cut_n);
        free(cut_units);
        /* A temporary 'run --debug' executable only needs the debug map
         * until it exits. Keep the object with it instead of leaving a dSYM. */
        if (!rc && source_debug && t->os == IRON_OS_MACOS && output == iron_run_tempfile_path &&
            !opts.debug_build)
            snprintf(iron_run_debug_object, sizeof(iron_run_debug_object), "%s", obj);
        else if (!opts.debug_build)
            unlink(obj);
        free(base_dir);
        return rc;
    }

    /* Link. Linux: a static musl executable (crt1.o is the non-PIE start
     * file, so no -pie). */
    char crt1[4200], crti[4200], crtn[4200], librt[4200], libc[4200], builtins[4200];
    snprintf(crt1, sizeof(crt1), "%s/crt1.o", rt->lib);
    snprintf(crti, sizeof(crti), "%s/crti.o", rt->lib);
    snprintf(crtn, sizeof(crtn), "%s/crtn.o", rt->lib);
    snprintf(librt, sizeof(librt), "%s/libiron_rt.a", rt->lib);
    snprintf(libc, sizeof(libc), "%s/libc.a", rt->lib);
    snprintf(builtins, sizeof(builtins), "%s/libclang_rt.builtins.a", rt->lib);
    const char *lld_path = iron_toolchain_tool(tc, "ld.lld");
    char *ld[64];
    int li = 0;
    ld[li++] = (char *)lld_path;
    ld[li++] = "-static";
    ld[li++] = "--gc-sections";
    if (!source_debug) ld[li++] = "--strip-debug";
    ld[li++] = "-o";
    ld[li++] = (char *)output;
    ld[li++] = crt1;
    ld[li++] = crti;
    ld[li++] = link_obj;
    for (int i = 0; opts.extra_link_flags && i < opts.extra_link_flag_count && li < 56; i++)
        ld[li++] = (char *)opts.extra_link_flags[i];
    ld[li++] = librt;
    char tls[3][4200];
    li = bundle_tls_inputs(rt, opts.wants_tls, ld, li, tls);
    ld[li++] = libc;
    ld[li++] = builtins;
    ld[li++] = crtn;
    ld[li] = NULL;
    if (opts.verbose) {
        fprintf(stderr, "cross link (%s):", t->name);
        for (int i = 0; ld[i]; i++) fprintf(stderr, " %s", ld[i]);
        fprintf(stderr, "\n");
    }
    rc = iron_toolchain_run(ld);
    if (rc != 0 && *cut == CUT_BUILT) *cut = CUT_NOT_LINKED;
    if (*cut >= CUT_BUILT) unlink(list);
    iron_cc_cache_done(cut_units, cut_n);
    free(cut_units);
    if (!opts.debug_build) unlink(obj);
    free(base_dir);
    if (rc != 0) {
        fprintf(stderr, "error: %s\n", rc < 0 ? "failed to start ld.lld" : "ld.lld failed to link the program");
        return 1;
    }
    return 0;
}

#ifndef _WIN32
/* Writes the build key for the test runner that asked for it: the key, and
 * " unlinked" when the build stopped before compiling and linking. */
static bool write_build_key(const char *path, const char *key, bool unlinked) {
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "%s%s\n", key, unlinked ? " unlinked" : "");
    if (fclose(f) != 0) {
        unlink(path);
        return false;
    }
    return true;
}
#endif

#ifndef _WIN32
/* The link of a build whose result is kept (result_cache.h): the command
 * `argv`, with the program under a name no other build writes and the
 * linker's own list of the files it read. False when it does not work, with
 * nothing said and nothing left behind: a linker without --dependency-file
 * is one reason. The caller then links as always, and the result is not
 * kept. */
static bool link_recorded(const char *clang, const char *const *argv, int argc,
                          const char *output, const IronCcUnit *units, int n) {
    char made[4200], depfile[4200], dep_flag[4300];
    const char **args = NULL;
    if (snprintf(made, sizeof(made), "%s.%d.tmp", output, (int)getpid()) >= (int)sizeof(made) ||
        snprintf(depfile, sizeof(depfile), "%s.%d.d", output, (int)getpid()) >= (int)sizeof(depfile) ||
        strchr(depfile, ',')) return false;
    snprintf(dep_flag, sizeof(dep_flag), "-Wl,--dependency-file=%s", depfile);
    args = (const char **)malloc(sizeof(*args) * (size_t)(argc + 2));
    if (!args) return false;
    for (int i = 0; i < argc; i++) args[i] = i > 0 && strcmp(argv[i - 1], "-o") == 0 ? made : argv[i];
    args[argc] = dep_flag;
    args[argc + 1] = NULL;
    IronCcCapture cap;
    if (!iron_cc_capture_open(&cap)) { free(args); return false; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, cap.fd, STDERR_FILENO);
    pid_t pid;
    int status = -1;
    /* What it reads is recorded below. */
    bool ok = (posix_spawnp)(&pid, clang, &fa, NULL, (char *const *)args, environ) == 0;
    free(args);
    posix_spawn_file_actions_destroy(&fa);
    ok = ok && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (ok) {
        iron_result_cache_linked(clang, argv, argc, made, units, n, depfile);
        ok = rename(made, output) == 0;
    }
    if (ok) {
        iron_cc_capture_finish(&cap, false);
    } else {
        close(cap.fd);
        unlink(cap.path);
        unlink(made);
    }
    unlink(depfile);
    return ok;
}
#endif

static int invoke_clang(const char *c_file, const char *output,
                        IronBuildOpts opts, char **debug_ir, CutResult *cut) {

    const IronToolchain *tc = iron_toolchain_get(true);
    if (!tc) return 1;
#ifdef _WIN32
    (void)cut;   /* no program is cut into units here */
    const char *clang_path = iron_toolchain_tool(tc, "clang-cl");
#else
    const char *clang_path = iron_toolchain_tool(tc, "clang");
#endif

    char *base_dir = NULL;
    char *src_i_flag = NULL, *vendor_i_flag = NULL, *stdlib_i_flag = NULL;
    char *rt_stb = NULL, *rt_arena = NULL, *rt_strbuf = NULL;
    char *rt_string = NULL, *rt_rc = NULL, *rt_builtin = NULL;
    char *rt_threads = NULL, *rt_collect = NULL, *rt_netinit = NULL;
    char *rt_oom = NULL;
    char *rt_fmt = NULL;    /* Phase 78: numeric → string runtime shim */
    char *rt_heap_track = NULL;  /* Phase 19: generational pointer tracker */
    char *rt_panic = NULL;       /* Phase 19-02: stale-pointer panic */
    char *rt_leakcheck = NULL;   /* Phase 31 DBG-07: release opt-in leak check */
    char *rt_arena_rt = NULL;    /* Phase 37: arena runtime substrate */
    char *sl_math = NULL, *sl_io = NULL, *sl_time = NULL, *sl_log = NULL;
    char *sl_hint = NULL, *sl_net = NULL, *sl_http = NULL, *sl_tls = NULL;
    char *sl_websocket = NULL;
    char *sl_rl = NULL, *sl_rl_layout = NULL;  /* Phase 60 Plan 01 */
    char *rl_src = NULL, *rl_i_flag = NULL;
    char *rl_glfw_src = NULL, *rl_glfw_i_flag = NULL;

    const char *argv_buf[176];
    _Static_assert(sizeof(argv_buf)/sizeof(argv_buf[0]) >= 160,
                   "argv_buf too small — bump if adding new stdlib modules");
    int ai = 0;

    if (build_src_list(argv_buf, &ai, debug_ir, clang_path, c_file, output,
                       &src_i_flag, &vendor_i_flag, &stdlib_i_flag,
                       &rt_stb, &rt_arena, &rt_strbuf,
                       &rt_string, &rt_rc, &rt_builtin,
                       &rt_threads, &rt_collect, &rt_netinit, &rt_oom,
                       &rt_fmt,
                       &rt_heap_track,
                       &rt_panic,
                       &rt_leakcheck,
                       &rt_arena_rt,
                       &sl_math, &sl_io, &sl_time, &sl_log,
                       &sl_hint, &sl_net, &sl_http, &sl_tls, &sl_websocket,
                       &sl_rl, &sl_rl_layout,
                       opts, &rl_src, &rl_i_flag,
                       &rl_glfw_src, &rl_glfw_i_flag, &base_dir) != 0) {
        free_src_list(base_dir, src_i_flag, vendor_i_flag, stdlib_i_flag,
                      rt_stb, rt_arena, rt_strbuf,
                      rt_string, rt_rc, rt_builtin,
                      rt_threads, rt_collect, rt_netinit, rt_oom,
                      rt_fmt,
                      rt_heap_track,
                      rt_panic,
                      rt_leakcheck,
                      rt_arena_rt,
                      sl_math, sl_io, sl_time, sl_log, sl_hint, sl_net, sl_http, sl_tls, sl_websocket,
                      sl_rl, sl_rl_layout,
                      rl_src, rl_i_flag,
                      rl_glfw_src, rl_glfw_i_flag);
        return 1;
    }

#ifdef _WIN32
    /* Build a single command-line string for CreateProcess */
    char cmd[32768];
    int pos = 0;
    for (int i = 0; i < ai && argv_buf[i]; i++) {
        if (i > 0) cmd[pos++] = ' ';
        /* Quote args containing spaces */
        int has_space = (strchr(argv_buf[i], ' ') != NULL);
        if (has_space) cmd[pos++] = '"';
        size_t arglen = strlen(argv_buf[i]);
        memcpy(cmd + pos, argv_buf[i], arglen);
        pos += (int)arglen;
        if (has_space) cmd[pos++] = '"';
    }
    cmd[pos] = '\0';
    if (opts.verbose) fprintf(stderr, "clang-cl invocation: %s\n", cmd);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    /* The compiler's stderr is captured so a missing Build Tools install
     * can be recognized and explained (prereqs.c). */
    IronCcCapture cap;
    bool captured = iron_cc_capture_open(&cap);
    if (captured) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = (HANDLE)cap.handle;
    }

    free_src_list(base_dir, src_i_flag, vendor_i_flag, stdlib_i_flag,
                  rt_stb, rt_arena, rt_strbuf,
                  rt_string, rt_rc, rt_builtin,
                  rt_threads, rt_collect, rt_netinit, rt_oom,
                  rt_fmt,
                  rt_heap_track,
                  rt_panic,
                  rt_leakcheck,
                  rt_arena_rt,
                  sl_math, sl_io, sl_time, sl_log, sl_hint, sl_net, sl_http, sl_tls, sl_websocket,
                  sl_rl, sl_rl_layout,
                  rl_src, rl_i_flag,
                  rl_glfw_src, rl_glfw_i_flag);

    if (!CreateProcessA(NULL, cmd, NULL, NULL, captured ? TRUE : FALSE, 0, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "error: failed to spawn clang-cl (error %lu)\n",
                GetLastError());
        if (captured) iron_cc_capture_finish(&cap, false);
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    if (captured) iron_cc_capture_finish(&cap, exit_code != 0);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (exit_code != 0) {
        fprintf(stderr, "error: clang-cl exited with code %lu\n", exit_code);
        return 1;
    }
    return 0;
#else
    /* Pre-compile each raylib source as a separate .o because the raylib
     * headers (rlgl.h, glad.h) have implementation sections without proper
     * include guards, making a single-TU amalgamation break on desktop.
     * Each .o goes into /tmp and is linked by the main clang invocation. */
    #define IRON_MAX_RAYLIB_OBJS 8
    char *rl_objs[IRON_MAX_RAYLIB_OBJS];
    int   rl_obj_count = 0;

    if (opts.use_raylib && rl_src) {
        static const char *raylib_sources[] = {
            "vendor/raylib/rcore.c",
            "vendor/raylib/rshapes.c",
            "vendor/raylib/rtextures.c",
            "vendor/raylib/rtext.c",
            "vendor/raylib/rmodels.c",
            "vendor/raylib/raudio.c",
            "vendor/raylib/rglfw.c",
            NULL
        };

        for (int ri = 0; raylib_sources[ri]; ri++) {
            char *src_path = make_path(base_dir, raylib_sources[ri]);
            if (!src_path) continue;

            char obj_path[] = "/tmp/iron_rl_XXXXXX.o";
            int ofd = mkstemps(obj_path, 2);
            if (ofd >= 0) close(ofd);

            const char *cc_argv[24];
            int ci = 0;
            cc_argv[ci++] = clang_path;
            cc_argv[ci++] = "-c";

            bool is_rglfw = (strstr(raylib_sources[ri], "rglfw") != NULL);
#ifdef __APPLE__
            if (is_rglfw) cc_argv[ci++] = "-xobjective-c";
#else
            (void)is_rglfw;
#endif
            cc_argv[ci++] = src_path;
            cc_argv[ci++] = rl_i_flag;
            cc_argv[ci++] = rl_glfw_i_flag;
            cc_argv[ci++] = "-DPLATFORM_DESKTOP";
            if (iron_toolchain_sysroot()) {
                cc_argv[ci++] = "-isysroot";
                cc_argv[ci++] = iron_toolchain_sysroot();
            }
#ifdef __linux__
            /* raylib's rglfw.c requires _GLFW_X11 or _GLFW_WAYLAND on
             * Linux (see comment at the link step above). */
            cc_argv[ci++] = "-D_GLFW_X11";
#endif
            cc_argv[ci++] = "-w";
            if (opts.release) cc_argv[ci++] = "-O2";
            cc_argv[ci++] = "-o";
            cc_argv[ci++] = obj_path;
            cc_argv[ci] = NULL;

            pid_t cc_pid;
            int cc_status = posix_spawnp(&cc_pid, clang_path, NULL, NULL,
                                          (char *const *)cc_argv, environ);
            free(src_path);
            if (cc_status != 0) {
                fprintf(stderr, "error: failed to spawn clang for %s: %s\n",
                        raylib_sources[ri], strerror(cc_status));
                for (int k = 0; k < rl_obj_count; k++) { unlink(rl_objs[k]); free(rl_objs[k]); }
                return 1;
            }
            int cc_exit;
            waitpid(cc_pid, &cc_exit, 0);
            if (!WIFEXITED(cc_exit) || WEXITSTATUS(cc_exit) != 0) {
                fprintf(stderr, "error: clang failed on %s (exit %d)\n",
                        raylib_sources[ri],
                        WIFEXITED(cc_exit) ? WEXITSTATUS(cc_exit) : -1);
                unlink(obj_path);
                for (int k = 0; k < rl_obj_count; k++) { unlink(rl_objs[k]); free(rl_objs[k]); }
                return 1;
            }

            rl_objs[rl_obj_count] = strdup(obj_path);
            argv_buf[ai++] = rl_objs[rl_obj_count];
            rl_obj_count++;
        }
        argv_buf[ai] = NULL;
    }

    /* The runtime, stdlib and program C go through the object cache
     * (cc_cache.h): each source is compiled with the flags before "-o",
     * exactly as the single clang command below would, and the command
     * links the objects instead. Without the cache, or when a compilation
     * through it fails, the command compiles every source as before. */
    IronCcUnit *cc_units = NULL;
    int cc_n = 0;
    char **cut_c = NULL;           /* the C of the program's units */
    int cut_n = 0;
    const char **cmd = argv_buf;   /* the command, with the units' objects */
    /* A key file of an earlier build never outlives a build without a key. */
    if (getenv("IRON_BUILD_KEY_FILE") && *getenv("IRON_BUILD_KEY_FILE"))
        unlink(getenv("IRON_BUILD_KEY_FILE"));
    if (iron_cc_cache_enabled()) {
        int o = -1;
        for (int i = 1; i + 1 < ai; i++)
            if (strcmp(argv_buf[i], "-o") == 0 && argv_buf[i + 1] == output) { o = i; break; }
        /* With debug info the program is compiled in this command, so the
         * clang driver writes its dSYM on macOS as before. */
        bool program_debug = opts.debug_info || (debug_ir && *debug_ir);
        for (int i = 1; i < o; i++)
            if (strncmp(argv_buf[i], "-g", 2) == 0) program_debug = true;
        int cc_idx[176];
        if (o > 0 && ai + 1 < (int)(sizeof(argv_buf) / sizeof(argv_buf[0]))) {
            if (!program_debug) cut_c = cut_program(opts, &cut_n);
            cc_units = (IronCcUnit *)calloc((size_t)(ai + cut_n), sizeof(*cc_units));
        }
        for (int i = o + 2; cc_units && i < ai; i++) {
            size_t len = strlen(argv_buf[i]);
            if (len < 3 || strcmp(argv_buf[i] + len - 2, ".c") != 0) continue;
            bool program = i == o + 2;
            if (program && program_debug) continue;
            cc_units[cc_n].src = argv_buf[i];
            cc_units[cc_n].program = program;
            cc_units[cc_n].key_path = opts.debug_build;  /* .iron-build/<name>.c, not a fresh name */
            cc_idx[cc_n++] = i;
        }
        /* The units: the first in the place of the program, the others
         * after every source. */
        for (int u = 0; cc_units && u < cut_n; u++) {
            IronCcUnit *unit = &cc_units[u == 0 ? 0 : cc_n + u - 1];
            unit->whole = c_file;
            unit->src = cut_c[u];
            unit->program = true;
        }
        int sources = cc_n;
        if (cc_units && cut_n > 0) cc_n += cut_n - 1;
        /* IRON_BUILD_KEY_FILE and IRON_BUILD_KEY_DIR (cc_cache.h, "Build
         * key"): the test runners ask for the key of this build, and skip
         * a test that already passed with it. The key is of the command as
         * it stands here, before objects replace its sources. No key with
         * raylib (its objects have fresh names) or when the program is
         * compiled by the link command. */
        const char *key_file = getenv("IRON_BUILD_KEY_FILE");
        const char *key_dir = getenv("IRON_BUILD_KEY_DIR");
        const char **key_argv = NULL;
        int key_argc = ai;
        char build_key[33];
        if (key_file && *key_file && key_dir && *key_dir && cc_n > 0 && cc_units[0].program &&
            !opts.use_raylib) {
            key_argv = (const char **)malloc(sizeof(*key_argv) * (size_t)(ai + 1));
            if (key_argv) memcpy(key_argv, argv_buf, sizeof(*key_argv) * (size_t)(ai + 1));
        }
        if (key_argv && !opts.run_after && !opts.test_mode &&
            iron_cc_build_key_known(key_dir, clang_path, key_argv, key_argc, output, cc_units,
                                    cc_n, build_key) &&
            iron_cc_build_key_passed(key_dir, build_key) &&
            write_build_key(key_file, build_key, true)) {
            /* A test passed with this very binary: nothing to compile or
             * link. A binary of an earlier build is not left in its place. */
            unlink(output);
            cut_done(cut_c, cut_n, CUT_NONE);
            free(key_argv);
            free(cc_units);
            for (int k = 0; k < rl_obj_count; k++) { unlink(rl_objs[k]); free(rl_objs[k]); }
            free_src_list(base_dir, src_i_flag, vendor_i_flag, stdlib_i_flag,
                          rt_stb, rt_arena, rt_strbuf,
                          rt_string, rt_rc, rt_builtin,
                          rt_threads, rt_collect, rt_netinit, rt_oom,
                          rt_fmt,
                          rt_heap_track,
                          rt_panic,
                          rt_leakcheck,
                          rt_arena_rt,
                          sl_math, sl_io, sl_time, sl_log, sl_hint, sl_net, sl_http, sl_tls, sl_websocket,
                          sl_rl, sl_rl_layout,
                          rl_src, rl_i_flag,
                          rl_glfw_src, rl_glfw_i_flag);
            return 0;
        }
        if (cc_n > 0 && iron_cc_cache_objects(clang_path, argv_buf + 1, o - 1, cc_units, cc_n,
                                              opts.verbose) == 0) {
            if (key_argv && iron_cc_build_key_record(key_dir, clang_path, key_argv, key_argc,
                                                     output, cc_units, cc_n, build_key))
                write_build_key(key_file, build_key, false);
            free(key_argv);
            key_argv = NULL;
            for (int k = 0; k < sources; k++) argv_buf[cc_idx[k]] = cc_units[k].obj;
            /* Compile flags on a command that only links are expected. */
            memmove(&argv_buf[o + 1], &argv_buf[o], sizeof(argv_buf[0]) * (size_t)(ai - o + 1));
            argv_buf[o] = "-Wno-unused-command-line-argument";
            ai++;
            if (cut_n > 0) *cut = CUT_BUILT;
            if (cut_n > 1) {
                /* The other units' objects follow the first. */
                int at = cc_idx[0] + 2, more = cut_n - 1;
                cmd = (const char **)malloc(sizeof(*cmd) * (size_t)(ai + more + 1));
                if (!cmd) iron_oom_abort("link command");
                memcpy(cmd, argv_buf, sizeof(*cmd) * (size_t)at);
                for (int u = 0; u < more; u++) cmd[at + u] = cc_units[sources + u].obj;
                memcpy(cmd + at + more, argv_buf + at, sizeof(*cmd) * (size_t)(ai - at + 1));
                ai += more;
            }
        } else {
            if (cut_n > 0) *cut = CUT_NOT_COMPILED;
            free(key_argv);
            free(cc_units);
            cc_units = NULL;
            cc_n = 0;
        }
    }

    bool linked = cc_n > 0 && iron_result_cache_recording() &&
                  link_recorded(clang_path, cmd, ai, output, cc_units, cc_n);

    /* The compiler's stderr is captured so a missing SDK or C library can
     * be recognized and explained (prereqs.c). */
    IronCcCapture cap;
    bool captured = !linked && iron_cc_capture_open(&cap);
    posix_spawn_file_actions_t cap_fa;
    posix_spawn_file_actions_init(&cap_fa);
    if (captured) posix_spawn_file_actions_adddup2(&cap_fa, cap.fd, STDERR_FILENO);
    pid_t pid;
    int status = linked ? 0 : posix_spawnp(&pid, clang_path, &cap_fa, NULL,
                                           (char *const *)cmd, environ);
    posix_spawn_file_actions_destroy(&cap_fa);
    if (cmd != argv_buf) free(cmd);

    free_src_list(base_dir, src_i_flag, vendor_i_flag, stdlib_i_flag,
                  rt_stb, rt_arena, rt_strbuf,
                  rt_string, rt_rc, rt_builtin,
                  rt_threads, rt_collect, rt_netinit, rt_oom,
                  rt_fmt,
                  rt_heap_track,
                  rt_panic,
                  rt_leakcheck,
                  rt_arena_rt,
                  sl_math, sl_io, sl_time, sl_log, sl_hint, sl_net, sl_http, sl_tls, sl_websocket,
                  sl_rl, sl_rl_layout,
                  rl_src, rl_i_flag,
                  rl_glfw_src, rl_glfw_i_flag);

    if (status != 0) {
        fprintf(stderr, "error: failed to spawn clang: %s\n",
                strerror(status));
        if (captured) iron_cc_capture_finish(&cap, false);
        cut_done(cut_c, cut_n, *cut);
        iron_cc_cache_done(cc_units, cc_n);
        free(cc_units);
        return 1;
    }
    int wait_rc = linked ? 0 : waitpid(pid, &status, 0);
    bool cc_failed = wait_rc >= 0 && (!WIFEXITED(status) || WEXITSTATUS(status) != 0);
    if (cc_failed && *cut == CUT_BUILT) *cut = CUT_NOT_LINKED;
    cut_done(cut_c, cut_n, *cut);
    iron_cc_cache_done(cc_units, cc_n);
    free(cc_units);
    if (wait_rc < 0) {
        fprintf(stderr, "error: waitpid failed: %s\n", strerror(errno));
        if (captured) iron_cc_capture_finish(&cap, false);
        return 1;
    }
    if (*cut == CUT_NOT_LINKED && captured) {
        /* The program is built again as one file, which says what is wrong. */
        close(cap.fd);
        unlink(cap.path);
        return 1;
    }
    if (captured) iron_cc_capture_finish(&cap, cc_failed);
    if (cc_failed) {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        fprintf(stderr, "error: clang exited with code %d\n", code);
        return 1;
    }
    return 0;
#endif
}

/* IRON_TASKS: what a task runs on. "threads" (or unset): an OS thread each.
 * "virtual": a stack of its own on one of a few OS threads
 * (docs/dev/virtual-threads.md, #3655), so far on Linux for x86-64 only: the
 * runtime also compiles for arm64, but has not been run there yet. It
 * is a define of the runtime and the program, so it is in the keys of the
 * caches like every flag. */
static bool read_tasks_mode(IronBuildOpts opts) {
    s_virtual_tasks = false;
    const char *mode = getenv("IRON_TASKS");
    if (!mode || !mode[0] || strcmp(mode, "threads") == 0) return true;
    if (strcmp(mode, "virtual") != 0) {
        fprintf(stderr, "error: IRON_TASKS is '%s'; it can be 'threads' (the default) or 'virtual'\n", mode);
        return false;
    }
#if defined(__linux__) && defined(__x86_64__)
    s_virtual_tasks = opts.target == IRON_TARGET_NATIVE;
#else
    (void)opts;
#endif
    if (!s_virtual_tasks)
        fprintf(stderr, "error: IRON_TASKS=virtual is available only for a program built on Linux x86-64 "
                "for that machine; build without it\n");
    return s_virtual_tasks;
}

/* Compiles and links the program with `step`: as one file when cutting it
 * into units did not work, which a forced cut reports. */
static int build_native(int (*step)(const char *, const char *, IronBuildOpts, char **, CutResult *),
                        const char *c_file, const char *output, IronBuildOpts opts, char **debug_ir) {
    CutResult cut = CUT_NONE, again = CUT_NONE;
    int rc = step(c_file, output, opts, debug_ir, &cut);
    if (cut == CUT_NOT_LINKED) {
        if (opts.verbose) fprintf(stderr, "note: the units do not link; compiling the program as one file\n");
        opts.program_c = NULL;
        rc = step(c_file, output, opts, debug_ir, &again);
    }
    if (rc == 0 && cut > CUT_BUILT && iron_c_units_mode() == IRON_C_UNITS_FORCE) {
        fprintf(stderr, "error: IRON_C_UNITS=force: the program compiles as one file and not cut into units\n");
        unlink(output);
        return 1;
    }
    return rc;
}

/* ── Main build function ─────────────────────────────────────────────────── */

static const char *declared_type_name(const Iron_Node *decl) {
    if (!decl) return NULL;
    switch ((int)decl->kind) {
        case IRON_NODE_OBJECT_DECL: {
            const Iron_ObjectDecl *obj = (const Iron_ObjectDecl *)decl;
            return obj->is_patch ? NULL : obj->name;
        }
        case IRON_NODE_ENUM_DECL: return ((const Iron_EnumDecl *)decl)->name;
        case IRON_NODE_INTERFACE_DECL: return ((const Iron_InterfaceDecl *)decl)->name;
        default: return NULL;
    }
}

typedef struct { const char *key; bool value; } PreludeType;

/* Every consumer has the prelude of an empty program. Collect its types
 * before reading the archive's own file markers. The declarations must
 * not enter the archive or its stub, and an optional import in some
 * other program must not reserve a name here (#1718). */
static PreludeType *archive_prelude_types(const char *base_dir, Iron_Arena *scratch) {
    const char *file = "<prelude>";
    char *source = strdup("");
    if (!source) iron_oom_abort("archive prelude");
    int lines = iron_stdlib_prepend_packed(&source, file, base_dir, false);
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(source, file, scratch, &diags);
    iron_lexer_set_user_start_line(&lexer, (uint32_t)lines + 1);
    Iron_Token *tokens = iron_lex_all(&lexer);
    Iron_Parser parser = iron_parser_create(tokens, (int)arrlen(tokens), source, file, scratch, &diags);
    parser.user_source_start_line = lines + 1;
    Iron_Program *prelude = (Iron_Program *)iron_parse(&parser);
    PreludeType *types = NULL;
    if (prelude && !diags.error_count) {
        sh_new_arena(types);
        for (int i = 0; i < prelude->decl_count; i++) {
            const char *name = declared_type_name(prelude->decls[i]);
            if (name) shput(types, name, true);
        }
    }
    arrfree(tokens);
    iron_diaglist_free(&diags);
    free(source);
    iron_stdlib_prelude_release();
    return types;
}

static int build_program(const char *source_path, const char *output_path,
                         IronBuildOpts opts) {
    if (opts.simd_mode && strcmp(opts.simd_mode, "dispatch") &&
        strcmp(opts.simd_mode, "off") && strcmp(opts.simd_mode, "baseline")) {
        fprintf(stderr, "error: invalid SIMD mode '%s' (choose dispatch, baseline, or off)\n", opts.simd_mode);
        return 1;
    }
    if (!read_tasks_mode(opts)) return 1;
#ifdef _WIN32
    char clang_cl_cpu[64];
#endif
    if (opts.target_cpu) {
        bool cross = opts.target == IRON_TARGET_CROSS;
        const IronCrossTarget *t = cross ? opts.cross_target : iron_target_lookup(iron_toolchain_host());
        opts.cpu_flag = opts.target == IRON_TARGET_WEB
                      ? (!strcmp(opts.target_cpu, "simd128") ? "-msimd128" : NULL)
                      : iron_target_cpu_flag(t, opts.target_cpu, cross);
        if (!opts.cpu_flag) {
            fprintf(stderr, "error: target CPU '%s' is unavailable for %s\n", opts.target_cpu,
                    opts.target == IRON_TARGET_WEB ? "web" : t ? t->name : "this host");
            return 1;
        }
#ifdef _WIN32
        if (opts.target == IRON_TARGET_NATIVE) {
            snprintf(clang_cl_cpu, sizeof(clang_cl_cpu), "/clang:%s", opts.cpu_flag);
            opts.clang_cl_cpu_flag = clang_cl_cpu;
        }
#endif
    }
    bool manifest = opts.manifest || opts.manifest_check;
    if (manifest && opts.target == IRON_TARGET_WEB) {
        fprintf(stderr, "error: a build manifest is not available for the web target yet\n");
        return 1;
    }
    /* Phase 6: on --target=web run the Phase 2 preflight (find_emcc + banner +
     * config validation + drift warning) BEFORE the main pipeline. The preflight
     * was previously a full stub that returned 0 without compiling. Now it's a
     * real gate: if it fails, iron_build() returns early. If it passes, we fall
     * through to the native pipeline which — after Phase 6 plan 02 — dispatches
     * to emit_web_module() at step 12. Phase 7 will replace the final invoke_clang
     * call (step 13) with emcc orchestration; for now --target=web still fails at
     * that boundary, which is expected scope for Phase 6. */
    if (opts.target == IRON_TARGET_WEB) {
        int pre_rc = iron_build_web(source_path, output_path, opts);
        if (pre_rc != 0) return pre_rc;
        /* fall through — the pipeline runs for both targets */
    }

    /* Resolve runtime lib/src base directory once for this build */
    char *base_dir = get_iron_lib_dir();
    if (!base_dir) return 1;

    /* 1. Read source file */
    long src_size = 0;
    char *source = read_file(source_path, &src_size);
    if (!source) { free(base_dir); return 1; }
    if (manifest)
        iron_build_manifest_begin(source, source_path, iron_file_markers_packed_source());
    size_t original_len = strlen(source);

    /* 1c–1g. Detect stdlib imports and prepend .iron wrappers.
     * Use a temporary arena for the token-level import detection so the
     * lexer allocations do not linger until full compilation. */
    Iron_Arena detect_arena = iron_arena_create(32 * 1024);

    /* Phase 93 VIS-03 stdlib carve-out: total lines added to the prefix by
     * all stdlib prepends. Each prepend block updates this. The resolver
     * uses (stdlib_prepended_lines + 1) as the line where user source
     * begins; decls below that line are stdlib (implicitly pub). */
    int stdlib_prepended_lines = 0;

    /* Phase 94 LIB-03 polyfill-duplication fix: when emitting a static archive
     * (`type = "lib"` -> `--emit-archive`), skip the stdlib auto-prepend region.
     * Reason: list.iron (Array.map/filter/reduce/forEach/sum), string.iron,
     * int.iron, float.iron each emit C function definitions that — when
     * inlined into BOTH the lib's archive .o AND every consumer's .o — collide
     * at link time with `duplicate symbol` errors. The consumer's own build
     * already prepends the same polyfills, so the lib doesn't need to ship
     * them inside the archive.
     *
     * v3.2 limitation: a lib whose own pub source references stdlib symbols
     * (e.g. uses Array.map internally) will not link correctly inside the
     * archive. The locked Phase 94 fixture (pub func hello / pub func greet
     * with String interpolation) doesn't hit this; richer lib code will
     * surface in Phase 96+ alongside the broader STR-01 / Array generics work
     * and a dedicated weak-linkage / hidden-visibility revisit per Plan
     * 94-02's deferred architectural note. */
    PreludeType *prelude_types = NULL;
    if (!opts.emit_archive) {

    /* 2026-07 diagnostics remediation: seat the user-file line-mapping marker
     * directly above the user's source BEFORE any stdlib prepend, so the
     * lexer resets to the user's own filename + 1-based line numbers where
     * user code resumes. When the marker cannot be placed (whitespace in the
     * path / OOM), line_markers stays false and every prepend below falls
     * back to the legacy marker-less bytes — never a half-marked buffer. */
    bool line_markers = prepend_user_line_marker(
        &source, source_path, iron_file_markers_packed_source()) == 1;
    if (line_markers) stdlib_prepended_lines += 1;
    iron_ml_pruned_reset();

    /* 1c. Detect "import raylib" in source and prepend raylib.iron */
    if (iron_detect_import(source, source_path, "raylib", &detect_arena)) {
        opts.use_raylib = true;
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/raylib.iron",
                                line_markers);
    }

    /* 1d. Detect "import math" and prepend math.iron */
    if (iron_detect_import(source, source_path, "math", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/math.iron",
                                line_markers);
    }

    /* 1e. Detect "import io" and prepend io.iron; csv.iron reads a
     * MappedFile, so `import csv` seats it too. */
    bool imports_csv = iron_detect_import(source, source_path, "csv", &detect_arena);
    if (imports_csv || iron_detect_import(source, source_path, "io", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/io.iron",
                                line_markers);
    }

    /* 1f. Detect "import time" and prepend time.iron */
    if (iron_detect_import(source, source_path, "time", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/time.iron",
                                line_markers);
        /* The time zones Zone.named knows: a generated table
         * (scripts/gen_tzdata.py) that time.iron reads. */
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/time_zones.iron",
                                line_markers);
    }

    /* 1f2. Detect "import hint" and prepend hint.iron */
    if (iron_detect_import(source, source_path, "hint", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/hint.iron",
                                line_markers);
    }

    /* Detect "import atomic" and prepend atomic.iron (AtomicInt, AtomicBool). */
    /* regex_engine.iron names AtomicInt. */
    if (iron_detect_import(source, source_path, "atomic", &detect_arena) ||
        iron_detect_import(source, source_path, "regex", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/atomic.iron",
                                line_markers);
    }

    /* Detect "import os" and prepend os.iron (OS.env / env_or / has_env). */
    if (iron_detect_import(source, source_path, "os", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/os.iron",
                                line_markers);
    }

    /* 1g. Detect "import log" and prepend log.iron */
    if (iron_detect_import(source, source_path, "log", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/log.iron",
                                line_markers);
    }

    /* 1h. Phase 59 02: detect "import net" and prepend net.iron */
    /* websocket.iron names NetError (WebSocketError.Connect), so importing
     * websocket seats net.iron too, exactly once. */
    bool imports_websocket = iron_detect_import(
        source, source_path, "websocket", &detect_arena);
    if (iron_detect_import(source, source_path, "net", &detect_arena) || imports_websocket) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/net.iron",
                                line_markers);
    }

    /* WebSocket shares HTTP upgrade models, so importing either module seats
     * http.iron exactly once. crypto needs libcrypto, which comes with the
     * same OpenSSL link (and, in a runtime bundle, the same libiron_tls). */
    bool imports_http = iron_detect_import(source, source_path, "http", &detect_arena);
    bool imports_crypto = iron_detect_import(source, source_path, "crypto", &detect_arena);
    if (imports_http || imports_websocket || imports_crypto) {
        opts.wants_tls = true;
#ifdef IRON_CLI_HAVE_OPENSSL
        opts.use_tls = true;
#else
        opts.use_tls = false;
#endif
    }
    bool imports_mysql = iron_detect_import(source, source_path, "mysql", &detect_arena);
    if (imports_http || imports_websocket || imports_mysql) {
        /* TlsError (see stdlib_prepend.c). */
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/tls.iron",
                                line_markers);
    }
    if (imports_http || imports_websocket) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/http.iron",
                                line_markers);
    }

    /* Hex and Base64 codecs (no dependencies). */
    if (iron_detect_import(source, source_path, "encoding", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/encoding.iron",
                                line_markers);
    }
    if (imports_crypto) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/crypto.iron",
                                line_markers);
    }

    /* WebSocket uses the HTTP upgrade models and verified TLS for wss://. */
    if (imports_websocket) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/websocket.iron",
                                line_markers);
    }

    /* `import json` prepends json.iron and links iron_json.c. */
    s_imports_json = iron_detect_import(source, source_path, "json", &detect_arena);
    if (s_imports_json) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/json.iron",
                                line_markers);
    }

    /* MySQL client: native protocol over TCP with TLS and the hashing its
     * authentication needs from libcrypto, so it links OpenSSL like http. */
    if (imports_mysql) {
        opts.use_mysql = true;
        opts.wants_tls = true;
#ifdef IRON_CLI_HAVE_OPENSSL
        opts.use_tls = true;
#else
        opts.use_tls = false;
#endif
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/mysql.iron",
                                line_markers);
    }

    /* `import ml` prepends ml.iron, compiles iron_ml.c and links the
     * backend package (ml_backend.h), which is looked up below. */
    if (iron_detect_import(source, source_path, "ml", &detect_arena)) {
        opts.use_ml = true;
        if (s_virtual_tasks) {
            /* libtorch keeps the gradient mode and the like for each OS
             * thread, and a task would leave them behind. */
            fprintf(stderr, "error: a program that imports ml cannot be built with IRON_TASKS=virtual yet\n");
            return 1;
        }
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/ml.iron",
                                line_markers);
        /* The generated operators (src/ml/gen/ml_ops.py) the program
         * can reach. */
        stdlib_prepended_lines += prepend_ml_ops(&source, base_dir, line_markers);
    }

    /* 1i. Phase 59 05: detect "import url" and prepend url.iron.
     * url.iron is pure Iron (per URL-07) — no C module, no link deps.
     * It depends on String primitives which the unconditional string.iron
     * prepend below already supplies. */
    if (iron_detect_import(source, source_path, "url", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/url.iron",
                                line_markers);
    }

    /* decimal.iron is pure Iron (#1900): Decimal is a library object with
     * no C module and no link dependency. */
    if (iron_detect_import(source, source_path, "decimal", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/decimal.iron",
                                line_markers);
    }

    /* binary.iron is pure Iron (#3267), with no C module. */
    if (iron_detect_import(source, source_path, "binary", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/binary.iron",
                                line_markers);
    }

    /* csv.iron is pure Iron (#3377), with no C module. */
    if (imports_csv) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/csv.iron",
                                line_markers);
    }

    /* `import compress` prepends compress.iron and links iron_compress.c
     * with the vendored zstd, lz4 and zlib (#2694). The libraries build
     * with Emscripten, but the module has never been run there, so it is
     * not offered for the web target yet. */
    bool imports_image = iron_detect_import(source, source_path, "image", &detect_arena);
    s_imports_compress = imports_image || iron_detect_import(source, source_path, "compress", &detect_arena);
    if (s_imports_compress) {
        if (imports_image && opts.target == IRON_TARGET_WEB) {
            fprintf(stderr, "error: the image module is not available for the web target\n");
            iron_arena_free(&detect_arena);
            free(source);
            free(base_dir);
            return 1;
        }
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/compress.iron",
                                line_markers);
    }

    /* `import image` prepends its files, which are pure Iron (#3374), over
     * the deflate of compress.iron. */
    if (imports_image) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/image.iron",
                                line_markers);
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/image_png.iron",
                                line_markers);
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/image_jpeg.iron",
                                line_markers);
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/image_webp.iron",
                                line_markers);
    }

    /* sqlite.iron and sqlite_sql.iron are pure Iron (#3381), with no C module. */
    if (iron_detect_import(source, source_path, "sqlite", &detect_arena)) {
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/sqlite.iron",
                                line_markers);
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/sqlite_sql.iron",
                                line_markers);
    }

    /* `import regex` prepends regex.iron (#3291) and its engine (#3396). */
    if (iron_detect_import(source, source_path, "regex", &detect_arena)) {
        static const char *const files[] = {
            "stdlib/regex_unicode.iron", "stdlib/regex_parse.iron", "stdlib/regex_program.iron",
            "stdlib/regex_search.iron", "stdlib/regex_engine.iron", "stdlib/regex.iron",
        };
        for (size_t i = 0; i < sizeof files / sizeof *files; i++)
            stdlib_prepended_lines +=
                prepend_marked_file(&source, base_dir, files[i], line_markers);
    }

    /* `import testing` prepends testing.iron and links iron_testing.c
     * (#3262). */
    s_imports_testing = iron_detect_import(source, source_path, "testing", &detect_arena);
    if (s_imports_testing)
        stdlib_prepended_lines +=
            prepend_marked_file(&source, base_dir, "stdlib/testing.iron",
                                line_markers);

    iron_arena_free(&detect_arena);

    /* 1i. Always prepend string.iron — String methods are available on every
     * String variable without an explicit import statement. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/string.iron",
                            line_markers);

    /* String.to_float and to_float_or, in Iron (#3395). Mirror of
     * stdlib_prepend.c. */
    size_t float_len_before = strlen(source);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/float_text.iron",
                            line_markers);
    size_t float_tail = strlen(source);
    size_t float_len = float_tail - float_len_before;

    /* Result[T, E] and the functions behind its methods are part of the
     * prelude (#1868). Mirror of stdlib_prepend.c. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/result.iron",
                            line_markers);

    /* 1i. Always prepend list.iron — Collection methods (map, filter, reduce,
     * forEach, sum) are available on every array variable without an explicit
     * import statement. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/list.iron",
                            line_markers);

    /* 1j. Phase 78 FMT: always prepend int.iron — Int.to_string / Int32.to_string
     * are available on every Int / Int32 variable without an explicit import. */
    size_t int_len_before = strlen(source);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/int.iron",
                            line_markers);
    /* Where int.iron stands, counted from the end of the source: the
     * files below are prepended above it. */
    size_t int_tail = strlen(source);
    size_t int_len = int_tail - int_len_before;

    /* 1k. Phase 78 FMT: always prepend float.iron — Float.to_string is available
     * on every Float variable without an explicit import. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/float.iron",
                            line_markers);

    /* 1l. Phase 25 STDLIB-05: always prepend box.iron — Box[T] is available
     * on any source file that uses Box.new / Box.unwrap / Box.free /
     * Box.null / Box.is_null without an explicit import. Mirror of check.c
     * arm (Phase 25 Anti-Pattern: prepending ONLY in build.c misses the
     * check.c path; prepending ONLY in check.c misses the build path). */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/box.iron",
                            line_markers);

    /* 1m. Phase 28 STDLIB-06 (Plan 28-03): always prepend arena.iron — Arena /
     * ArenaSave + Arena.new / new_threadsafe / with_capacity / save / restore /
     * reset / used / capacity are available on any source file that uses an
     * arena without an explicit import. Mirror of check.c arm (Pitfall 4:
     * prepending ONLY in build.c misses the check.c / iron_analyze_buffer
     * CORE-22 LSP path; prepending ONLY in check.c misses the build path). */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/arena.iron",
                            line_markers);

    /* 1n. Phase 33 OQ-01 (Plan 33-02): always prepend hashable.iron — the
     * Hashable constraint interface must resolve as IRON_SYM_INTERFACE BEFORE
     * any Map/Set instantiation is checked, else the K: Hashable bound silently
     * passes (type_satisfies_constraint returns true for an unresolved
     * constraint). Ordered before map.iron/set.iron below. Mirror of check.c
     * arm. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/hashable.iron",
                            line_markers);

    /* 1o/1p. Phase 33 STDLIB-03/04 (Plan 33-02): always prepend map.iron +
     * set.iron — Map[K: Hashable, V] / Set[T: Hashable] declare the generic
     * bound so the OQ-01 constraint check fires at user instantiation sites.
     * MUST come after hashable.iron above (the Hashable interface must resolve
     * first). Mirror of check.c arm. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/map.iron", line_markers);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/set.iron", line_markers);

    /* 1q. Phase 33 STDLIB-07/08/09 (Plan 33-05): always prepend the nocopy
     * resource types — Mutex[T] / RWLock[T] / Channel[T] / FileHandle. Each is
     * a nocopy object surface; the C backing is synthesized by emit_ensure_* in
     * emit_helpers.c and the by-name dispatch in typecheck.c recognizes
     * Mutex.new / m.lock / Channel.new / FileHandle.open / etc. Mirror of
     * check.c arm. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/mutex.iron", line_markers);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/rwlock.iron", line_markers);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/channel.iron", line_markers);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/concurrency.iron", line_markers);
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/filehandle.iron", line_markers);

    /* Ptr.of declaration and borrow summary. */
    stdlib_prepended_lines +=
        prepend_marked_file(&source, base_dir, "stdlib/ptr.iron",
                            line_markers);

    /* The checked integer conversions of int.iron that nothing calls are
     * removed now that the whole prelude is known (analyzer/int_convert.h). */
    if (int_len > 0) {
        size_t total = strlen(source);
        char *seg = source + (total - int_tail);
        const char *roots[2] = { source, seg + int_len };
        size_t root_lens[2] = { (size_t)(seg - source), int_tail - int_len };
        size_t kept = iron_int_convert_prune(seg, int_len, roots, root_lens, 2);
        if (kept < int_len) memmove(seg + kept, seg + int_len, int_tail - int_len + 1);
    }
    /* The same for float_text.iron, for a program that reads no Float from
     * a text. */
    if (float_len > 0) {
        char *seg = source + (strlen(source) - float_tail);
        const char *roots[2] = { source, seg + float_len };
        size_t root_lens[2] = { (size_t)(seg - source), float_tail - float_len };
        size_t kept = iron_float_text_prune(seg, float_len, roots, root_lens, 2);
        if (kept < float_len) memmove(seg + kept, seg + float_len, float_tail - float_len + 1);
    }

    } else {
        prelude_types = archive_prelude_types(base_dir, &detect_arena);
        if (!prelude_types) {
            fprintf(stderr, "error: cannot parse the standard library prelude for this archive\n");
            iron_arena_free(&detect_arena);
            free(source);
            free(base_dir);
            return 1;
        }
        /* Task[T] and Pool are compiler-recognized, but their owning value
         * layouts live in the concurrency prelude. This conservative check
         * also picks up uses inside interpolations and packed package sources. */
        if (strstr(source, "spawn") || strstr(source, "Task") || strstr(source, "Pool")) {
            bool line_markers = prepend_user_line_marker(
                &source, source_path, iron_file_markers_packed_source()) == 1;
            if (line_markers) stdlib_prepended_lines++;
            stdlib_prepended_lines += prepend_marked_file(
                &source, base_dir, "stdlib/concurrency.iron", line_markers);
        }
        iron_arena_free(&detect_arena);
    }

    /* A program that imports ml links the backend package, which is
     * installed here when it is missing (ml_backend.h). */
    if (opts.use_ml) {
        int ml_rc = 0;
        if (opts.target != IRON_TARGET_NATIVE) {
            fprintf(stderr, "error: the ml module builds only for this host for now: there is no "
                            "ml backend for --target=%s\n",
                    opts.target == IRON_TARGET_WEB ? "web" :
                    opts.cross_target ? opts.cross_target->name : "?");
            ml_rc = 1;
        } else {
#ifdef _WIN32
            fprintf(stderr, "error: the ml module has no backend for Windows yet (the first targets "
                            "are linux-x86_64 and macos-arm64)\n");
            ml_rc = 1;
#else
            if (iron_ml_backend_find(base_dir, &s_ml_backend) != 0) ml_rc = 1;
            else if (opts.verbose)
                fprintf(stderr, "note: ml backend %s (LibTorch %s)\n", s_ml_backend.root,
                        s_ml_backend.libtorch);
#endif
        }
        if (ml_rc) {
            shfree(prelude_types);
            free(source);
            free(base_dir);
            return 1;
        }
    }

    /* 2. Set up arena and diagnostics */
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags = iron_diaglist_create();
    /* The prelude stands above the source as read, which is still the end of
     * the text. */
    IronRecheck recheck = { source_path, source + strlen(source) - original_len, original_len,
                            iron_file_markers_packed_source(), base_dir,
                            opts.strict_v3 ? IRON_ANALYSIS_MODE_CLI : IRON_ANALYSIS_MODE_CLI_LENIENT,
                            opts.target };
    IronDiagReport report = { .diags = &diags, .source = source, .recheck = &recheck };

    /* 3. Lex */
    Iron_Lexer lexer = iron_lexer_create(source, source_path, &arena, &diags);
    /* Everything above the user's source is the prelude written above: its
     * file markers are honored, a `@file:` comment in the user's source is
     * not (see diagnostics.h). */
    iron_lexer_set_user_start_line(&lexer, (uint32_t)stdlib_prepended_lines + 1);
    iron_diag_set_user_start_line((uint32_t)stdlib_prepended_lines + 1);
    Iron_Token *tokens = iron_lex_all(&lexer);

    if (diags.error_count > 0) {
        iron_diag_report(&report);
        shfree(prelude_types);
        arrfree(tokens);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 4. Parse */
    int token_count = (int)arrlen(tokens);
    Iron_Parser parser = iron_parser_create(tokens, token_count,
                                            source, source_path,
                                            &arena, &diags);
    /* Phase 88: propagate --strict-v3 gate to parser */
    parser.v3_strict_mode = opts.strict_v3;
    /* Phase 93 VIS-03 stdlib carve-out: tell the parser where the user's
     * source begins. Decls below this line in the combined source are stdlib
     * (prepended above); the resolver treats them as implicitly pub regardless
     * of whether they carry an explicit `pub` modifier. When no stdlib was
     * prepended, stdlib_prepended_lines == 0 and user_source_start_line == 1
     * (every real source line is at line >= 1, so the gate is inert). */
    parser.user_source_start_line = stdlib_prepended_lines + 1;
    /* Fixed-size arrays are checked as [T; N] and compiled as the bounded
     * vector [T; <=N] (types.h); record the types the checker creates. */
    iron_type_track_fixed_arrays();
    Iron_Node *ast = iron_parse(&parser);
    if (ast) {
        Iron_Program *program = (Iron_Program *)ast;
        if (opts.emit_archive && !diags.error_count)
            iron_check_library_signatures(program, &arena, &diags);
        program->simd_off = opts.simd_mode && !strcmp(opts.simd_mode, "off");
        program->target_cpu = opts.target_cpu;
        if (opts.target == IRON_TARGET_WEB) {
            program->target_os = "web";
            program->target_arch = "wasm32";
        } else if (opts.cross_target) {
            const IronCrossTarget *t = opts.cross_target;
            program->target_arch = t->arch;
            program->target_os = t->os == IRON_OS_MACOS ? "macos" : t->os == IRON_OS_WINDOWS ? "windows" : "linux";
        }
    }
    arrfree(tokens);
    if (prelude_types && ast) {
        Iron_Program *program = (Iron_Program *)ast;
        for (int i = 0; i < program->decl_count; i++) {
            Iron_Node *decl = program->decls[i];
            const char *name = declared_type_name(decl);
            if (!name || !shget(prelude_types, name) ||
                iron_stdlib_origin_classify(decl->span.filename) == 1) continue;
            char msg[256], help[256];
            snprintf(msg, sizeof(msg), "duplicate type declaration '%s'", name);
            snprintf(help, sizeof(help), "the standard library already declares '%s'; rename this one", name);
            iron_diag_emit(&diags, &arena, IRON_DIAG_ERROR, IRON_ERR_DUPLICATE_DECL,
                           decl->span, msg, help);
        }
    }
    shfree(prelude_types);

    /* An archive needs its initializer, not a second program entry
     * point (#1757). Check the written declaration before analysis drops
     * unused generic templates. An extern declares no body here. */
    if (ast && opts.emit_archive) {
        Iron_FuncDecl *entry = program_main((Iron_Program *)ast);
        if (entry && !entry->is_extern)
            iron_diag_emit(&diags, &arena, IRON_DIAG_ERROR, IRON_ERR_TYPE_MISMATCH,
                           entry->span, "a library cannot define `func main`",
                           "move `main` to a program that uses the library, or rename the function");
    }

    /* HARD-03 WR-01: do NOT short-circuit on parse errors.
     * Previously the CLI build path bailed here, diverging from `iron check`
     * which routes through iron_analyze_buffer (which does NOT short-circuit).
     * That divergence produced different diagnostic sets for the same
     * malformed input across `ironc build` and `ironc check`.
     * The has-errors gate at the analyze site below still prevents codegen. */

    /* Dropping run-time checks (#1133) is for release builds only: a test,
     * debug or unoptimized build keeps every check, so that a checker
     * mistake still shows up as an abort there, and a library keeps them
     * because its callers are compiled in another build. The function
     * conditions must be computed in this build, so the stored borrow
     * results are not read. */
    const char *elide_off = !opts.elide_checks   ? "elide_checks is off"
                            : !opts.release      ? "not a release build (--release)"
                            : opts.test_mode     ? "a test build keeps every check"
                            : opts.debug_info || opts.debug_build
                                                 ? "a debug build keeps every check"
                            : opts.no_optimize   ? "an unoptimized build keeps every check"
                            : opts.emit_archive  ? "a library keeps every check: its callers are "
                                                   "compiled in another build"
                                                 : NULL;
    if (!elide_off) iron_borrow_cache_config_disable();

    bool check_overflow = g_check_overflow_set ? g_check_overflow
                                               : opts.debug_info && !opts.release;
    iron_comptime_set_check_overflow(check_overflow);
    iron_hir_to_lir_set_check_overflow(check_overflow);

    /* 5. Analyze */
    /* Derive source directory for comptime read_file() resolution */
    char *src_path_copy = strdup(source_path);
    const char *src_file_dir = src_path_copy ? dirname(src_path_copy) : NULL;
    /* HARD-01 NOTE: iron_build uses iron_analyze directly because it needs the
     * source_file_dir / source_text / force_comptime / target parameters for
     * comptime cache + read_file + web-target dispatch. The Plan 01 stub for
     * iron_analyze_buffer does not yet forward those parameters; parity of
     * the LSP surface is covered by `iron check` routing through
     * iron_analyze_buffer instead. Plans 02-05 may widen the buffer entry
     * point; for now iron_build stays on the legacy call. */
    Iron_AnalyzeResult analysis = iron_analyze((Iron_Program *)ast, &arena,
                                               &diags,
                                               src_file_dir,
                                               source,
                                               (size_t)src_size,
                                               opts.force_comptime,
                                               opts.target);
    free(src_path_copy);
    if (opts.emit_archive && !diags.error_count && !analysis.has_errors)
        iron_check_library_globals((Iron_Program *)ast, &arena, &diags);
    /* What a library and its consumer both lay out follows from the
     * declarations, not from what this build's code does (#1684). */
    iron_iface_fix_library_abi(&analysis.iface_registry, opts.emit_archive);
    report.program = (Iron_Program *)ast;
    report.borrow = analysis.borrow;

    if (diags.error_count > 0 || analysis.has_errors) {
        iron_diag_report(&report);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* A program starts at main (manual 5.1). A test build supplies its own. */
    if (!opts.emit_archive && !opts.test_mode && !opts.emit_c &&
        !program_main((Iron_Program *)ast)) {
        fprintf(stderr, "error: %s has no `func main()`: a program starts at main\n"
                        "  = help: add `func main() { ... }`, or build a library package\n",
                source_path ? source_path : "the program");
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 5b. `test "name" { ... }` functions were checked with the rest; a test
     * build keeps them (in order, for the test main), any other drops them. */
    const char **test_names = NULL, **test_funcs = NULL;
    const Iron_Node **test_decls = NULL;
    {
        Iron_Program *prog = (Iron_Program *)ast;
        int w = 0;
        for (int i = 0; i < prog->decl_count; i++) {
            Iron_Node *d = prog->decls[i];
            if (d && d->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)d)->is_test) {
                if (!opts.test_mode) continue;
                arrput(test_names, ((Iron_FuncDecl *)d)->test_name);
                arrput(test_funcs, ((Iron_FuncDecl *)d)->name);
                arrput(test_decls, d);
            }
            prog->decls[w++] = d;
        }
        prog->decl_count = w;
    }

    /* 5a. Verbose: print capture analysis summary */
    if (opts.verbose) {
        fprintf(stderr, "=== Capture Analysis ===\n");
        iron_capture_verbose_report((Iron_Program *)ast, &arena);
        fprintf(stderr, "=== End Capture Analysis ===\n\n");
    }

    /* 6. Lower AST to HIR (module creates its own internal arena). From
     * here on a fixed-size array is its bounded-vector representation. */
    iron_type_fixed_arrays_as_bounded();
    /* A library archive defines the initialization its stub declares,
     * named after the package as the stub names it (#1612). */
    char library_package[256];
    library_package[0] = '\0';
    if (opts.emit_archive) {
        if (opts.pkg_name) {
            snprintf(library_package, sizeof(library_package), "%s", opts.pkg_name);
        } else {
            char *derived = output_path ? NULL : derive_output_name(source_path);
            archive_base_name(output_path ? output_path : derived ? derived : "",
                              library_package, sizeof(library_package));
            free(derived);
        }
    }
    /* Plan the stub once, before lowering: the globals it declares for
     * its generic bodies must be defined in the archive (#1614). Publish
     * the text only if code generation succeeds. */
    Iron_LibraryStub stub = {0};
    if (opts.emit_archive) {
        Iron_StubBorrow writer = iron_borrow_stub_writer(analysis.borrow, (const Iron_Program *)ast);
        if (!iron_prepare_library_stub((Iron_Program *)ast, &arena, &stub, library_package,
                                       opts.pkg_version ? opts.pkg_version : "0.0.0",
                                       analysis.borrow ? &writer : NULL)) {
            fprintf(stderr, "error: cannot prepare the library stub\n");
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return 1;
        }
    }
    iron_hir_lower_set_archive(opts.emit_archive ? library_package : NULL, stub.private_globals);
    arrfree(stub.private_globals);
    /* (read by the lowering already: iron_lir_prune_round_holds) */
    iron_lir_set_archive_abi(opts.emit_archive);
    IronHIR_Module *hir_module = iron_hir_lower((Iron_Program *)ast,
                                               analysis.global_scope,
                                               NULL, &diags);
    iron_hir_lower_set_archive(NULL, NULL);
    if (!hir_module || diags.error_count > 0) {
        iron_diag_report(&report);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 6a. Verbose: print HIR */
    if (opts.verbose) {
        char *hir_text = iron_hir_print(hir_module);
        if (hir_text) {
            fprintf(stdout, "=== Generated HIR ===\n%s\n=== End HIR ===\n\n", hir_text);
            free(hir_text);
        }
    }

    /* 6b. Lower HIR to LIR */
    Iron_Arena ir_arena = iron_arena_create(1024 * 1024);
    /* --debug: set before lowering too, which names more bindings then. */
    iron_lir_emit_set_line_directives(opts.target != IRON_TARGET_WEB && opts.debug_info &&
                                      !opts.release);
    /* A copy made to keep an argument the caller was about to drop is a
     * move (#2034): with the other optimizations, and left out like them
     * (IRON_LIR_SKIP=keepmove). IRON_KEEP_MOVE_REPORT=1 lists the calls,
     * =2 also the copies and calls left as they are, with the reason. */
    {
        const char *skip = getenv("IRON_LIR_SKIP");
        const char *rep = getenv("IRON_KEEP_MOVE_REPORT");
        bool skipped = skip && (strstr(skip, "keepmove") || strstr(skip, "all"));
        bool report = rep && *rep && strcmp(rep, "0") != 0;
        iron_hir_to_lir_set_keep_move(!opts.no_optimize && !opts.debug_info && !skipped,
                                      report ? stderr : NULL, report && strcmp(rep, "2") == 0);
    }
    IronLIR_Module *ir_module = iron_hir_to_lir(hir_module, (Iron_Program *)ast,
                                               analysis.global_scope,
                                               &ir_arena, &diags);

    if (ir_module) {
        ir_module->test_mode  = opts.test_mode;
        ir_module->test_names = test_names;
        ir_module->test_funcs = test_funcs;
        ir_module->test_count = (int)arrlen(test_names);
    }

    if (!ir_module || diags.error_count > 0) {
        iron_diag_report(&report);
        iron_diaglist_free(&diags);
        iron_lir_module_destroy(ir_module);
        arrfree(test_decls);
        arrfree(test_names);
        arrfree(test_funcs);
        iron_hir_module_destroy(hir_module);
        iron_arena_free(&ir_arena);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 7. Verbose: print IR (before phi elimination) */
    if (opts.verbose) {
        char *ir_text = iron_lir_print(ir_module, true);
        if (ir_text) {
            fprintf(stdout, "=== Generated IR ===\n%s\n=== End IR ===\n\n", ir_text);
            free(ir_text);
        }
    }

    /* W0618: `//iron:fusible` on a function that cannot be fused. Checked
     * before optimization so the answer is the same in every build mode. */
    iron_lir_check_fusible_hints(ir_module, &diags, &arena);

    /* 7a'. Drop the functions nothing can call (#1123): every function of
     * the prelude and the imported modules was otherwise optimized, emitted
     * and compiled by clang. */
    {
        IronLIR_ReachOptions reach = { .archive = opts.emit_archive,
                                       .ifaces = &analysis.iface_registry };
        int pruned = iron_lir_prune_unreachable(ir_module, &reach);
        if (opts.verbose)
            fprintf(stderr, "note: %d unreachable functions not emitted\n", pruned);
        iron_lir_keep_used_implementors(ir_module, &analysis.iface_registry);
    }

    /* 7a''. The frame loop of a web build becomes a function the browser
     * calls. Before the optimizer, which then sees that the locals of the
     * loop live between two calls. */
    iron_lir_web_main_loop_split(ir_module, &arena, &diags, opts.target);
    if (diags.error_count > 0) {
        iron_diag_report(&report);
        iron_diaglist_free(&diags);
        iron_lir_module_destroy(ir_module);
        iron_arena_free(&ir_arena);
        iron_hir_module_destroy(hir_module);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 7a. IR optimization passes */
    IronLIR_OptimizeInfo optimize_info;
    /* --debug keeps every function and binding where the source has it. */
    bool no_optimize = opts.no_optimize || opts.debug_info;
    iron_lir_set_function_inlining(!(opts.debug_info && !opts.release));
    iron_lir_set_lock_ranks(!opts.release);
    iron_lir_set_archive_abi(opts.emit_archive);
    if (!elide_off)
        iron_lir_set_verified_elision(true, analysis.borrow, opts.report_elided ? stderr : NULL);
    else if (opts.report_elided)
        fprintf(stderr, "note: --report-elided: no check dropped: %s\n", elide_off);
    iron_lir_optimize(ir_module, &optimize_info, &arena,
                     opts.dump_ir_passes, no_optimize,
                     /*elision_enabled=*/ !no_optimize && !opts.debug_build);
    if (opts.report_bounds_checks)
        iron_lir_report_bounds_checks(ir_module, stderr, false);

    /* 7c. Drop the types nothing emitted uses (#1287): their structs and
     * helpers, and the tags and literals numbered among them. */
    {
        int unused = iron_lir_prune_unused_types(ir_module, &analysis.iface_registry);
        if (opts.verbose)
            fprintf(stderr, "note: %d unused types not emitted\n", unused);
    }

    /* 8. Emit C from IR — dispatch by target.
     *   --target=web    -> emit_web_module (src/lir/emit_web.c, Phase 6 plan 02)
     *   --target=native -> iron_lir_emit_c (src/lir/emit_c.c, the canonical native emitter)
     * Both emitters return an arena-allocated const char * with identical error
     * semantics. The web emitter prepends #include <emscripten/emscripten.h>
     * and gives the browser the function iron_lir_web_main_loop_split made of
     * the frame loop. */
    const char *c_src;
    if (opts.target == IRON_TARGET_WEB) {
        c_src = emit_web_module(ir_module, &arena, &diags, &optimize_info,
                                &analysis.iface_registry,
                                opts.warn_fusion_break,
                                opts.report_compression);
    } else {
        iron_lir_emit_set_line_directives(opts.debug_info && !opts.release);
        iron_lir_emit_set_virtual_tasks(s_virtual_tasks);
        iron_lir_emit_set_count_allocations(opts.count_allocations);
        reserve_runtime_symbols();
        iron_lir_emit_set_library_package(opts.emit_archive ? library_package : NULL);
        c_src = iron_lir_emit_c(ir_module, &arena, &diags, &optimize_info,
                                &analysis.iface_registry,
                                opts.warn_fusion_break,
                                opts.report_compression);
        iron_lir_emit_set_library_package(NULL);
    }

    iron_lir_module_destroy(ir_module);
    iron_arena_free(&ir_arena);

    /* The borrow audit's stamp table (cli/borrow_audit.h): read only when a
     * run-time check stops the program. Never in a release build. */
    if (c_src && opts.target != IRON_TARGET_WEB && !opts.release && !opts.emit_archive &&
        iron_borrow_audit_requested(opts.borrow_audit || opts.test_mode)) {
        char *table = iron_borrow_audit_table(analysis.borrow,
                                              (const struct Iron_Node *const *)test_decls,
                                              (int)arrlen(test_decls));
        if (table) {
            size_t n = strlen(c_src), m = strlen(table);
            char *joined = iron_arena_alloc(&arena, n + m + 1, 1);
            if (!joined) iron_oom_abort("borrow audit table");
            memcpy(joined, c_src, n);
            memcpy(joined + n, table, m + 1);
            c_src = joined;
            free(table);
        }
    }
    arrfree(test_decls);
    arrfree(test_names);
    arrfree(test_funcs);

    /* Free HIR — types referenced by LIR are now fully emitted */
    iron_hir_module_destroy(hir_module);

    if (!c_src || diags.error_count > 0) {
        iron_diag_report(&report);
        iron_diaglist_free(&diags);
        iron_lir_optimize_info_free(&optimize_info);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* --warnings-as-errors: every pass that warns has run; nothing is
     * compiled or written for a program that has a warning. */
    if (diags.warning_count > 0 && g_warnings_as_errors) {
        iron_diag_report(&report);
        if (iron_warnings_as_errors_count(&diags) > 0) {
            iron_diaglist_free(&diags);
            iron_lir_optimize_info_free(&optimize_info);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return 1;
        }
        /* Only the standard library warned: they were printed; go on
         * without printing them a second time. */
        iron_diaglist_truncate(&diags, 0);
    }

    iron_lir_optimize_info_free(&optimize_info);

    if (opts.simd_mode && strcmp(opts.simd_mode, "dispatch") != 0) {
        const char *prefix = !strcmp(opts.simd_mode, "off")
            ? "#define IRON_SIMD_SCALAR 1\n#define IRON_SIMD_BASELINE 1\n"
            : "#define IRON_SIMD_BASELINE 1\n";
        size_t n = strlen(prefix), body = strlen(c_src);
        char *configured = iron_arena_alloc(&arena, n + body + 1, 1);
        if (!configured) iron_oom_abort("SIMD build options");
        memcpy(configured, prefix, n);
        memcpy(configured + n, c_src, body + 1);
        c_src = configured;
    }

    /* The build manifest (build_manifest.h): everything that goes into the
     * program is known now. */
    if (manifest) {
        IronBuildOpts probe = opts;
        probe.verbose = false;
        bool bundled = opts.target == IRON_TARGET_CROSS ||
                       (opts.target == IRON_TARGET_NATIVE && !opts.emit_archive && bundle_native(&probe));
        const IronRtBundle *rt = bundled ? iron_rt_bundle_get(probe.cross_target, true) : NULL;
        const IronMlBackend *ml = NULL;
#ifndef _WIN32
        if (opts.use_ml) ml = &s_ml_backend;
#endif
        int rc = (!bundled || rt) && iron_build_manifest_collect(&opts, base_dir, rt, ml)
                     ? 0 : 1;
        if (rc == 0 && opts.manifest_check) rc = iron_build_manifest_check(opts.manifest_check);
        if (rc != 0 || opts.manifest_check) {
            if (diags.warning_count > 0) iron_diag_report(&report);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return rc;
        }
    }

    /* 9. Verbose: print generated C */
    if (opts.verbose) {
        fprintf(stdout, "=== Generated C ===\n%s\n=== End Generated C ===\n",
                c_src);
    }

    /* 10. Determine output binary name.
     *
     * Phase 96 RUN-01: when `run_after && output_path == NULL` (the
     * `iron run foo.iron` direct-source path), compile to a tempfile under
     * ${TMPDIR} (or /tmp fallback) instead of dropping a binary in cwd. The
     * atexit handler unlinks it on process exit; the run_after branch below
     * also unlinks promptly at each return point as defense in depth.
     *
     * `run -o <path>` builds to <path> and keeps the binary.
     *
     * `iron build foo.iron` (run_after=false, no -o) keeps the v3.1
     * basename-in-cwd behavior so users still get a useful binary name. */
    char *derived_output = NULL;
    const char *binary_name;
    if (output_path) {
        binary_name = output_path;
    } else if (opts.run_after) {
        const char *tmpdir = getenv("TMPDIR");
#ifdef _WIN32
        if (!tmpdir || tmpdir[0] == '\0') tmpdir = getenv("TEMP");
        if (!tmpdir || tmpdir[0] == '\0') tmpdir = getenv("TMP");
#endif
        if (!tmpdir || tmpdir[0] == '\0') tmpdir = "/tmp";
        snprintf(iron_run_tempfile_path, sizeof(iron_run_tempfile_path),
                 "%s/iron-run-XXXXXX", tmpdir);
        int tmp_fd = mkstemp(iron_run_tempfile_path);
        if (tmp_fd < 0) {
            fprintf(stderr,
                    "error: failed to create tempfile in %s: %s\n",
                    tmpdir, strerror(errno));
            iron_run_tempfile_path[0] = '\0';
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return 1;
        }
        close(tmp_fd);  /* mkstemp opened it; clang -o overwrites the path */
#ifdef _WIN32
        /* An executable needs the .exe suffix to run; keep the unique name
         * and move it to the suffixed path (also what clang-cl /Fe writes). */
        unlink(iron_run_tempfile_path);
        strncat(iron_run_tempfile_path, ".exe",
                sizeof(iron_run_tempfile_path) - strlen(iron_run_tempfile_path) - 1);
#endif
        if (!iron_run_tempfile_atexit_registered) {
            atexit(iron_run_tempfile_cleanup);
            iron_run_tempfile_atexit_registered = true;
        }
        binary_name = iron_run_tempfile_path;
    } else {
        derived_output = derive_output_name(source_path);
        if (!derived_output) {
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return 1;
        }
        binary_name = derived_output;
    }

    /* A manifest describes the program beside it: the one of an earlier
     * build goes before this build replaces the program. */
    char manifest_path[4400];
    snprintf(manifest_path, sizeof(manifest_path), "%s.manifest.json", binary_name);
    if (!opts.emit_c) iron_build_manifest_remove(manifest_path, false);
    if (opts.manifest_file)
        snprintf(manifest_path, sizeof(manifest_path), "%s", opts.manifest_file);
    if (opts.manifest && !iron_build_manifest_remove(manifest_path, true)) {
        free(derived_output);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* 12. Write generated C to temp file */
    char *c_file_path = write_temp_c(c_src, opts.debug_build || opts.emit_c, binary_name);
    if (!c_file_path) {
        free(derived_output);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 1;
    }

    /* --emit-c: the generated C is the product; nothing is compiled. */
    if (opts.emit_c) {
        if (opts.verbose) fprintf(stderr, "Emitted: %s\n", c_file_path);
        /* (Warnings are part of every build, also one that stops at C.) */
        if (diags.warning_count > 0) iron_diag_report(&report);
        free(c_file_path);
        free(derived_output);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        return 0;
    }

    /* 13. Invoke the linker — target-branched.
     *
     * Native: invoke_clang produces a native executable at binary_name.
     * Web (Phase 7): iron_build_web_link spawns emcc to produce
     *                dist/web/index.{html,js,wasm}. The emitted C has
     *                already been produced by emit_web_module at step 8,
     *                written to c_file_path by write_temp_c at step 12.
     *                The Phase 2/6 preflight at iron_build() entry has
     *                already validated find_emcc, the config, and the
     *                emsdk version pin.
     */
    int ret;
#ifndef _WIN32
    if (opts.emit_archive) {
        /* Phase 94 LIB-01/02/05: compile to .o then wrap with llvm-ar (or fall
         * back to system ar). Also write target/<name>.iron-stub alongside the
         * archive (the consumer's import surface). */

        /* Derive obj path and stub path from output_path:
         *   target/lib<name>.a -> target/<name>.o, target/<name>.iron-stub */
        char obj_path[4096];
        char stub_path[4096];
        char base_buf[256];
        char outdir[3072];
        {
            const char *out_base = strrchr(binary_name, '/');
            out_base = out_base ? out_base + 1 : binary_name;
            archive_base_name(binary_name, base_buf, sizeof(base_buf));
            size_t dirlen = (size_t)(out_base - binary_name);
            if (dirlen >= sizeof(outdir)) dirlen = sizeof(outdir) - 1;
            memcpy(outdir, binary_name, dirlen);
            outdir[dirlen] = '\0';
            snprintf(obj_path, sizeof(obj_path), "%s%s.o", outdir, base_buf);
            snprintf(stub_path, sizeof(stub_path), "%s%s.iron-stub", outdir, base_buf);
        }

        FILE *stub_f = fopen(stub_path, "w");
        bool written = stub_f && fwrite(stub.text, 1, stub.len, stub_f) == stub.len;
        if (stub_f && fclose(stub_f) != 0) written = false;
        if (!written) {
            fprintf(stderr, "error: cannot write %s: %s\n", stub_path, strerror(errno));
            free(c_file_path);
            free(derived_output);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            return 1;
        }
        if (stub.public_count == 0) {
            fprintf(stderr,
                    "warning: no `pub` symbols in src/lib.iron — the archive will be empty.\n"
                    "  hint: add `pub` to declarations you want to expose.\n");
        }

        /* 1. Compile-only: clang -c [-O0|-O2] -o <obj_path> <c_file_path> */
        int compile_ret = invoke_clang_compile_only(c_file_path, obj_path, opts);
        if (compile_ret != 0) {
            /* On failure, intermediates kept for debugging (per CONTEXT). */
            if (!opts.debug_build) {
                /* Still clean the c_file at the bottom block per existing flow. */
            }
            free(c_file_path);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            free(derived_output);
            return compile_ret;
        }

        /* 2. Wrap the object with the toolchain's llvm-ar. */
        const IronToolchain *ar_tc = iron_toolchain_get(true);
        if (!ar_tc) {
            free(c_file_path);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            free(derived_output);
            return 1;
        }
        const char *ar_path = iron_toolchain_tool(ar_tc, "llvm-ar");
        char *llvm_argv[] = {
            (char *)ar_path, (char *)"rcs",
            (char *)binary_name, obj_path, NULL
        };
        pid_t ar_pid;
        int spawn_ret = posix_spawnp(&ar_pid, ar_path, NULL, NULL,
                                     llvm_argv, environ);
        int ar_exit = -1;
        bool used_fallback = false;
        if (spawn_ret == 0) {
            waitpid(ar_pid, &ar_exit, 0);
        } else {
            fprintf(stderr, "error: failed to spawn llvm-ar: %s\n",
                    strerror(spawn_ret));
            free(c_file_path);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            free(derived_output);
            return 1;
        }
        if (!(WIFEXITED(ar_exit) && WEXITSTATUS(ar_exit) == 0)) {
            fprintf(stderr, "error: %s failed wrapping %s into %s\n",
                    used_fallback ? "ar" : "llvm-ar", obj_path, binary_name);
            /* .o kept on failure */
            free(c_file_path);
            iron_diaglist_free(&diags);
            iron_arena_free(&arena);
            free(source);
            free(base_dir);
            free(derived_output);
            return 1;
        }

        /* 3. Cleanup intermediate .o on success. */
        unlink(obj_path);

        /* Cleanup combined-source temp file (mirrors the existing block at
         * line 1454+ for the non-archive path). */
        if (!opts.debug_build) {
            unlink(c_file_path);
        }
        free(c_file_path);

        if (diags.warning_count > 0) {
            iron_diag_report(&report);
        }

        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(base_dir);
        free(derived_output);
        return opts.manifest && !iron_build_manifest_write(manifest_path) ? 1 : 0;
    }
#endif
    char *debug_ir = NULL;
    opts.program_c = c_src;
    char **var_locations = opts.debug_info && !opts.release &&
        strstr(c_src, "#ifdef IRON_VAR_LOCATION") ? &debug_ir : NULL;
    if (opts.target == IRON_TARGET_WEB) {
        /* Web: spawn emcc with the canonical flag set + Iron runtime + web stdlib.
         * Parse iron.toml once to obtain [web] config (cfg) and toml_dir for
         * resolving relative asset paths (WEB-ASSET-04). The preflight at
         * iron_build() entry already validated find_emcc + emsdk version pin.
         * When no iron.toml exists alongside the source file (e.g. bare hello.iron
         * builds), web_proj is NULL and web_cfg/web_toml_dir are also NULL —
         * iron_build_web_link treats NULL cfg as "no [web] overrides" and NULL
         * toml_dir as "." so the asset section is a no-op. */
        IronProject *web_proj = NULL;
        IronWebConfig *web_cfg = NULL;
        const char *web_toml_dir = NULL;
        {
            char *src_copy = strdup(source_path);
            if (src_copy) {
                char *dir = dirname(src_copy);
                size_t toml_len = strlen(dir) + strlen("/iron.toml") + 1;
                char *toml_path = (char *)malloc(toml_len);
                if (toml_path) {
                    snprintf(toml_path, toml_len, "%s/iron.toml", dir);
                    web_proj = iron_toml_parse(toml_path);
                    free(toml_path);
                }
                free(src_copy);
            }
            if (web_proj) {
                web_cfg = &web_proj->web;
                web_toml_dir = web_proj->toml_dir;
            }
        }
        char *web_lib_dir = get_iron_lib_dir();
        ret = iron_build_web_link(c_file_path, opts, web_cfg, web_toml_dir, web_lib_dir);
        free(web_lib_dir);
        if (web_proj) iron_toml_free(web_proj);
    } else if (opts.target == IRON_TARGET_CROSS) {
        ret = build_native(invoke_cross, c_file_path, binary_name, opts, var_locations);
    } else if (bundle_native(&opts)) {
        ret = build_native(invoke_cross, c_file_path, binary_name, opts, var_locations);
    } else {
        ret = build_native(invoke_clang, c_file_path, binary_name, opts, var_locations);
    }

    if (debug_ir) {
        unlink(debug_ir);
        free(debug_ir);
    }

    /* 14. Clean up temp file unless --debug-build */
    if (!opts.debug_build) {
#ifdef _WIN32
        DeleteFileA(c_file_path);
#else
        unlink(c_file_path);
#endif
    }
    free(c_file_path);

    /* 15. Print any compiler warnings (before cleanup) */
    if (diags.warning_count > 0) {
        iron_diag_report(&report);
    }

    /* Clean up compiler resources */
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(source);
    free(base_dir);

    if (ret != 0) {
        free(derived_output);
        return 1;
    }

    if (opts.manifest && !iron_build_manifest_write(manifest_path)) {
        free(derived_output);
        return 1;
    }

    /* 16. Run if requested (iron run) */
    if (opts.run_after) {
#ifdef _WIN32
        /* On Windows use CreateProcess to run the compiled binary */
        char run_cmd[32768];
        snprintf(run_cmd, sizeof(run_cmd), "%s", binary_name);
        /* Append extra args */
        for (int i = 0; i < opts.run_arg_count; i++) {
            size_t pos = strlen(run_cmd);
            snprintf(run_cmd + pos, sizeof(run_cmd) - pos, " %s", opts.run_args[i]);
        }
        STARTUPINFOA run_si;
        PROCESS_INFORMATION run_pi;
        memset(&run_si, 0, sizeof(run_si));
        run_si.cb = sizeof(run_si);
        memset(&run_pi, 0, sizeof(run_pi));
        if (!CreateProcessA(NULL, run_cmd, NULL, NULL, FALSE, 0, NULL, NULL,
                            &run_si, &run_pi)) {
            fprintf(stderr, "error: failed to run '%s' (error %lu)\n",
                    binary_name, GetLastError());
            free(derived_output);
            return 1;
        }
        WaitForSingleObject(run_pi.hProcess, INFINITE);
        DWORD run_exit = 0;
        GetExitCodeProcess(run_pi.hProcess, &run_exit);
        CloseHandle(run_pi.hProcess);
        CloseHandle(run_pi.hThread);
        /* Phase 96 RUN-01: prompt unlink (atexit is the safety net). */
        iron_run_tempfile_cleanup();
        free(derived_output);
        return (int)run_exit;
#else
        /* Web target (Phase 7): spawn `emrun dist/web/index.html` via PATH.
         * emrun is shipped with emsdk; if the user has `emcc` on PATH they
         * should also have `emrun`. If emrun is missing, fall back to a
         * friendly message pointing at the output file. */
        if (opts.target == IRON_TARGET_WEB) {
            char *emrun_argv[] = {
                (char *)"emrun",
                (char *)"dist/web/index.html",
                NULL,
            };
            pid_t emrun_pid;
            int emrun_spawn_rc = posix_spawnp(&emrun_pid, "emrun", NULL, NULL,
                                              emrun_argv, environ);
            if (emrun_spawn_rc != 0) {
                /* emrun not found (ENOENT) or spawn failure — fall back
                 * to a message, do NOT fail the build. */
                fprintf(stderr,
                        "note: emrun not found in PATH (%s)\n"
                        "      Open dist/web/index.html in a browser manually.\n",
                        strerror(emrun_spawn_rc));
                free(derived_output);
                return 0;  /* Build succeeded; run is a best-effort extra */
            }
            int emrun_wstatus;
            if (waitpid(emrun_pid, &emrun_wstatus, 0) < 0) {
                fprintf(stderr, "error: waitpid on emrun failed: %s\n",
                        strerror(errno));
                free(derived_output);
                return 1;
            }
            /* Phase 96 RUN-01: prompt unlink (atexit is the safety net). */
            iron_run_tempfile_cleanup();
            free(derived_output);
            return WIFEXITED(emrun_wstatus) ? WEXITSTATUS(emrun_wstatus) : 1;
        }

        /* Native run — existing posix_spawn flow continues unchanged below */

        /* If binary_name has no '/', it's in the current directory.
         * posix_spawnp searches PATH, which won't find ./binary.
         * Prefix with "./" so the shell-like search works correctly. */
        char *exec_path = NULL;
        bool needs_free = false;
        if (strchr(binary_name, '/') == NULL) {
            size_t plen = strlen("./") + strlen(binary_name) + 1;
            exec_path = (char *)malloc(plen);
            if (exec_path) {
                snprintf(exec_path, plen, "./%s", binary_name);
                needs_free = true;
            } else {
                exec_path = (char *)binary_name;
            }
        } else {
            exec_path = (char *)binary_name;
        }

        /* Build argv */
        int total_args = 1 + opts.run_arg_count;
        char **run_argv = (char **)malloc(
            (size_t)(total_args + 1) * sizeof(char *));
        if (!run_argv) {
            if (needs_free) free(exec_path);
            free(derived_output);
            return 1;
        }
        run_argv[0] = exec_path;
        for (int i = 0; i < opts.run_arg_count; i++) {
            run_argv[i + 1] = (char *)opts.run_args[i];
        }
        run_argv[total_args] = NULL;

        /* Use posix_spawn (not posix_spawnp) so path is used directly */
        pid_t pid;
        int spawn_status = posix_spawn(&pid, exec_path, NULL, NULL,
                                        run_argv, environ);
        free(run_argv);
        if (needs_free) free(exec_path);
        if (spawn_status != 0) {
            fprintf(stderr, "error: failed to run '%s': %s\n",
                    binary_name, strerror(spawn_status));
            free(derived_output);
            return 1;
        }
        int wstatus;
        if (waitpid(pid, &wstatus, 0) < 0) {
            fprintf(stderr, "error: waitpid failed: %s\n", strerror(errno));
            free(derived_output);
            return 1;
        }
        /* Phase 96 RUN-01: prompt unlink (atexit is the safety net). */
        iron_run_tempfile_cleanup();
        free(derived_output);
        if (WIFEXITED(wstatus)) return WEXITSTATUS(wstatus);
        if (WIFSIGNALED(wstatus)) {
            /* A panic ends in abort() after printing its own message; any
             * other signal (a crash) would otherwise go unreported. */
            int sig = WTERMSIG(wstatus);
            if (sig != SIGABRT)
                /* binary_name is the run temp file, cleared above: name
                 * the program by its source (it printed ''). */
                fprintf(stderr, "error: '%s' terminated by signal %d (%s)\n",
                        source_path, sig, strsignal(sig));
            return 128 + sig;
        }
        return 1;
#endif
    }

    /* 14. Success message; the web link already reported its own output. */
    if (opts.target != IRON_TARGET_WEB && !opts.quiet)
        fprintf(stderr, "Built: %s\n", binary_name);
    free(derived_output);
    return 0;
}

int iron_build(const char *source_path, const char *output_path,
               IronBuildOpts opts) {
    int code = build_program(source_path, output_path, opts);
    /* What the prelude registered for diagnostics is per thread and outlives
     * the arenas: nothing reads it after a build, as after a check (#1642). */
    iron_stdlib_prelude_release();
    return code;
}
