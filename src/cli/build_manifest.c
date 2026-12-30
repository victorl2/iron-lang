/* build_manifest.c: the record of what a program was built from (see
 * build_manifest.h; manual 10.8). */
#include "cli/build_manifest.h"

#include "analyzer/borrow_config.h"
#include "cli/borrow_audit.h"
#include "cli/target.h"
#include "cli/toolchain.h"
#include "cli/version.h"
#include "comptime/comptime.h"
#include "diagnostics/diagnostics.h"   /* IRON_FILE_MARKER_OPEN */
#include "lsp/store/sha256.h"
#include "util/os.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
  #include <windows.h>
#else
  #include <dirent.h>
  #include <unistd.h>
#endif
#ifdef __APPLE__
  #include <limits.h>
  #include <mach-o/dyld.h>
#endif

#include "util/io_record.h"

#define MANIFEST_FORMAT "iron-build-manifest 1"
#define MANIFEST_HEAD "{\n  \"format\": \"iron-build-manifest "
#define PATH_CAP 4400

/* ── The record ─────────────────────────────────────────────────────────── */

typedef enum {
    SEC_COMPILER, SEC_TOOLCHAIN, SEC_RUNTIME, SEC_TARGET, SEC_FLAGS, SEC_ENVIRONMENT,
    SEC_NUMERICS, SEC_LIBRARIES, SEC_CONFIGURATION, SEC_SOURCES, SEC_VENDOR, SEC_READ_FILES,
    SEC_SUPPLIED, SEC_COUNT
} Section;

static const char *const k_sections[SEC_COUNT] = {
    "compiler", "toolchain", "runtime", "target", "flags", "environment",
    "numerics", "libraries", "configuration", "sources", "vendor", "read_files",
    "supplied"
};

/* Names and values are kept as they stand in the file, JSON escapes and
 * all: a manifest read back is compared without decoding it. */
typedef struct { Section sec; char *name; char *value; } Entry;
typedef struct { Entry *items; int count, cap; } Entries;

static Entries g_record;
static char    g_source_dir[PATH_CAP];   /* of a source outside a package */
static char  **g_values;                 /* NAME=VALUE as given */
static int     g_value_count;

static void *need(void *p) {
    if (!p) {
        fprintf(stderr, "error: out of memory making the build manifest\n");
        exit(1);
    }
    return p;
}

static char *copy_n(const char *s, size_t n) {
    char *out = need(malloc(n + 1));
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *json_escape(const char *s) {
    char *out = need(malloc(strlen(s) * 6 + 1)), *o = out;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { *o++ = '\\'; *o++ = (char)c; }
        else if (c < 0x20) o += snprintf(o, 7, "\\u%04x", c);
        else *o++ = (char)c;
    }
    *o = '\0';
    return out;
}

/* Takes ownership of name and value. */
static void entries_push(Entries *l, Section sec, char *name, char *value) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->items = need(realloc(l->items, sizeof(*l->items) * (size_t)l->cap));
    }
    l->items[l->count++] = (Entry){ sec, name, value };
}

static void entries_free(Entries *l) {
    for (int i = 0; i < l->count; i++) {
        free(l->items[i].name);
        free(l->items[i].value);
    }
    free(l->items);
    *l = (Entries){ 0 };
}

static void put(Section sec, const char *name, const char *value) {
    entries_push(&g_record, sec, json_escape(name), json_escape(value));
}

static void put_flag(const char *name, bool on) { put(SEC_FLAGS, name, on ? "on" : "off"); }

static int entry_cmp(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (x->sec != y->sec) return x->sec < y->sec ? -1 : 1;
    int c = strcmp(x->name, y->name);
    return c ? c : strcmp(x->value, y->value);
}

/* Sorts, and drops an entry given twice (a file read by two comptime
 * calls). Two files that share a name, which only files outside the package
 * can, are told apart with `#2`, `#3`. */
static void entries_finish(Entries *l) {
    if (l->count == 0) return;
    qsort(l->items, (size_t)l->count, sizeof(*l->items), entry_cmp);
    int n = 1, same = 1;
    char *base = l->items[0].name;
    for (int i = 1; i < l->count; i++) {
        Entry e = l->items[i], *last = &l->items[n - 1];
        bool same_name = e.sec == last->sec && strcmp(e.name, base) == 0;
        if (same_name && strcmp(e.value, last->value) == 0) {
            free(e.name);
            free(e.value);
            continue;
        }
        if (same_name) {
            size_t cap = strlen(e.name) + 16;
            char *numbered = need(malloc(cap));
            snprintf(numbered, cap, "%s#%d", e.name, ++same);
            free(e.name);
            e.name = numbered;
        } else {
            same = 1;
            base = e.name;
        }
        l->items[n++] = e;
    }
    l->count = n;
}

