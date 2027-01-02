#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

#define IRON_STDLIB_ORIGIN_MAX 64

/* Per thread: the language server analyzes each document on its own worker
 * thread, each with its own prelude. */
static _Thread_local char *g_paths[IRON_STDLIB_ORIGIN_MAX];
static _Thread_local int   g_count;
static _Thread_local bool  g_unknown;
/* Every name a `-- @file:` marker gave while lexing this compile. */
static _Thread_local char **g_markers;
static _Thread_local int    g_marker_count, g_marker_cap;
/* The same names, to tell a new one: a package has thousands of files. */
typedef struct { char *key; int value; } MarkerSeen;
static _Thread_local MarkerSeen *g_marker_seen;   /* stb_ds; keys are g_markers' */
/* The versions each library stub stated: of the borrow format and of the C
 * interface of its archive. */
typedef struct { char *file; int version, abi; bool generated; } StubVersion;
static _Thread_local StubVersion *g_stubs;
static _Thread_local int          g_stub_count, g_stub_cap;

static _Thread_local bool g_slice;

void iron_origin_set_slice(bool on) { g_slice = on; }
bool iron_origin_in_slice(void) { return g_slice; }
bool iron_origin_is_other_library(const char *filename) {
    return !g_slice && iron_origin_is_library_stub(filename);
}

bool iron_origin_is_standard(const char *filename) {
    return iron_stdlib_origin_classify(filename) == 1 && !iron_origin_is_library_stub(filename);
}

void iron_stdlib_origin_reset(void) {
    for (int i = 0; i < g_count; i++) free(g_paths[i]);
    g_count = 0;
    g_unknown = false;
    for (int i = 0; i < g_marker_count; i++) free(g_markers[i]);
    free(g_markers);
    g_markers = NULL;
    g_marker_count = g_marker_cap = 0;
    shfree(g_marker_seen);
    for (int i = 0; i < g_stub_count; i++) free(g_stubs[i].file);
    free(g_stubs);
    g_stubs = NULL;
    g_stub_count = g_stub_cap = 0;
}

/* The entry of `filename`, made when there is none. NULL without memory. */
static StubVersion *stub_entry(const char *filename) {
    if (!filename) return NULL;
    for (int i = 0; i < g_stub_count; i++)
        if (strcmp(g_stubs[i].file, filename) == 0) return &g_stubs[i];
    if (g_stub_count == g_stub_cap) {
        int cap = g_stub_cap ? g_stub_cap * 2 : 4;
        StubVersion *grown = (StubVersion *)realloc(g_stubs, sizeof(StubVersion) * (size_t)cap);
        if (!grown) return NULL;
        g_stubs = grown;
        g_stub_cap = cap;
    }
    char *copy = strdup(filename);
    if (!copy) return NULL;
    g_stubs[g_stub_count] = (StubVersion){ .file = copy };
    return &g_stubs[g_stub_count++];
}

void iron_stub_borrow_version_set(const char *filename, int version) {
    StubVersion *stub = stub_entry(filename);
    if (stub) stub->version = version;
}

void iron_stub_generated_set(const char *filename) {
    StubVersion *stub = stub_entry(filename);
    if (stub) stub->generated = true;
}

void iron_stub_interface_version_set(const char *filename, int version) {
    StubVersion *stub = stub_entry(filename);
    if (stub) stub->abi = version;
}

const char *iron_stub_generated_get(int i, int *version) {
    for (int k = 0; k < g_stub_count; k++) {
        if (!g_stubs[k].generated || i-- > 0) continue;
        *version = g_stubs[k].abi;
        return g_stubs[k].file;
    }
    return NULL;
}

int iron_stub_borrow_version(const char *filename) {
    if (!filename) return 0;
    for (int i = 0; i < g_stub_count; i++)
        if (strcmp(g_stubs[i].file, filename) == 0) return g_stubs[i].version;
    return 0;
}