/* ── Digests ────────────────────────────────────────────────────────────── */

static void put_bytes(Section sec, const char *name, const void *bytes, size_t len) {
    uint8_t d[32];
    char hex[65];
    ilsp_sha256((const uint8_t *)bytes, len, d);
    ilsp_sha256_hex(d, hex);
    put(sec, name, hex);
}

static bool put_file(Section sec, const char *name, const char *path) {
    char hex[65];
    if (iron_toolchain_sha256_file(path, hex) != 0) {
        fprintf(stderr, "error: cannot read '%s' for the build manifest\n", path);
        return false;
    }
    put(sec, name, hex);
    return true;
}

static bool is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

typedef struct { char **items; int count, cap; } Names;

static void names_add(Names *l, const char *s) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->items = need(realloc(l->items, sizeof(*l->items) * (size_t)l->cap));
    }
    l->items[l->count++] = copy_n(s, strlen(s));
}

static void names_free(Names *l) {
    for (int i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    *l = (Names){ 0 };
}

static int name_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* What a build reads of the runtime and the standard library. Documents and
 * licences beside them are not installed in every layout. */
static bool is_code(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && (!strcmp(dot, ".c") || !strcmp(dot, ".h") || !strcmp(dot, ".m") ||
                   !strcmp(dot, ".iron"));
}

/* Every file under root/rel, named from root; `all` or those is_code. */
static void walk(const char *root, const char *rel, bool all, Names *out) {
    char dir[PATH_CAP];
    snprintf(dir, sizeof(dir), "%s%s%s", root, *rel ? "/" : "", rel);
    Names here = { 0 };
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) names_add(&here, e->d_name);
    closedir(d);
    for (int i = 0; i < here.count; i++) {
        if (here.items[i][0] == '.') continue;
        char sub[PATH_CAP], path[PATH_CAP * 2];
        snprintf(sub, sizeof(sub), "%s%s%s", rel, *rel ? "/" : "", here.items[i]);
        snprintf(path, sizeof(path), "%s/%s", root, sub);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) walk(root, sub, all, out);
        else if (S_ISREG(st.st_mode) && (all || is_code(sub))) names_add(out, sub);
    }
    names_free(&here);
}

/* One digest for a directory: of the names and the digests of its files, in
 * the order of the names. */
static bool put_tree(Section sec, const char *name, const char *dir, bool all) {
    Names files = { 0 };
    walk(dir, "", all, &files);
    if (files.count == 0) {
        fprintf(stderr, "error: cannot read '%s' for the build manifest\n", dir);
        return false;
    }
    qsort(files.items, (size_t)files.count, sizeof(*files.items), name_cmp);
    IlspSha256Ctx ctx;
    ilsp_sha256_init(&ctx);
    bool ok = true;
    for (int i = 0; i < files.count && ok; i++) {
        char path[PATH_CAP * 2], hex[65];
        snprintf(path, sizeof(path), "%s/%s", dir, files.items[i]);
        ok = iron_toolchain_sha256_file(path, hex) == 0;
        if (!ok) fprintf(stderr, "error: cannot read '%s' for the build manifest\n", path);
        ilsp_sha256_update(&ctx, files.items[i], strlen(files.items[i]) + 1);
        ilsp_sha256_update(&ctx, hex, sizeof(hex));
    }
    names_free(&files);
    uint8_t digest[32];
    char hex[65];
    ilsp_sha256_final(&ctx, digest);
    ilsp_sha256_hex(digest, hex);
    if (ok) put(sec, name, hex);
    return ok;
}

static bool self_path(char *buf, size_t cap) {
#if defined(__APPLE__)
    char raw[PATH_MAX], resolved[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, resolved)) return false;
    return (size_t)snprintf(buf, cap, "%s", resolved) < cap;
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    return true;
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)cap);
    return n > 0 && n < (DWORD)cap;
#else
    (void)buf; (void)cap;
    return false;
#endif
}

/* ── Names without the machine ──────────────────────────────────────────── */

static bool absolute_at(const char *s) {
    if (*s == '/') return true;
    return isalpha((unsigned char)s[0]) && s[1] == ':' && (s[2] == '/' || s[2] == '\\');
}

/* The text of `value` with every absolute path in it written <path>
 * (malloc'd). */
static char *redact(const char *value) {
    static const char *const glued[] = {   /* options a path follows directly */
        "-isystem", "-idirafter", "-iquote", "-isysroot", "-include", "-I", "-L", "-F", "-B"
    };
    char *out = need(malloc(strlen(value) * 7 + 1)), *o = out;
    bool start = true;   /* a path can begin here */
    for (const char *s = value; *s; ) {
        for (size_t i = 0; start && *s == '-' && i < sizeof(glued) / sizeof(*glued); i++) {
            size_t n = strlen(glued[i]);
            if (strncmp(s, glued[i], n) != 0) continue;
            memcpy(o, s, n);
            o += n;
            s += n;
            break;
        }
        if (start && absolute_at(s)) {
            memcpy(o, "<path>", 6);
            o += 6;
            if (*s != '/') s += 2;                 /* the drive's colon */
            while (*s && !strchr(" \t:;,=", *s)) s++;
            start = false;
            continue;
        }
        if (!*s) break;
        start = strchr(" \t:;,=", *s) != NULL;
        *o++ = *s++;
    }
    *o = '\0';
    return out;
}

/* `path` without `.` and `..` steps, separated by '/'. False when it leaves
 * the directory it starts in. */
static bool normalize(const char *path, char *out, size_t cap) {
    size_t len = 0;
    out[0] = '\0';
    while (*path) {
        size_t n = strcspn(path, "/\\");
        if (n == 2 && path[0] == '.' && path[1] == '.') {
            if (len == 0) return false;
            char *slash = strrchr(out, '/');
            len = slash ? (size_t)(slash - out) : 0;
            out[len] = '\0';
        } else if (n > 0 && !(n == 1 && path[0] == '.')) {
            if (len + n + 2 > cap) return false;
            if (len) out[len++] = '/';
            memcpy(out + len, path, n);
            len += n;
            out[len] = '\0';
        }
        path += n;
        if (*path) path++;
    }
    return len > 0;
}