void iron_source_marker_add(const char *path) {
    if (!path) return;
    if (g_marker_seen && shgeti(g_marker_seen, path) >= 0) return;
    if (g_marker_count == g_marker_cap) {
        int cap = g_marker_cap ? g_marker_cap * 2 : 16;
        char **grown = (char **)realloc(g_markers, sizeof(char *) * (size_t)cap);
        if (!grown) return;
        g_markers = grown;
        g_marker_cap = cap;
    }
    char *copy = strdup(path);
    if (!copy) return;
    g_markers[g_marker_count++] = copy;
    shput(g_marker_seen, copy, 1);
}

const char *iron_source_marker_get(int i) {
    return (i >= 0 && i < g_marker_count) ? g_markers[i] : NULL;
}

void iron_stdlib_origin_add(const char *path) {
    if (!path) return;
    if (g_count >= IRON_STDLIB_ORIGIN_MAX) { g_unknown = true; return; }
    char *copy = strdup(path);
    if (!copy) { g_unknown = true; return; }
    g_paths[g_count++] = copy;
}

void iron_stdlib_origin_mark_unknown(void) {
    g_unknown = true;
}

bool iron_origin_is_library_stub(const char *filename) {
    static const char suffix[] = ".iron-stub";
    size_t n = filename ? strlen(filename) : 0;
    return n >= sizeof(suffix) - 1 && strcmp(filename + n - (sizeof(suffix) - 1), suffix) == 0;
}

bool iron_origin_is_stub_changes_types(const char *filename, const char *func_name) {
    /* The name first: nearly every function fails at its first letter. */
    return func_name &&
           strncmp(func_name, IRON_STUB_CHANGES_PREFIX, sizeof(IRON_STUB_CHANGES_PREFIX) - 1) == 0 &&
           iron_origin_is_library_stub(filename);
}

bool iron_origin_is_stub_library_init(const char *filename, const char *func_name) {
    return func_name &&
           strncmp(func_name, IRON_STUB_LIBRARY_INIT, sizeof(IRON_STUB_LIBRARY_INIT) - 1) == 0 &&
           iron_origin_is_library_stub(filename);
}

void iron_origin_package_word(const char *package, char *buf, size_t n) {
    static const char hex[] = "0123456789abcdef";
    size_t w = 0;
    for (const unsigned char *c = (const unsigned char *)(package ? package : ""); *c; c++) {
        bool plain = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9');
        size_t need = plain ? 1 : *c == '_' ? 2 : 3;
        /* A whole byte or none: a cut escape could read as another name. */
        if (w + need >= n) break;
        if (plain) {
            buf[w++] = (char)*c;
        } else if (*c == '_') {
            buf[w++] = '_';
            buf[w++] = '_';
        } else {
            buf[w++] = '_';
            buf[w++] = hex[*c >> 4];
            buf[w++] = hex[*c & 15];
        }
    }
    if (n) buf[w] = '\0';
}

bool iron_stdlib_origin_is_stub_file(const char *filename) {
    if (g_unknown) return true;
    if (!filename) return false;
    if (iron_origin_is_library_stub(filename)) return true;
    for (int i = 0; i < g_count; i++)
        if (strcmp(g_paths[i], filename) == 0) return true;
    return false;
}

bool iron_origin_may_declare_summary(const char *filename) {
    if (g_unknown) return true;
    if (!filename) return false;
    if (iron_origin_is_library_stub(filename)) return true;
    for (int i = 0; i < g_count; i++)
        if (strcmp(g_paths[i], filename) == 0) return true;
    return false;
}

int iron_stdlib_origin_classify(const char *filename) {
    if (g_unknown || g_count == 0) return -1;
    if (!filename) return 0;
    /* A file of the program, of which a slice has the interface. */
    if (g_slice && iron_origin_is_library_stub(filename)) return 0;
    return iron_stdlib_origin_is_stub_file(filename) ? 1 : 0;
}