static const char *base_name(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

/* A file's name from the package, or from the directory of a source that is
 * in no package; a file elsewhere is <outside>/ and its last name. */
static void local_name(const char *path, char *out, size_t cap) {
    const char *root = iron_comptime_package_root();
    if (!root) root = g_source_dir;
    size_t n = strlen(root);
    const char *rel = path;
    if (n > 0 && strncmp(path, root, n) == 0 && (path[n] == '/' || path[n] == '\\'))
        rel = path + n + 1;
    if ((rel == path && absolute_at(path)) || !normalize(rel, out, cap))
        snprintf(out, cap, "<outside>/%s", base_name(path));
}

/* ── Sources ────────────────────────────────────────────────────────────── */

static void read_hook(const char *path, const void *bytes, size_t len) {
    char name[PATH_CAP];
    local_name(path, name, sizeof(name));
    put_bytes(SEC_READ_FILES, name, bytes, len);
}

static bool in_vendor(const char *name) { return strncmp(name, "vendor/", 7) == 0; }

/* The files of a packed source are what stands between iron's markers
 * (append_marked_file, project_build.c): `@lines` counts the lines of the
 * file and the line break added after it. They are hashed from here, not
 * read again, so the record is of what is compiled. */
static void put_packed(const char *source) {
    const char *p = source;
    while (*p) {
        const char *eol = strchr(p, '\n');
        const char *next = eol ? eol + 1 : p + strlen(p);
        size_t open = strlen(IRON_FILE_MARKER_OPEN);
        if (strncmp(p, IRON_FILE_MARKER_OPEN, open) != 0) { p = next; continue; }
        const char *name = p + open, *quote = strchr(name, '"');
        const char *count = quote && quote < next ? strstr(quote, "@lines: ") : NULL;
        if (!count || count >= next) { p = next; continue; }
        unsigned long lines = strtoul(count + 8, NULL, 10);
        const char *end = next;
        for (; lines > 0 && *end; lines--) {
            const char *nl = strchr(end, '\n');
            end = nl ? nl + 1 : end + strlen(end);
        }
        char *file = copy_n(name, (size_t)(quote - name));
        size_t len = (size_t)(end - next);
        if (len > 0 && next[len - 1] == '\n') len--;
        put_bytes(in_vendor(file) ? SEC_VENDOR : SEC_SOURCES, file, next, len);
        free(file);
        p = end;
    }
}

void iron_build_manifest_begin(const char *source, const char *source_path, bool packed) {
    entries_free(&g_record);
    size_t dir = (size_t)(base_name(source_path) - source_path);
    snprintf(g_source_dir, sizeof(g_source_dir), "%.*s", dir > 0 ? (int)dir - 1 : 0, source_path);
    iron_comptime_set_read_hook(read_hook);
    if (packed) {
        put_packed(source);
    } else {
        char name[PATH_CAP];
        local_name(source_path, name, sizeof(name));
        put_bytes(SEC_SOURCES, name, source, strlen(source));
    }
}

/* iron.toml and iron.borrow of the package and of each vendored one that
 * has a source in the record. */
static bool put_configuration(void) {
    const char *root = iron_comptime_package_root();
    if (!root) return true;
    Names dirs = { 0 };
    names_add(&dirs, "");
    for (int i = 0; i < g_record.count; i++) {
        if (g_record.items[i].sec != SEC_VENDOR) continue;
        /* vendor/, vendor/NAME/ and the directories below that */
        const char *name = g_record.items[i].name;
        for (const char *s = strchr(name, '/'); s; s = strchr(s + 1, '/')) {
            char *d = copy_n(name, (size_t)(s - name) + 1);
            bool seen = false;
            for (int k = 0; k < dirs.count && !seen; k++) seen = strcmp(dirs.items[k], d) == 0;
            if (!seen) names_add(&dirs, d);
            free(d);
        }
    }
    static const char *const files[] = { "iron.toml", "iron.borrow" };
    bool ok = true;
    for (int i = 0; i < dirs.count; i++) {
        for (int k = 0; k < 2 && ok; k++) {
            char name[PATH_CAP], path[PATH_CAP * 2];
            snprintf(name, sizeof(name), "%s%s", dirs.items[i], files[k]);
            snprintf(path, sizeof(path), "%s/%s", root, name);
            if (is_file(path)) ok = put_file(SEC_CONFIGURATION, name, path);
        }
    }
    names_free(&dirs);
    return ok;
}

/* ── Toolchain, flags, numerics, libraries ──────────────────────────────── */

/* What the C compiler defines for this target and CPU: the vector level and
 * the version of the C library's headers. False when it cannot be run (the
 * build itself then reports why). */
static bool probe_macros(const IronBuildOpts *opts, const IronToolchain *tc, bool host_headers,
                         char *level, size_t level_cap, char *libc, size_t libc_cap) {
    static const struct { const char *macro, *name; } features[] = {
        { "__SSE4_2__", "sse4.2" }, { "__AVX__", "avx" }, { "__AVX2__", "avx2" },
        { "__FMA__", "fma" }, { "__AVX512F__", "avx512f" }, { "__AVX512BW__", "avx512bw" },
        { "__ARM_NEON", "neon" }, { "__ARM_FEATURE_SVE", "sve" }
    };
    enum { FEATURES = sizeof(features) / sizeof(*features) };
    const char *tmp = getenv("TMPDIR");
    char out[PATH_CAP], target[128];
#ifdef _WIN32
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    const char *null_file = "NUL";
#else
    const char *null_file = "/dev/null";
#endif
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(out, sizeof(out), "%s/iron-macros-XXXXXX", tmp);
    int fd = mkstemp(out);
    if (fd < 0) return false;
    close(fd);
    const char *argv[24];
    int n = 0;
    argv[n++] = iron_toolchain_tool(tc, "clang");
    if (opts->target == IRON_TARGET_CROSS) {
        snprintf(target, sizeof(target), "--target=%s", opts->cross_target->triple);
        argv[n++] = target;
    }
    if (opts->cpu_flag) argv[n++] = opts->cpu_flag;
    argv[n++] = "-dM";
    argv[n++] = "-E";
#ifdef __linux__
    if (host_headers) {
        argv[n++] = "-include";
        argv[n++] = "features.h";
    }
#else
    (void)host_headers;
#endif
    argv[n++] = "-o";
    argv[n++] = out;
    argv[n++] = "-x";
    argv[n++] = "c";
    argv[n++] = null_file;
    argv[n] = NULL;
    bool ok = iron_toolchain_run((char *const *)argv) == 0;
    bool have[FEATURES] = { false };
    int major = -1, minor = -1;
    FILE *f = ok ? fopen(out, "r") : NULL;
    char line[1024], name[256], value[512];
    while (f && fgets(line, sizeof(line), f)) {
        value[0] = '\0';
        if (sscanf(line, "#define %255s %511s", name, value) < 1) continue;
        for (int i = 0; i < FEATURES; i++) have[i] |= strcmp(name, features[i].macro) == 0;
        if (strcmp(name, "__GLIBC__") == 0) major = atoi(value);
        if (strcmp(name, "__GLIBC_MINOR__") == 0) minor = atoi(value);
    }
    if (f) fclose(f);
    unlink(out);
    size_t len = 0;
    level[0] = '\0';
    for (int i = 0; i < FEATURES; i++)
        if (have[i]) len += (size_t)snprintf(level + len, level_cap - len, " %s", features[i].name);
    if (major >= 0 && minor >= 0) snprintf(libc, libc_cap, "glibc %d.%d", major, minor);
    return f != NULL;
}

/* An option that changes what float arithmetic gives; it is an entry of
 * `numerics` and is left out of the variable that carried it. */
static bool is_float_option(const char *w) {
    static const char *const prefixes[] = {
        "-ffp-", "-ffast-math", "-fno-fast-math", "-Ofast", "-funsafe-math", "-fno-unsafe-math",
        "-fassociative-math", "-freciprocal-math", "-ffinite-math", "-fno-finite-math",
        "-fno-signed-zeros", "-fno-honor-", "-fno-math-errno", "-fno-trapping-math",
        "-fapprox-func", "-fdenormal-fp-math", "-frounding-math", "-mfma"
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++)
        if (strncmp(w, prefixes[i], strlen(prefixes[i])) == 0) return true;
    return false;
}

static void append_word(char **text, const char *word) {
    size_t have = *text ? strlen(*text) : 0;
    size_t cap = have + strlen(word) + 2;
    *text = need(realloc(*text, cap));
    snprintf(*text + have, cap - have, "%s%s", have ? " " : "", word);
}

/* The -ffp-contract a word of the C compiler's options leaves in force, or
 * NULL when it does not touch it. `named` is the value the last
 * -ffp-contract= gave: the options that turn fast math off go back to it. */
static const char *contract_after(const char *w, const char *named) {
    static const struct { const char *option, *contract; } sets[] = {
        { "-ffast-math", "fast" }, { "-Ofast", "fast" }, { "-funsafe-math-optimizations", "fast" },
        { "-ffp-model=fast", "fast" }, { "-ffp-model=aggressive", "fast" },
        { "-ffp-model=precise", "on" }, { "-ffp-model=strict", "off" }
    };
    if (strncmp(w, "-ffp-contract=", 14) == 0 || !strcmp(w, "-fno-fast-math") ||
        !strcmp(w, "-fno-unsafe-math-optimizations"))
        return named;
    for (size_t i = 0; i < sizeof(sets) / sizeof(*sets); i++)
        if (!strcmp(w, sets[i].option)) return sets[i].contract;
    return NULL;
}

/* The variables that reach the C compiler or change the code Iron
 * generates. The float options among IRON_CC_FLAGS and IRON_CFLAGS go to
 * *floats and *contract, in the order the compiler reads them. */
static void put_environment(char **floats, char **contract) {
    static const char *const plain[] = {
        "SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "CPATH", "C_INCLUDE_PATH", "LIBRARY_PATH",
        "CCC_OVERRIDE_OPTIONS", "SOURCE_DATE_EPOCH", "IRON_LIR_SKIP", "IRON_DEBUG_TEMPORARIES",
        "IRON_STDLIB_WHOLE", "IRON_ML_NO_PRUNE", "IRON_ELIDE_FORCE"
    };
    for (size_t i = 0; i < sizeof(plain) / sizeof(*plain); i++) {
        const char *v = getenv(plain[i]);
        if (!v || !*v) continue;
        char *shown = redact(v);
        put(SEC_ENVIRONMENT, plain[i], shown);
        free(shown);
    }
    static const char *const flags[] = { "IRON_CC_FLAGS", "IRON_CFLAGS" };
    char *named = NULL;
    for (int i = 0; i < 2; i++) {
        const char *v = getenv(flags[i]);
        if (!v) continue;
        char *copy = copy_n(v, strlen(v)), *rest = NULL;
        for (char *w = strtok(copy, " \t"); w; w = strtok(NULL, " \t")) {
            bool names_contract = strncmp(w, "-ffp-contract=", 14) == 0;
            if (names_contract) {
                free(named);
                named = copy_n(w + 14, strlen(w + 14));
            }
            const char *now = contract_after(w, named ? named : IRON_CC_FP_CONTRACT);
            if (now) {
                char *next = copy_n(now, strlen(now));
                free(*contract);
                *contract = next;
            }
            if (!names_contract) append_word(is_float_option(w) ? floats : &rest, w);
        }
        if (rest) {
            char *shown = redact(rest);
            put(SEC_ENVIRONMENT, flags[i], shown);
            free(shown);
        }
        free(rest);
        free(copy);
    }
    free(named);
}

/* Each -l library: the digest of the file the linker takes from a -L
 * directory, or `system` when none of them holds it. */
static bool put_libraries(const IronBuildOpts *opts) {
    static const char *const forms[] = { "lib%s.so", "lib%s.dylib", "lib%s.tbd", "lib%s.a",
                                         "%s.lib", "lib%s.lib" };
    char *order = NULL;
    int count = 0;
    for (int i = 0; i < opts->extra_link_flag_count; i++) {
        const char *flag = opts->extra_link_flags[i];
        if (flag[1] != 'l') continue;
        const char *lib = flag + 2;
        append_word(&order, lib);
        count++;
        char found[PATH_CAP] = "";
        for (int d = 0; d < opts->extra_link_flag_count && !found[0]; d++) {
            const char *dir = opts->extra_link_flags[d];
            if (dir[1] != 'L') continue;
            char path[PATH_CAP], file[512];
            for (size_t k = 0; k < sizeof(forms) / sizeof(*forms) && !found[0]; k++) {
                snprintf(file, sizeof(file), forms[k], lib);
                snprintf(path, sizeof(path), "%s/%s", dir + 2, lib[0] == ':' ? lib + 1 : file);
                if (is_file(path)) snprintf(found, sizeof(found), "%s", path);
            }
        }
        if (!found[0]) put(SEC_LIBRARIES, lib, "system");
        else if (!put_file(SEC_LIBRARIES, lib, found)) { free(order); return false; }
    }
    if (count > 1) put(SEC_FLAGS, "link_order", order);
    free(order);
    return true;
}

bool iron_build_manifest_collect(const IronBuildOpts *opts, const char *lib_dir,
                                 const IronRtBundle *rt, const IronMlBackend *ml) {
    char path[PATH_CAP * 2];

    put(SEC_COMPILER, "version", IRON_VERSION_STRING);
    if (!self_path(path, sizeof(path))) {
        fprintf(stderr, "error: cannot find the compiler's own file for the build manifest\n");
        return false;
    }
    if (!put_file(SEC_COMPILER, "sha256", path)) return false;

    const IronToolchain *tc = iron_toolchain_get(true);
    if (!tc) return false;
    char version[64], level[128] = "", libc[64] = "";
    snprintf(version, sizeof(version), "%s-%s", tc->llvm, tc->bundle);
    put(SEC_TOOLCHAIN, "version", version);
    if (!put_file(SEC_TOOLCHAIN, "clang_sha256", iron_toolchain_tool(tc, "clang"))) return false;
    if (!probe_macros(opts, tc, !rt, level, sizeof(level), libc, sizeof(libc))) {
        fprintf(stderr, "error: cannot ask the C compiler about the target for the build "
                        "manifest\n");
        return false;
    }
    if (rt) put(SEC_TOOLCHAIN, "c_library", rt->libc);
    else if (libc[0]) put(SEC_TOOLCHAIN, "c_library", libc);

    static const char *const trees[] = { "runtime", "stdlib", "vendor" };
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", lib_dir, trees[i]);
        if (!put_tree(SEC_RUNTIME, trees[i], path, false)) return false;
    }
    if (rt && !put_tree(SEC_RUNTIME, "bundle", rt->lib, true)) return false;
    if (ml) {
        put(SEC_RUNTIME, "ml_libtorch", ml->libtorch);
        if (!put_file(SEC_RUNTIME, "ml_bridge", ml->bridge)) return false;
        snprintf(path, sizeof(path), "%s/manifest.txt", ml->root);
        if (!put_file(SEC_RUNTIME, "ml_package", path)) return false;
    }

    put(SEC_TARGET, "name", opts->target == IRON_TARGET_CROSS ? opts->cross_target->name
                                                              : iron_toolchain_host());
    put(SEC_TARGET, "output", opts->emit_archive ? "archive" : opts->test_mode ? "tests"
                                                                               : "program");

    put(SEC_FLAGS, "profile", opts->release ? "release" : opts->debug_info ? "debug" : "dev");
    char mode[64];
    snprintf(mode, sizeof(mode), "%s%s%s", iron_borrow_mode_name(iron_borrow_config_default()),
             iron_borrow_config_waived() ? ", waived" : "",
             iron_borrow_config_changed_only() ? ", changed lines only" : "");
    put(SEC_FLAGS, "borrow_check", mode);
    put_flag("borrow_audit", iron_borrow_audit_requested(opts->borrow_audit));
    put_flag("debug_build", opts->debug_build);
    put_flag("elide_checks", opts->elide_checks);
    put_flag("optimize", !opts->no_optimize);
    put_flag("strict_v3", opts->strict_v3);
    put_flag("warnings_as_errors", iron_warnings_as_errors());

    char *floats = NULL, *contract = NULL;
    put_environment(&floats, &contract);
    char cpu[256];
    snprintf(cpu, sizeof(cpu), "%s%s%s", opts->target_cpu ? opts->target_cpu : "default",
             level[0] ? ":" : "", level);
    put(SEC_NUMERICS, "cpu", cpu);
    put(SEC_NUMERICS, "simd", opts->simd_mode ? opts->simd_mode : "dispatch");
    put(SEC_NUMERICS, "fp_contract", contract ? contract : IRON_CC_FP_CONTRACT);
    put(SEC_NUMERICS, "float_options", floats ? floats : "none");
    free(floats);
    free(contract);

    if (!put_libraries(opts) || !put_configuration()) return false;
    for (int i = 0; i < g_value_count; i++) {
        const char *eq = strchr(g_values[i], '=');
        char *name = copy_n(g_values[i], (size_t)(eq - g_values[i]));
        put(SEC_SUPPLIED, name, eq + 1);
        free(name);
    }
    entries_finish(&g_record);
    return true;
}

/* ── Supplied values ────────────────────────────────────────────────────── */

bool iron_build_manifest_add_value(const char *arg) {
    size_t n = strspn(arg, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.");
    if (n == 0 || arg[n] != '=') return false;
    for (int i = 0; i < g_value_count; i++)
        if (strncmp(g_values[i], arg, n + 1) == 0) return false;
    g_values = need(realloc(g_values, sizeof(*g_values) * (size_t)(g_value_count + 1)));
    g_values[g_value_count++] = copy_n(arg, strlen(arg));
    return true;
}

int iron_build_manifest_value_count(void) { return g_value_count; }

/* ── The file ───────────────────────────────────────────────────────────── */

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536, len = 0, n;
    char *text = need(malloc(cap));
    while ((n = fread(text + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (len + 1 == cap) text = need(realloc(text, cap *= 2));
    }
    bool bad = ferror(f) != 0;
    fclose(f);
    text[len] = '\0';
    if (bad) { free(text); return NULL; }
    return text;
}

/* `"text"` at *p; the text as it stands, and *p after the closing quote. */
static char *quoted(const char **p) {
    if (**p != '"') return NULL;
    const char *start = ++*p;
    while (**p && **p != '"' && **p != '\n') *p += **p == '\\' && (*p)[1] ? 2 : 1;
    if (**p != '"') return NULL;
    char *out = copy_n(start, (size_t)(*p - start));
    ++*p;
    return out;
}

/* Reads the lines iron_build_manifest_write writes, and no other JSON. */
static bool parse(const char *text, Entries *out) {
    const char *p = text;
    char *end = NULL;
    if (strncmp(p, MANIFEST_HEAD, strlen(MANIFEST_HEAD)) != 0) return false;
    end = strchr(p + strlen(MANIFEST_HEAD), '\n');
    if (!end) return false;
    int sec = -1;
    for (p = end + 1; *p; ) {
        if (strcmp(p, "}\n") == 0) return sec < 0;
        if (sec < 0) {
            if (strncmp(p, "  \"", 3) != 0) return false;
            p += 2;
            char *name = quoted(&p);
            for (int i = 0; name && i < SEC_COUNT; i++)
                if (strcmp(name, k_sections[i]) == 0) sec = i;
            free(name);
            if (sec < 0) return false;
            if (strncmp(p, ": {},\n", 6) == 0 || strncmp(p, ": {}\n", 5) == 0) {
                sec = -1;
                p = strchr(p, '\n') + 1;
            } else if (strncmp(p, ": {\n", 4) == 0) {
                p += 4;
            } else {
                return false;
            }
        } else if (strncmp(p, "  }", 3) == 0) {
            p += 3;
            if (*p == ',') p++;
            if (*p++ != '\n') return false;
            sec = -1;
        } else {
            if (strncmp(p, "    \"", 5) != 0) return false;
            p += 4;
            char *name = quoted(&p), *value = NULL;
            if (name && strncmp(p, ": ", 2) == 0) {
                p += 2;
                value = quoted(&p);
            }
            if (!value) { free(name); return false; }
            entries_push(out, (Section)sec, name, value);
            if (*p == ',') p++;
            if (*p++ != '\n') return false;
        }
    }
    return false;
}

static bool is_manifest(const char *file) {
    char head[sizeof(MANIFEST_HEAD)];
    FILE *f = fopen(file, "rb");
    if (!f) return false;
    size_t n = fread(head, 1, sizeof(head) - 1, f);
    fclose(f);
    return n == sizeof(head) - 1 && memcmp(head, MANIFEST_HEAD, n) == 0;
}

bool iron_build_manifest_remove(const char *file, bool report) {
    struct stat st;
    if (stat(file, &st) != 0) return true;
    if (is_manifest(file)) {
        if (unlink(file) == 0) return true;
        if (report) fprintf(stderr, "error: cannot replace '%s': %s\n", file, strerror(errno));
    } else if (report) {
        fprintf(stderr, "error: '%s' exists and is not a build manifest; it was not replaced\n",
                file);
    }
    return false;
}

bool iron_build_manifest_write(const char *file) {
    char tmp[PATH_CAP];
    snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", file, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "error: cannot write the build manifest '%s': %s\n", file, strerror(errno));
        return false;
    }
    fprintf(f, "{\n  \"format\": \"" MANIFEST_FORMAT "\",\n");
    int i = 0;
    for (int s = 0; s < SEC_COUNT; s++) {
        fprintf(f, "  \"%s\": {", k_sections[s]);
        bool any = false;
        for (; i < g_record.count && (int)g_record.items[i].sec == s; i++) {
            fprintf(f, "%s\n    \"%s\": \"%s\"", any ? "," : "", g_record.items[i].name,
                    g_record.items[i].value);
            any = true;
        }
        fprintf(f, "%s}%s\n", any ? "\n  " : "", s + 1 < SEC_COUNT ? "," : "");
    }
    fprintf(f, "}\n");
    bool ok = !ferror(f);
    ok = fclose(f) == 0 && ok;
#ifdef _WIN32
    ok = ok && MoveFileExA(tmp, file, MOVEFILE_REPLACE_EXISTING);
#else
    ok = ok && rename(tmp, file) == 0;
#endif
    if (!ok) {
        fprintf(stderr, "error: cannot write the build manifest '%s'\n", file);
        unlink(tmp);
    }
    return ok;
}

int iron_build_manifest_check(const char *file) {
    char *text = read_text(file);
    if (!text) {
        fprintf(stderr, "error: cannot read the build manifest '%s': %s\n", file, strerror(errno));
        return 1;
    }
    if (strncmp(text, MANIFEST_HEAD, strlen(MANIFEST_HEAD)) == 0 &&
        strncmp(text, "{\n  \"format\": \"" MANIFEST_FORMAT "\",\n",
                strlen("{\n  \"format\": \"" MANIFEST_FORMAT "\",\n")) != 0) {
        fprintf(stderr, "error: '%s' has another format than this compiler writes ("
                        MANIFEST_FORMAT ")\n", file);
        free(text);
        return 1;
    }
    Entries old = { 0 };
    bool parsed = parse(text, &old);
    free(text);
    if (!parsed) {
        fprintf(stderr, "error: '%s' is not a build manifest as iron writes it\n", file);
        entries_free(&old);
        return 1;
    }
    /* Both lists are in the order of entry_cmp but for the numbered names. */
    qsort(old.items, (size_t)old.count, sizeof(*old.items), entry_cmp);
    qsort(g_record.items, (size_t)g_record.count, sizeof(*g_record.items), entry_cmp);
    int differ = 0;
    for (int i = 0, k = 0; i < old.count || k < g_record.count; ) {
        const Entry *a = i < old.count ? &old.items[i] : NULL;
        const Entry *b = k < g_record.count ? &g_record.items[k] : NULL;
        int c = !a ? 1 : !b ? -1 : a->sec != b->sec ? (a->sec < b->sec ? -1 : 1)
                                                    : strcmp(a->name, b->name);
        if (c <= 0) i++;
        if (c >= 0) k++;
        const Entry *e = c <= 0 ? a : b;
        if (e->sec == SEC_SUPPLIED || (c == 0 && strcmp(a->value, b->value) == 0)) continue;
        if (differ++ == 0)
            fprintf(stderr, "error: this build differs from the one recorded in '%s':\n", file);
        const char *sec = k_sections[e->sec];
        if (c == 0)
            fprintf(stderr, "  %s \"%s\" changed: \"%s\", now \"%s\"\n", sec, e->name, a->value,
                    b->value);
        else
            fprintf(stderr, "  %s \"%s\" %s: \"%s\"\n", sec, e->name, c < 0 ? "removed" : "added",
                    e->value);
    }
    entries_free(&old);
    if (differ) return 1;
    fprintf(stderr, "This build is the one recorded in '%s'\n", file);
    return 0;
}
